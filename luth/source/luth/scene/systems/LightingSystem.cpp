#include "luthpch.h"
#include "luth/scene/systems/LightingSystem.h"
#include "luth/core/RenderSnapshot.h"
#include "luth/core/diagnostics/Profiler.h"

namespace Luth
{
    void LightingSystem::UpdateFor(const RenderSnapshot& snapshot, const EmissiveLightSettings& emissiveSettings,
                                   bool diEnabled)
    {
        LH_PROFILE_FUNCTION();
        m_Gatherer.Gather(snapshot, m_Lights, m_Shadow);
        m_FogGatherer.Gather(snapshot, m_FogVolumes);
        // Emissive-material triangles as area lights: fills m_Lights.tris + the unified alias table.
        m_EmissiveGatherer.Gather(snapshot, m_Lights, emissiveSettings, diEnabled);
    }
}
