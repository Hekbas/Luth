#include "luthpch.h"
#include "luth/jobs/IOThread.h"
#include "luth/core/diagnostics/Log.h"
#include "luth/jobs/JobSystem.h"
#include "luth/core/diagnostics/Profiler.h"

#include <fstream>

namespace Luth
{
    std::thread IOThread::s_Thread;
    std::atomic<bool> IOThread::s_Running = false;
    std::deque<IOThread::Request> IOThread::s_Queue;
    std::mutex IOThread::s_QueueLock;
    std::deque<IOThread::WriteRequest> IOThread::s_WriteQueue;
    std::mutex IOThread::s_WriteQueueLock;
    std::condition_variable IOThread::s_WakeCondition;

    void IOThread::Init()
    {
        if (s_Running) return;
        s_Running = true;
        s_Thread = std::thread(ThreadEntryPoint);
        LH_LOG(Jobs, info, "I/O Thread Initialized");
    }

    void IOThread::Shutdown()
    {
        if (!s_Running) return;
        s_Running = false;
        { std::lock_guard<std::mutex> lock(s_QueueLock); }   // as WriteFile: no notify between check and block
        s_WakeCondition.notify_all();
        if (s_Thread.joinable()) s_Thread.join();

        // Flush any remaining writes that were queued after the thread stopped
        FlushWrites();
    }

    void IOThread::ReadFile(const std::string& path, std::function<void(std::vector<u8>)> callback)
    {
        // Held until the callback job has run, so a Quiesce covers the read and the job it ends in.
        JobSystem::BeginExternalWork();
        {
            std::lock_guard<std::mutex> lock(s_QueueLock);
            s_Queue.push_back({ path, callback });
        }
        s_WakeCondition.notify_one();
    }

    void IOThread::WriteFile(const std::string& path, std::vector<u8> data)
    {
        {
            std::lock_guard<std::mutex> lock(s_WriteQueueLock);
            s_WriteQueue.push_back({ path, std::move(data) });
        }
        // The IO thread evaluates its wait predicate under s_QueueLock, not s_WriteQueueLock. Passing through
        // s_QueueLock orders this push before its next evaluation, so the notify cannot land in the gap between
        // a predicate that saw an empty write queue and the block.
        { std::lock_guard<std::mutex> lock(s_QueueLock); }
        s_WakeCondition.notify_one();
    }

    void IOThread::FlushWrites()
    {
        std::deque<WriteRequest> pending;
        {
            std::lock_guard<std::mutex> lock(s_WriteQueueLock);
            pending.swap(s_WriteQueue);
        }
        for (auto& wreq : pending)
        {
            std::ofstream file(wreq.Path, std::ios::binary);
            if (file.is_open())
                file.write((const char*)wreq.Data.data(), wreq.Data.size());
            else
                LH_LOG(Jobs, error, "IOThread: Failed to write file: {0}", wreq.Path);
        }
    }

    // ---- Static callback job data ----
    // Ring of pre-allocated slots; avoids new/delete in the dispatch path.

    static constexpr u32 MAX_IO_CALLBACKS = 64;

    struct IOCallbackSlot
    {
        std::function<void(std::vector<u8>)> Callback;
        std::vector<u8> Data;
        std::atomic<bool> InUse = false;
    };

    static IOCallbackSlot s_CallbackSlots[MAX_IO_CALLBACKS];
    static std::atomic<u32> s_NextSlot = 0;
    static std::atomic<u32> s_CallbackStalls = 0;

    u32 IOThread::GetCallbackStallCount() { return s_CallbackStalls.load(std::memory_order_relaxed); }

