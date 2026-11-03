// Scheduler policy: the background queue, the V5 inline-help filter, quiesce and submissions from threads outside
// the pool. The policy tests fail on the pre-policy scheduler (one FIFO for Low and High, inline help from the global
// queue, foreign threads pushing into worker 0's deque, no quiesce); the IO test is a liveness check.

#include <doctest/doctest.h>

#include "luth/core/diagnostics/Log.h"
#include "luth/jobs/JobSystem.h"
#include "luth/jobs/IOThread.h"
#include "support/JobSystemFixture.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace
{
    using namespace Luth;
    using Clock = std::chrono::steady_clock;

    void SpinFor(std::chrono::microseconds d)
    {
        const auto end = Clock::now() + d;
        while (Clock::now() < end) {}
    }

    // A scheduler bug here shows up as a hang (a lost wake, a count that never reaches zero). Fail it instead.
    struct Deadline
    {
        explicit Deadline(const char* what, std::chrono::seconds limit = std::chrono::seconds(60))
            : m_Thread([this, what, limit] {
                  std::unique_lock<std::mutex> lock(m_Mutex);
                  if (!m_Cv.wait_for(lock, limit, [this] { return m_Done; }))
                  {
                      std::fprintf(stderr, "DEADLINE: '%s' did not finish in %llds\n", what, (long long)limit.count());
                      std::fflush(stderr);
                      std::_Exit(3);
                  }
              })
        {}
        ~Deadline()
        {
            { std::lock_guard<std::mutex> lock(m_Mutex); m_Done = true; }
            m_Cv.notify_all();
            m_Thread.join();
        }
        std::mutex m_Mutex;
        std::condition_variable m_Cv;
        bool m_Done = false;
        std::thread m_Thread;
    };

    struct SixWorkers : LuthTests::JobSystemFixture { SixWorkers() : JobSystemFixture(6) {} };
    struct FourWorkers : LuthTests::JobSystemFixture { FourWorkers() : JobSystemFixture(4) {} };
    struct TwoWorkers : LuthTests::JobSystemFixture { TwoWorkers() : JobSystemFixture(2) {} };

    // ---- Cap ----

    struct CapState
    {
        std::atomic<u32> current{ 0 };
        std::atomic<u32> peak{ 0 };
        std::atomic<u32> ran{ 0 };
    };

    void CapJob(JobSystem::JobArgs args)
    {
        auto* s = static_cast<CapState*>(args.data);
        const u32 now = s->current.fetch_add(1) + 1;
        u32 peak = s->peak.load();
        while (now > peak && !s->peak.compare_exchange_weak(peak, now)) {}
        SpinFor(std::chrono::microseconds(3000));
        s->current.fetch_sub(1);
        s->ran.fetch_add(1);
    }

    // ---- Ordering ----

    struct StormState
    {
        std::atomic<u32> lowDone{ 0 };
        std::atomic<u32> lowDoneWhenHighRan{ ~0u };
    };

    void StormJob(JobSystem::JobArgs args)
    {
        SpinFor(std::chrono::microseconds(5000));
        static_cast<StormState*>(args.data)->lowDone.fetch_add(1);
    }

    void FrameJob(JobSystem::JobArgs args)
    {
        auto* s = static_cast<StormState*>(args.data);
        s->lowDoneWhenHighRan.store(s->lowDone.load());
    }

    // ---- Inline filter ----

    struct InlineState
    {
        std::atomic<u32> inlinedLow{ 0 };
        std::atomic<u32> inlinedGlobal{ 0 };
        std::atomic<u32> lowRan{ 0 };
    };

    void ReportInline(std::atomic<u32>& counter)
    {
        const JobSystem::JobContext* ctx = JobSystem::GetCurrentJobContext();
        if (ctx && ctx->InlineDepth > 0) counter.fetch_add(1);
    }

    void LowProbe(JobSystem::JobArgs args)
    {
        auto* s = static_cast<InlineState*>(args.data);
        ReportInline(s->inlinedLow);
        SpinFor(std::chrono::microseconds(200));
        s->lowRan.fetch_add(1);
    }

    void SlowGlobalChild(JobSystem::JobArgs args)
    {
        ReportInline(static_cast<InlineState*>(args.data)->inlinedGlobal);
        SpinFor(std::chrono::microseconds(2000));
    }

    void WaitingRoot(JobSystem::JobArgs args)
    {
        auto* s = static_cast<InlineState*>(args.data);
        for (u32 i = 0; i < 4; ++i)
        {
            JobSystem::Counter c;
            JobSystem::Execute(SlowGlobalChild, s, &c, "SlowGlobalChild", JobSystem::Priority::High);
            JobSystem::WaitForCounter(&c);
        }
    }

    // ---- Quiesce ----

    struct QuiesceState
    {
        std::atomic<u32> executed{ 0 };
    };

    void QuiesceLeaf(JobSystem::JobArgs args)
    {
        SpinFor(std::chrono::microseconds(100));
        static_cast<QuiesceState*>(args.data)->executed.fetch_add(1);
    }

    void QuiesceSpawner(JobSystem::JobArgs args)
    {
        auto* s = static_cast<QuiesceState*>(args.data);
        // Children are submitted while the main thread is already inside Quiesce.
        for (u32 i = 0; i < 3; ++i)
            JobSystem::Execute(QuiesceLeaf, s, nullptr, "QLow", JobSystem::Priority::Low);
        for (u32 i = 0; i < 2; ++i)
            JobSystem::Execute(QuiesceLeaf, s, nullptr, "QHigh", JobSystem::Priority::High);
        JobSystem::YieldFiber();
        // A waited parallel-for: its groups may run inline on this fiber, and the inline path must count them done.
        JobSystem::Counter c;
        JobSystem::Dispatch(8, 1, QuiesceLeaf, s, &c, "QFor", JobSystem::Priority::Normal);
        JobSystem::WaitForCounter(&c);
        s->executed.fetch_add(1);
    }

    void SeesQuiescing(JobSystem::JobArgs args)
    {
        const auto end = Clock::now() + std::chrono::seconds(2);
        while (!JobSystem::IsQuiescing() && Clock::now() < end) {}
        static_cast<std::atomic<bool>*>(args.data)->store(JobSystem::IsQuiescing());
    }

    // ---- Parked frame fibers ----

    std::atomic<u64> g_Seq{ 0 };

    struct ParkLog
    {
        static constexpr u32 k_Max = 4096;
        std::atomic<u32> lowCount{ 0 };
        u64 lowSeq[k_Max]{};
        u32 lowThread[k_Max]{};
        std::atomic<u32> parkCount{ 0 };
        u64 parkSeq[k_Max]{}, resumeSeq[k_Max]{};
        u32 parkThread[k_Max]{};
    };

    void LoggedLowJob(JobSystem::JobArgs args)
    {
        auto* log = static_cast<ParkLog*>(args.data);
        const u32 i = log->lowCount.fetch_add(1);
        if (i < ParkLog::k_Max)
        {
            log->lowThread[i] = JobSystem::GetWorkerThreadId();
            log->lowSeq[i] = g_Seq.fetch_add(1);
        }
        SpinFor(std::chrono::microseconds(30000));
    }

    void ShortChild(JobSystem::JobArgs) { SpinFor(std::chrono::microseconds(300)); }

    void ParkingRoot(JobSystem::JobArgs args)
    {
        auto* log = static_cast<ParkLog*>(args.data);
        for (u32 k = 0; k < 20; ++k)
        {
            JobSystem::Counter c;
            JobSystem::Execute(ShortChild, nullptr, &c, "ShortChild", JobSystem::Priority::High);
            const u64 park = g_Seq.fetch_add(1);
            const u32 thread = JobSystem::GetWorkerThreadId();
            JobSystem::WaitForCounter(&c);
            const u64 resume = g_Seq.fetch_add(1);
            const u32 i = log->parkCount.fetch_add(1);
            if (i < ParkLog::k_Max) { log->parkSeq[i] = park; log->resumeSeq[i] = resume; log->parkThread[i] = thread; }
        }
    }

    // ---- Nested background ----

    struct NestedState
    {
        std::atomic<u32> children{ 0 };
        std::atomic<u32> notBackground{ 0 };
    };

    void NestedChild(JobSystem::JobArgs args)
    {
        auto* s = static_cast<NestedState*>(args.data);
        const JobSystem::JobContext* ctx = JobSystem::GetCurrentJobContext();
        if (!ctx || !ctx->IsBackground) s->notBackground.fetch_add(1);
        SpinFor(std::chrono::microseconds(500));
        s->children.fetch_add(1);
    }

    void NestedParent(JobSystem::JobArgs args)
    {
        JobSystem::Counter c;
        for (u32 i = 0; i < 4; ++i)
            JobSystem::Execute(NestedChild, args.data, &c, "NestedLow", JobSystem::Priority::Low);
        // Normal and High sub-jobs of a background job are background too.
        JobSystem::Dispatch(8, 1, NestedChild, args.data, &c, "NestedFor", JobSystem::Priority::Normal);
        JobSystem::Execute(NestedChild, args.data, &c, "NestedHigh", JobSystem::Priority::High);
        JobSystem::WaitForCounter(&c);
    }

    // ---- Foreign threads ----

    void CountJob(JobSystem::JobArgs args)
    {
        static_cast<std::atomic<u32>*>(args.data)->fetch_add(1, std::memory_order_relaxed);
    }
}

