#pragma once

#include "luth/renderer/lighting/LightTypes.h"

#include <vector>

namespace Luth
{
    struct RenderSnapshot;

    // Translates the per-frame RenderSnapshot's light rows into a GatheredLights aggregate (the sun + one
    // LocalLightData per point/spot light) plus DirectionalLightShadowParams. Shadow params are "sticky": if no
    // directional light is present this frame, the out struct is left untouched so last-known values persist.
    //
    // invariant: a light (entity, type) keeps its slot in locals[] for as long as it exists, so ReSTIR history indices stay
    // meaningful across frames. A removed light's slot turns None (zero power) and is reused only after
    // k_SlotQuarantineFrames, by which time no reservoir can still carry it with weight. Gather is idempotent
    // within one render frame (it runs once per view).
    class LightGatherer
    {
    public:
        void Gather(const RenderSnapshot& snapshot,
                    GatheredLights& outLights,
                    DirectionalLightShadowParams& outShadow);

        static constexpr u64 k_SlotQuarantineFrames = 3;

    private:
        struct Slot { u32 entity = 0; LocalLightType type = LocalLightType::None; bool used = false; u64 freedFrame = 0;
                     u64 seenFrame = 0; };
        u32 FindSlot(u32 entity, LocalLightType type) const;
        u32 AcquireSlot(u32 entity, LocalLightType type, u64 frame);

        std::vector<Slot> m_Slots;   // linear search: a level holds hundreds of lights, not millions
    };
}
