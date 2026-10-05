#include "luthpch.h"
#include "GeometryPool.h"
#include "VulkanContext.h"
#include "VulkanAllocator.h"

#include <vma/vk_mem_alloc.h>

namespace Luth
{
    namespace
    {
        // 256 MiB of vertices (3.7 M) and 128 MiB of indices (33 M): one chunk of each holds Bistro or Sponza.
        constexpr u64 k_VertexChunkElements = (256ull << 20) / GeometryPool::ElementSize(GeometryPool::Kind::Vertex);
        constexpr u64 k_IndexChunkElements  = (128ull << 20) / GeometryPool::ElementSize(GeometryPool::Kind::Index);
    }

    GeometryPool& GeometryPool::Get()
    {
        static GeometryPool s_Pool;
        return s_Pool;
    }

    bool GeometryPool::AddChunk(Kind kind, u64 minElements, size_t seenChunks)
    {
        // Built outside the lock (vkCreateBuffer is not a spin-length section), then published under it.
        Chunk c;
        c.capacity = std::max(minElements, kind == Kind::Vertex ? k_VertexChunkElements : k_IndexChunkElements);

        VkBufferCreateInfo info{ VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
        info.size  = c.capacity * ElementSize(kind);
        info.usage = (kind == Kind::Vertex ? VK_BUFFER_USAGE_VERTEX_BUFFER_BIT : VK_BUFFER_USAGE_INDEX_BUFFER_BIT)
                   | VK_BUFFER_USAGE_TRANSFER_DST_BIT
                   | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT
                   | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT
                   | VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR;
        info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        // BLAS builds and the deform compute read the pool on AsyncCompute (see VKVertexBuffer).
        VulkanContext::Get().ApplyConcurrentSharing(info);
        c.alloc = VulkanAllocator::AllocateBuffer(info, VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, c.buffer, GpuResourceClass::Mesh);
        if (!c.alloc || c.buffer == VK_NULL_HANDLE)
        {
            LH_LOG(Renderer, error, "GeometryPool: failed to allocate a {} MiB {} chunk", info.size >> 20,
                   kind == Kind::Vertex ? "vertex" : "index");
            return false;
        }

        VkBufferDeviceAddressInfo addr{ VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO };
        addr.buffer = c.buffer;
        c.address = vkGetBufferDeviceAddress(VulkanContext::Get().GetDevice(), &addr);

        VmaVirtualBlockCreateInfo blockInfo{};
        blockInfo.size = c.capacity;   // in elements: offsets come back as vertexOffset / firstIndex
        vmaCreateVirtualBlock(&blockInfo, &c.block);

        m_Lock.Lock();
        // Another thread may have grown the pool while this chunk was built: keep one, retry the allocation there.
        if (Chunks(kind).size() != seenChunks)
        {
            m_Lock.Unlock();
            vmaDestroyVirtualBlock(c.block);
            VulkanAllocator::FreeBuffer(c.buffer, c.alloc);
            return true;
        }
        Chunks(kind).push_back(c);
        m_Lock.Unlock();
        LH_LOG(Renderer, info, "GeometryPool: new {} chunk, {} MiB", kind == Kind::Vertex ? "vertex" : "index", info.size >> 20);
        return true;
    }

    GeometryPool::Range GeometryPool::Allocate(Kind kind, u32 count)
    {
        Range r;
        if (count == 0) return r;
        for (int attempt = 0; attempt < 2; ++attempt)
        {
            m_Lock.Lock();
            auto& chunks = Chunks(kind);
            const size_t seen = chunks.size();
            for (u32 i = 0; i < chunks.size(); ++i)
            {
                VmaVirtualAllocationCreateInfo ai{};
                ai.size = count;
                VkDeviceSize offset = 0;
                if (vmaVirtualAllocate(chunks[i].block, &ai, &r.alloc, &offset) == VK_SUCCESS)
                {
                    r.chunk = i;
                    r.first = static_cast<u32>(offset);
                    r.count = count;
                    chunks[i].used += count;
                    m_Lock.Unlock();
                    return r;
                }
            }
            m_Lock.Unlock();
            if (attempt == 0 && !AddChunk(kind, count, seen)) break;
        }
        LH_LOG(Renderer, error, "GeometryPool: out of {} space for {} elements", kind == Kind::Vertex ? "vertex" : "index", count);
        return Range{};
    }

    void GeometryPool::Free(Kind kind, const Range& range)
    {
        if (!range.IsValid()) return;
        m_Lock.Lock();
        auto& chunks = Chunks(kind);
        if (range.chunk < chunks.size() && chunks[range.chunk].block)
        {
            vmaVirtualFree(chunks[range.chunk].block, range.alloc);
            chunks[range.chunk].used -= range.count;
        }
        m_Lock.Unlock();
    }

    VkBuffer GeometryPool::GetBuffer(Kind kind, u32 chunk) const
    {
        m_Lock.Lock();
        const auto& chunks = Chunks(kind);
        VkBuffer b = chunk < chunks.size() ? chunks[chunk].buffer : VK_NULL_HANDLE;
        m_Lock.Unlock();
        return b;
    }

    VkDeviceAddress GeometryPool::GetAddress(Kind kind, u32 chunk) const
    {
        m_Lock.Lock();
        const auto& chunks = Chunks(kind);
        VkDeviceAddress a = chunk < chunks.size() ? chunks[chunk].address : 0;
        m_Lock.Unlock();
        return a;
    }

    GeometryPool::Stats GeometryPool::GetStats() const
    {
        Stats s;
        m_Lock.Lock();
        for (const auto& c : m_Vertex) { s.vertexChunkBytes += c.capacity * 72u; s.vertexUsedBytes += c.used * 72u; ++s.vertexChunks; }
        for (const auto& c : m_Index)  { s.indexChunkBytes  += c.capacity * 4u;  s.indexUsedBytes  += c.used * 4u;  ++s.indexChunks; }
        m_Lock.Unlock();
        return s;
    }

    void GeometryPool::Shutdown()
    {
        for (auto* chunks : { &m_Vertex, &m_Index })
        {
            for (auto& c : *chunks)
            {
                if (c.used > 0) LH_LOG(Renderer, warn, "GeometryPool: chunk destroyed with {} live elements", c.used);
                vmaClearVirtualBlock(c.block);
                vmaDestroyVirtualBlock(c.block);
                VulkanAllocator::FreeBuffer(c.buffer, c.alloc);
            }
            chunks->clear();
        }
    }
}