TEST_CASE_FIXTURE(SixWorkers, "Background jobs never hold more than half the workers at once [stress]")
{
    CapState s;
    JobSystem::Counter c;
    for (u32 i = 0; i < 64; ++i)
        JobSystem::Execute(CapJob, &s, &c, "CapJob", JobSystem::Priority::Low);
    JobSystem::WaitForCounter(&c);
    JobSystem::Quiesce();

    CHECK(s.ran.load() == 64);
    CHECK(JobSystem::GetStats().BackgroundLimit == 3);
    CHECK(s.peak.load() <= 3);
    CHECK(s.peak.load() >= 2);   // still parallel, not serialized
    CHECK(JobSystem::GetStats().BackgroundRunning == 0);
}

TEST_CASE_FIXTURE(FourWorkers, "A frame job submitted behind an import storm runs before the storm drains [stress]")
{
    Deadline d("frame job behind storm");
    StormState s;
    JobSystem::Counter storm;
    for (u32 i = 0; i < 200; ++i)
        JobSystem::Execute(StormJob, &s, &storm, "Storm", JobSystem::Priority::Low);

    JobSystem::Counter frame;
    JobSystem::Execute(FrameJob, &s, &frame, "Frame", JobSystem::Priority::High);
    JobSystem::WaitForCounter(&frame);

    // FIFO with the storm would put it behind ~200 x 5 ms jobs; the background cap (2 of 4) leaves workers free.
    CHECK(s.lowDoneWhenHighRan.load() < 20);
    JobSystem::WaitForCounter(&storm);
    CHECK(s.lowDone.load() == 200);
}

