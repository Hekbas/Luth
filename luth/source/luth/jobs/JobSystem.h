#pragma once

#include "luth/core/types/LuthTypes.h"
#include "luth/jobs/AtomicCounter.h"
#include "luth/memory/TaggedPageAllocator.h"
#include "luth/memory/GPUTaggedPageAllocator.h"
#include <functional>
#include <cassert>

// invariant: V<n> markers in this file refer to JobSystem hazards.
// See docs/development/arch/fiber-system.md for the hazard catalog and version-glossary.md for V<n> labels.
//
// The job scheduler. Naughty-Dog-style fibers with per-fiber context in the TIB, per-worker Chase-Lev work-
// stealing deques for normal-priority jobs, a global lock-free MPMC queue for high-priority dispatches and a
// capped background queue for Low. The main thread (worker 0) is V2-isolated: it pumps OS events and busy-spins
// on frame counters without entering the steal loop. WaitForCounter cooperates with V5 inline execution of the
// waiter's own deque up to depth 4 before falling back to a fiber switch through the AllocateFiber pool.

namespace Luth
{
    struct FrameParams;
    class CommandAllocatorPool;
}

namespace Luth::JobSystem
{
    // ---- Job Descriptor ----

    struct JobArgs
    {
        u32 jobIndex;
        u32 groupIndex;
        void* data;
    };

    using JobFunction = void(*)(JobArgs);
    using Counter = AtomicCounter;

    // ---- Job Priority ----

    enum class Priority : u8
    {
        High,   // Critical path: render recording, physics, audio
        Normal, // General gameplay, entity logic (per-thread Chase-Lev deque; global queue off the pool)
        Low     // Asset loading, imports, bakes: background queue, polled last, at most half the workers at once.
                // invariant: frame work never waits on a Low counter; a frame fiber parked on its worker keeps that
                // worker off background work, so such a wait could deadlock.
    };

    // ---- Worker State (per-thread, profiler viz) ----

    enum class WorkerState : u8
    {
        Idle,
        Running,
        Stealing,
        Sleeping
    };

    // ---- Stage Tag ----
    // Frame-pipeline stage owning the current fiber. Sub-jobs inherit from their dispatching parent.
    // Stage-isolated subsystems assert on it to catch cross-stage mutations that would race under concurrent dispatch.

    enum class Stage : u8
    {
        Main,
        Game,
        Render
    };

    // ---- Runtime Stats ----

    static constexpr u32 MAX_WORKER_THREADS = 64;

    struct Stats
    {
        u32 ThreadCount;
        u32 TotalFibers;
        u32 FreeFibers;
        u32 PeakFibers;
        u32 HighQueueSize;
        u32 BackgroundQueueSize;
        u32 BackgroundRunning;   // background jobs holding a slot (running or suspended)
        u32 BackgroundLimit;
        u32 Outstanding;         // submitted jobs whose body has not finished

        // Per-frame aggregated counters (reset each frame)
        u32 JobsExecuted;
        u32 StealAttempts;
        u32 StealSuccesses;
        u32 FiberYields;
        u32 ReadyFiberCount;

        // Per-stage CPU body time of the last completed frame. Game and render run concurrently in steady state so these can overlap.
        f32 GameStageMs;
        f32 RenderStageMs;

        // Per-worker breakdown (index 0 = main thread). State nanos are CUMULATIVE/monotonic; the
        // profiler diffs successive snapshots for a windowed occupancy %. Jobs/Steals are per-frame.
        u64 PerThreadStateNanos[MAX_WORKER_THREADS][4];  // ns per WorkerState (Idle/Running/Stealing/Sleeping)
        u32 PerThreadJobs[MAX_WORKER_THREADS];           // jobs executed this frame
        u32 PerThreadSteals[MAX_WORKER_THREADS];         // successful steals this frame
        u32 PerThreadQueued[MAX_WORKER_THREADS];         // current local deque depth
    };

    // ---- Job Context: per-fiber state (accessed via GetCurrentJobContext, stored in the TIB ArbitraryUserPointer) ----

