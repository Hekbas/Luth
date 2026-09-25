#include "luthpch.h"
#include "luth/renderer/lighting/LightGatherer.h"
#include "luth/core/RenderSnapshot.h"
#include "luth/renderer/settings/HarnessRenderSettings.h"
#include "luth/renderer/Renderer.h"


namespace Luth
{
    u32 LightGatherer::FindSlot(u32 entity, LocalLightType type) const
    {
        for (u32 i = 0; i < static_cast<u32>(m_Slots.size()); ++i)
            if (m_Slots[i].used && m_Slots[i].entity == entity && m_Slots[i].type == type) return i;
        return ~0u;
    }

    u32 LightGatherer::AcquireSlot(u32 entity, LocalLightType type, u64 frame)
    {
        if (const u32 found = FindSlot(entity, type); found != ~0u) return found;
        u32 slot = static_cast<u32>(m_Slots.size());
        for (u32 i = 0; i < static_cast<u32>(m_Slots.size()); ++i)
            if (!m_Slots[i].used && frame >= m_Slots[i].freedFrame + k_SlotQuarantineFrames) { slot = i; break; }
        if (slot == m_Slots.size()) m_Slots.emplace_back();
        m_Slots[slot] = Slot{ entity, type, true, 0, frame };
        return slot;
    }

    void LightGatherer::Gather(const RenderSnapshot& snapshot,
                               GatheredLights& outLights,
                               DirectionalLightShadowParams& outShadow)
    {
        LH_PROFILE_FUNCTION();
        const HarnessRenderSettings& iso = HarnessRenderSettings::Get();

        if (snapshot.directionalLight.present)
        {
            const auto& dl = snapshot.directionalLight;
            outLights.dirLight.direction = dl.direction;
            outLights.dirLight.color     = dl.color;
            outLights.dirLight.intensity = dl.intensity * iso.sun * iso.scale;
            outLights.dirLight._pad      = 0.0f;

            outShadow.castShadows           = dl.castShadows;
            outShadow.shadowBias            = dl.shadowBias;
            outShadow.shadowNormalBias      = dl.shadowNormalBias;
            outShadow.splitLambda           = dl.splitLambda;
            outShadow.shadowDistance        = dl.shadowDistance;
            outShadow.stabilizeCascades     = dl.stabilizeCascades;
            outShadow.cascadeBlendWidth     = dl.cascadeBlendWidth;
            outShadow.debugVisualizeCascades = dl.debugVisualizeCascades;
            outShadow.mode                  = dl.shadowing;
            outShadow.rtOriginEpsilon       = dl.rtOriginEpsilon;
            outShadow.rtNormalEpsilon       = dl.rtNormalEpsilon;
        }
        else
        {
            // No directional light in the scene: zero direct-sun contribution so only ambient/IBL
            // lights the surface, and disable shadows (castShadows gates the CSM/RT passes in
            // RenderPipeline). Direction/color are irrelevant at zero intensity but kept sane.
            outLights.dirLight.direction = Math::Normalize(Vec3(1.0f, 1.0f, 0.5f));
            outLights.dirLight.color     = Vec3(1.0f);
            outLights.dirLight.intensity = 0.0f;
            outLights.dirLight._pad      = 0.0f;
            outShadow.castShadows        = false;
        }

        // Stable slots: every live (entity, type) keeps its slot; lights gone this frame free theirs (quarantined).
        const u64 frame = Renderer::GetFrameData() ? Renderer::GetFrameData()->GetRenderFrameIndex() : 0;
        for (const auto& pl : snapshot.pointLights) m_Slots[AcquireSlot(pl.entity, LocalLightType::Point, frame)].seenFrame = frame;
        for (const auto& sl : snapshot.spotLights)  m_Slots[AcquireSlot(sl.entity, LocalLightType::Spot, frame)].seenFrame = frame;
        for (u32 i = 0; i < static_cast<u32>(m_Slots.size()); ++i)
        {
            Slot& s = m_Slots[i];
            if (s.used && s.seenFrame != frame)
                s = Slot{ 0, LocalLightType::None, false, frame, 0 };
        }

        outLights.locals.assign(m_Slots.size(), LocalLightData{});   // None everywhere until filled below
        for (u32 i = 0; i < static_cast<u32>(m_Slots.size()); ++i) outLights.locals[i].stableId = i;

        for (const auto& pl : snapshot.pointLights)
        {
            const u32 slot = FindSlot(pl.entity, LocalLightType::Point);
            LocalLightData& d = outLights.locals[slot];
            d.position  = pl.position;
            d.range     = pl.range;
            d.intensity = pl.color * (pl.intensity * iso.local * iso.scale);
            d.flags     = static_cast<u32>(LocalLightType::Point) | (pl.castShadows ? k_LocalLightCastShadows : 0u);
            d.direction = Vec3(0.0f, -1.0f, 0.0f);
            d.cosOuter  = -1.0f;
            d.cosInner  = -1.0f;
            d.radius    = Math::Max(pl.radius, 0.0f);
            d.stableId  = pl.entity;
        }
        for (const auto& sl : snapshot.spotLights)
        {
            // inner <= outer and cosInner > cosOuter: smoothstep edges must not invert or collide.
            const f32 outerDeg = Math::Clamp(sl.outerConeAngleDeg, 0.0f, 89.9f);
            const f32 innerDeg = Math::Clamp(sl.innerConeAngleDeg, 0.0f, outerDeg);
            const u32 slot = FindSlot(sl.entity, LocalLightType::Spot);
            LocalLightData& d = outLights.locals[slot];
            d.position  = sl.position;
            d.range     = sl.range;
            d.intensity = sl.color * (sl.intensity * iso.local * iso.scale);
            d.flags     = static_cast<u32>(LocalLightType::Spot) | (sl.castShadows ? k_LocalLightCastShadows : 0u);
            d.direction = sl.direction;
            d.cosOuter  = Math::Cos(Math::Radians(outerDeg));
            d.cosInner  = Math::Max(Math::Cos(Math::Radians(innerDeg)), d.cosOuter + 1e-3f);
            d.radius    = Math::Max(sl.radius, 0.0f);
            d.stableId  = sl.entity;
        }
    }
}
