#include "luthpch.h"
#include "luth/renderer/subsystems/GeometrySubsystem.h"
#include "luth/renderer/RenderPipeline.h"
#include "luth/renderer/Renderer.h"
#include "luth/renderer/FrameTargets.h"
#include "luth/renderer/draw/DrawList.h"
#include "luth/renderer/backend/vulkan/VulkanContext.h"
#include "luth/renderer/backend/vulkan/VulkanTexture.h"
#include "luth/renderer/backend/vulkan/VulkanBuffer.h"
#include "luth/renderer/backend/vulkan/GeometryPool.h"
#include "luth/renderer/shader/ShaderLibrary.h"
#include "luth/jobs/JobSystem.h"
#include "luth/scene/systems/RenderingSystem.h"

// Two-pass GPU occlusion culling (Haar and Aaltonen 2015; Kapoulkine, niagara): cull_instances.slang flags items,
// cull_compact.slang writes ordered, compacted indirect draws, hzb_build.slang reduces the early prepass depth.
// see arch/rendering-pipeline.md "GPU-driven geometry"

namespace Luth
{
    namespace
    {
        // GPU mirrors of cull_instances.slang / cull_compact.slang / hzb_build.slang.
        struct GpuCullItem
        {
            u32  object, slot, bucket, flags;
            Vec4 boxMin, boxMax;
        };
        static_assert(sizeof(GpuCullItem) == 48, "CullItem layout must match cull_instances.slang");

        struct GpuCullView
        {
            Mat4 viewProjRel;
            Vec4 cameraPos;
            u32  width, height, hzbLevels, slotCapacity;
            u32  hzbLevel[16][4];
        };
        static_assert(sizeof(GpuCullView) == 352, "CullView layout must match cull_instances.slang");

        struct HzbPC
        {
            u64 hzb;
            u32 srcOffset, srcW, srcH, dstOffset, dstW, dstH, fromDepth, pad;
        };
        static_assert(sizeof(HzbPC) == 40);
        static_assert(sizeof(CullInstancesPC) == 64 && sizeof(CullCompactPC) == 72, "push constants must match the shaders");

        std::atomic<VkDescriptorPool> s_LiveHzbPool{ VK_NULL_HANDLE };

        constexpr u32 k_ItemPrepass   = 1u;
        constexpr u32 k_OptOcclusion  = 1u;
        constexpr u32 k_OptVisValid   = 2u;
        constexpr u32 k_OptDebugBias  = 4u;
        constexpr u32 k_CmdStride     = sizeof(VkDrawIndexedIndirectCommand);
        constexpr u32 k_ListCount     = 3;   // early, late, main

        VkDeviceAddress Bda(const Memory::GPUSubRegion& r)
        {
            if (!r.buffer) return 0;
            VkBufferDeviceAddressInfo info{ VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO };
            info.buffer = r.buffer;
            return vkGetBufferDeviceAddress(VulkanContext::Get().GetDevice(), &info) + r.offset;
        }

        u32 NextPow2(u32 v, u32 floor)
        {
            u32 p = floor;
            while (p < v) p <<= 1;
            return p;
        }

