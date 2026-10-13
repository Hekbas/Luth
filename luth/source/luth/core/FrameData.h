#pragma once

#include "luth/core/types/LuthMath.h"
#include "luth/core/RenderSnapshot.h"
#include "luth/jobs/AtomicCounter.h"
#include "luth/jobs/SpinLock.h"
#include "luth/memory/LinearAllocator.h"
#include <vector>
#include <atomic>
#include <array>
#include <vulkan/vulkan.h>

namespace Luth
{
    class CommandAllocatorPool;

    // Triple-buffered frame state for the Game(N) | Render(N-1) | GPU(N-2) pipeline. FrameData
    // owns the ring of FrameContext slots; each frame consumes one slot for game-stage scratch,
    // one for render-stage state, and one for the GPU's still-in-flight resources. Slot N gets
    // recycled only after the GPU fence for frame N-2 retires. See arch/frame-pipeline.md.
    static constexpr u32 MAX_FRAMES_IN_FLIGHT = 3;

    // Hard cap on visible views per frame (Scene + Game panels today; reserves room for future PIP / reflection
    // views / cubemap captures). Drives the per-view x per-frame primary cmd buffer ring sized in VulkanBackend:
    // each view needs its own gA / compute / gB primaries so cross-queue semaphores can sequence
    // (view K writes shared resource -> view K+1 reads it); single-primary-per-type-per-frame would race.
    // See docs/development/arch/multi-queue.md.
    static constexpr u32 MAX_VIEWS_PER_FRAME = 4;

    // ---- Frame Params ----
    // Read-only data packet for the frame. Written by Game(N), read by Render(N-1). Immutable after GameReady signals.

    struct FrameParams
    {
        // Time
        f32 DeltaTime = 0.0f;
        f32 TotalTime = 0.0f;
        u64 FrameNumber = 0;

        // Camera
        Mat4 ViewMatrix{1.0f};
        Mat4 ProjectionMatrix{1.0f};
        Vec3 CameraPosition{0.0f};
        Vec3 CameraForward{0.0f, 0.0f, -1.0f};

        // Viewport
        u32 ViewportWidth = 0;
        u32 ViewportHeight = 0;
    };

    // ---- Frame Context ----
    // One per in-flight frame (triple buffered).

    struct FrameContext
    {
        // ---- Data Packet ----
        FrameParams Params;
        
        // ---- Synchronization ----
        JobSystem::AtomicCounter GameReady;     // Signaled when Game Logic finishes
        JobSystem::AtomicCounter RenderReady;   // Signaled when Render Recording finishes

        // ---- Memory ----
        Memory::LinearAllocator LogicMemory;    // Game-thread allocations
        Memory::LinearAllocator RenderMemory;   // Render-thread allocations (barriers, cmd arrays)

        // ---- Render Resources ----
        CommandAllocatorPool* CmdPool = nullptr;

        // V6: Overflow allocator tier
        // If GPU(N-2) hasn't finished when frame N starts, the primary allocators can't be reset.
        // Instead, this frame uses overflow memory. Pages are tagged with the frame index and
        // reclaimed when GPU eventually finishes.
        bool UsingOverflow = false;

        // Secondary command buffers collected from parallel recording
        std::vector<VkCommandBuffer> CommandBuffers;
        SpinLock CommandBufferLock; // Replaces std::mutex (V1 compliant)

        // ---- Render Snapshot ----
        // Captured at end of game stage (Game N), read by render stage of frame N+1 (Render N-1
        // from N+1's perspective). Spans into LogicMemory; reset alongside it. See RenderSnapshot.h.
        RenderSnapshot Snapshot;

        void AddCommandBuffer(VkCommandBuffer cmd)
        {
            SpinLockGuard lock(CommandBufferLock);
            CommandBuffers.push_back(cmd);
        }

        FrameContext()
            : LogicMemory(10 * 1024 * 1024),   // 10MB per frame for logic
              RenderMemory(10 * 1024 * 1024)    // 10MB per frame for render
        {
            CommandBuffers.reserve(16);
        }

        void Reset()
        {
            Params = {};
            GameReady.Value = 0;
            GameReady.WaitingListHead = nullptr;
            // Defense-in-depth: a stuck Lock would deadlock WaitForCounter forever on this counter;
            // Reset is the only safe clear point.
            GameReady.Lock.clear(std::memory_order_release);
            RenderReady.Value = 0;
            RenderReady.WaitingListHead = nullptr;
            RenderReady.Lock.clear(std::memory_order_release);
            UsingOverflow = false;

            // Snapshot spans point into LogicMemory; clear them BEFORE resetting the allocator
            // so dangling pointers never carry across frames.
            Snapshot.Clear();

            LogicMemory.Reset();
            RenderMemory.Reset();

            {
                SpinLockGuard lock(CommandBufferLock);
                CommandBuffers.clear();
            }
        }
    };

    // ---- Frame Data ----
    // Triple-buffered ring. Owned exclusively by App; passed to systems by reference.

    class FrameData
    {
    public:
        void Init()
        {
            m_FrameIndex = 0;
            m_RenderFrameIndex = 0;
            for (auto& f : m_Frames) f.Reset();
        }

        void Shutdown() {}

        // Current frame (Game N writes here)
        FrameContext& Current()  { return m_Frames[m_FrameIndex % MAX_FRAMES_IN_FLIGHT]; }

        // Previous frame (Render N-1 reads here in steady state)
        FrameContext& Previous() { return m_Frames[(m_FrameIndex - 1) % MAX_FRAMES_IN_FLIGHT]; }

        // Two frames ago (GPU N-2, check for completion)
        FrameContext& GPU()      { return m_Frames[(m_FrameIndex - 2) % MAX_FRAMES_IN_FLIGHT]; }

        // Slot the render stage targets this iteration; set by App::Run before dispatching RenderStageFn.
        // Decoupled from m_FrameIndex so game and render can write/read different slots concurrently.
        FrameContext& RenderFrame() { return m_Frames[m_RenderFrameIndex % MAX_FRAMES_IN_FLIGHT]; }
        void SetRenderFrameIndex(u64 index) { m_RenderFrameIndex = index; }
        u64 GetRenderFrameIndex() const { return m_RenderFrameIndex; }

        // Frame number for random sequences only (sampling seeds, TAA jitter, dither), counted from the last
        // ResetSeedSequence. The harness restarts it when warmup starts, so two captures of the same scene
        // draw the same samples however long their assets took to stream. Never use it for ping-pong parity.
        // A nonzero salt starts the sequence 2^20 frames per salt further on: an independent stream, same scene.
        u32 GetSeedFrameIndex() const { return static_cast<u32>(m_RenderFrameIndex - m_SeedBase.load(std::memory_order_relaxed)); }
        void ResetSeedSequence(u32 salt = 0)
        {
            m_SeedBase.store(m_FrameIndex - (static_cast<u64>(salt) << 20), std::memory_order_relaxed);
        }

        // Access by absolute index
        FrameContext& GetFrame(u64 index) { return m_Frames[index % MAX_FRAMES_IN_FLIGHT]; }

        u64 GetFrameIndex() const { return m_FrameIndex; }

        void Advance() { m_FrameIndex++; }

    private:
        std::array<FrameContext, MAX_FRAMES_IN_FLIGHT> m_Frames;
        u64 m_FrameIndex = 0;
        u64 m_RenderFrameIndex = 0;
        std::atomic<u64> m_SeedBase{ 0 };
    };
}