    struct JobContext
    {
        // Memory: Allocator points at the global TaggedPageAllocator instance;
        // CpuCache is the per-fiber active page + tag (V6 hot path holds no lock).
        // GpuCache is the per-fiber tagged-heap cache (GPU-side Onion/Garlic split).
        Memory::TaggedPageAllocator* Allocator = nullptr;
        Memory::TaggedPageAllocator::ThreadCache CpuCache{};
        Memory::GPUThreadCache GpuCache{};

        // Frame Data
        const FrameParams* Params = nullptr; // Read-only params for the current frame

        // Command Recording
        CommandAllocatorPool* CommandPool = nullptr;
        void* CurrentCommandAllocator = nullptr;

        // V3: prevents yield while recording VkCommandBuffer
        bool IsRecording = false;

        // V5: inline execution depth tracking
        u32 InlineDepth = 0;

        // Running a Priority::Low job (or a sub-job of one): holds a background slot, and its sub-jobs are background
        bool IsBackground = false;

        Stage CurrentStage = Stage::Main;

        // Metadata
        u32 ThreadIndex = 0;
        u32 FiberID = 0;
    };

    // ---- V3: RAII Recording Scope ----
    // Sets IsRecording = true for the scope duration. Fiber::Yield() asserts on
    // IsRecording, catching VkCommandBuffer thread-affinity violations at the call site.

    struct RecordingScope
    {
        explicit RecordingScope(JobContext* ctx) : m_Ctx(ctx)
        {
            assert(ctx && "RecordingScope: null JobContext");
            assert(!ctx->IsRecording && "RecordingScope: nested recording not allowed");
            ctx->IsRecording = true;
        }

        ~RecordingScope()
        {
            m_Ctx->IsRecording = false;
        }

        RecordingScope(const RecordingScope&) = delete;
        RecordingScope& operator=(const RecordingScope&) = delete;

    private:
        JobContext* m_Ctx;
    };

    // ---- API ----

    // Lifecycle
    void Init(u32 numThreads = 0);
    void Shutdown();
    void ResetFrameStats();

    // Run a single task (defaults to High priority for backward compat).
    // `name` is a Tracy zone label for the dispatched job's outer fiber zone; pass a
    // string literal at the call site (e.g. "AssetLoad"). Defaults to "Job" if omitted.
    void Execute(JobFunction function, void* data = nullptr,
                 Counter* counter = nullptr, const char* name = "Job",
                 Priority priority = Priority::High);

    // Run multiple tasks (data parallelism). See Execute for the `name` contract.
    void Dispatch(u32 jobCount, u32 groupSize, JobFunction function,
                  void* data = nullptr, Counter* counter = nullptr,
                  const char* name = "Job", Priority priority = Priority::Normal);

    // Fiber-aware wait. V5: depth-limited inline execution before fiber switch.
    // Main thread: busy-spins (V2 isolated, no stealing).
    void WaitForCounter(Counter* counter, u32 targetValue = 0);

    // Yield current fiber to scheduler. V3: asserts IsRecording == false.
    void YieldFiber();

    // Returns true if the counter has not reached the target value
    bool IsBusy(const Counter* counter);

    // Blocks the calling thread until no job is queued, running or suspended, including jobs those jobs submit.
    // For teardown and project switch; call from the main thread (never from a job) with the frame pipeline idle.
    // Jobs read IsQuiescing() to cut optional work short while it waits.
    void Quiesce();
    bool IsQuiescing();

    // Work outside the scheduler that will submit a job when it completes (an IO read and its callback) holds Quiesce
    // open the same way a queued job does. Pair every Begin with one End.
    void BeginExternalWork();
    void EndExternalWork();

    Stats GetStats();

    // Returns the index of the current worker thread (0 to N-1)
    u32 GetWorkerThreadId();

    // True on a job-system worker, where blocking on the OS is forbidden. False on main, IO and watcher threads.
    bool IsPoolWorker();

    // Access the current fiber's context (TIB slot; null on threads outside the job system)
    JobContext* GetCurrentJobContext();

    // Set the global command pool for the current frame (used by Renderer at frame boundary)
    void SetGlobalCommandPool(CommandAllocatorPool* pool);

    // Stage tag accessors. GetCurrentStage on the main thread (no JobContext) returns Stage::Main.
    Stage GetCurrentStage();
    void  SetCurrentStage(Stage stage);

    // Records the outer stage body's wall time for ProfilerPanel.
    void RecordStageTime(Stage stage, f32 ms);
}
