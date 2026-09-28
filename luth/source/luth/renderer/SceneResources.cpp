#include "luthpch.h"
#include "luth/renderer/SceneResources.h"
#include "luth/renderer/backend/vulkan/VulkanContext.h"

namespace Luth
{
    void SceneResources::Shutdown()
    {
        for (Buffer& b : m_Buffers)
            if (b.tag != 0) { Memory::GPUTaggedPageAllocator::Get().FreeTagAndDestroy(b.tag); m_Tags.Release(b.tag); }
        m_Buffers.clear();
    }

    void SceneResources::BeginFrame(u64 renderFrame, u64 sceneEpoch)
    {
        m_Frame = renderFrame;
        m_SetupOpen = true;
        if (m_HaveEpoch && sceneEpoch == m_SceneEpoch) return;
        if (m_HaveEpoch) LH_LOG(Renderer, info, "SceneResources: scene changed, clearing {} buffer(s)", m_Buffers.size());
        m_SceneEpoch = sceneEpoch;
        m_HaveEpoch  = true;
        for (Buffer& b : m_Buffers) { b.clearPending = true; b.sceneEpoch = sceneEpoch; }
    }

    SceneBufferId SceneResources::Find(const std::string& name) const
    {
        for (u32 i = 0; i < static_cast<u32>(m_Buffers.size()); ++i)
            if (m_Buffers[i].name == name) return i;
        return k_InvalidSceneBuffer;
    }

    SceneBufferId SceneResources::Ensure(const std::string& name, u64 size)
    {
        size = (size + 15ull) & ~15ull;   // vkCmdFillBuffer wants a multiple of 4; keep 16 for vector loads
        SceneBufferId id = Find(name);
        if (id != k_InvalidSceneBuffer && m_Buffers[id].region.size >= size) return id;
        if (!m_SetupOpen)
        {
            LH_LOG(Renderer, error, "SceneResources::Ensure('{}') outside the frame setup window", name);
            return id;
        }
        if (id == k_InvalidSceneBuffer) { id = static_cast<u32>(m_Buffers.size()); m_Buffers.push_back({}); }

        Buffer& b = m_Buffers[id];
        if (b.tag != 0) { Memory::GPUTaggedPageAllocator::Get().FreeTagAndDestroy(b.tag); m_Tags.Release(b.tag); }
        b.name   = name;
        b.tag    = m_Tags.Mint();
        b.region = Memory::GPUTaggedPageAllocator::Get().AllocateLargeTaggedDeviceLocal(b.tag, size, 16);
        VkBufferDeviceAddressInfo ai{ VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO };
        ai.buffer    = b.region.buffer;
        b.address    = b.region.buffer ? vkGetBufferDeviceAddress(VulkanContext::Get().GetDevice(), &ai) + b.region.offset : 0;
        b.sceneEpoch = m_SceneEpoch;
        b.clearPending    = true;
        b.lastUpdateFrame = ~u64(0);
        LH_LOG(Renderer, info, "SceneResources: '{}' {} KiB (tag 0x{:08X})", name, size / 1024, b.tag);
        return id;
    }

    RG::BufferHandle SceneResources::Import(RG::RenderGraph& rg, SceneBufferId id)
    {
        Buffer& b = m_Buffers[id];
        RG::BufferDesc desc{ b.name, b.region.size, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT };
        RG::BufferHandle h = rg.ImportBuffer(desc, (void*)b.region.buffer, RG::ResourceState::StorageBufferWrite);
        if (!b.clearPending) return h;

        b.clearPending = false;
        struct ClearData { RG::BufferHandle buf; };
        RG::BufferHandle cleared;
        const VkBuffer vb = b.region.buffer;
        const u64 off = b.region.offset, size = b.region.size;
        rg.AddComputePass<ClearData>("SceneClear:" + b.name, RG::QueueFamily::AsyncCompute,
            [&](ClearData& data, RG::RenderPassBuilder& builder) { data.buf = builder.WriteBufferTransfer(h); cleared = data.buf; },
            [vb, off, size](ClearData&, RG::RenderPassContext& ctx) { vkCmdFillBuffer(ctx.commandBuffer, vb, off, size, 0u); });
        return cleared;
    }

    bool SceneResources::ClaimFrameUpdate(SceneBufferId id)
    {
        Buffer& b = m_Buffers[id];
        if (b.lastUpdateFrame == m_Frame) return false;
        b.lastUpdateFrame = m_Frame;
        return true;
    }

    u64 SceneResources::TotalBytes() const
    {
        u64 n = 0;
        for (const Buffer& b : m_Buffers) n += b.region.size;
        return n;
    }
}