TEST_CASE_FIXTURE(FourWorkers, "Inline helping never runs global-queue or background jobs on the waiter [stress]")
{
    for (u32 round = 0; round < 20; ++round)
    {
        InlineState s;
        JobSystem::Counter low;
        for (u32 i = 0; i < 32; ++i)
            JobSystem::Execute(LowProbe, &s, &low, "LowProbe", JobSystem::Priority::Low);

        JobSystem::Counter roots;
        for (u32 i = 0; i < 3; ++i)
            JobSystem::Execute(WaitingRoot, &s, &roots, "WaitingRoot", JobSystem::Priority::High);
        JobSystem::WaitForCounter(&roots);
        JobSystem::WaitForCounter(&low);

        CHECK(s.lowRan.load() == 32);
        CHECK(s.inlinedLow.load() == 0);
        CHECK(s.inlinedGlobal.load() == 0);
    }
}

TEST_CASE_FIXTURE(SixWorkers, "Quiesce returns only after every job, and every job those jobs submit, has run [stress]")
{
    Deadline d("quiesce stress");
    for (u32 iter = 0; iter < 50; ++iter)
    {
        QuiesceState s;
        constexpr u32 spawners = 20;
        for (u32 i = 0; i < spawners; ++i)
            JobSystem::Execute(QuiesceSpawner, &s, nullptr, "QSpawner",
                               i % 2 ? JobSystem::Priority::Low : JobSystem::Priority::High);
        JobSystem::Quiesce();

        // Each spawner: itself + 3 low + 2 high + 8 parallel-for leaves.
        const u32 expected = spawners * (1 + 3 + 2 + 8);
        REQUIRE(s.executed.load() == expected);
        CHECK(JobSystem::GetStats().Outstanding == 0);

        // Nothing runs after Quiesce returned.
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        REQUIRE(s.executed.load() == expected);
    }
    CHECK_FALSE(JobSystem::IsQuiescing());
}

