#pragma once

#include "luth/core/types/LuthMath.h"

#include <vector>


namespace Luth
{
    // Cascaded shadow maps for directional lights. Cascade count and per-cascade resolution
    // must stay in sync with the GLSL counterparts in pbr.frag and shadowDepth.* shaders.
    inline constexpr u32 k_ShadowCascadeCount = 4;
    inline constexpr u32 k_ShadowResolution   = 2048;

    // Sun shadowing path selector. RT is the default; CSM stays as opt-in compare mode.
    // Both paths consume identical inputs (sun direction, world-space
    // position, surface normal) and produce a per-fragment shadow factor in [0,1]; the dispatch
    // happens at the pbr.frag::ComputeShadow wrapper.
    enum class ShadowingMode : i32
    {
        RasterCSM = 0,
        RtShadows = 1,
    };

    // ---- Light records: mirror lights.slang (MaterialLayoutGuard checks field offsets at boot) ----

    struct DirectionalLightData {
        Vec3 direction;   // 12
        float     intensity;   // 4
        Vec3 color;       // 12
        float     _pad;        // 4
    };  // 32 bytes

    enum class LocalLightType : u32 { None = 0, Point = 1, Spot = 2 };
    inline constexpr u32 k_LocalLightTypeMask    = 0x3u;
    inline constexpr u32 k_LocalLightCastShadows = 0x4u;

    // Every point and spot light, one record. Slots are stable per light entity (LightGatherer): a reservoir's
    // index keeps naming the same light across frames, and a removed light leaves a None slot (zero power).
    struct LocalLightData {
        Vec3 position;   f32 range;      //  0
        Vec3 intensity;  u32 flags;      // 16  colour x luminous intensity (cd); flags = type | cast-shadow bit
        Vec3 direction;  f32 cosOuter;   // 32  spot beam axis (normalized)
        f32  cosInner;   f32 radius;     // 48  radius > 0 = sphere light
        u32  stableId;   f32 _pad;       // 56
    };  // 64 bytes

    // Emissive triangle light in WORLD space. Sampled uniformly by area: a barycentric uv maps to
    // x_L = v0 + b1*e1 + b2*e2 (sqrt-warp of uv); emitter normal = normalize(cross(e1,e2)), area =
    // 0.5*length(cross(e1,e2)). avgLe = average emitted radiance (linear); textured emitters fold to
    // the material factor in v1. see arch/rendering-pipeline.md
    struct TriLightData {
        Vec3  v0;      //  0  world vertex 0
        float area;    // 12  world-space triangle area (CPU power weighting; shader derives from e1xe2)
        Vec3  e1;      // 16  world edge v1-v0
        float _pad0;   // 28
        Vec3  e2;      // 32  world edge v2-v0
        float _pad1;   // 44
        Vec3  avgLe;   // 48  average emitted radiance, linear
        float _pad2;   // 60
    };  // 64 bytes

    // Power-weighted alias-table entry over the UNIFIED [locals | triangles] light list (Vose).
    // Sample: pick i uniformly in [0,N); draw u in [0,1); take i when u < prob else `alias`. pmf is the
    // selection probability of THIS entry's own light (power_i / totalPower) -> invSourcePdf = 1/pmf.
    struct LightAliasEntry {
        float prob;    //  0  Vose keep-probability
        u32   alias;   //  4  fallback unified light index
        float pmf;     //  8  selection pmf of this light (power_i / total)
        float _pad;    // 12
    };  // 16 bytes

    // CPU-side aggregate produced by LightGatherer + EmissiveLightGatherer each frame. Held on
    // LightingSystem; the light vectors reuse capacity across frames so steady-state allocations stay flat.
    struct GatheredLights {
        DirectionalLightData           dirLight{};
        std::vector<LocalLightData>    locals;  // stable slots; None entries are freed (or quarantined) slots
        std::vector<TriLightData>      tris;    // emissive triangle lights (world-space); empty when off
        std::vector<LightAliasEntry>   alias;   // power table over [locals | tris]; empty when no light has power
        f32                            totalPower = 0.0f;   // sum of the alias weights; see LightBufferHeader
        u32                            triEpoch = 0;        // bumped whenever tris[] is rebuilt (indices move)
        // Entities that contributed at least one triangle, sorted. The TLAS emitter bit follows this list,
        // not the material predicate: an instance whose triangles were all culled must keep its on-hit
        // emission in GI, or its energy reaches neither path.
        std::vector<u32>               emitterEntities;
    };

