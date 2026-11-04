#include "luthpch.h"
#include "luth/jobs/JobSystem.h"
#include "luth/jobs/Fiber.h"
#include "luth/jobs/SpinLock.h"
#include "luth/jobs/MPMCQueue.h"
#include "luth/jobs/WorkStealingDeque.h"
#include "luth/core/diagnostics/Log.h"
#include "luth/core/diagnostics/Profiler.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <emmintrin.h> // _mm_pause
#include <thread>
#include <vector>

#ifdef _WIN32
#include <windows.h>   // Fibers, FLS, WaitOnAddress
#pragma comment(lib, "Synchronization.lib") // WaitOnAddress / WakeByAddress
#endif

// V<n> markers refer to JobSystem hazards; see docs/development/arch/version-glossary.md

namespace Luth::JobSystem
{
    // ---- Constants ----

    static constexpr u32 MAX_FIBERS         = 512;
    static constexpr u32 HIGH_QUEUE_SIZE    = 4096;  // Must be power of 2
    static constexpr u32 BACKGROUND_QUEUE_SIZE = 4096; // Must be power of 2
    static constexpr u32 LOCAL_DEQUE_SIZE   = 1024;
    static constexpr u32 MAX_INLINE_DEPTH   = 4;     // V5: depth-limited inline execution

    // Stable pointer-identity names for TRACY_FIBERS instrumentation.
    static char s_FiberNames[MAX_FIBERS][16];
    static char s_SchedulerNames[MAX_WORKER_THREADS][16];

    // ---- Internal Job Struct ----

    struct Job
    {
        JobFunction Function = nullptr;
        void* Data = nullptr;
        Counter* CounterPtr = nullptr;
        u32 JobIndex = 0;
        u32 GroupIndex = 0;
        const char* Name = "Job"; // Tracy zone label
        Stage StageTag = Stage::Main;
        bool Background = false; // Priority::Low: holds a background slot while its fiber lives
    };

    // Per-fiber JobContext lookup via TIB ArbitraryUserPointer at gs:[0x28], swapped
    // per switch by FiberPrimitive.asm's jump_fcontext save/restore of NT_TIB fields.

    static void SetCurrentContext(JobContext* ctx)
    {
        __writegsqword(0x28, reinterpret_cast<uintptr_t>(ctx));
    }

    // Forward-declare; body needs s_Data which is defined below.
    static const char* GetMyTracyName();

    // ---- Per-Worker Data (indexed by thread ID, not per-fiber) ----

    struct WorkerData
    {
        std::thread Thread;
        Fiber SchedulerFiber;   // The OS thread converted to fiber
        Fiber* CurrentFiber = nullptr;
        std::unique_ptr<WorkStealingDeque<Job>> LocalDeque;
        JobContext Context;     // One context per fiber (swapped on fiber switch)
        u32 ThreadIndex = 0;

        WorkerData() : LocalDeque(std::make_unique<WorkStealingDeque<Job>>(LOCAL_DEQUE_SIZE)) {}
    };

    // ---- Global Scheduler Data ----

    struct SchedulerData
    {
        // Workers
        std::vector<WorkerData> Workers;
        u32 ThreadCount = 0;
        std::atomic<bool> Running = false;

        // Fiber Pool
        Fiber FiberPool[MAX_FIBERS];
        Job FiberJobs[MAX_FIBERS]; // Per-fiber job storage (avoids thread_local lifetime issue)
        JobContext FiberContexts[MAX_FIBERS]; // One context per fiber
        SpinLock FiberPoolLock;
        u32 FreeFibers[MAX_FIBERS];
        u32 FreeFiberCount = 0;

        // Global frame queue (Lock-Free MPMC): High, plus Normal from threads that own no deque
        MPMCQueue<Job, HIGH_QUEUE_SIZE> HighQueue;

        // Background queue (Priority::Low): polled only after every frame source is empty, and only through a
        // slot, so at most BackgroundLimit background fibers run at once. A slot is held while the job runs or
        // yields, given back while it is parked in WaitForCounter (retaken on resume, over the cap if need be) and
        // released when the job returns.
        MPMCQueue<Job, BACKGROUND_QUEUE_SIZE> BackgroundQueue;
        alignas(64) std::atomic<u32> BackgroundRunning{ 0 };
        u32 BackgroundLimit = 1;

        // Frame (non-background) fibers parked in WaitForCounter, per home worker. A worker with one neither starts
        // nor resumes background work: the parked fiber is pinned to it and could only resume once that work
        // yielded. Written and read only on the owning worker's thread (a fiber parks and resumes on its home
        // worker); one cache line each.
        struct alignas(64) ParkedCount { u32 Value = 0; };
        ParkedCount ParkedFrameFibers[MAX_WORKER_THREADS]{};

        // Quiesce: every submitted job counts until its body and counter decrement have run. Touched by every job,
        // so it gets its own cache line away from the V4 epoch.
        alignas(64) std::atomic<u32> Outstanding{ 0 };
        std::atomic<u32> Quiescing{ 0 };

        // V4: one work-available epoch for every kind of insertion (high queue, local deque, ready list).
        // Idle workers WaitOnAddress on it; NotifyWork bumps it and wakes only when someone sleeps.
        // invariant: both counters are seq_cst so a sleeper either sees the push in its pre-sleep scan or
        // the producer sees the sleeper and wakes it; see arch/fiber-system.md (V4).
        alignas(64) std::atomic<u32> WorkEpoch{ 0 };
        std::atomic<u32> Sleepers{ 0 };

        // Ready Fibers (waiting fibers whose counter reached target)
        Fiber* ReadyFibers[MAX_FIBERS];
        u32 ReadyFiberCount = 0;
        SpinLock ReadyFibersLock;

