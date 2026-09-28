#pragma once

#include "luth/renderer/lighting/LightTypes.h"

#include <vector>

namespace Luth
{
    // Stable GPU slots for local lights, keyed by (entity, type). ReSTIR history stores slot indices, so a slot
    // must name the same light for as long as that light exists.
    //
    // invariant: a live light keeps its slot; a light missing from a frame frees its slot, which is reused only
    // k_QuarantineFrames later, by which time no reservoir can still carry it with weight. Acquire/Retire are
    // idempotent within one frame (the gather runs once per view). Reset forgets everything: only valid when no
    // history can name a slot any more (scene change, where every view resets too).
    class LightSlotTable
    {
    public:
        static constexpr u64 k_QuarantineFrames = 3;
        static constexpr u32 k_None = ~0u;

        u32 Find(u32 entity, LocalLightType type) const
        {
            for (u32 i = 0; i < static_cast<u32>(m_Slots.size()); ++i)
                if (m_Slots[i].used && m_Slots[i].entity == entity && m_Slots[i].type == type) return i;
            return k_None;
        }

        // Slot for a light present this frame; marks it seen.
        u32 Acquire(u32 entity, LocalLightType type, u64 frame)
        {
            u32 slot = Find(entity, type);
            if (slot == k_None)
            {
                slot = static_cast<u32>(m_Slots.size());
                for (u32 i = 0; i < static_cast<u32>(m_Slots.size()); ++i)
                    if (!m_Slots[i].used && frame >= m_Slots[i].freedFrame + m_Quarantine) { slot = i; break; }
                if (slot == m_Slots.size()) m_Slots.emplace_back();
                m_Slots[slot] = Slot{ entity, type, true, 0, frame };
            }
            m_Slots[slot].seenFrame = frame;
            return slot;
        }

        // Frees every slot whose light was not acquired this frame.
        void Retire(u64 frame)
        {
            for (Slot& s : m_Slots)
                if (s.used && s.seenFrame != frame)
                    s = Slot{ 0, LocalLightType::None, false, frame, 0 };
        }

        void Reset() { m_Slots.clear(); }

        // Harness negative control only (harness.slotQuarantine): a table with a broken quarantine.
        void SetQuarantine(u64 frames) { m_Quarantine = frames; }

        u32 Size() const { return static_cast<u32>(m_Slots.size()); }

    private:
        struct Slot
        {
            u32 entity = 0; LocalLightType type = LocalLightType::None; bool used = false;
            u64 freedFrame = 0; u64 seenFrame = 0;
        };
        std::vector<Slot> m_Slots;   // linear search: a level holds hundreds of lights, not millions
        u64 m_Quarantine = k_QuarantineFrames;
    };
}
