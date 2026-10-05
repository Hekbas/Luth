#pragma once

#include "luth/core/types/LuthTypes.h"
#include "luth/jobs/SpinLock.h"

#include <vector>
#include <vulkan/vulkan.h>

typedef struct VmaAllocation_T* VmaAllocation;
typedef struct VmaVirtualBlock_T* VmaVirtualBlock;
typedef struct VmaVirtualAllocation_T* VmaVirtualAllocation;

namespace Luth
{
    // Pooled device-local storage for model geometry: a few large vertex chunks (72 B Vertex layout) and index
    // chunks (u32), sub-allocated with VMA virtual blocks counted in elements, so a range's first element is
    // directly a draw's vertexOffset / firstIndex. One chunk binds for every mesh in it, which is what lets the
    // culled main passes issue one multi-draw per pipeline bucket. Skinned vertices (104 B) stay dedicated.
    // invariant: Allocate/Free are rare (load/unload) and SpinLock-guarded; Free runs from the deletion queue,
    // after every frame that could reference the range has retired. see arch/memory.md
    class GeometryPool
    {
    public:
        enum class Kind : u8 { Vertex, Index };

        struct Range
        {
            u32                  chunk = ~0u;
            u32                  first = 0;   // element index inside the chunk
            u32                  count = 0;
            VmaVirtualAllocation alloc = nullptr;
            bool IsValid() const { return chunk != ~0u; }
        };

        struct Stats
        {
            u64 vertexChunkBytes = 0, vertexUsedBytes = 0;
            u64 indexChunkBytes  = 0, indexUsedBytes  = 0;
            u32 vertexChunks = 0, indexChunks = 0;
        };

        static GeometryPool& Get();

        Range Allocate(Kind kind, u32 count);
        void  Free(Kind kind, const Range& range);   // immediate; callers defer it through PushDeletion

        VkBuffer        GetBuffer(Kind kind, u32 chunk) const;
        VkDeviceAddress GetAddress(Kind kind, u32 chunk) const;
        static constexpr u32 ElementSize(Kind kind) { return kind == Kind::Vertex ? 72u : 4u; }

        Stats GetStats() const;
        void  Shutdown();

    private:
        struct Chunk
        {
            VkBuffer        buffer   = VK_NULL_HANDLE;
            VmaAllocation   alloc    = nullptr;
            VmaVirtualBlock block    = nullptr;
            VkDeviceAddress address  = 0;
            u64             capacity = 0;   // elements
            u64             used     = 0;   // elements
        };

        bool AddChunk(Kind kind, u64 minElements, size_t seenChunks);
        std::vector<Chunk>& Chunks(Kind kind) { return kind == Kind::Vertex ? m_Vertex : m_Index; }
        const std::vector<Chunk>& Chunks(Kind kind) const { return kind == Kind::Vertex ? m_Vertex : m_Index; }

        mutable SpinLock   m_Lock;
        std::vector<Chunk> m_Vertex;
        std::vector<Chunk> m_Index;
    };
}