        // Global Contexts (propagated at frame boundary)
        std::atomic<CommandAllocatorPool*> GlobalCommandPool = nullptr;

        // Stats
        std::atomic<u32> PeakFibers = 0;

        // Per-worker live state (separate from WorkerData to avoid breaking move semantics). Read by
        // SetWorkerState to bank time into the state being left.
        std::atomic<WorkerState> WorkerStates[MAX_WORKER_THREADS]{};

        // Per-frame stats counters (reset by ResetFrameStats). Read by ProfilerPanel only;
        // relaxed loads/stores throughout, no synchronization with workers.
        std::atomic<u32> FrameJobsExecuted = 0;
        std::atomic<u32> FrameStealAttempts = 0;
        std::atomic<u32> FrameStealSuccesses = 0;
        std::atomic<u32> FrameFiberYields = 0;

        // Sticky (not reset per frame) so ProfilerPanel still shows the last value on iterations where a stage was gated off.
        std::atomic<f32> LastGameStageMs = 0.0f;
        std::atomic<f32> LastRenderStageMs = 0.0f;

        // Per-worker occupancy + counters. StateNanos bank the time spent in the state a worker is LEAVING
        // on each SetWorkerState transition. Written only by the owning worker, so no contention; monotonic
        // (the profiler diffs successive snapshots for a window). Jobs/Steals reset per frame.
        std::atomic<u64> WorkerStateNanos[MAX_WORKER_THREADS][4]{};
        u64              WorkerLastTransitionNs[MAX_WORKER_THREADS]{};
        std::atomic<u32> WorkerJobs[MAX_WORKER_THREADS]{};
        std::atomic<u32> WorkerSteals[MAX_WORKER_THREADS]{};
    };

    static SchedulerData s_Data;

    static const char* GetMyTracyName()
    {
        JobContext* ctx = GetCurrentJobContext();
        if (!ctx) return "Unknown";
        // Pool-fiber contexts live in FiberContexts[]; worker schedulers in WorkerData::Context.
        JobContext* poolBase = &s_Data.FiberContexts[0];
        if (ctx >= poolBase && ctx < poolBase + MAX_FIBERS)
            return s_FiberNames[ctx - poolBase];
        return s_SchedulerNames[ctx->ThreadIndex];
    }

