#pragma once

#include "luth/scene/systems/ISystem.h"
#include "luth/renderer/CameraParams.h"
#include "luth/renderer/lighting/FogVolumeGatherer.h"
#include "luth/renderer/lighting/LightGatherer.h"
#include "luth/renderer/lighting/EmissiveLightGatherer.h"
#include "luth/renderer/lighting/LightTypes.h"

namespace Luth
{
    struct RenderSnapshot;
    struct EmissiveLightSettings;

    // CPU-side per-frame light gathering. Outputs feed RenderPipeline's per-view LightSSBO, cluster and fog
    // passes.
    //
    // Invoked from RenderingSystem::Update via UpdateFor() so the CPU flow stays sequenced.
    // The ISystem Update override is intentionally a no-op.
    class LightingSystem : public ISystem
    {
    public:
        void Update(Scene* scene) override {}

        void UpdateFor(const RenderSnapshot& snapshot, const EmissiveLightSettings& emissiveSettings, bool diEnabled);

        const GatheredLights&               GetLights()       const { return m_Lights; }
        const GatheredFogVolumes&           GetFogVolumes()   const { return m_FogVolumes; }
        const DirectionalLightShadowParams& GetShadowParams() const { return m_Shadow; }

    private:
        LightGatherer                m_Gatherer;
        EmissiveLightGatherer        m_EmissiveGatherer;
        FogVolumeGatherer            m_FogGatherer;
        GatheredLights               m_Lights{};
        GatheredFogVolumes           m_FogVolumes{};
        DirectionalLightShadowParams m_Shadow{};
    };
}
