#pragma once

#include "luth/core/types/LuthMath.h"

#include <vector>


namespace Luth
{
    // ---- Light records: mirror lights.slang (MaterialLayoutGuard checks field offsets at boot) ----

    struct DirectionalLightData {
        Vec3 direction;   // 12
        float     intensity;   // 4
        Vec3 color;       // 12
        float     volumetricScale;   // 4  art scale on fog in-scatter (1 = physical)
    };  // 32 bytes

    enum class LocalLightType : u32 { None = 0, Point = 1, Spot = 2, Rect = 3, Disk = 4 };
    inline constexpr u32 k_LocalLightTypeMask    = 0x7u;
    inline constexpr u32 k_LocalLightCastShadows = 0x8u;

    // Every local light, one record; slots are stable per light (LightGatherer). Planar lights (rect, disk) reuse the
    // cone fields: direction = emitting normal, cosOuter = tangent oct snorm16x2 bits, cosInner = half extents f16x2
    // bits, radius = bounding radius (lights.slang LoadPlanarLight).
    struct LocalLightData {
        Vec3 position;   f32 range;      //  0
        Vec3 intensity;  u32 flags;      // 16  colour x luminous intensity (cd); flags = type | cast-shadow bit
        Vec3 direction;  f32 cosOuter;   // 32  spot beam axis (normalized)
        f32  cosInner;   f32 radius;     // 48  radius > 0 = sphere light
        u32  stableId;   f32 volumetricScale;   // 56  art scale on fog in-scatter (1 = physical)
    };  // 64 bytes

    // Emissive triangle light in WORLD space. Sampled uniformly by area: a barycentric uv maps to
    // x_L = v0 + b1*e1 + b2*e2 (sqrt-warp of uv); emitter normal = normalize(cross(e1,e2)), area =
    // 0.5*length(cross(e1,e2)). avgLe = emitted radiance (linear), the emissive map's
    // mean over this triangle's own UV footprint included. see arch/rendering-pipeline.md
    struct TriLightData {
        Vec3  v0;      //  0  world vertex 0
        float area;    // 12  world-space triangle area (CPU power weighting; shader derives from e1xe2)
        Vec3  e1;      // 16  world edge v1-v0
        float _pad0;   // 28
        Vec3  e2;      // 32  world edge v2-v0
        float _pad1;   // 44
        Vec3  avgLe;   // 48  mean emitted radiance of this triangle, linear
        float _pad2;   // 60
    };  // 64 bytes

    // Vose alias entry over [locals | triangles]; pmf is this entry's own light's power_i / totalPower.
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
        u32                            tableEpoch = 0;      // bumped whenever tris[] or alias[] changes content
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

    // Set 3 binding 0 layout: { LightBufferHeader; LocalLightData locals[]; }  one tagged-heap region per view per
    // frame. tris[] and alias[] live in their own region, rewritten only when tableEpoch moves: the header points at
    // them, and carries the view's pre-exposure for their radiance.
    struct LightBufferHeader {
        DirectionalLightData dirLight;      // 32 B
        u32                  localCount;    //  4 (offset 32) slots in locals[], None slots included
        u32                  triCount;      //  4 (offset 36) emissive triangle lights (0 = feature off)
        // Sum of alias power weights (see lights.slang LightTotalPower); 0 when no table exists.
        f32                  totalPower;    //  4 (offset 40)
        u32                  aliasCount;    //  4 (offset 44) localCount + triCount, or 0 with no table
        u64                  triAddress;    //  8 (offset 48) TriLightData*; avgLe NOT pre-exposed
        u64                  aliasAddress;  //  8 (offset 56) LightAliasEntry*
        f32                  preExposure;   //  4 (offset 64) multiplies avgLe on load
        f32                  _pad[3];
    };
    static_assert(sizeof(LightBufferHeader)    == 80, "LightBufferHeader std430 layout");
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

    // Per-frame sun shadow config from the first Component::DirectionalLight. Sun visibility is ray traced only;
    // the epsilons offset every RT shadow ray's origin (RT Gems ch. 6, Waechter and Binder 2019).
    struct DirectionalLightShadowParams
    {
        bool  castShadows     = true;
        float rtOriginEpsilon = 0.001f;   // world-space offset along the ray (avoids self-intersection at the origin)
        float rtNormalEpsilon = 0.05f;    // upper bound of the normal offset (TexelRayOffset, visibility.slang)
    };
}
