#pragma once

#include "luth/core/types/LuthTypes.h"
#include "luth/core/diagnostics/Log.h"

#include <vector>

namespace Luth::Memory
{
    // Tags for persistent GPUTaggedPageAllocator allocations, minted from a reserved range the per-frame
    // FreeTag(N-2) sweep never reaches. A released tag returns to a free list (after its owner's FreeTagAndDestroy),
    // so reallocations recycle tags instead of walking into the next range. see arch/memory.md
    class ReservedTagRange
    {
    public:
        ReservedTagRange(u32 base, u32 count) : m_Base(base), m_Count(count) {}

        u32 Mint()
        {
            if (!m_Free.empty()) { const u32 t = m_Free.back(); m_Free.pop_back(); return t; }
            if (m_Next == m_Count)
            {
                // Tag 0 is a per-frame tag: the buffer recycles on the sweep (stale data), never a shared live tag
                // whose FreeTagAndDestroy would destroy another owner's buffer.
                LH_CORE_CRITICAL("ReservedTagRange 0x{:08X}: all {} tags live", m_Base, m_Count);
                return 0;
            }
            return m_Base + m_Next++;
        }

        // Call after the allocation tagged t was released with FreeTagAndDestroy.
        void Release(u32 t)
        {
            if (t >= m_Base && t < m_Base + m_Next) m_Free.push_back(t);
        }

        bool Owns(u32 t) const { return t >= m_Base && t < m_Base + m_Count; }

    private:
        u32 m_Base = 0, m_Count = 0, m_Next = 0;
        std::vector<u32> m_Free;
    };
}
