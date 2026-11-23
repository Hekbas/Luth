#include "luthpch.h"
#include "luth/core/RenderSnapshot.h"

#include "luth/core/diagnostics/Profiler.h"
#include "luth/memory/LinearAllocator.h"
#include "luth/renderer/RenderPipeline.h"
#include "luth/renderer/Renderer.h"
#include "luth/renderer/material/Material.h"
#include "luth/renderer/material/MaterialSystem.h"
#include "luth/renderer/resources/BoneMatrixBuffer.h"
#include "luth/renderer/resources/Model.h"
#include "luth/resources/AssetManager.h"
#include "luth/scene/Components.h"
#include "luth/scene/Scene.h"
#include "luth/scene/systems/RenderingSystem.h"
#include "luth/scene/systems/SystemRegistry.h"

#include <cstring>
#include <new>

namespace Luth
{
    void CaptureSnapshot(Scene& scene, Memory::LinearAllocator& mem, RenderSnapshot& out)
    {
        LH_PROFILE_FUNCTION();

        out.Clear();
        out.environment       = scene.GetEnvironment();
        out.sceneEpoch        = scene.GetContentEpoch();
        out.historyResetEpoch = scene.GetHistoryResetEpoch();

        auto& registry = scene.Registry();
        auto* renderingSystem = SystemRegistry::GetSystem<RenderingSystem>();
        // Written by App::SyncSkyEnvironment on the main thread before stages dispatch; stable here.
        if (renderingSystem) out.skySun = renderingSystem->GetPipeline().GetSkySun();

        // ---- Mesh draws ----
        // One row per (WorldTransform + MeshRenderer) entity with a valid model + mesh index. boneOffset is
        // pre-resolved here from the entity's Animation or its parent's, so the render stage never walks the
        // registry to find one (lookup used to be duplicated in DrawListBuilder + GPUObjectBuffers).
        {
            auto view = registry.view<Component::WorldTransform, Component::MeshRenderer>();
            const size_t maxMeshes = view.size_hint();
            auto* meshRows = maxMeshes > 0
                ? static_cast<MeshDrawSnapshot*>(
                      mem.Allocate(maxMeshes * sizeof(MeshDrawSnapshot), alignof(MeshDrawSnapshot)))
                : nullptr;
            size_t count = 0;

            for (auto [entity, wt, mr] : view.each())
            {
                if (!wt.ActiveInHierarchy) continue;
                if (!mr.ModelUUID.IsValid()) continue;
                auto model = AssetManager::GetAsset<Model>(mr.ModelUUID);
                if (!model) continue;
                const auto& meshesData = model->GetMeshesData();
                if (mr.MeshIndex >= (u32)meshesData.size()) continue;

                MeshDrawSnapshot* dst = new (meshRows + count) MeshDrawSnapshot();
                dst->worldMatrix  = wt.Matrix;
                dst->modelUUID    = mr.ModelUUID;
                dst->materialUUID = mr.MaterialUUID;
                // Registered here, on the game stage that owns the slot map, so the row carries its slot.
                if (renderingSystem && mr.MaterialUUID.IsValid())
                    if (auto material = AssetManager::GetAsset<Material>(mr.MaterialUUID))
                    {
                        dst->materialSlot = renderingSystem->GetPipeline().EnsureMaterialRegistered(material);
                        if (material->GetGraphVariant() != 0)
                            dst->graphShaderUUID = material->GetGraphShaderUUID();
                    }
                dst->meshIndex    = mr.MeshIndex;
                dst->modelGeneration = model->Generation();
                dst->isSkinned    = meshesData[mr.MeshIndex].IsSkinned;
                dst->isDeformable = meshesData[mr.MeshIndex].IsDeformable;
                dst->entity       = static_cast<u32>(entity);
                if (scene.HasTeleports()) dst->teleportEpoch = scene.GetTeleportEpoch(entity);

                // Per-entity wind response. Captured unconditionally; the deform dispatch's
                // !isDeformable filter makes Wind on a non-deformable mesh a silent no-op. Defaults
                // already encode "no component," so absence needs no else branch.
                if (auto* w = registry.try_get<Component::Wind>(entity))
                {
                    dst->windRespond         = w->enabled;
                    dst->windStrengthMul     = w->strengthMultiplier;
                    dst->windPhaseOffset     = w->phaseOffset;
                    dst->windGustMul         = w->gustMultiplier;
                    dst->windDetailMul       = w->detailMultiplier;
                    dst->windDirOverride     = w->useDirectionOverride;
                    dst->windOverrideDir     = w->directionOverride;
                    dst->windOverrideIsWorld = w->overrideIsWorldSpace;
                }

                // Animation lives on this entity OR its direct parent. Without the parent
                // fallback, child meshes read boneOffset=0 and render a frozen pose.
                if (dst->isSkinned)
                {
                    entt::entity animEntity = entt::null;
                    if (registry.all_of<Component::Animation>(entity))
                        animEntity = entity;
                    else if (registry.all_of<Component::Parent>(entity))
                    {
                        auto parentEnt = static_cast<entt::entity>(
                            registry.get<Component::Parent>(entity).Value);
                        if (registry.valid(parentEnt) && registry.all_of<Component::Animation>(parentEnt))
                            animEntity = parentEnt;
                    }
                    if (animEntity != entt::null)
                    {
                        const auto& anim = registry.get<Component::Animation>(animEntity);
                        if (anim.BufferAllocated)
                            dst->boneOffset = anim.BoneBufferOffset;
                        if (anim.AnimatedLocalAABB.IsValid())
                            dst->cullSphere = Vec4(anim.AnimatedLocalAABB.Center(),
                                                   Math::Length(anim.AnimatedLocalAABB.Extents()));
                    }
                }

                ++count;
            }

            out.meshes = std::span<const MeshDrawSnapshot>(meshRows, count);
        }

        // ---- Directional light (first-wins) ----
        // The sun exists exactly once: an authored DirectionalLight, or else the sun extracted from the sky
        // (which the sky maps no longer contain either way). see SkyExtraction.h
        auto fillSun = [&](const Vec3& direction, const Vec3& color, f32 intensity, const Component::DirectionalLight& dl) {
            out.directionalLight.present                 = true;
            out.directionalLight.direction              = direction;
            out.directionalLight.color                  = color;
            out.directionalLight.intensity              = intensity;
            out.directionalLight.castShadows            = dl.CastShadows;
            out.directionalLight.rtOriginEpsilon        = dl.RtOriginEpsilon;
            out.directionalLight.rtNormalEpsilon        = dl.RtNormalEpsilon;
            out.directionalLight.volumetricScattering   = std::max(dl.VolumetricScattering, 0.0f);
        };
        {
            auto view = registry.view<Component::WorldTransform, Component::DirectionalLight>();
            for (auto [entity, wt, dl] : view.each())
            {
                if (!wt.ActiveInHierarchy) continue;
                ++out.directionalLight.count;
                if (out.directionalLight.present) continue;   // count them all, still render the first
                fillSun(Math::Normalize(-Vec3(wt.Matrix[2])), dl.Color, dl.Intensity, dl);
            }
            if (!out.directionalLight.present && out.skySun.found)
            {
                // Sky frame -> world: lookups rotate world directions by +yaw (globals.slang SkyDir), so the
                // sun sits at the inverse rotation. Illuminance is per unit sky intensity.
                const f32 yaw = Math::Radians(out.environment.sky.rotationDeg);
                const f32 c = std::cos(yaw), sn = std::sin(yaw);
                const Vec3 d = out.skySun.direction;
                const Vec3 toSun(c * d.x - sn * d.z, d.y, sn * d.x + c * d.z);
                const Vec3 e = out.skySun.illuminance * out.environment.sky.intensity;
                const f32  lum = 0.2126f * e.x + 0.7152f * e.y + 0.0722f * e.z;
                if (lum > 0.0f)
                    fillSun(-Math::Normalize(toSun), e / lum, lum, Component::DirectionalLight{});
            }
        }

        // ---- Point lights (unbounded; Forward+ clustered lighting iterates per-cluster) ----
        {
            auto view = registry.view<Component::WorldTransform, Component::PointLight>();
            const size_t maxCount = view.size_hint();
            auto* lightRows = maxCount > 0
                ? static_cast<PointLightSnapshot*>(
                      mem.Allocate(maxCount * sizeof(PointLightSnapshot), alignof(PointLightSnapshot)))
                : nullptr;
            size_t count = 0;

            for (auto [entity, wt, pl] : view.each())
            {
                if (!wt.ActiveInHierarchy) continue;
                PointLightSnapshot* dst = new (lightRows + count) PointLightSnapshot();
                dst->position  = Vec3(wt.Matrix[3]);
                dst->color     = pl.Color;
                dst->intensity = pl.Intensity;
                dst->range     = pl.Range;
                dst->radius    = pl.Radius;
                dst->castShadows = pl.CastShadows;
                dst->volumetricScattering = std::max(pl.VolumetricScattering, 0.0f);
                dst->entity    = static_cast<u32>(entity);
                ++count;
            }

            out.pointLights = std::span<const PointLightSnapshot>(lightRows, count);
        }

        // ---- Spot lights (unbounded; clustered alongside points) ----
        {
            auto view = registry.view<Component::WorldTransform, Component::SpotLight>();
            const size_t maxCount = view.size_hint();
            auto* lightRows = maxCount > 0
                ? static_cast<SpotLightSnapshot*>(
                      mem.Allocate(maxCount * sizeof(SpotLightSnapshot), alignof(SpotLightSnapshot)))
                : nullptr;
            size_t count = 0;

            for (auto [entity, wt, sl] : view.each())
            {
                if (!wt.ActiveInHierarchy) continue;
                SpotLightSnapshot* dst = new (lightRows + count) SpotLightSnapshot();
                dst->position           = Vec3(wt.Matrix[3]);
                dst->direction          = Math::Normalize(-Vec3(wt.Matrix[2]));   // -Z axis, like the sun
                dst->color              = sl.Color;
                dst->intensity          = sl.Intensity;
                dst->range              = sl.Range;
                dst->innerConeAngleDeg  = sl.InnerConeAngleDeg;
                dst->outerConeAngleDeg  = sl.OuterConeAngleDeg;
                dst->radius             = sl.Radius;
                dst->castShadows        = sl.CastShadows;
                dst->volumetricScattering = std::max(sl.VolumetricScattering, 0.0f);
                dst->entity             = static_cast<u32>(entity);
                ++count;
            }

            out.spotLights = std::span<const SpotLightSnapshot>(lightRows, count);
        }

        // ---- Area lights (rect, disk; clustered alongside points) ----
        {
            auto view = registry.view<Component::WorldTransform, Component::AreaLight>();
            const size_t maxCount = view.size_hint();
            auto* lightRows = maxCount > 0
                ? static_cast<AreaLightSnapshot*>(
                      mem.Allocate(maxCount * sizeof(AreaLightSnapshot), alignof(AreaLightSnapshot)))
                : nullptr;
            size_t count = 0;

            for (auto [entity, wt, al] : view.each())
            {
                if (!wt.ActiveInHierarchy) continue;
                const bool disk = al.shape == Component::AreaLight::Shape::Disk;
                AreaLightSnapshot* dst = new (lightRows + count) AreaLightSnapshot();
                dst->position   = Vec3(wt.Matrix[3]);
                dst->normal     = Math::Normalize(-Vec3(wt.Matrix[2]));
                dst->tangent    = Math::Normalize(Vec3(wt.Matrix[0]));
                dst->color      = al.Color;
                dst->intensity  = al.Intensity;
                dst->halfWidth  = std::max(disk ? al.Radius : 0.5f * al.Width, 1.0e-4f);
                dst->halfHeight = std::max(disk ? al.Radius : 0.5f * al.Height, 1.0e-4f);
                dst->shape      = static_cast<u32>(al.shape);
                dst->range      = al.Range;
                dst->castShadows = al.CastShadows;
                dst->volumetricScattering = std::max(al.VolumetricScattering, 0.0f);
                dst->entity     = static_cast<u32>(entity);
                ++count;
            }

            out.areaLights = std::span<const AreaLightSnapshot>(lightRows, count);
        }

        // ---- Fog volumes ----
        // Bake the entity world matrix with the fog's local-offset/rotation so the injection
        // shader inverts a single transform per volume. extentsOrRadius is the active union
        // member packed as Vec3 (halfExtents for Box, radius in .x for Sphere).
        {
            auto view = registry.view<Component::WorldTransform, Component::FogVolume>();
            const size_t maxCount = view.size_hint();
            auto* rows = maxCount > 0
                ? static_cast<FogVolumeSnapshot*>(
                      mem.Allocate(maxCount * sizeof(FogVolumeSnapshot), alignof(FogVolumeSnapshot)))
                : nullptr;
            size_t count = 0;

            for (auto [entity, wt, fv] : view.each())
            {
                if (!wt.ActiveInHierarchy) continue;
                const Mat4 fogLocal =
                    Math::Translate(Mat4(1.0f), fv.localOffset) * Math::ToMat4(fv.localRotation);

                FogVolumeSnapshot* dst = new (rows + count) FogVolumeSnapshot();
                dst->worldMatrix     = wt.Matrix * fogLocal;
                dst->type            = static_cast<u32>(fv.type);
                dst->extentsOrRadius = (fv.type == Component::FogVolume::Type::Box)
                                       ? fv.halfExtents
                                       : Vec3(fv.radius, 0.0f, 0.0f);
                dst->color           = fv.color;
                dst->density         = fv.density;
                dst->falloffStart    = fv.falloffStart;
                dst->falloffEnd      = fv.falloffEnd;
                dst->affectsAmbient  = fv.affectsAmbient;
                ++count;
            }

            out.fogVolumes = std::span<const FogVolumeSnapshot>(rows, count);
        }

        // ---- Frame Debugger entity tags ----
        // Indexed by entt::to_entity(handle) (dense index, version stripped). Strings are copied into
        // LogicMemory so the snapshot stays valid across game-stage mutations once stages run concurrently.
        {
            auto view = registry.view<Component::Tag>();
            u32 maxIdx = 0;
            bool any = false;
            for (auto e : view)
            {
                u32 idx = entt::to_entity(e);
                if (idx > maxIdx) maxIdx = idx;
                any = true;
            }

            if (any)
            {
                const size_t arrSize = static_cast<size_t>(maxIdx) + 1;
                auto** arr = static_cast<const char**>(
                    mem.Allocate(arrSize * sizeof(const char*), alignof(const char*)));
                std::memset(arr, 0, arrSize * sizeof(const char*));

                for (auto [e, tag] : view.each())
                {
                    const std::string& str = tag.Value;
                    char* copy = static_cast<char*>(mem.Allocate(str.size() + 1, alignof(char)));
                    std::memcpy(copy, str.c_str(), str.size() + 1);
                    arr[entt::to_entity(e)] = copy;
                }

                out.tagsByEntity = std::span<const char* const>(arr, arrSize);
            }
        }

        // ---- Material registration + dirty flush (game stage) ----
        // Walk the registry a second time so even entities skipped by the mesh capture (no model
        // loaded yet) still hold their material refs alive. MaterialSystem::Update flushes any
        // dirty material UBO writes; running it on the game stage keeps m_Lock stage-isolated.
        if (auto* rs = SystemRegistry::GetSystem<RenderingSystem>())
        {
            RenderPipeline& pipeline = rs->GetPipeline();
            auto matView = registry.view<Component::WorldTransform, Component::MeshRenderer>();
            for (auto [entity, wt, mr] : matView.each())
            {
                if (mr.ModelUUID.IsValid())
                {
                    if (auto model = AssetManager::GetAsset<Model>(mr.ModelUUID))
                        scene.HoldAsset(mr.ModelUUID, model);
                }
                if (!mr.MaterialUUID.IsValid()) continue;
                if (auto material = AssetManager::GetAsset<Material>(mr.MaterialUUID))
                {
                    scene.HoldAsset(mr.MaterialUUID, material);
                    pipeline.EnsureMaterialRegistered(material);
                }
            }
            MaterialSystem::Update(VK_NULL_HANDLE);
            BoneMatrixBuffer::Update();
        }
    }

    std::shared_ptr<Model> ResolveRowModel(const MeshDrawSnapshot& row)
    {
        auto model = AssetManager::GetAsset<Model>(row.modelUUID);
        if (!model || model->Generation() != row.modelGeneration) return nullptr;
        return model;
    }
}
