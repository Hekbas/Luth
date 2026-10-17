#pragma once

#include "luth/core/types/LuthTypes.h"
#include "luth/memory/GPUTaggedPageAllocator.h"
#include "luth/memory/ReservedTagRange.h"
#include "luth/renderer/rendergraph/RenderGraph.h"

#include <string>
#include <vector>
#include <vulkan/vulkan.h>

namespace Luth
{
    using SceneBufferId = u32;
    inline constexpr SceneBufferId k_InvalidSceneBuffer = ~0u;

    // Scene-global persistent GPU buffers: owned by the renderer, shared by every view, surviving views, frames,
    // camera cuts and resizes, zeroed when the scene's content is replaced. The radiance cache is the intended
    // tenant. see arch/rendering-pipeline.md "Scene-global resources" and arch/memory.md
    //
    // invariant: device-local reserved-tag allocations (AllocateLargeTaggedDeviceLocal), released only through
    // FreeTagAndDestroy (deferred N+2), never destroyed while a frame can still reference them.
    // invariant: accessed only from AsyncCompute passes. That queue's submits are ordered across views and frames
    // (each view's compute waits its graphics-A, which completes after the previous view's graphics-B, which waits
    // the previous view's compute); graphics-A is not, because the inter-view wait sits at EARLY_FRAGMENT_TESTS.
    // invariant: Ensure runs between BeginFrame and the first view's record, so every view of a frame sees the same
    // buffer; contents are stored in absolute units (never a view's pre-exposure).
    class SceneResources
    {
    public:
        struct Buffer
        {
            std::string          name;
            Memory::GPUSubRegion region{};
            u32                  tag = 0;
            VkDeviceAddress      address = 0;
            u64                  sceneEpoch = 0;          // scene content the buffer holds (bumps on clear)
            u64                  lastUpdateFrame = ~u64(0);
            bool                 clearPending = true;      // zero-fill before the next access
        };

        void Shutdown();

        // Once per render frame, before any view records. A new scene epoch marks every buffer for clearing.
        void BeginFrame(u64 renderFrame, u64 sceneEpoch);
        void EndFrameSetup() { m_SetupOpen = false; }

        // Allocates the named buffer, or grows it (old one deferred-destroyed, new one cleared). Setup window only.
        SceneBufferId Ensure(const std::string& name, u64 size);
        SceneBufferId Find(const std::string& name) const;
        // Zero-fills the buffer before its next access (a tenant whose contents stop making sense, e.g. a re-keyed hash).
        void RequestClear(SceneBufferId id) { if (id < m_Buffers.size()) m_Buffers[id].clearPending = true; }
        const Buffer& Get(SceneBufferId id) const { return m_Buffers[id]; }

        // Imports the buffer into this view's graph claiming a written state, so its first access gets an execution
        // barrier in this graph; visibility of earlier graphs' writes comes from the AsyncCompute semaphore chain.
        // If a clear is pending, an AsyncCompute zero fill is recorded first and its handle returned.
        RG::BufferHandle Import(RG::RenderGraph& rg, SceneBufferId id);

        // invariant: true once per render frame (first recording view), so a once-per-frame update runs in one view;
        // per-view inputs reach it through the buffer itself.
        bool ClaimFrameUpdate(SceneBufferId id);

        u64 SceneEpoch() const { return m_SceneEpoch; }
        u64 TotalBytes() const;

    private:
        std::vector<Buffer>      m_Buffers;
        Memory::ReservedTagRange m_Tags{ 0xFFFE0000u, 0x10000u };
        u64  m_Frame = 0;
        u64  m_SceneEpoch = 0;
        bool m_HaveEpoch = false;
        bool m_SetupOpen = false;
    };
}
