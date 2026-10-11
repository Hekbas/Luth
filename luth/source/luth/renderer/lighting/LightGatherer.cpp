#include "luthpch.h"
#include "luth/renderer/lighting/LightGatherer.h"
#include "luth/core/RenderSnapshot.h"
#include "luth/renderer/settings/HarnessRenderSettings.h"
#include "luth/renderer/Renderer.h"


namespace Luth
{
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
            outLights.dirLight.volumetricScale = dl.volumetricScattering;

            outShadow.castShadows           = dl.castShadows;
            outShadow.rtOriginEpsilon       = dl.rtOriginEpsilon;
            outShadow.rtNormalEpsilon       = dl.rtNormalEpsilon;
        }
        else
        {
            // No directional light in the scene: zero direct-sun contribution so only ambient/IBL
            // lights the surface, and disable shadows (castShadows gates the RT sun mask in
            // RenderPipeline). Direction/color are irrelevant at zero intensity but kept sane.
            outLights.dirLight.direction = Math::Normalize(Vec3(1.0f, 1.0f, 0.5f));
            outLights.dirLight.color     = Vec3(1.0f);
            outLights.dirLight.intensity = 0.0f;
            outLights.dirLight.volumetricScale = 1.0f;
            outShadow.castShadows        = false;
        }

        // Stable slots: every live (entity, type) keeps its slot; lights gone this frame free theirs (quarantined).
        // harness.denseLightSlots / slotQuarantine break the table on purpose: the light-slot gate's negative controls.
        const u64 frame = Renderer::GetFrameData() ? Renderer::GetFrameData()->GetRenderFrameIndex() : 0;
        if (iso.denseLightSlots && m_DenseFrame != frame) { m_Slots.Reset(); m_DenseFrame = frame; }
        // New scene content: entity ids recycle, and every view resets its history with this snapshot.
        if (snapshot.sceneEpoch != m_SceneEpoch) { m_Slots.Reset(); m_SceneEpoch = snapshot.sceneEpoch; }
        m_Slots.SetQuarantine(iso.slotQuarantine >= 0 ? u64(iso.slotQuarantine) : k_SlotQuarantineFrames);
        for (const auto& pl : snapshot.pointLights) m_Slots.Acquire(pl.entity, LocalLightType::Point, frame);
        for (const auto& sl : snapshot.spotLights)  m_Slots.Acquire(sl.entity, LocalLightType::Spot, frame);
        for (const auto& al : snapshot.areaLights)
            m_Slots.Acquire(al.entity, al.shape == 1u ? LocalLightType::Disk : LocalLightType::Rect, frame);
        m_Slots.Retire(frame);

        outLights.locals.assign(m_Slots.Size(), LocalLightData{});   // None everywhere until filled below
        for (u32 i = 0; i < m_Slots.Size(); ++i) outLights.locals[i].stableId = i;

        for (const auto& pl : snapshot.pointLights)
        {
            const u32 slot = m_Slots.Find(pl.entity, LocalLightType::Point);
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
            d.volumetricScale = pl.volumetricScattering;
        }
        for (const auto& sl : snapshot.spotLights)
        {
            // inner <= outer and cosInner > cosOuter: smoothstep edges must not invert or collide.
            const f32 outerDeg = Math::Clamp(sl.outerConeAngleDeg, 0.0f, 89.9f);
            const f32 innerDeg = Math::Clamp(sl.innerConeAngleDeg, 0.0f, outerDeg);
            const u32 slot = m_Slots.Find(sl.entity, LocalLightType::Spot);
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
            d.volumetricScale = sl.volumetricScattering;
        }
        for (const auto& al : snapshot.areaLights)
        {
            // Planar record (lights.slang LoadPlanarLight): tangent and half extents ride in the cone fields' bits.
            const LocalLightType type = al.shape == 1u ? LocalLightType::Disk : LocalLightType::Rect;
            const u32 slot = m_Slots.Find(al.entity, type);
            LocalLightData& d = outLights.locals[slot];
            const Vec3 n = al.normal;
            Vec3 t = al.tangent - n * Math::Dot(al.tangent, n);
            t = Math::Length(t) > 1.0e-6f ? Math::Normalize(t) : Vec3(1.0f, 0.0f, 0.0f);
            const f32 l1 = std::abs(t.x) + std::abs(t.y) + std::abs(t.z);
            Vec2 o(t.x / l1, t.y / l1);
            if (t.z < 0.0f)
                o = Vec2((1.0f - std::abs(o.y)) * (o.x >= 0.0f ? 1.0f : -1.0f),
                         (1.0f - std::abs(o.x)) * (o.y >= 0.0f ? 1.0f : -1.0f));
            const u32 tBits = Math::PackSnorm2x16(o);
            const u32 hBits = Math::PackHalf2x16(Vec2(al.halfWidth, al.halfHeight));
            d.position  = al.position;
            d.range     = al.range;
            d.intensity = al.color * (al.intensity * iso.local * iso.scale);
            d.flags     = static_cast<u32>(type) | (al.castShadows ? k_LocalLightCastShadows : 0u);
            d.direction = n;
            std::memcpy(&d.cosOuter, &tBits, sizeof(u32));
            std::memcpy(&d.cosInner, &hBits, sizeof(u32));
            d.radius    = type == LocalLightType::Disk ? al.halfWidth
                        : std::sqrt(al.halfWidth * al.halfWidth + al.halfHeight * al.halfHeight);
            d.stableId  = al.entity;
            d.volumetricScale = al.volumetricScattering;
        }
    }
}