TEST_CASE_FIXTURE(FourWorkers, "Jobs observe IsQuiescing while a Quiesce waits on them [smoke]")
{
    std::atomic<bool> saw{ false };
    JobSystem::Execute(SeesQuiescing, &saw, nullptr, "SeesQuiescing", JobSystem::Priority::Low);
    JobSystem::Quiesce();
    CHECK(saw.load());
    CHECK_FALSE(JobSystem::IsQuiescing());
}

TEST_CASE_FIXTURE(FourWorkers, "Normal jobs from threads outside the pool all run [stress]")
{
    Deadline d("foreign threads");
    constexpr u32 threads = 4;
    constexpr u32 perThread = 5000;
    std::atomic<u32> ran{ 0 };

    std::vector<std::thread> producers;
    for (u32 t = 0; t < threads; ++t)
    {
        producers.emplace_back([&ran] {
            JobSystem::Counter c;
            for (u32 i = 0; i < perThread; ++i)
                JobSystem::Execute(CountJob, &ran, &c, "Foreign", JobSystem::Priority::Normal);
            JobSystem::WaitForCounter(&c);   // a non-pool thread spins; it has no fiber to park
        });
    }
    for (auto& p : producers) p.join();

    CHECK(ran.load() == threads * perThread);
    JobSystem::Quiesce();
    CHECK(JobSystem::GetStats().Outstanding == 0);
}

TEST_CASE_FIXTURE(FourWorkers, "A worker never starts background work while a frame fiber is parked on it [stress]")
{
    Deadline d("parked frame fibers");
    ParkLog log;
    JobSystem::Counter storm;
    for (u32 i = 0; i < 40; ++i)
        JobSystem::Execute(LoggedLowJob, &log, &storm, "Storm", JobSystem::Priority::Low);

    JobSystem::Counter roots;
    for (u32 i = 0; i < 4; ++i)
        JobSystem::Execute(ParkingRoot, &log, &roots, "ParkingRoot", JobSystem::Priority::High);
    JobSystem::WaitForCounter(&roots);
    JobSystem::WaitForCounter(&storm);

    // A Low job that started on a root's home worker between its park and its resume would hold that root for 30 ms.
    const u32 lows = std::min(log.lowCount.load(), ParkLog::k_Max);
    const u32 parks = std::min(log.parkCount.load(), ParkLog::k_Max);
    REQUIRE(parks == 80);
    u32 violations = 0;
    for (u32 p = 0; p < parks; ++p)
        for (u32 l = 0; l < lows; ++l)
            if (log.lowThread[l] == log.parkThread[p] && log.lowSeq[l] > log.parkSeq[p] && log.lowSeq[l] < log.resumeSeq[p])
                ++violations;
    CHECK(violations == 0);
}

