#pragma once

#include "luth/core/types/LuthTypes.h"

namespace Luth
{
    // Per-BLAS wind-deform decision, made once per render frame before any pass records. Instances share a mesh's
    // BLAS, so each instance votes and the BLAS holds a static pose only if every vote is static; Settle then
    // decides once. A time-independent pose is dispatched into each of the two deformed regions once, after which
    // deform, refit and TLAS rebuild are skipped until a vote changes or the deform shader reloads (epoch).
    // invariant: a BLAS that was not settled this frame deforms, so every reader errs toward the full path.
    class DeformPlan
    {
    public:
        void Vote(u32 frame, bool staticPose)
        {
            if (m_VoteFrame != frame) { m_VoteFrame = frame; m_AllStatic = staticPose; }
            else m_AllStatic = m_AllStatic && staticPose;
        }

        void Settle(u32 frame, u32 epoch)
        {
            if (m_VoteFrame != frame || m_SettleFrame == frame) return;
            m_SettleFrame = frame;
            if (!m_AllStatic || epoch != m_Epoch) { m_Regions = 0; m_Epoch = epoch; }
            m_Deform = m_Regions != 3u;
            if (m_Deform && m_AllStatic) m_Regions |= static_cast<u8>(1u << (frame & 1u));
        }

        bool Deforms(u32 frame) const { return m_SettleFrame != frame || m_Deform; }

    private:
        u32  m_VoteFrame   = ~0u;
        u32  m_SettleFrame = ~0u;
        u32  m_Epoch       = 0;
        u8   m_Regions     = 0;      // bit per deformed region (frame parity) holding the static pose
        bool m_AllStatic   = false;
        bool m_Deform      = true;
    };
}