        // Intra-pass dependency between two of our own dispatches. The RG's incoming barrier for a buffer in
        // StorageBufferWrite carries SHADER_WRITE only, so a pass that also reads what an earlier pass wrote (the
        // late cull reads the early flags) gets its read visibility here as well.
        void ComputeToCompute(VkCommandBuffer cmd)
        {
            VkMemoryBarrier2 mb{ VK_STRUCTURE_TYPE_MEMORY_BARRIER_2 };
            mb.srcStageMask  = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
            mb.srcAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT;
            mb.dstStageMask  = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
            mb.dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT;
            VkDependencyInfo dep{ VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
            dep.memoryBarrierCount = 1;
            dep.pMemoryBarriers    = &mb;
            vkCmdPipelineBarrier2(cmd, &dep);
        }

        std::unique_ptr<VKComputePipeline> MakePipeline(const char* path, u32 pcBytes, VkDescriptorSetLayout layout)
        {
            auto shader = ShaderLibrary::LoadEngine(path);
            auto spv = shader ? shader->GetSpirV() : std::vector<u32>{};
            if (spv.empty())
            {
                LH_LOG(Renderer, error, "GeometrySubsystem: failed to load '{}'; GPU-driven culling disabled", path);
                return nullptr;
            }
            VkPushConstantRange range{ VK_SHADER_STAGE_COMPUTE_BIT, 0, pcBytes };
            std::vector<VkDescriptorSetLayout> layouts;
            if (layout) layouts.push_back(layout);
            return std::make_unique<VKComputePipeline>(spv, layouts, std::vector<VkPushConstantRange>{ range });
        }

        void ReleaseRegion(Memory::ReservedTagRange& tags, Memory::GPUSubRegion& r, u32& tag)
        {
            if (tag == 0) return;
            Memory::GPUTaggedPageAllocator::Get().FreeTagAndDestroy(tag);
            tags.Release(tag);
            tag = 0;
            r = {};
        }

        void EnsureRegion(Memory::ReservedTagRange& tags, Memory::GPUSubRegion& r, u32& tag, u64 bytes, bool deviceLocal)
        {
            ReleaseRegion(tags, r, tag);
            tag = tags.Mint();
            auto& heap = Memory::GPUTaggedPageAllocator::Get();
            r = deviceLocal ? heap.AllocateLargeTaggedDeviceLocal(tag, bytes, 16) : heap.AllocateLargeTagged(tag, bytes, 16);
            if (!deviceLocal && r.mappedPtr) std::memset(r.mappedPtr, 0, bytes);
        }
    }

    void GeometrySubsystem::ShutdownGpuCulling()
    {
        VkDevice device = VulkanContext::Get().GetDevice();
        s_LiveHzbPool.store(VK_NULL_HANDLE, std::memory_order_release);
        m_CullInstancesPipeline.reset();
        m_CullCompactPipeline.reset();
        m_HzbPipeline.reset();
        if (m_HzbDescPool)   { vkDestroyDescriptorPool(device, m_HzbDescPool, nullptr); m_HzbDescPool = VK_NULL_HANDLE; }
        if (m_HzbDescLayout) { vkDestroyDescriptorSetLayout(device, m_HzbDescLayout, nullptr); m_HzbDescLayout = VK_NULL_HANDLE; }
    }

