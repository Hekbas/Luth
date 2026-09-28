#pragma once

#include "luth/renderer/lighting/LightSlotTable.h"
#include "luth/renderer/lighting/LightTypes.h"

#include <vector>

namespace Luth
{
    struct RenderSnapshot;

    // Translates the per-frame RenderSnapshot's light rows into a GatheredLights aggregate (the sun + one
    // LocalLightData per point/spot light) plus DirectionalLightShadowParams. Shadow params are "sticky": if no
    // directional light is present this frame, the out struct is left untouched so last-known values persist.
    //
    // Local lights land in stable slots (LightSlotTable): a removed light's slot turns None (zero power) until its
    // quarantine ends. Gather is idempotent within one render frame (it runs once per view).
    class LightGatherer
    {
    public:
        void Gather(const RenderSnapshot& snapshot,
                    GatheredLights& outLights,
                    DirectionalLightShadowParams& outShadow);

        static constexpr u64 k_SlotQuarantineFrames = LightSlotTable::k_QuarantineFrames;

    private:
        LightSlotTable m_Slots;
        u64            m_DenseFrame = ~u64(0);   // harness.denseLightSlots: last frame the table was rebuilt
        u64            m_SceneEpoch = ~u64(0);   // content epoch the slots belong to
    };
}