TEST_CASE_FIXTURE(TwoWorkers, "Background jobs waiting on background sub-jobs never deadlock the single slot [stress]")
{
    Deadline d("nested background");
    REQUIRE(JobSystem::GetStats().BackgroundLimit == 1);
    NestedState s;
    for (u32 i = 0; i < 6; ++i)
        JobSystem::Execute(NestedParent, &s, nullptr, "NestedParent", JobSystem::Priority::Low);
    JobSystem::Quiesce();
    CHECK(s.children.load() == 6 * 13);
    CHECK(s.notBackground.load() == 0);
    CHECK(JobSystem::GetStats().BackgroundRunning == 0);
}

TEST_CASE_FIXTURE(FourWorkers, "IOThread: writes wake the thread, reads past the callback slots all complete [stress]")
{
    Deadline d("io thread");
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / "luth_iothread_test";
    fs::create_directories(dir);
    const fs::path src = dir / "src.bin";
    { std::ofstream(src, std::ios::binary) << "luth"; }

    IOThread::Init();

    // Writes alone (no reads) must still be picked up: a lost wake would leave them queued until shutdown.
    for (u32 i = 0; i < 50; ++i)
    {
        const fs::path out = dir / ("w" + std::to_string(i) + ".bin");
        fs::remove(out);
        IOThread::WriteFile(out.string(), std::vector<u8>{ 1, 2, 3 });
        const auto end = Clock::now() + std::chrono::seconds(5);
        while (!fs::exists(out) && Clock::now() < end) std::this_thread::sleep_for(std::chrono::microseconds(200));
        REQUIRE(fs::exists(out));
    }

    // 200 reads with slow callbacks: more than the 64 slots are pending at once, and none may be dropped.
    std::atomic<u32> callbacks{ 0 };
    for (u32 i = 0; i < 200; ++i)
        IOThread::ReadFile(src.string(), [&callbacks](std::vector<u8> data) {
            SpinFor(std::chrono::microseconds(500));
            if (data.size() == 4) callbacks.fetch_add(1);
        });
    JobSystem::Quiesce();   // reads count as external work until their callback job has run
    CHECK(callbacks.load() == 200);

    IOThread::Shutdown();
    fs::remove_all(dir);
}

#ifdef _WIN32
namespace
{
    double ProcessCpuSeconds()
    {
        FILETIME created, exited, kernel, user;
        GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user);
        auto secs = [](const FILETIME& f) { return double((u64(f.dwHighDateTime) << 32) | f.dwLowDateTime) * 1.0e-7; };
        return secs(kernel) + secs(user);
    }
}

TEST_CASE_FIXTURE(SixWorkers, "Idle workers sleep: an empty background queue wakes nobody [stress]")
{
    // An idle pass that reserves a background slot on an empty queue gives it back with a wake-all, and the woken
    // worker does the same: idle workers ping-pong instead of sleeping (~all cores busy). Measured as process CPU time
    // while idle; what remains is the sleep timeout backstop.
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const double cpu0 = ProcessCpuSeconds();
    const auto   t0   = Clock::now();
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    const double cpu  = ProcessCpuSeconds() - cpu0;
    const double wall = std::chrono::duration<double>(Clock::now() - t0).count();
    MESSAGE("idle pool CPU: " << cpu / wall << " cores");
    CHECK(cpu < wall);   // under one core in total
}
#endif

TEST_CASE("IOThread: shutdown right after init never hangs the join [stress]")
{
    // The IO thread checks its wait predicate under s_QueueLock; a Shutdown that stores the flag and notifies
    // outside that lock can land between a predicate that saw it running and the block. Sweep the gap.
    // Each round leaves about 4 MB committed (Tracy state per thread); the old race hung within 700 rounds.
    Deadline d("io thread init/shutdown", std::chrono::seconds(30));
    auto* jobsLog = Log::GetLogger(LogCategory::Jobs);
    const auto level = jobsLog->level();
    jobsLog->set_level(spdlog::level::warn);
    for (u32 i = 0; i < 1000; ++i)
    {
        IOThread::Init();
        SpinFor(std::chrono::microseconds(i % 97));
        IOThread::Shutdown();
    }
    jobsLog->set_level(level);
}
