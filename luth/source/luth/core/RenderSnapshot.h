#pragma once

// Frame-coherent snapshot of game-stage state, consumed by the render stage. Captured at the end
// of the game stage (after Transform / Animation / Material updates) and before
// FrameContext::GameReady signals. Frame N's snapshot is read by frame N+1's render stage, then
// released two frames later when the FrameContext ring slot resets.
//
// Lives in core/ alongside FrameData so renderer modules depend on core, not the reverse.
// Implementation in luth/core/RenderSnapshot.cpp.

#include "luth/core/types/LuthMath.h"
#include "luth/core/types/LuthTypes.h"
#include "luth/core/UUID.h"
#include "luth/renderer/lighting/LightTypes.h"
#include "luth/scene/SceneEnvironment.h"
#include "luth/renderer/lighting/SkyExtraction.h"

#include <memory>
#include <span>

namespace Luth
{
    namespace Memory { class LinearAllocator; }
    class Scene;
    class Model;

    // ---- Per-draw snapshot ----
    // One row per (WorldTransform + MeshRenderer) entity. Animation parent chain is pre-resolved
    // here so the render stage never walks the registry to find a bone offset.

    struct MeshDrawSnapshot
    {
        Mat4 worldMatrix{ 1.0f };
        UUID modelUUID = UUID::Invalid();
        UUID materialUUID = UUID::Invalid();
        // Material-SSBO slot, resolved on the game stage that owns the slot map. invariant: the render
        // stage reads slots only from here; it runs concurrently with the next game stage's registrations.
        u32  materialSlot = 0;
        // Graph fragment shader, captured with the slot. Invalid = stock. A graph compile lands between
        // stages, so reading it live at render time could switch raster to the graph shader in a frame
        // whose material upload still carried no graph params and stock RT flags.
        UUID graphShaderUUID = UUID::Invalid();   // UUID() is random, which would key a new pipeline per row
        // Culling sphere in mesh space (xyz centre, w radius) for a skinned row, from the animation's posed
        // bounds. w == 0: no animated bounds, the renderer uses the bind-pose box.
        Vec4 cullSphere  = Vec4(0.0f);
        u32  meshIndex   = 0;
        u32  modelGeneration = 0;    // the model's Asset::Generation at capture; see ResolveRowModel
        u32  boneOffset  = 0;        // Pre-resolved from Animation / Parent chain
        bool isSkinned   = false;
        bool isDeformable = false;   // static wind-deformable (reads the deformed buffer like skinned)
        u32  entity      = 0;        // entt::entity underlying value; cast at the use site
        u64  teleportEpoch = 0;      // Scene::GetTeleportEpoch: a change means no motion from the previous pose

        // Per-entity wind response (Component::Wind). Defaults == "no component" -> full global response.
        bool windRespond        = true;
        f32  windStrengthMul    = 1.0f;
        f32  windPhaseOffset    = 0.0f;
        f32  windGustMul        = 1.0f;
        f32  windDetailMul      = 1.0f;
        bool windDirOverride    = false;
        Vec3 windOverrideDir    = Vec3(1.0f, 0.0f, 0.0f);
        bool windOverrideIsWorld = true;
    };

    // ---- Lighting snapshots ----

    struct DirectionalLightSnapshot
    {
        bool present = false;
        // Total DirectionalLight components in the scene. Selection is first-wins in ENTT POOL order,
        // which is not hierarchy order, so with more than one the light the user sees at the top of the
        // Hierarchy is very likely NOT the one being rendered. Editing it then appears to do nothing.
        // Surfaced so the editor can say so instead of leaving it to be discovered by measurement.
        u32  count = 0;
        Vec3 direction{ 0.0f, -1.0f, 0.0f };
        Vec3 color{ 1.0f };
        f32  intensity = 1.0f;
        bool castShadows = false;

        // RT shadow-ray origin offsets.
        f32           rtOriginEpsilon = 0.001f;
        f32           rtNormalEpsilon = 0.05f;
        f32           volumetricScattering = 1.0f;
    };

    struct PointLightSnapshot
    {
        Vec3 position{ 0.0f };
        Vec3 color{ 1.0f };
        f32  intensity = 1.0f;
        f32  range = 10.0f;
        f32  radius = 0.0f;
        u32  entity = 0;          // light identity for stable GPU slots (LightGatherer)
        bool castShadows = true;
        f32  volumetricScattering = 1.0f;
    };