    // ---- Forward+ clustered lighting ----
    // invariant: cluster tile + slice counts must match the GLSL constants in cluster_build.slang,
    // light_assign.slang, and pbr.frag's ComputeClusterID. SSBO bindings on Set 3 b0-b2 (see arch/rendering-pipeline.md).

    inline constexpr u32 k_ClusterTilesX        = 16;
    inline constexpr u32 k_ClusterTilesY        =  9;
    // 48 slices sized so each cluster spans ~2.7 atlas slices (128 atlas slices total); keeps
    // fog Z-banding below the visible threshold.
    inline constexpr u32 k_ClusterSlicesZ       = 48;
    inline constexpr u32 k_ClusterCount         = k_ClusterTilesX * k_ClusterTilesY * k_ClusterSlicesZ;  // 6912
    inline constexpr u32 k_MaxLightsPerCluster  = 128;

    // Set 3 binding 0 layout: { LightBufferHeader; LocalLightData locals[]; TriLightData tris[];
    //                           LightAliasEntry alias[aliasCount]; }  one tagged-heap region per view per frame.
    struct LightBufferHeader {
        DirectionalLightData dirLight;      // 32 B
        u32                  localCount;    //  4 (offset 32) slots in locals[], None slots included
        u32                  triCount;      //  4 (offset 36) emissive triangle lights (0 = feature off)
        // Sum of the alias table's power weights. power_i = 2*pi*area_i*Lum(Le_i) for a triangle and
        // pmf_i = power_i/total, so its area pdf is 2*pi*Lum(Le)/total: the path tracer prices an emitter its
        // BSDF ray hit without a hit->light-index lookup. 0 when no alias table exists.
        f32                  totalPower;    //  4 (offset 40)
        u32                  aliasCount;    //  4 (offset 44) localCount + triCount, or 0 with no table
    };
    static_assert(sizeof(LightBufferHeader)    == 48, "LightBufferHeader std430 layout");
    static_assert(sizeof(DirectionalLightData) == 32, "DirectionalLightData std430 layout");
    static_assert(sizeof(LocalLightData)       == 64, "LocalLightData std430 layout");
    static_assert(sizeof(TriLightData)         == 64, "TriLightData std430 layout");
    static_assert(sizeof(LightAliasEntry)      == 16, "LightAliasEntry std430 layout");

    // Set 3 binding 1 element. uvec2 (offset, count) into the LightIndexSSBO range for one cluster.
    struct GPUCluster {
        u32 offset;
        u32 count;
    };
    static_assert(sizeof(GPUCluster) == 8, "GPUCluster std430 layout");

    // Per-frame directional-light shadow config, snapshot from the first Component::DirectionalLight
    // each frame. Sticky: last-known values remain when no directional light is present.
    struct DirectionalLightShadowParams
    {
        Vec4 shadowBias            = Vec4(0.005f, 0.008f, 0.012f, 0.02f);
        Vec4 shadowNormalBias      = Vec4(1.0f);
        float     splitLambda           = 0.5f;
        float     shadowDistance        = 200.0f;
        float     cascadeBlendWidth     = 0.2f;
        bool      castShadows           = true;
        bool      stabilizeCascades     = true;
        bool      debugVisualizeCascades = false;

        // RT-shadows path (consumed when mode == RtShadows). RT epsilons are world-space, semantically
        // distinct from CSM's shadowBias/shadowNormalBias (which are NDC depth biases). See Wächter &
        // Binder 2019 "A Fast and Robust Method for Avoiding Self-Intersection" (RT Gems Ch. 6).
        ShadowingMode mode             = ShadowingMode::RtShadows;
        float         rtOriginEpsilon  = 0.001f;   // World-space offset along sun direction (avoids self-int at origin)
        float         rtNormalEpsilon  = 0.05f;    // Normal-offset multiplier scaled by (1-NdotL) for grazing-angle correctness
    };

    // CSM output produced each frame. PBR shader needs view-Z splits + world-space
    // texel size (for normal-bias scaling) alongside the light-space matrices.
    struct CascadeData
    {
        Mat4 lightSpaceMatrix[k_ShadowCascadeCount] = {
            Mat4(1.0f), Mat4(1.0f), Mat4(1.0f), Mat4(1.0f)
        };
        Vec4 splitsViewZ = Vec4(0.0f);  // Per-cascade far view-Z (absolute)
        Vec4 texelSize   = Vec4(1.0f);  // World-space size of one shadow texel per cascade
    };
}