    static IOCallbackSlot* AcquireSlot()
    {
        // s_NextSlot is a probe hint (relaxed is fine); the CAS on InUse is the gate.
        for (u32 attempt = 0; attempt < MAX_IO_CALLBACKS; ++attempt)
        {
            u32 idx = s_NextSlot.fetch_add(1, std::memory_order_relaxed) % MAX_IO_CALLBACKS;
            bool expected = false;
            if (s_CallbackSlots[idx].InUse.compare_exchange_strong(expected, true))
                return &s_CallbackSlots[idx];
        }
        return nullptr; // All slots busy; caller should handle
    }

    static void IOCallbackJob(JobSystem::JobArgs args)
    {
        LH_PROFILE_FUNCTION();

        IOCallbackSlot* slot = (IOCallbackSlot*)args.data;
        slot->Callback(std::move(slot->Data));
        slot->Callback = nullptr;
        slot->Data.clear();
        // Release pairs with the acquire implicit in AcquireSlot's CAS so the next acquirer
        // sees the cleared Callback/Data, not stale state.
        slot->InUse.store(false, std::memory_order_release);
        JobSystem::EndExternalWork();
    }

    void IOThread::ThreadEntryPoint()
    {
        LH_PROFILE_THREAD("IO Thread");

        // Runs until shut down AND drained: every queued read holds Quiesce open (BeginExternalWork) until its
        // callback job has run, so none may be left behind.
        while (true)
        {
            Request req;
            bool foundRead = false;

            {
                std::unique_lock<std::mutex> lock(s_QueueLock);
                s_WakeCondition.wait(lock, [] {
                    bool hasWrite = false;
                    { std::lock_guard<std::mutex> wl(s_WriteQueueLock); hasWrite = !s_WriteQueue.empty(); }
                    return !s_Queue.empty() || hasWrite || !s_Running;
                });

                if (!s_Running && s_Queue.empty()) { FlushWrites(); break; }

                if (!s_Queue.empty())
                {
                    req = s_Queue.front();
                    s_Queue.pop_front();
                    foundRead = true;
                }
            }

            // Process writes (fire-and-forget)
            {
                WriteRequest wreq;
                bool foundWrite = false;
                {
                    std::lock_guard<std::mutex> lock(s_WriteQueueLock);
                    if (!s_WriteQueue.empty())
                    {
                        wreq = std::move(s_WriteQueue.front());
                        s_WriteQueue.pop_front();
                        foundWrite = true;
                    }
                }
                if (foundWrite)
                {
                    LH_PROFILE_SCOPE("IO Write");
                    std::ofstream file(wreq.Path, std::ios::binary);
                    if (file.is_open())
                        file.write((const char*)wreq.Data.data(), wreq.Data.size());
                    else
                        LH_LOG(Jobs, error, "IOThread: Failed to write file: {0}", wreq.Path);
                }
            }

            if (foundRead)
            {
                LH_PROFILE_SCOPE("IO Read");

                // Blocking read is fine on this dedicated OS thread.
                std::ifstream file(req.Path, std::ios::ate | std::ios::binary);

                // All slots busy means 64 callbacks are queued or running on workers; they free up, so wait for one
                // rather than drop the read (a dropped thumbnail request stayed pending forever).
                IOCallbackSlot* slot = AcquireSlot();
                if (!slot)
                {
                    s_CallbackStalls.fetch_add(1, std::memory_order_relaxed);
                    while (!(slot = AcquireSlot()))
                        std::this_thread::yield();
                }

                if (!file.is_open())
                {
                    LH_LOG(Jobs, error, "IOThread: Failed to open file: {0}", req.Path);
                    slot->Callback = req.Callback;
                    slot->Data.clear();
                    JobSystem::Execute(IOCallbackJob, slot, nullptr, "IOCallback");
                    continue;
                }

                size_t fileSize = (size_t)file.tellg();
                slot->Data.resize(fileSize);
                file.seekg(0);
                file.read((char*)slot->Data.data(), fileSize);
                file.close();

                slot->Callback = req.Callback;
                JobSystem::Execute(IOCallbackJob, slot, nullptr, "IOCallback");
            }
        }
    }
}