    struct SpotLightSnapshot
    {
        Vec3 position{ 0.0f };
        Vec3 direction{ 0.0f, -1.0f, 0.0f };   // entity -Z axis
        Vec3 color{ 1.0f };
        f32  intensity = 1.0f;
        f32  range = 10.0f;
        f32  innerConeAngleDeg = 25.0f;        // half-angles; gatherer converts to cosines
        f32  outerConeAngleDeg = 45.0f;
        f32  radius = 0.0f;
        u32  entity = 0;                       // light identity for stable GPU slots (LightGatherer)
        bool castShadows = true;
        f32  volumetricScattering = 1.0f;
    };

    struct AreaLightSnapshot
    {
        Vec3 position{ 0.0f };
        Vec3 normal{ 0.0f, -1.0f, 0.0f };      // emitting side: entity -Z axis
        Vec3 tangent{ 1.0f, 0.0f, 0.0f };      // entity X axis
        Vec3 color{ 1.0f };
        f32  intensity = 1.0f;                 // luminance, nits
        f32  halfWidth = 0.5f, halfHeight = 0.5f;   // disk: both = radius
        u32  shape = 0;                        // AreaLight::Shape
        f32  range = 10.0f;
        u32  entity = 0;
        bool castShadows = true;
        f32  volumetricScattering = 1.0f;
    };

    // ---- Volumetric fog snapshots ----
    // worldMatrix bakes the entity's WorldTransform * fog local-offset/rotation so the injection
    // shader gets a single volume-to-world transform per row. extentsOrRadius carries Box
    // halfExtents (xyz) or Sphere radius (x, others ignored) per `type`.

    struct FogVolumeSnapshot
    {
        Mat4 worldMatrix{ 1.0f };
        u32  type = 0;                  // 0 = Box, 1 = Sphere; matches FogVolume::Type
        Vec3 extentsOrRadius{ 1.0f };
        Vec3 color{ 1.0f };
        f32  density = 0.1f;
        f32  falloffStart = 0.0f;
        f32  falloffEnd = 1.0f;
        bool affectsAmbient = true;
    };

    // ---- RenderSnapshot ----
    // POD aggregate. Spans point into a per-frame LinearAllocator (FrameContext::LogicMemory),
    // which resets two iterations later; backing memory survives long enough for one render pass.

    struct RenderSnapshot
    {
        std::span<const MeshDrawSnapshot>   meshes;
        std::span<const PointLightSnapshot> pointLights;
        std::span<const SpotLightSnapshot>  spotLights;
        std::span<const AreaLightSnapshot>  areaLights;
        std::span<const FogVolumeSnapshot>  fogVolumes;
        DirectionalLightSnapshot            directionalLight;
        SceneEnvironment                    environment;
        u64                                 sceneEpoch = 0;          // Scene::GetContentEpoch at capture
        u64                                 historyResetEpoch = 0;   // Scene::GetHistoryResetEpoch at capture
        ExtractedSun                        skySun;   // the baked sky's sun; used when no DirectionalLight exists
        std::span<const char* const>        tagsByEntity;   // debug-only; empty when frame-debugger not capturing

        void Clear()
        {
            meshes = {};
            pointLights = {};
            spotLights = {};
            areaLights = {};
            fogVolumes = {};
            directionalLight = {};
            environment = {};
            skySun = {};
            tagsByEntity = {};
        }
    };

    // ---- Capture API ----
    // Walks the registry once, allocates the spans from `mem`, fills `out`.

    void CaptureSnapshot(Scene& scene, Memory::LinearAllocator& mem, RenderSnapshot& out);

    // The model a mesh row was captured against, or null when a reload replaced it since: the render stage runs a
    // frame behind the game stage, so for one render after a model reload its rows name the previous topology, and
    // their mesh index may name another mesh (or none) in the new one. Every render-side model lookup for a row
    // goes through here, so that render skips the reloaded model's rows instead of drawing a wrong mesh.
    std::shared_ptr<Model> ResolveRowModel(const MeshDrawSnapshot& row);
}