    void GeometrySubsystem::InitGpuCulling()
    {
        LH_PROFILE_FUNCTION();
        VkDevice device = VulkanContext::Get().GetDevice();

        // HZB level 0 reads the scene depth through one sampled image (one set per view per frame slot).
        VkDescriptorSetLayoutBinding b{};
        b.binding         = 0;
        b.descriptorType  = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        b.descriptorCount = 1;
        b.stageFlags      = VK_SHADER_STAGE_COMPUTE_BIT;
        // Update-after-bind: a resize rewrites the set while an earlier frame that sampled the old depth may still
        // be pending.
        VkDescriptorBindingFlags bf = VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT;
        VkDescriptorSetLayoutBindingFlagsCreateInfo bfi{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO };
        bfi.bindingCount  = 1;
        bfi.pBindingFlags = &bf;
        VkDescriptorSetLayoutCreateInfo li{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
        li.pNext        = &bfi;
        li.flags        = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT;
        li.bindingCount = 1;
        li.pBindings    = &b;
        vkCreateDescriptorSetLayout(device, &li, nullptr, &m_HzbDescLayout);

        VkDescriptorPoolSize ps{ VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 16 * MAX_FRAMES_IN_FLIGHT };
        VkDescriptorPoolCreateInfo pi{ VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
        pi.flags         = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT | VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT;
        pi.maxSets       = 16 * MAX_FRAMES_IN_FLIGHT;
        pi.poolSizeCount = 1;
        pi.pPoolSizes    = &ps;
        vkCreateDescriptorPool(device, &pi, nullptr, &m_HzbDescPool);
        s_LiveHzbPool.store(m_HzbDescPool, std::memory_order_release);

        m_CullInstancesPipeline = MakePipeline("shaders/cull_instances.slang", sizeof(CullInstancesPC), VK_NULL_HANDLE);
        m_CullCompactPipeline   = MakePipeline("shaders/cull_compact.slang",   sizeof(CullCompactPC),   VK_NULL_HANDLE);
        m_HzbPipeline           = MakePipeline("shaders/hzb_build.slang",      sizeof(HzbPC),           m_HzbDescLayout);
    }

    void GeometrySubsystem::BuildCullBatches(const DrawList& drawList)
    {
        LH_PROFILE_FUNCTION();
        m_Buckets.clear();
        m_CullItemCount = 0;
        m_CullItemsRegion = {};
        m_BucketRegion = {};
        if (!m_Pipeline->GetSystem().GetGeometrySettings().gpuDriven
            || !m_CullInstancesPipeline || !m_CullCompactPipeline || !m_HzbPipeline)
            return;

        struct Pending { u32 bucket; const DrawCommand* dc; };
        std::vector<Pending> pending;
        pending.reserve(drawList.opaque.size() + drawList.cutout.size());

        auto collect = [&](const std::vector<DrawCommand>& draws, bool cutout)
        {
            for (const DrawCommand& dc : draws)
            {
                auto mesh = dc.model ? dc.model->GetMesh(dc.meshIndex) : nullptr;
                if (!mesh || dc.range.indexCount == 0) continue;
                auto* ib = static_cast<const VKIndexBuffer*>(mesh->GetIndexBuffer().get());
                auto* vb = static_cast<const VKVertexBuffer*>(mesh->GetVertexBuffer().get());
                if (!ib || !ib->IsPooled()) continue;
                CullBucket key;
                key.cutout   = cutout;
                key.deformed = dc.isDeformed;
                key.cullMode = dc.cullMode;
                key.mirrored = dc.mirrored;
                key.frag     = dc.fragShaderUUID;
                key.ibChunk  = ib->GetPoolChunk();
                key.vbChunk  = dc.isDeformed ? ~0u : (vb && vb->IsPooled() ? vb->GetPoolChunk() : ~1u);
                if (key.vbChunk == ~1u) continue;   // a static mesh outside the pools cannot share a bind
                u32 b = 0;
                for (; b < m_Buckets.size(); ++b)
                {
                    const CullBucket& o = m_Buckets[b];
                    if (o.cutout == key.cutout && o.deformed == key.deformed && o.cullMode == key.cullMode && o.mirrored == key.mirrored
                        && o.frag == key.frag && o.ibChunk == key.ibChunk && o.vbChunk == key.vbChunk)
                        break;
                }
                if (b == m_Buckets.size()) m_Buckets.push_back(key);
                ++m_Buckets[b].count;
                pending.push_back({ b, &dc });
            }
        };
        collect(drawList.opaque, false);
        collect(drawList.cutout, true);
        if (pending.empty()) { m_Buckets.clear(); return; }

        // Bucket order = draw order across buckets: opaque before cutout, static before deformed (fewest pipeline
        // switches), then a stable key. Items keep draw-list order inside a bucket.
        std::vector<u32> order(m_Buckets.size());
        for (u32 i = 0; i < order.size(); ++i) order[i] = i;
        std::stable_sort(order.begin(), order.end(), [&](u32 a, u32 b) {
            const CullBucket& x = m_Buckets[a];
            const CullBucket& y = m_Buckets[b];
            if (x.cutout != y.cutout)     return !x.cutout;
            if (x.deformed != y.deformed) return !x.deformed;
            if (x.cullMode != y.cullMode) return x.cullMode < y.cullMode;
            if (x.mirrored != y.mirrored) return !x.mirrored;
            if (x.ibChunk != y.ibChunk)   return x.ibChunk < y.ibChunk;
            return x.vbChunk < y.vbChunk;
        });
        std::vector<u32> remap(m_Buckets.size());
        std::vector<CullBucket> sorted;
        sorted.reserve(m_Buckets.size());
        u32 first = 0;
        for (u32 i = 0; i < order.size(); ++i)
        {
            remap[order[i]] = i;
            CullBucket b = m_Buckets[order[i]];
            b.first = first;
            first += b.count;
            b.count = 0;   // refilled while placing
            sorted.push_back(b);
        }
        m_Buckets = std::move(sorted);
        m_CullItemCount = static_cast<u32>(pending.size());

        auto* jobCtx = JobSystem::GetCurrentJobContext();
        if (!jobCtx) { m_Buckets.clear(); m_CullItemCount = 0; return; }
        const u32 frameAbs = static_cast<u32>(Renderer::GetFrameData()->GetRenderFrameIndex());
        jobCtx->GpuCache.CurrentTag = frameAbs;
        auto& heap = Memory::GPUTaggedPageAllocator::Get();
        m_CullItemsRegion = heap.Allocate(jobCtx->GpuCache, u64(m_CullItemCount) * sizeof(GpuCullItem), 16);
        m_BucketRegion    = heap.Allocate(jobCtx->GpuCache, u64(m_Buckets.size()) * sizeof(u32) * 2, 16);
        if (!m_CullItemsRegion.mappedPtr || !m_BucketRegion.mappedPtr) { m_Buckets.clear(); m_CullItemCount = 0; return; }

        auto* items = static_cast<GpuCullItem*>(m_CullItemsRegion.mappedPtr);
        for (const Pending& p : pending)
        {
            CullBucket& b = m_Buckets[remap[p.bucket]];
            const DrawCommand& dc = *p.dc;
            GpuCullItem& it = items[b.first + b.count++];
            it.object = dc.gpuObjectIndex;
            it.slot   = m_Scene.SlotOf(static_cast<u32>(dc.entity));
            it.bucket = remap[p.bucket];
            it.flags  = b.cutout ? 0u : k_ItemPrepass;
            it.boxMin = dc.gpuObjectIndex < m_ObjBoxMin.size() ? m_ObjBoxMin[dc.gpuObjectIndex] : Vec4(-1e30f);
            it.boxMax = dc.gpuObjectIndex < m_ObjBoxMax.size() ? m_ObjBoxMax[dc.gpuObjectIndex] : Vec4(1e30f);
        }
        auto* buckets = static_cast<u32*>(m_BucketRegion.mappedPtr);
        for (u32 i = 0; i < m_Buckets.size(); ++i) { buckets[i * 2] = m_Buckets[i].first; buckets[i * 2 + 1] = m_Buckets[i].count; }
        heap.FlushRegion(m_CullItemsRegion);
        heap.FlushRegion(m_BucketRegion);
    }

    void GeometrySubsystem::EnsureCullView(ViewResources& vr, FrameTargets& targets)
    {
        LH_PROFILE_FUNCTION();
        auto& c = vr.cull;
        const u32 slotCap   = NextPow2(m_Scene.SlotCapacity(), 1024);
        const u32 itemCap   = NextPow2(m_CullItemCount, 1024);
        const u32 bucketCap = NextPow2(static_cast<u32>(m_Buckets.size()), 64);
        if (slotCap > c.slotCapacity)
        {
            EnsureRegion(m_CullTags, c.visibility, c.visTag, u64(slotCap) * 4u, true);
            c.slotCapacity = slotCap;
            c.visWritten   = false;   // fresh memory: the history is garbage until a late cull writes it
        }
        if (itemCap > c.itemCapacity)
        {
            EnsureRegion(m_CullTags, c.flags,    c.flagsTag,    u64(itemCap) * 4u, true);
            EnsureRegion(m_CullTags, c.commands, c.commandsTag, u64(itemCap) * k_ListCount * k_CmdStride, true);
            c.itemCapacity = itemCap;
        }
        if (bucketCap > c.bucketCapacity)
        {
            EnsureRegion(m_CullTags, c.counts, c.countsTag, u64(bucketCap) * k_ListCount * 4u, true);
            c.bucketCapacity = bucketCap;
        }

        auto depth = std::static_pointer_cast<VKTexture>(targets.GetSceneDepth());
        const u32 w = depth->GetWidth(), h = depth->GetHeight();
        if (w != c.hzbW || h != c.hzbH)
        {
            // Level L: ceil-halving from the depth size until 1x1 (or 16 levels).
            u32 lw = w, lh = h, offset = 0, levels = 0;
            while (levels < 16)
            {
                lw = std::max(1u, (lw + 1) / 2);
                lh = std::max(1u, (lh + 1) / 2);
                c.hzbOffset[levels] = offset;
                c.hzbLevelW[levels] = lw;
                c.hzbLevelH[levels] = lh;
                offset += lw * lh;
                ++levels;
                if (lw == 1 && lh == 1) break;
            }
            EnsureRegion(m_CullTags, c.hzb, c.hzbTag, u64(offset) * 4u, true);
            c.hzbW = w; c.hzbH = h; c.hzbLevels = levels;
            c.depthViews.fill(VK_NULL_HANDLE);   // a recreated depth image may reuse a view handle value
        }

        if (c.statsTag == 0)
            EnsureRegion(m_CullTags, c.stats, c.statsTag, u64(ViewResources::CullView::kStatsSlotBytes) * MAX_FRAMES_IN_FLIGHT, false);

        // Stats: this slot last ran MAX_FRAMES_IN_FLIGHT frames ago and has retired; read it, zero it for this frame.
        const u32 frameAbs = static_cast<u32>(Renderer::GetFrameData()->GetRenderFrameIndex());
        const u32 slot = frameAbs % MAX_FRAMES_IN_FLIGHT;
        if (c.stats.mappedPtr)
        {
            auto* words = reinterpret_cast<u32*>(static_cast<u8*>(c.stats.mappedPtr) + slot * ViewResources::CullView::kStatsSlotBytes);
            for (u32 l = 0; l < 3; ++l) { c.latest.draws[l] = words[l]; c.latest.triangles[l] = words[3 + l]; }
            c.latest.items = words[6];
            c.latest.valid = words[6] != 0;
            std::memset(words, 0, 64u);
            Memory::GPUTaggedPageAllocator::Get().FlushRegion(c.stats);
        }

        VkDevice device = VulkanContext::Get().GetDevice();
        if (c.depthSets[slot] == VK_NULL_HANDLE)
        {
            VkDescriptorSetAllocateInfo ai{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
            ai.descriptorPool     = m_HzbDescPool;
            ai.descriptorSetCount = 1;
            ai.pSetLayouts        = &m_HzbDescLayout;
            if (vkAllocateDescriptorSets(device, &ai, &c.depthSets[slot]) != VK_SUCCESS) c.depthSets[slot] = VK_NULL_HANDLE;
        }
        if (c.depthSets[slot] != VK_NULL_HANDLE && c.depthViews[slot] != depth->GetImageView())
        {
            c.depthViews[slot] = depth->GetImageView();
            VkDescriptorImageInfo img{ VK_NULL_HANDLE, depth->GetImageView(), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
            VkWriteDescriptorSet wr{ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
            wr.dstSet          = c.depthSets[slot];
            wr.descriptorCount = 1;
            wr.descriptorType  = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
            wr.pImageInfo      = &img;
            vkUpdateDescriptorSets(device, 1, &wr, 0, nullptr);
        }
    }

    void GeometrySubsystem::ReleaseCullView(ViewResources& vr)
    {
        auto& c = vr.cull;
        ReleaseRegion(m_CullTags, c.visibility, c.visTag);
        ReleaseRegion(m_CullTags, c.flags,      c.flagsTag);
        ReleaseRegion(m_CullTags, c.commands,   c.commandsTag);
        ReleaseRegion(m_CullTags, c.counts,     c.countsTag);
        ReleaseRegion(m_CullTags, c.hzb,        c.hzbTag);
        ReleaseRegion(m_CullTags, c.stats,      c.statsTag);
        std::vector<VkDescriptorSet> sets;
        for (VkDescriptorSet s : c.depthSets) if (s) sets.push_back(s);
        // Deferred past in-flight frames; a pool destroyed at shutdown already freed them.
        if (!sets.empty() && m_HzbDescPool)
            VulkanContext::Get().PushDeletion([pool = m_HzbDescPool, sets]() {
                if (s_LiveHzbPool.load(std::memory_order_acquire) == pool)
                    vkFreeDescriptorSets(VulkanContext::Get().GetDevice(), pool, static_cast<u32>(sets.size()), sets.data());
            });
        c = ViewResources::CullView{};
    }

    CullHandles GeometrySubsystem::AddCullEarlyPass(RG::RenderGraph& rg, RG::BufferHandle objectBuffer)
    {
        LH_PROFILE_FUNCTION();
        CullHandles h;
        ViewResources* vr = m_Pipeline->GetCurrentViewResources();
        const RenderView* view = m_Pipeline->GetCurrentView();
        if (vr) vr->cull.latest.valid = false;   // refreshed by EnsureCullView only when the GPU path runs
        auto& sys = m_Pipeline->GetSystem();
        // The frame debugger replays individual draws from the per-object commands, so a capture frame keeps them.
        if (!vr || !view || !view->targets || m_CullItemCount == 0 || m_Buckets.empty()
            || sys.GetFrameDebugger().state == DebuggerState::CaptureRequested)
            return h;

        EnsureCullView(*vr, *view->targets);
        auto& c = vr->cull;
        if (!c.visibility.buffer || !c.flags.buffer || !c.commands.buffer || !c.counts.buffer || !c.hzb.buffer) return h;

        // Per-view constants for this frame: the matrix and camera position the depth is rasterized with, which UpdateUBO
        // already stored as this view's next "previous" pair.
        auto* jobCtx = JobSystem::GetCurrentJobContext();
        if (!jobCtx) return h;
        const u32 frameAbs = static_cast<u32>(Renderer::GetFrameData()->GetRenderFrameIndex());
        jobCtx->GpuCache.CurrentTag = frameAbs;
        auto& heap = Memory::GPUTaggedPageAllocator::Get();
        Memory::GPUSubRegion viewRegion = heap.Allocate(jobCtx->GpuCache, sizeof(GpuCullView), 16);
        if (!viewRegion.mappedPtr) return h;
        auto* gv = static_cast<GpuCullView*>(viewRegion.mappedPtr);
        gv->viewProjRel  = vr->prevViewProjRel;
        gv->cameraPos    = Vec4(vr->prevCameraPos, 0.0f);
        gv->width        = c.hzbW;
        gv->height       = c.hzbH;
        gv->hzbLevels    = c.hzbLevels;
        gv->slotCapacity = c.slotCapacity;
        for (u32 l = 0; l < 16; ++l)
        {
            gv->hzbLevel[l][0] = c.hzbOffset[l]; gv->hzbLevel[l][1] = c.hzbLevelW[l];
            gv->hzbLevel[l][2] = c.hzbLevelH[l]; gv->hzbLevel[l][3] = 0;
        }
        heap.FlushRegion(viewRegion);

        auto import = [&](const char* name, const Memory::GPUSubRegion& r, RG::ResourceState state) {
            RG::BufferDesc d{ name, r.size, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT };
            return rg.ImportBuffer(d, (void*)r.buffer, state);
        };
        h.commands   = import("CullCommands",   c.commands,   RG::ResourceState::IndirectRead);
        h.counts     = import("CullCounts",     c.counts,     RG::ResourceState::IndirectRead);
        h.visibility = import("CullVisibility", c.visibility, RG::ResourceState::StorageBufferWrite);
        // Read, not Write: their first use this frame is a write, and an imported write-after-write gets no barrier
        // (no last writer in this graph), while last frame's CullLate / compaction still read them.
        h.flags      = import("CullFlags",      c.flags,      RG::ResourceState::StorageBufferRead);
        h.hzb        = import("Hzb",            c.hzb,        RG::ResourceState::StorageBufferRead);

        const GeometrySettings& gs = sys.GetGeometrySettings();
        u32 options = 0;
        if (gs.occlusion)    options |= k_OptOcclusion;
        if (c.visWritten)    options |= k_OptVisValid;
        if (gs.hzbDebugBias) options |= k_OptDebugBias;

        CullInstancesPC ipc{};
        ipc.view       = Bda(viewRegion);
        ipc.objects    = Bda(m_ObjectRegion);
        ipc.items      = Bda(m_CullItemsRegion);
        ipc.visibility = Bda(c.visibility);
        ipc.flags      = Bda(c.flags);
        ipc.hzb        = Bda(c.hzb);
        ipc.itemCount  = m_CullItemCount;
        ipc.options    = options;

        CullCompactPC cpc{};
        cpc.objects        = ipc.objects;
        cpc.items          = ipc.items;
        cpc.buckets        = Bda(m_BucketRegion);
        cpc.flags          = ipc.flags;
        cpc.commands       = Bda(c.commands);
        cpc.counts         = Bda(c.counts);
        cpc.itemCapacity   = c.itemCapacity;
        cpc.bucketCapacity = c.bucketCapacity;
        cpc.stats          = c.stats.buffer ? Bda(c.stats) + u64(frameAbs % MAX_FRAMES_IN_FLIGHT) * ViewResources::CullView::kStatsSlotBytes : 0;

        struct Data { RG::BufferHandle objects, visibility, flags, commands, counts; };
        const u32 itemGroups = (m_CullItemCount + 63) / 64;
        const u32 bucketCount = static_cast<u32>(m_Buckets.size());
        auto* inst = m_CullInstancesPipeline.get();
        auto* compact = m_CullCompactPipeline.get();

        rg.AddComputePass<Data>("CullEarly",
            [&](Data& d, RG::RenderPassBuilder& b)
            {
                d.objects    = b.ReadBuffer(objectBuffer);
                d.visibility = b.ReadBuffer(h.visibility);
                d.flags      = b.WriteBuffer(h.flags);
                d.commands   = b.WriteBuffer(h.commands);
                d.counts     = b.WriteBuffer(h.counts);
                h.flags = d.flags; h.commands = d.commands; h.counts = d.counts;
            },
            [=](Data&, RG::RenderPassContext& ctx)
            {
                VkCommandBuffer cmd = ctx.commandBuffer;
                CullInstancesPC p = ipc; p.phase = 0;
                inst->Bind(cmd);
                vkCmdPushConstants(cmd, inst->GetLayout(), VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(p), &p);
                vkCmdDispatch(cmd, itemGroups, 1, 1);
                ComputeToCompute(cmd);
                CullCompactPC q = cpc; q.phase = 0;
                compact->Bind(cmd);
                vkCmdPushConstants(cmd, compact->GetLayout(), VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(q), &q);
                vkCmdDispatch(cmd, bucketCount, 1, 1);
            });

        // The late pass reuses these with phase 1.
        m_LateCull = { ipc, cpc, itemGroups, bucketCount, cpc.stats };
        h.active = true;
        return h;
    }

    RG::ResourceHandle GeometrySubsystem::AddHzbPass(RG::RenderGraph& rg, RG::ResourceHandle sceneDepth, CullHandles& cull)
    {
        LH_PROFILE_FUNCTION();
        cull.hzbBuilt = false;
        if (!cull.active || !m_Pipeline->GetSystem().GetGeometrySettings().occlusion) return sceneDepth;
        ViewResources* vr = m_Pipeline->GetCurrentViewResources();
        const auto& c = vr->cull;
        const u32 slot = static_cast<u32>(Renderer::GetFrameData()->GetRenderFrameIndex()) % MAX_FRAMES_IN_FLIGHT;
        if (c.depthSets[slot] == VK_NULL_HANDLE) return sceneDepth;

        struct Data { RG::ResourceHandle depth; RG::BufferHandle hzb; };
        RG::ResourceHandle depthOut = sceneDepth;
        auto* pipe = m_HzbPipeline.get();
        VkDescriptorSet set = c.depthSets[slot];
        const VkDeviceAddress hzbBda = Bda(c.hzb);
        const u32 levels = c.hzbLevels;
        std::array<u32, 16> off{}, lw{}, lh{};
        for (u32 l = 0; l < 16; ++l) { off[l] = c.hzbOffset[l]; lw[l] = c.hzbLevelW[l]; lh[l] = c.hzbLevelH[l]; }
        const u32 dw = c.hzbW, dh = c.hzbH;

        rg.AddComputePass<Data>("HzbBuild",
            [&](Data& d, RG::RenderPassBuilder& b)
            {
                d.depth = b.ReadStorageImage(sceneDepth);
                d.hzb   = b.WriteBuffer(cull.hzb);
                depthOut = d.depth;
                cull.hzb = d.hzb;
                cull.hzbBuilt = true;
            },
            [=](Data&, RG::RenderPassContext& ctx)
            {
                VkCommandBuffer cmd = ctx.commandBuffer;
                pipe->Bind(cmd);
                vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe->GetLayout(), 0, 1, &set, 0, nullptr);
                for (u32 l = 0; l < levels; ++l)
                {
                    HzbPC p{};
                    p.hzb       = hzbBda;
                    p.fromDepth = l == 0 ? 1u : 0u;
                    p.srcOffset = l == 0 ? 0u : off[l - 1];
                    p.srcW      = l == 0 ? dw : lw[l - 1];
                    p.srcH      = l == 0 ? dh : lh[l - 1];
                    p.dstOffset = off[l];
                    p.dstW      = lw[l];
                    p.dstH      = lh[l];
                    vkCmdPushConstants(cmd, pipe->GetLayout(), VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(p), &p);
                    vkCmdDispatch(cmd, (lw[l] + 7) / 8, (lh[l] + 7) / 8, 1);
                    if (l + 1 < levels) ComputeToCompute(cmd);
                }
            });
        return depthOut;
    }

    void GeometrySubsystem::AddCullLatePass(RG::RenderGraph& rg, RG::BufferHandle objectBuffer, CullHandles& cull)
    {
        LH_PROFILE_FUNCTION();
        if (!cull.active) return;
        ViewResources* vr = m_Pipeline->GetCurrentViewResources();
        // Without this frame's pyramid (setting off, or the HZB pass could not run) the late test is frustum only:
        // the buffer would hold last frame's pyramid or fresh memory.
        const bool occlusion = m_Pipeline->GetSystem().GetGeometrySettings().occlusion && cull.hzbBuilt;
        LateCull lc = m_LateCull;
        if (!occlusion) lc.inst.options &= ~k_OptOcclusion;
        auto* inst = m_CullInstancesPipeline.get();
        auto* compact = m_CullCompactPipeline.get();

        struct Data { RG::BufferHandle objects, hzb, visibility, flags, commands, counts; };
        rg.AddComputePass<Data>("CullLate",
            [&](Data& d, RG::RenderPassBuilder& b)
            {
                d.objects    = b.ReadBuffer(objectBuffer);
                if (occlusion) d.hzb = b.ReadBuffer(cull.hzb);
                d.visibility = b.WriteBuffer(cull.visibility);
                d.flags      = b.WriteBuffer(cull.flags);
                d.commands   = b.WriteBuffer(cull.commands);
                d.counts     = b.WriteBuffer(cull.counts);
                cull.visibility = d.visibility; cull.flags = d.flags; cull.commands = d.commands; cull.counts = d.counts;
            },
            [=](Data&, RG::RenderPassContext& ctx)
            {
                VkCommandBuffer cmd = ctx.commandBuffer;
                ComputeToCompute(cmd);   // early flags (written by CullEarly) are read here
                CullInstancesPC p = lc.inst; p.phase = 1;
                inst->Bind(cmd);
                vkCmdPushConstants(cmd, inst->GetLayout(), VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(p), &p);
                vkCmdDispatch(cmd, lc.itemGroups, 1, 1);
                ComputeToCompute(cmd);
                CullCompactPC q = lc.compact; q.phase = 1; q.stats = lc.stats;
                compact->Bind(cmd);
                vkCmdPushConstants(cmd, compact->GetLayout(), VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(q), &q);
                vkCmdDispatch(cmd, lc.bucketCount, 1, 1);
            });
        vr->cull.visWritten = true;
    }

    void GeometrySubsystem::DrawBucketList(VkCommandBuffer cmd, const ViewResources& vr, u32 list, bool cutout,
                                           const std::function<bool(const CullBucket&)>& bind) const
    {
        const auto& c = vr.cull;
        auto& pool = GeometryPool::Get();
        u32 boundVb = ~0u, boundIb = ~0u;
        for (u32 b = 0; b < m_Buckets.size(); ++b)
        {
            const CullBucket& bk = m_Buckets[b];
            if (bk.cutout != cutout || bk.count == 0) continue;
            if (!bind(bk)) continue;
            if (!bk.deformed && bk.vbChunk != boundVb)
            {
                VkBuffer vb = pool.GetBuffer(GeometryPool::Kind::Vertex, bk.vbChunk);
                VkDeviceSize zero = 0;
                vkCmdBindVertexBuffers(cmd, 0, 1, &vb, &zero);
                boundVb = bk.vbChunk;
            }
            if (bk.ibChunk != boundIb)
            {
                vkCmdBindIndexBuffer(cmd, pool.GetBuffer(GeometryPool::Kind::Index, bk.ibChunk), 0, VK_INDEX_TYPE_UINT32);
                boundIb = bk.ibChunk;
            }
            const VkDeviceSize cmdOffset   = c.commands.offset + (u64(list) * c.itemCapacity + bk.first) * k_CmdStride;
            const VkDeviceSize countOffset = c.counts.offset + (u64(list) * c.bucketCapacity + b) * 4u;
            vkCmdDrawIndexedIndirectCount(cmd, c.commands.buffer, cmdOffset, c.counts.buffer, countOffset, bk.count, k_CmdStride);
        }
    }
}