    // Monotonic nanosecond clock for per-worker occupancy accounting.
    static u64 NowNs()
    {
        return (u64)std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    // Worker state observed by the profiler; relaxed throughout. Banks time spent in the state being LEFT
    // into this worker's occupancy bin (owner-only write; the first transition is skipped via last==0).
    static void SetWorkerState(u32 index, WorkerState state)
    {
        const u64 now  = NowNs();
        const u64 last = s_Data.WorkerLastTransitionNs[index];
        if (last != 0) {
            const WorkerState prev = s_Data.WorkerStates[index].load(std::memory_order_relaxed);
            s_Data.WorkerStateNanos[index][static_cast<u8>(prev)].fetch_add(now - last, std::memory_order_relaxed);
        }
        s_Data.WorkerLastTransitionNs[index] = now;

        s_Data.WorkerStates[index].store(state, std::memory_order_relaxed);
    }

    // ---- Worker Thread ID ----
    // thread_local is safe here: per-OS-thread, not per-fiber. Worker index doesn't change when fibers switch on the same OS thread.

    static thread_local u32 t_WorkerIndex = 0;
    static thread_local bool t_IsMainThread = false;
    // True only on pool workers 1..N. Main, the IO thread, watchers and any other std::thread own no deque and no
    // fiber state, so they submit through the global queue and wait by spinning.
    static thread_local bool t_IsPoolWorker = false;

    // ---- Fiber Pool Management ----

    static Fiber* AllocateFiber()
    {
        SpinLockGuard lock(s_Data.FiberPoolLock);

        if (s_Data.FreeFiberCount == 0)
        {
            LH_LOG(Jobs, error, "Fiber Pool Exhausted! ({0} fibers)", MAX_FIBERS);
            return nullptr;
        }

        u32 index = s_Data.FreeFibers[--s_Data.FreeFiberCount];

        u32 used = MAX_FIBERS - s_Data.FreeFiberCount;
        u32 peak = s_Data.PeakFibers.load(std::memory_order_relaxed);
        if (used > peak) s_Data.PeakFibers.store(used, std::memory_order_relaxed);

        return &s_Data.FiberPool[index];
    }

    // `all` for insertions a specific worker must see: a ready fiber may be pinned to any of them, and a
    // parallel-for wants every idle worker, not one.
    static void NotifyWork(bool all)
    {
        s_Data.WorkEpoch.fetch_add(1, std::memory_order_seq_cst);
        if (s_Data.Sleepers.load(std::memory_order_seq_cst) == 0) return;
#ifdef _WIN32
        if (all) WakeByAddressAll(&s_Data.WorkEpoch);
        else     WakeByAddressSingle(&s_Data.WorkEpoch);
#endif
    }

    static void FreeFiber(Fiber* fiber)
    {
        u32 index = (u32)(fiber - s_Data.FiberPool);

        SpinLockGuard lock(s_Data.FiberPoolLock);
        s_Data.FreeFibers[s_Data.FreeFiberCount++] = index;
    }

    static JobContext* GetFiberContext(Fiber* fiber)
    {
        u32 index = (u32)(fiber - s_Data.FiberPool);
        return &s_Data.FiberContexts[index];
    }

    // ---- Background slots ----

    static void ReleaseBackgroundSlot();

    // Reserve a slot, then pop. A reservation that finds the queue empty is given back and announced, because a
    // worker that saw the cap full during the reservation may have gone to sleep with a job queued.
    static bool TryPopBackground(Job& job)
    {
        // Never reserve on an empty queue: the give-back wakes every sleeper, and they would wake each other forever.
        // A push after this check bumps the epoch itself (V4), so nothing is lost.
        if (s_Data.BackgroundQueue.IsEmpty()) return false;
        u32 running = s_Data.BackgroundRunning.load(std::memory_order_seq_cst);
        while (running < s_Data.BackgroundLimit)
        {
            if (!s_Data.BackgroundRunning.compare_exchange_weak(running, running + 1, std::memory_order_seq_cst))
                continue;
            if (s_Data.BackgroundQueue.TryPop(job))
                return true;
            ReleaseBackgroundSlot();
            return false;
        }
        return false;
    }

    static void ReleaseBackgroundSlot()
    {
        s_Data.BackgroundRunning.fetch_sub(1, std::memory_order_seq_cst);
        // Unconditional, and to everyone: a sleeper that saw the cap full is waiting for this epoch bump, and a
        // single wake could land on a worker that may not take background work (a parked frame fiber).
        NotifyWork(true);
    }

    static bool MayStartBackground(u32 workerIndex)
    {
        return s_Data.ParkedFrameFibers[workerIndex].Value == 0;
    }

    // Push back a job that was popped but could not start (fiber pool exhausted, stack allocation failed).
    static void Requeue(const Job& job)
    {
        if (job.Background)
        {
            while (!s_Data.BackgroundQueue.TryPush(job)) _mm_pause();
            ReleaseBackgroundSlot();   // wakes everyone
            return;
        }
        while (!s_Data.HighQueue.TryPush(job)) _mm_pause();
        NotifyWork(false);
    }

    // A job's body and counter decrement have both run.
    static void FinishJob()
    {
        s_Data.Outstanding.fetch_sub(1, std::memory_order_release);
    }

    // ---- Counter Decrement Logic ----

    static void DecrementCounter(Counter* counter)
    {
        // Atomic decrement with Busy Bit (Bit 0 = Busy, Bits 1..31 = Count)
        u32 old = counter->Value.load();
        while (true)
        {
            // If Busy (odd), spin until clear
            if ((old & 1) == 1)
            {
                _mm_pause();
                old = counter->Value.load();
                continue;
            }

            if (old < 2) break; // Should not happen

            if (old == 2) // Last job (Count 1 -> 0)
            {
                // Set Busy Bit (Value 1)
                if (counter->Value.compare_exchange_weak(old, 1))
                    break;
            }
            else // old > 2
            {
                // Decrement count (Value - 2)
                if (counter->Value.compare_exchange_weak(old, old - 2))
                    break;
            }
        }

        if (old == 2)
        {
            // Counter reached zero: wake waiting fibers.
            while (counter->Lock.test_and_set(std::memory_order_acquire))
                _mm_pause();

            Fiber* waitingFiber = counter->WaitingListHead;
            counter->WaitingListHead = nullptr;

            counter->Lock.clear(std::memory_order_release);

            // Move all waiting fibers to the Ready list
            while (waitingFiber)
            {
                Fiber* next = waitingFiber->NextWaiting;
                waitingFiber->NextWaiting = nullptr;

                {
                    SpinLockGuard lock(s_Data.ReadyFibersLock);
                    s_Data.ReadyFibers[s_Data.ReadyFiberCount++] = waitingFiber;
                }

                // V4: the fiber may be pinned to a worker that is asleep, so wake them all.
                NotifyWork(true);

                waitingFiber = next;
            }

            // Clear Busy Bit (Value 1 -> 0)
            counter->Value.fetch_sub(1);
        }
    }

    // ---- Public counter primitives (declared in AtomicCounter.h) ----

    void AtomicCounter::Increment(u32 n)
    {
        Value.fetch_add(n << 1);
    }

    void AtomicCounter::Decrement(u32 n)
    {
        for (u32 i = 0; i < n; ++i)
            DecrementCounter(this);
    }

    // ---- Fiber Entry Point ----

    // A custom fiber stack has no OS top-level SEH frame (CreateFiber's BaseFiberStart supplies one), so a fault
    // in a job would end the process without reaching the process filter: no CrashHandler report, no WER.
    // Route it there explicitly, as BaseFiberStart does.
    static void RunJobGuarded(JobFunction fn, JobArgs args)
    {
        __try { fn(args); }
        __except (UnhandledExceptionFilter(GetExceptionInformation()))
        {
            TerminateProcess(GetCurrentProcess(), GetExceptionCode());
        }
    }

    static void WINAPI FiberEntryPoint(void* args)
    {
        Job* jobPtr = (Job*)args;

        // Set up FLS for this fiber
        Fiber* self = s_Data.Workers[t_WorkerIndex].CurrentFiber;
        JobContext* ctx = GetFiberContext(self);

        // Propagate global state. GlobalCommandPool is set once per frame by the main thread before
        // any worker dispatch; relaxed is safe, the frame fence orders the publish.
        ctx->CommandPool = s_Data.GlobalCommandPool.load(std::memory_order_relaxed);
        ctx->ThreadIndex = t_WorkerIndex;
        ctx->FiberID = (u32)(self - s_Data.FiberPool);
        ctx->IsRecording = false;
        ctx->InlineDepth = 0;
        ctx->CurrentStage = jobPtr ? jobPtr->StageTag : Stage::Main;
        ctx->IsBackground = jobPtr && jobPtr->Background;
        ctx->Allocator = &Memory::TaggedPageAllocator::Get();
        ctx->CpuCache = {};
        ctx->GpuCache = {};
        SetCurrentContext(ctx);

        // Pin yielded resumes to this worker; see WorkerThreadLoop ready-pickup.
        self->PinnedThreadIndex = t_WorkerIndex;

        LH_PROFILE_FIBER_ENTER(s_FiberNames[ctx->FiberID]);

        if (jobPtr && jobPtr->Function)
        {
            LH_PROFILE_SCOPE_DYNAMIC_CSTR(jobPtr->Name);

            JobArgs jArgs{ jobPtr->JobIndex, jobPtr->GroupIndex, jobPtr->Data };
            RunJobGuarded(jobPtr->Function, jArgs);

            // Slot first: whoever the counter wakes sees the slot already free.
            if (jobPtr->Background)
                ReleaseBackgroundSlot();
            if (jobPtr->CounterPtr)
                DecrementCounter(jobPtr->CounterPtr);

            s_Data.FrameJobsExecuted.fetch_add(1, std::memory_order_relaxed);
            s_Data.WorkerJobs[t_WorkerIndex].fetch_add(1, std::memory_order_relaxed);
            FinishJob();
        }

        self->IsFinished = true;
        LH_PROFILE_FIBER_LEAVE;
        Fiber::SwitchTo(*self, s_Data.Workers[t_WorkerIndex].SchedulerFiber);
    }

    // ---- Worker Thread Loop ----

    static void WorkerThreadLoop(u32 workerIndex)
    {
        LH_PROFILE_THREAD("Worker");

        t_WorkerIndex = workerIndex;
        t_IsMainThread = false;
        t_IsPoolWorker = true;

        WorkerData& worker = s_Data.Workers[workerIndex];
        worker.ThreadIndex = workerIndex;

        // Wrap OS thread as a Fiber so the scheduler can switch away. Seeds gs:[0x28] / FLS
        // with worker.Context on the custom / Win32 backends respectively.
        worker.SchedulerFiber = Fiber::CaptureCurrentThreadAsFiber(&worker.Context);
        worker.CurrentFiber = &worker.SchedulerFiber;

        // Set up initial context for the scheduler fiber
        worker.Context.ThreadIndex = workerIndex;
        SetCurrentContext(&worker.Context);

        LH_PROFILE_FIBER_ENTER(s_SchedulerNames[workerIndex]);

        while (s_Data.Running.load(std::memory_order_relaxed))
        {
            // Priority 1: resume ready fibers pinned to this worker. Yielded fibers may carry per-thread
            // state (Tracy zones, etc.) that must end on the OS thread it began on. Sub-jobs never yield,
            // so work-stealing still distributes them freely.
            // Frame fibers first: a resumed background fiber may run for a long time before it yields again, so none
            // resumes here while a frame fiber is parked on this worker.
            Fiber* readyFiber = nullptr;
            {
                SpinLockGuard lock(s_Data.ReadyFibersLock);
                const bool backgroundOk = MayStartBackground(workerIndex);
                u32 pick = ~0u;
                for (u32 i = s_Data.ReadyFiberCount; i-- > 0; )
                {
                    Fiber* candidate = s_Data.ReadyFibers[i];
                    if (candidate->IsPinned() && candidate->PinnedThreadIndex != workerIndex) continue;
                    const bool background = GetFiberContext(candidate)->IsBackground;
                    if (background && !backgroundOk) continue;
                    pick = i;
                    if (!background) break;
                }
                if (pick != ~0u)
                {
                    readyFiber = s_Data.ReadyFibers[pick];
                    s_Data.ReadyFibers[pick] = s_Data.ReadyFibers[--s_Data.ReadyFiberCount];
                }
            }

            if (readyFiber)
            {
                SetWorkerState(workerIndex, WorkerState::Running);
                JobContext* fiberCtx = GetFiberContext(readyFiber);
                fiberCtx->ThreadIndex = workerIndex;
                SetCurrentContext(fiberCtx);

                worker.CurrentFiber = readyFiber;

                LH_PROFILE_FIBER_LEAVE;
                Fiber::SwitchTo(worker.SchedulerFiber, *readyFiber);
                LH_PROFILE_FIBER_ENTER(s_SchedulerNames[workerIndex]);

                worker.CurrentFiber = &worker.SchedulerFiber;
                SetCurrentContext(&worker.Context);

                if (readyFiber->IsFinished)
                    FreeFiber(readyFiber);

                continue;
            }

            // Priority 2: global high queue (MPMC)
            Job job;
            bool foundJob = false;

            if (s_Data.HighQueue.TryPop(job))
            {
                foundJob = true;
            }
            // Priority 3: local deque (LIFO for cache locality)
            else if (worker.LocalDeque->TryPop(job))
            {
                foundJob = true;
            }
            // Priority 4: steal from other workers (FIFO for load balance)
            else
            {
                s_Data.FrameStealAttempts.fetch_add(1, std::memory_order_relaxed);
                u32 victimStart = workerIndex + 1;
                for (u32 i = 0; i < s_Data.ThreadCount; ++i)
                {
                    u32 victim = (victimStart + i) % s_Data.ThreadCount;
                    if (victim == workerIndex) continue;

                    if (s_Data.Workers[victim].LocalDeque->TrySteal(job))
                    {
                        SetWorkerState(workerIndex, WorkerState::Stealing);
                        s_Data.FrameStealSuccesses.fetch_add(1, std::memory_order_relaxed);
                        s_Data.WorkerSteals[workerIndex].fetch_add(1, std::memory_order_relaxed);
                        foundJob = true;
                        break;
                    }
                }
            }
            // Priority 5: background work, only when every frame source is empty, a slot is free and no frame fiber
            // is parked on this worker
            if (!foundJob && MayStartBackground(workerIndex) && TryPopBackground(job))
                foundJob = true;

            if (foundJob)
            {
                SetWorkerState(workerIndex, WorkerState::Running);
                Fiber* fiber = AllocateFiber();
                if (!fiber)
                {
                    // Pool exhausted: the job must go back to its own queue, a dropped push loses it
                    Requeue(job);
                    _mm_pause();
                    continue;
                }

                // Store job in per-fiber storage (NOT thread_local; survives fiber yield)
                u32 fiberIndex = (u32)(fiber - s_Data.FiberPool);
                s_Data.FiberJobs[fiberIndex] = job;

                // Re-arm the pooled fiber on its own stack; the owning JobContext is patched into the
                // gs:[0x28] save slot so the first resume restores it into the TIB.
                JobContext* fiberCtx = GetFiberContext(fiber);
                if (!Fiber::Prepare(*fiber, FiberEntryPoint, &s_Data.FiberJobs[fiberIndex], fiberCtx))
                {
                    FreeFiber(fiber);
                    Requeue(job);
                    continue;
                }

                *fiberCtx = {};
                fiberCtx->ThreadIndex = workerIndex;
                SetCurrentContext(fiberCtx);

                worker.CurrentFiber = fiber;

                LH_PROFILE_FIBER_LEAVE;
                Fiber::SwitchTo(worker.SchedulerFiber, *fiber);
                LH_PROFILE_FIBER_ENTER(s_SchedulerNames[workerIndex]);

                worker.CurrentFiber = &worker.SchedulerFiber;
                SetCurrentContext(&worker.Context);

                if (fiber->IsFinished)
                    FreeFiber(fiber);

                continue;
            }

            // Priority 6: idle, wait for work (V4)
#ifdef _WIN32
            {
                // V4 compare-and-wait: announce the sleep, snapshot the epoch, then re-scan everything this
                // worker could run. Any insertion after the snapshot changes the epoch, so WaitOnAddress
                // returns at once instead of sleeping through it.
                s_Data.Sleepers.fetch_add(1, std::memory_order_seq_cst);
                u32 gen = s_Data.WorkEpoch.load(std::memory_order_seq_cst);

                bool workVisible = !s_Data.HighQueue.IsEmpty() ||
                    (MayStartBackground(workerIndex) && !s_Data.BackgroundQueue.IsEmpty() &&
                     s_Data.BackgroundRunning.load(std::memory_order_seq_cst) < s_Data.BackgroundLimit);
                if (!workVisible)
                {
                    // Only fibers this worker may resume count: a fiber pinned elsewhere is its owner's to
                    // run, and treating it as work is what made idle workers spin on this lock.
                    SpinLockGuard lock(s_Data.ReadyFibersLock);
                    const bool backgroundOk = MayStartBackground(workerIndex);
                    for (u32 i = 0; i < s_Data.ReadyFiberCount && !workVisible; ++i)
                    {
                        Fiber* f = s_Data.ReadyFibers[i];
                        workVisible = (!f->IsPinned() || f->PinnedThreadIndex == workerIndex) &&
                                      (backgroundOk || !GetFiberContext(f)->IsBackground);
                    }
                }
                for (u32 v = 0; v < s_Data.ThreadCount && !workVisible; ++v)
                    workVisible = v != workerIndex && !s_Data.Workers[v].LocalDeque->IsEmpty();

                if (!workVisible)
                {
                    SetWorkerState(workerIndex, WorkerState::Sleeping);
                    WaitOnAddress(&s_Data.WorkEpoch, &gen, sizeof(gen), 1 /* ms, rounds up to the OS tick; shutdown backstop */);
                }
                s_Data.Sleepers.fetch_sub(1, std::memory_order_seq_cst);
            }
#else
            _mm_pause();
#endif
        }

        LH_PROFILE_FIBER_LEAVE;
    }

    // ---- API Implementation ----

    void Init(u32 numThreads)
    {
        if (numThreads == 0) numThreads = std::thread::hardware_concurrency() - 1;
        if (numThreads < 1) numThreads = 1;

        s_Data.ThreadCount = numThreads + 1; // +1 for main thread (index 0)
        s_Data.Running = true;
        // Half the workers at most run background work, so the frame stages keep the other half during an import storm.
        s_Data.BackgroundLimit = numThreads >= 2 ? numThreads / 2 : 1;
        s_Data.BackgroundRunning = 0;
        s_Data.Outstanding = 0;
        s_Data.Quiescing = 0;
        for (auto& parked : s_Data.ParkedFrameFibers) parked.Value = 0;
        // The queues are static: drop anything a previous Init/Shutdown cycle abandoned.
        {
            Job stale;
            while (s_Data.HighQueue.TryPop(stale)) {}
            while (s_Data.BackgroundQueue.TryPop(stale)) {}
            s_Data.ReadyFiberCount = 0;
        }

        // Tracy fiber names; must be ready before any FiberEnter.
        for (u32 i = 0; i < MAX_FIBERS; ++i)
            std::snprintf(s_FiberNames[i], sizeof(s_FiberNames[i]), "Fiber_%u", i);
        for (u32 i = 0; i < MAX_WORKER_THREADS; ++i)
            std::snprintf(s_SchedulerNames[i], sizeof(s_SchedulerNames[i]), "Sched_%u", i);

        // Initialize Fiber Pool
        s_Data.FreeFiberCount = MAX_FIBERS;
        for (u32 i = 0; i < MAX_FIBERS; ++i)
            s_Data.FreeFibers[i] = i;

        // Initialize Workers (index 0 is reserved for main thread)
        s_Data.Workers.resize(s_Data.ThreadCount);

        // Pre-wire the global TaggedPageAllocator pointer onto every scheduler context and every fiber-pool context.
        // The pointer is stable for engine lifetime (function-local singleton); FiberEntryPoint resets CpuCache per-job.
        Memory::TaggedPageAllocator& tpa = Memory::TaggedPageAllocator::Get();
        for (u32 i = 0; i < s_Data.ThreadCount; ++i)
            s_Data.Workers[i].Context.Allocator = &tpa;
        for (u32 i = 0; i < MAX_FIBERS; ++i)
            s_Data.FiberContexts[i].Allocator = &tpa;

        // Main thread setup (index 0)
        t_WorkerIndex = 0;
        t_IsMainThread = true;
        t_IsPoolWorker = false;
        s_Data.Workers[0].ThreadIndex = 0;
        s_Data.Workers[0].SchedulerFiber =
            Fiber::CaptureCurrentThreadAsFiber(&s_Data.Workers[0].Context);
        s_Data.Workers[0].CurrentFiber = &s_Data.Workers[0].SchedulerFiber;
        s_Data.Workers[0].Context.ThreadIndex = 0;
        SetCurrentContext(&s_Data.Workers[0].Context);

        LH_PROFILE_FIBER_ENTER(s_SchedulerNames[0]);

        // Spawn Worker Threads (index 1..N)
        for (u32 i = 1; i < s_Data.ThreadCount; ++i)
        {
            s_Data.Workers[i].Thread = std::thread(WorkerThreadLoop, i);
        }

        LH_LOG(Jobs, info, "JobSystem initialized: {0} workers + main thread (isolated)", numThreads);
    }

    void Shutdown()
    {
        // Callers quiesce first; anything still outstanding here is abandoned with its fiber.
        if (const u32 left = s_Data.Outstanding.load(std::memory_order_acquire); left > 0)
            LH_LOG(Jobs, warn, "JobSystem shutdown with {0} job(s) still outstanding", left);

        s_Data.Running = false;

        LH_PROFILE_FIBER_LEAVE;

        // Wake all sleeping workers
        NotifyWork(true);

        for (u32 i = 1; i < s_Data.ThreadCount; ++i)
        {
            if (s_Data.Workers[i].Thread.joinable())
                s_Data.Workers[i].Thread.join();
        }

        // Destroy fiber pool
        for (u32 i = 0; i < MAX_FIBERS; ++i)
            Fiber::Destroy(s_Data.FiberPool[i]);

        s_Data.Workers.clear();
        LH_LOG(Jobs, info, "JobSystem shut down.");
    }

    void ResetFrameStats()
    {
        s_Data.PeakFibers = 0;
        s_Data.FrameJobsExecuted = 0;
        s_Data.FrameStealAttempts = 0;
        s_Data.FrameStealSuccesses = 0;
        s_Data.FrameFiberYields = 0;

        // Per-worker per-frame counters (occupancy nanos are monotonic, not reset here).
        for (u32 i = 0; i < s_Data.ThreadCount && i < MAX_WORKER_THREADS; ++i) {
            s_Data.WorkerJobs[i].store(0, std::memory_order_relaxed);
            s_Data.WorkerSteals[i].store(0, std::memory_order_relaxed);
        }
    }

    // The TIB slot belongs to the job system only on the main thread and pool workers; elsewhere it is the OS's.
    static JobContext* CallerContext()
    {
        return (t_IsPoolWorker || t_IsMainThread) ? GetCurrentJobContext() : nullptr;
    }

    void Execute(JobFunction function, void* data, Counter* counter, const char* name, Priority priority)
    {
        if (counter) counter->Value.fetch_add(2); // Add 1 count (shifted by 1 for busy bit)

        // Capture parent's stage for child inheritance. Main thread has no JobContext, so its dispatches default to Stage::Main.
        JobContext* parentCtx = CallerContext();
        Stage parentStage = parentCtx ? parentCtx->CurrentStage : Stage::Main;

        Job job;
        job.Function = function;
        job.Data = data;
        job.CounterPtr = counter;
        job.JobIndex = 0;
        job.GroupIndex = 0;
        job.Name = name;
        job.StageTag = parentStage;
        // A background job's sub-jobs are background too, so they neither escape the cap nor land in a deque a frame
        // waiter helps from.
        job.Background = priority == Priority::Low || (parentCtx && parentCtx->IsBackground);

        // Counted before the push so a Quiesce can never see zero while the job is queued.
        s_Data.Outstanding.fetch_add(1, std::memory_order_relaxed);

        if (job.Background)
        {
            while (!s_Data.BackgroundQueue.TryPush(job))
                _mm_pause();
            NotifyWork(true);   // a single wake could land on a worker that may not take background work
        }
        else if (priority == Priority::Normal && t_IsPoolWorker)
        {
            // Push to local deque (worker-thread path). No wake: a lone job is usually waited on by its
            // pusher, which runs it inline (V5). Waking a thief here lets it steal every level of a nested
            // wait chain, each level then pins its own fiber, and a deep chain exhausts the fiber pool.
            s_Data.Workers[t_WorkerIndex].LocalDeque->Push(job);
        }
        else
        {
            // High, or Normal from a thread that owns no deque: global queue. Spin-retry if full.
            while (!s_Data.HighQueue.TryPush(job))
                _mm_pause(); // Workers are consuming, space will free up
            NotifyWork(false);
        }
    }

    void Dispatch(u32 jobCount, u32 groupSize, JobFunction function,
                  void* data, Counter* counter, const char* name, Priority priority)
    {
        if (jobCount == 0) return;

        u32 groupCount = (jobCount + groupSize - 1) / groupSize;
        if (counter) counter->Value.fetch_add(groupCount << 1);
        s_Data.Outstanding.fetch_add(groupCount, std::memory_order_relaxed);
        JobContext* parentCtx = CallerContext();
        Stage parentStage = parentCtx ? parentCtx->CurrentStage : Stage::Main;
        const bool background = priority == Priority::Low || (parentCtx && parentCtx->IsBackground);
        const bool local = !background && priority == Priority::Normal && t_IsPoolWorker;

        for (u32 i = 0; i < groupCount; ++i)
        {
            Job job;
            job.Function = function;
            job.Data = data;
            job.CounterPtr = counter;
            job.JobIndex = i * groupSize;
            job.GroupIndex = i;
            job.Name = name;
            job.StageTag = parentStage;
            job.Background = background;

            if (background)
            {
                while (!s_Data.BackgroundQueue.TryPush(job))
                    _mm_pause();
            }
            else if (local)
            {
                s_Data.Workers[t_WorkerIndex].LocalDeque->Push(job);
            }
            else
            {
                while (!s_Data.HighQueue.TryPush(job))
                    _mm_pause();
            }
        }
        // A parallel-for is only parallel if the idle workers hear about it; inline helping would otherwise
        // run the groups serially until a sleeper's timeout. A single group follows Execute's rule.
        if (groupCount > 1 || !local)
            NotifyWork(groupCount > 1 || background);
    }

    void WaitForCounter(Counter* counter, u32 targetValue)
    {
        if (!counter) return;

        u32 target = targetValue << 1;

        if (!t_IsPoolWorker)
        {
            // V2: Main thread is ISOLATED, no job stealing. Busy-spin with _mm_pause until counter reaches target.
            // Any other non-pool thread has no fiber to park, so it spins the same way.
            while (true)
            {
                u32 v = counter->Value.load(std::memory_order_acquire);
                if (v <= target && (v & 1) == 0) return;
                _mm_pause();
            }
        }

        // Worker fiber path: yield to scheduler
        while (true)
        {
            u32 v = counter->Value.load(std::memory_order_acquire);
            if (v <= target && (v & 1) == 0) return;

            // If Busy bit set, spin briefly
            if ((v & 1) == 1)
            {
                _mm_pause();
                continue;
            }

            // V5: Try to help (depth-limited inline execution)
            JobContext* ctx = GetCurrentJobContext();
            if (ctx && ctx->InlineDepth < MAX_INLINE_DEPTH)
            {
                // Only this worker's own deque: the frame sub-jobs this fiber (or its neighbours) pushed. The global
                // and background queues hold stage, record, physics and import jobs of unbounded length, and running
                // one here would keep a frame fiber from resuming after its own counter reaches zero. A background
                // waiter may also help the background queue (it holds a slot already, and its own children wait
                // there), so a fan-out of background parents cannot strand their children behind the fiber pool.
                Job inlineJob;
                const bool found = s_Data.Workers[t_WorkerIndex].LocalDeque->TryPop(inlineJob) ||
                                   (ctx->IsBackground && s_Data.BackgroundQueue.TryPop(inlineJob));

                if (found)
                {
                    ctx->InlineDepth++;
                    // Run inline job under its own stage tag so its assertions fire correctly
                    // and SetCurrentStage calls inside don't leak into the calling fiber.
                    // Its background class too, so its own sub-jobs are classed by it, not by this waiter.
                    Stage savedStage = ctx->CurrentStage;
                    const bool savedBackground = ctx->IsBackground;
                    ctx->CurrentStage = inlineJob.StageTag;
                    ctx->IsBackground = inlineJob.Background;
                    {
                        JobArgs jArgs{ inlineJob.JobIndex, inlineJob.GroupIndex, inlineJob.Data };
                        inlineJob.Function(jArgs);

                        if (inlineJob.CounterPtr)
                            DecrementCounter(inlineJob.CounterPtr);
                        FinishJob();
                    }
                    ctx->CurrentStage = savedStage;
                    ctx->IsBackground = savedBackground;
                    ctx->InlineDepth--;
                    continue; // Re-check the wait counter
                }
            }

            // No inline work available or depth exceeded: yield to scheduler via the counter's wait list.
            while (counter->Lock.test_and_set(std::memory_order_acquire))
                _mm_pause();

            // Double-check inside lock
            v = counter->Value.load(std::memory_order_acquire);
            if (v <= target && (v & 1) == 0)
            {
                counter->Lock.clear(std::memory_order_release);
                return;
            }

            if ((v & 1) == 1)
            {
                counter->Lock.clear(std::memory_order_release);
                _mm_pause();
                continue;
            }

            // Add current fiber to wait list
            Fiber* currentFiber = s_Data.Workers[t_WorkerIndex].CurrentFiber;
            currentFiber->NextWaiting = counter->WaitingListHead;
            counter->WaitingListHead = currentFiber;

            counter->Lock.clear(std::memory_order_release);

            currentFiber->WaitCounter = counter;
            currentFiber->WaitTarget = targetValue;

            // A parked background fiber gives its slot back (a Low job waiting on Low children must not starve them)
            // and takes one again on resume, over the cap if need be. A parked frame fiber keeps its worker off
            // background work until it resumes there.
            const bool background = ctx && ctx->IsBackground;
            const u32 home = t_WorkerIndex;
            if (background) ReleaseBackgroundSlot();
            else            ++s_Data.ParkedFrameFibers[home].Value;

            LH_PROFILE_FIBER_LEAVE;
            Fiber::SwitchTo(*currentFiber, s_Data.Workers[t_WorkerIndex].SchedulerFiber);
            LH_PROFILE_FIBER_ENTER(GetMyTracyName());

            if (background) s_Data.BackgroundRunning.fetch_add(1, std::memory_order_seq_cst);
            else            --s_Data.ParkedFrameFibers[home].Value;

            // invariant: DecrementCounter wakes us BEFORE its final fetch_sub(1) clears the busy bit; returning would UAF
            // caller's stack-local counter. Loop back; the busy-bit spin path blocks until fetch_sub(1) completes.
        }
    }

    void YieldFiber()
    {
        if (!t_IsPoolWorker) return; // Main thread cannot yield (V2); other non-pool threads have no fiber

        // V3: Assert not recording
        JobContext* ctx = GetCurrentJobContext();
        assert(!ctx || !ctx->IsRecording &&
            "YieldFiber called while IsRecording == true! Contract 4 violation.");

        Fiber* currentFiber = s_Data.Workers[t_WorkerIndex].CurrentFiber;
        if (currentFiber == &s_Data.Workers[t_WorkerIndex].SchedulerFiber)
            return; // Already in scheduler

        s_Data.FrameFiberYields.fetch_add(1, std::memory_order_relaxed);

        // Push to ready list (so it gets picked up again)
        {
            SpinLockGuard lock(s_Data.ReadyFibersLock);
            s_Data.ReadyFibers[s_Data.ReadyFiberCount++] = currentFiber;
        }

        LH_PROFILE_FIBER_LEAVE;
        Fiber::SwitchTo(*currentFiber, s_Data.Workers[t_WorkerIndex].SchedulerFiber);
        LH_PROFILE_FIBER_ENTER(GetMyTracyName());
    }

    bool IsBusy(const Counter* counter)
    {
        if (!counter) return false;
        u32 v = counter->Value.load(std::memory_order_acquire);
        return v > 0;
    }

    Stats GetStats()
    {
        Stats stats{};
        stats.ThreadCount = s_Data.ThreadCount;
        stats.TotalFibers = MAX_FIBERS;
        stats.FreeFibers  = s_Data.FreeFiberCount;
        stats.PeakFibers  = s_Data.PeakFibers.load(std::memory_order_relaxed);
        stats.HighQueueSize = s_Data.HighQueue.GetSize();
        stats.BackgroundQueueSize = s_Data.BackgroundQueue.GetSize();
        stats.BackgroundRunning = s_Data.BackgroundRunning.load(std::memory_order_relaxed);
        stats.BackgroundLimit = s_Data.BackgroundLimit;
        stats.Outstanding = s_Data.Outstanding.load(std::memory_order_relaxed);

        // Per-worker occupancy nanos + counters + live deque depth (index 0 = main thread).
        for (u32 i = 0; i < s_Data.ThreadCount && i < MAX_WORKER_THREADS; ++i) {
            for (u32 s = 0; s < 4; ++s)
                stats.PerThreadStateNanos[i][s] = s_Data.WorkerStateNanos[i][s].load(std::memory_order_relaxed);
            stats.PerThreadJobs[i]   = s_Data.WorkerJobs[i].load(std::memory_order_relaxed);
            stats.PerThreadSteals[i] = s_Data.WorkerSteals[i].load(std::memory_order_relaxed);
            stats.PerThreadQueued[i] = (i < s_Data.Workers.size())
                ? (u32)std::max<i64>(0, s_Data.Workers[i].LocalDeque->Size()) : 0u;
        }

        stats.JobsExecuted   = s_Data.FrameJobsExecuted.load(std::memory_order_relaxed);
        stats.StealAttempts   = s_Data.FrameStealAttempts.load(std::memory_order_relaxed);
        stats.StealSuccesses  = s_Data.FrameStealSuccesses.load(std::memory_order_relaxed);
        stats.FiberYields     = s_Data.FrameFiberYields.load(std::memory_order_relaxed);
        stats.ReadyFiberCount = s_Data.ReadyFiberCount;

        stats.GameStageMs   = s_Data.LastGameStageMs.load(std::memory_order_relaxed);
        stats.RenderStageMs = s_Data.LastRenderStageMs.load(std::memory_order_relaxed);

        return stats;
    }

    void Quiesce()
    {
        LH_PROFILE_FUNCTION();
        assert(!t_IsPoolWorker && "Quiesce from a job would wait on itself");
        if (t_IsPoolWorker) return;

        s_Data.Quiescing.fetch_add(1, std::memory_order_seq_cst);
        const auto start = std::chrono::steady_clock::now();
        auto nextWarn = start + std::chrono::seconds(5);
        u32 spins = 0;
        while (s_Data.Outstanding.load(std::memory_order_acquire) != 0)
        {
            if (++spins < 4096) { _mm_pause(); continue; }
            std::this_thread::yield();
            if (std::chrono::steady_clock::now() >= nextWarn)
            {
                LH_LOG(Jobs, warn, "Quiesce: still waiting on {0} job(s)", s_Data.Outstanding.load(std::memory_order_relaxed));
                nextWarn += std::chrono::seconds(5);
            }
        }
        s_Data.Quiescing.fetch_sub(1, std::memory_order_seq_cst);
    }

    void BeginExternalWork()
    {
        s_Data.Outstanding.fetch_add(1, std::memory_order_relaxed);
    }

    void EndExternalWork()
    {
        FinishJob();
    }

    bool IsQuiescing()
    {
        return s_Data.Quiescing.load(std::memory_order_acquire) != 0;
    }

    u32 GetWorkerThreadId()
    {
        return t_WorkerIndex;
    }

    bool IsPoolWorker()
    {
        return t_IsPoolWorker;
    }

    JobContext* GetCurrentJobContext()
    {
        return reinterpret_cast<JobContext*>(__readgsqword(0x28));
    }

    void SetGlobalCommandPool(CommandAllocatorPool* pool)
    {
        s_Data.GlobalCommandPool.store(pool, std::memory_order_relaxed);
    }

    // ---- Stage tag accessors ----

    Stage GetCurrentStage()
    {
        JobContext* ctx = GetCurrentJobContext();
        return ctx ? ctx->CurrentStage : Stage::Main;
    }

    void SetCurrentStage(Stage stage)
    {
        JobContext* ctx = GetCurrentJobContext();
        if (ctx) ctx->CurrentStage = stage;
    }

    void RecordStageTime(Stage stage, f32 ms)
    {
        switch (stage)
        {
            case Stage::Game:   s_Data.LastGameStageMs.store(ms, std::memory_order_relaxed);   break;
            case Stage::Render: s_Data.LastRenderStageMs.store(ms, std::memory_order_relaxed); break;
            default: break;
        }
    }
}
