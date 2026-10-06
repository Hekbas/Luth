#include "luthpch.h"
#include "luth/renderer/GPUScene.h"
#include "luth/renderer/resources/Mesh.h"
#include "luth/renderer/settings/GeometrySettings.h"

namespace Luth
{
    void GPUScene::BeginFrame(u64 sceneEpoch)
    {
        ++m_Frame;
        if (sceneEpoch == m_Epoch) return;
        m_Epoch = sceneEpoch;
        m_SlotByEntity.clear();
        m_Slots.clear();
        m_Free.clear();
    }

    u32 GPUScene::Acquire(u32 entity)
    {
        auto [it, inserted] = m_SlotByEntity.try_emplace(entity, 0u);
        if (inserted)
        {
            if (!m_Free.empty()) { it->second = m_Free.back(); m_Free.pop_back(); }
            else { it->second = static_cast<u32>(m_Slots.size()); m_Slots.emplace_back(); }
            m_Slots[it->second] = Slot{ entity };
        }
        m_Slots[it->second].seenFrame = m_Frame;
        return it->second;
    }

    void GPUScene::EndFrame()
    {
        for (auto it = m_SlotByEntity.begin(); it != m_SlotByEntity.end();)
        {
            if (m_Slots[it->second].seenFrame != m_Frame)
            {
                m_Slots[it->second] = Slot{};
                m_Free.push_back(it->second);
                it = m_SlotByEntity.erase(it);
            }
            else ++it;
        }
    }

    u32 GPUScene::SlotOf(u32 entity) const
    {
        auto it = m_SlotByEntity.find(entity);
        return it == m_SlotByEntity.end() ? ~0u : it->second;
    }

    u32 GPUScene::LodOf(u32 entity) const
    {
        const u32 s = SlotOf(entity);
        return s < m_Slots.size() ? m_Slots[s].lod : 0u;
    }

    u32 GPUScene::SelectLod(u32 slot, const Mesh& mesh, const Mat4& world, const Vec4& localSphere,
                            std::span<const LodCamera> cameras, const GeometrySettings& settings, bool pinLod0) const
    {
        if (slot >= m_Slots.size()) return 0;
        const Slot& s = m_Slots[slot];
        const u32 lodCount = mesh.GetLodCount();
        u32 lod = 0;
        if (pinLod0)
            lod = 0;   // even under forceLod: the area-light triangles are LOD 0
        else if (settings.forceLod >= 0)
            lod = std::min(static_cast<u32>(settings.forceLod), lodCount ? lodCount - 1 : 0u);
        else if (settings.lod && lodCount > 1 && !cameras.empty())
        {
            // Error in mesh units scales with the largest axis of the instance; distance is to the sphere's surface,
            // so a camera inside the bounds always gets LOD 0.
            const f32 maxScale = std::max({ Math::Length(Vec3(world[0])), Math::Length(Vec3(world[1])),
                                            Math::Length(Vec3(world[2])) });
            const Vec3 centre  = Vec3(world * Vec4(Vec3(localSphere), 1.0f));
            const f32  radius  = localSphere.w * maxScale;
            f32 pixelsPerUnit = 0.0f;   // worst (largest) over the views
            for (const LodCamera& c : cameras)
            {
                const f32 ppu = c.orthoPixelsPerUnit > 0.0f
                    ? c.orthoPixelsPerUnit
                    : c.pixelsPerRadian / std::max(Math::Length(centre - c.position) - radius, 1e-3f);
                pixelsPerUnit = std::max(pixelsPerUnit, ppu);
            }
            const f32 threshold = std::max(settings.lodErrorPixels, 0.0f);
            // Hysteresis: a coarser LOD than the current one must fit 0.75x the threshold, so an instance sitting on
            // a boundary does not flip every frame as the camera jitters.
            const u32 current = s.lodValid ? s.lod : 0u;
            for (u32 l = lodCount - 1; l > 0; --l)
            {
                const f32 errPx = mesh.GetLod(l).Error * maxScale * pixelsPerUnit;
                const f32 limit = (l > current) ? threshold * 0.75f : threshold;
                if (errPx <= limit) { lod = l; break; }
            }
        }
        return lod;
    }
}
