// Volumetric fog inject. Per froxel, at a zero-mean jittered point (ubo.fogFrame): the medium (the scene's height
// medium + FogVolume rows + optional noise) and its single-scattered light, all visibility from ray queries:
//   sun   - one ray, closed-form sun transmittance through the medium, HG phase;
//   local - one light chosen by RIS over the froxel cluster's lights (enumerated) plus one alias-table triangle draw
//           (disjoint domains), one ray, divided by its selection probability;
//   sky   - one ray along an HG-sampled direction, sky radiance on a miss (phase / pdf = 1).
// Writes (S, sigma_t) with S = sigma_s * J: both are linear in the medium, so the resolve's averages (over jitter,
// time and the trilinear history fetch) stay exact where a froxel straddles a medium boundary. CONTRACT (Hillaire
// 2015): integrate adds T * S * (1 - exp(-sigma_t dt)) / sigma_t.
// see arch/rendering-pipeline.md
import globals;
import restir_common;        // the light model (lights.slang) + PCG / Luminance / DrawLightCandidate
import material;             // GtGeomEntry
import material_bindings_rt; // RtAlphaConfirm (Set 3 material, Set 4 bindless)
import visibility;           // TLAS (Set 0 b6) + the shared shadow-ray entry
import media;
import sky;
import froxel;

[[vk::binding(0, 1)]] Sampler3D volNoise3D;
[[vk::binding(1, 1)]] [[vk::image_format("rgba16f")]] RWTexture3D<float4> volInScatter;
[[vk::binding(2, 1)]] ByteAddressBuffer       g_Lights;
[[vk::binding(3, 1)]] StructuredBuffer<uint2> g_ClusterGrid;
[[vk::binding(4, 1)]] StructuredBuffer<uint>  g_LightIndex;
// FogVolumeBuffer = header { uint count; uint3 _pad } (16 B) then FogVolumeRow[] (112 B std430 each) at offset 16.
[[vk::binding(5, 1)]] ByteAddressBuffer       g_Fog;
[[vk::binding(6, 1)]] Sampler2D               u_SceneDepth;    // the view's opaque depth (prepass)

struct PC
{
    float4x4     invView;
    uint         volDimX, volDimY, volDimZ, _pad;
    GtGeomEntry* geomTable;
};
[[vk::push_constant]] PC pc;

// Forward+ cluster grid (pbr_lighting.slang / light_assign.slang): 16 x 9 screen tiles, 48 log slices over the camera
// planes.
static const uint k_ClusterTilesX  = 16u;
static const uint k_ClusterTilesY  =  9u;
static const uint k_ClusterSlicesZ = 48u;

uint ClusterIndex(float2 uv, float viewZ)
{
    const float sliceF = log(max(viewZ, ubo.nearZ) / ubo.nearZ) / log(ubo.farZ / ubo.nearZ) * float(k_ClusterSlicesZ);
    const uint  slice  = uint(clamp(floor(sliceF), 0.0, float(k_ClusterSlicesZ - 1u)));
    const uint2 tile   = min(uint2(saturate(uv) * float2(k_ClusterTilesX, k_ClusterTilesY)),
                             uint2(k_ClusterTilesX - 1u, k_ClusterTilesY - 1u));
    return slice * k_ClusterTilesX * k_ClusterTilesY + tile.y * k_ClusterTilesX + tile.x;
}

// FogVolume rows: additive extinction with their colour as scattering albedo.
void AddFogVolumes(float3 worldPos, inout float sigmaT, inout float3 sigmaS)
{
    const uint count = g_Fog.Load(0u);
    for (uint i = 0u; i < count; ++i)
    {
        const uint b = 16u + i * 112u;
        const float4x4 worldToVolume = transpose(float4x4(asfloat(g_Fog.Load4(b + 0u)), asfloat(g_Fog.Load4(b + 16u)),
                                                          asfloat(g_Fog.Load4(b + 32u)), asfloat(g_Fog.Load4(b + 48u))));
        const float3 extents = asfloat(g_Fog.Load3(b + 64u));
        const uint   type    = g_Fog.Load(b + 76u);
        const float3 vColor  = asfloat(g_Fog.Load3(b + 80u));
        const float  vDens   = asfloat(g_Fog.Load(b + 92u));
        const float  fStart  = asfloat(g_Fog.Load(b + 96u));
        const float  fEnd    = asfloat(g_Fog.Load(b + 100u));

        const float3 localPos = mul(worldToVolume, float4(worldPos, 1.0)).xyz;
        const float  d = (type == 0u) ? max(max(abs(localPos.x) / max(extents.x, 1e-4), abs(localPos.y) / max(extents.y, 1e-4)),
                                            abs(localPos.z) / max(extents.z, 1e-4))
                                      : length(localPos) / max(extents.x, 1e-4);
        if (d > 1.0) continue;
        const float fEndC   = max(fEnd, 1e-4);
        const float fStartC = clamp(fStart, 0.0, fEndC);
        const float dens    = vDens * clamp((fEndC - d) / max(fEndC - fStartC, 1e-4), 0.0, 1.0);
        sigmaT += dens;
        sigmaS += saturate(vColor) * dens;
    }
}

[shader("compute")]
[numthreads(8, 8, 4)]
void main(uint3 tid : SV_DispatchThreadID)
{
    const uint3 dim = uint3(pc.volDimX, pc.volDimY, pc.volDimZ);
    if (any(tid >= dim)) return;

    uint seed = PcgHash((tid.z * dim.y + tid.y) * dim.x + tid.x) ^ PcgHash(ubo.geomTable.z * 2654435761u + 0x9E3779B9u);

    // Jittered point inside the cell (slice 0 spans camera .. face 1; it samples [fogNear, face 1]).
    const float3 cell  = float3(tid) + 0.5 + ubo.fogFrame.xyz;
    const float2 uv    = cell.xy / float2(dim.xy);
    const float  viewZ = FroxelZFromSlice(cell.z, ubo.fogGrid);
    const float2 ndcXY = uv * 2.0 - 1.0;
    const float3 vsPos = float3(ndcXY.x * viewZ / ubo.projection[0][0], ndcXY.y * viewZ / ubo.projection[1][1], -viewZ);
    const float3 x     = mul(pc.invView, float4(vsPos, 1.0)).xyz;
    const float3 v     = normalize(x - ubo.cameraPos);

    // Medium.
    const Medium med = LoadMedium();
    float  sigmaT = MediumActive() ? MediumExtinction(med, x.y) : 0.0;
    float3 sigmaS = med.albedo * sigmaT;
    AddFogVolumes(x, sigmaT, sigmaS);
    const float noiseStrength = ubo.volNoiseParams.y;
    if (noiseStrength > 1e-4 && sigmaT > 0.0)
    {
        const float3 uvw = (x + ubo.volNoiseWind.xyz * ubo.time) * ubo.volNoiseParams.x;
        const float  n   = lerp(1.0 - noiseStrength, 1.0 + noiseStrength, volNoise3D.SampleLevel(uvw, 0.0).a);
        sigmaT *= n; sigmaS *= n;
    }
    // invariant: a sample hidden behind the surface at its own pixel is never seen there, and outside a sealed room
    // it would carry the light beyond the wall into every pixel of its froxel. It is marked (alpha = -1 - sigma_t, a
    // sentinel no fp16 flush can lose) and skipped by the temporal filter, so a froxel averages only the samples the
    // camera sees; no rays are spent on it.
    uint2 depthSize; u_SceneDepth.GetDimensions(depthSize.x, depthSize.y);
    const float depth = u_SceneDepth.Load(int3(int2(min(uv * float2(depthSize), float2(depthSize - 1u))), 0)).r;
    if (depth < 1.0 && viewZ > FroxelDepthToViewZ(depth, ubo.nearZ, ubo.farZ))
    {
        volInScatter[tid] = float4(0.0, 0.0, 0.0, -1.0 - sigmaT);
        return;
    }
    if (sigmaT < 1.0e-7) { volInScatter[tid] = float4(0.0); return; }

    RtAlphaConfirm alpha; alpha.geomTable = pc.geomTable;
    const float g = med.g;
    float3 J = float3(0.0);

    // Sun.
    const DirectionalLightData dl = LoadDirLight(g_Lights);
    if (dl.intensity > 0.0 && dl.volumetricScale > 0.0)
    {
        const float3 Ls = normalize(-dl.direction);
        const float3 Ts = (ubo.rtShadowParams.x < 0.5) ? float3(1.0) : TransmittanceFrom(alpha, x, Ls, 1.0e30);
        J += dl.color * dl.intensity * dl.volumetricScale * Ts * SunTransmittance(x) * PhaseHG(dot(Ls, v), g);
    }

    // Local lights: RIS with target = luminance of the unshadowed contribution. Cluster lights are enumerated
    // (weight = target); the triangle draw weighs target / source pdf. Estimate = f(y) * wSum / target(y).
    {
        float  wSum = 0.0;
        uint   selIndex = 0xFFFFFFFFu; uint selUv = 0u; float selTarget = 0.0;
        const uint2 lc = g_ClusterGrid[ClusterIndex(uv, viewZ)];
        for (uint j = 0u; j < lc.y; ++j)
        {
            const uint li = g_LightIndex[lc.x + j] & LIGHT_INDEX_MASK;
            LocalLightData l = LoadLocalLight(g_Lights, li);
            if (l.volumetricScale <= 0.0) continue;
            l.radius = 0.0;   // the selection weight uses the centre; the chosen light shades with an area sample
            const LightSample ls = EvalLocalLight(l, 0u, x);
            const float t = Luminance(ls.Li) * l.volumetricScale * PhaseHG(dot(ls.L, v), g);
            if (t <= 0.0) continue;
            wSum += t;
            if (RandFromSeed(seed) * wSum < t) { selIndex = li; selUv = 0u; selTarget = t; }
        }
        if (LightTriCount(g_Lights) > 0u && LightAliasCount(g_Lights) > 0u)
        {
            uint idx; uint uvp; float invSourcePdf;
            DrawLightCandidate(g_Lights, seed, idx, uvp, invSourcePdf);
            if ((idx & LIGHT_TYPE_TRI) != 0u && invSourcePdf > 0.0)
            {
                const LightSample ls = ReSampleLight(g_Lights, idx, uvp, x);
                const float t = Luminance(ls.Li) * PhaseHG(dot(ls.L, v), g);
                const float w = t * invSourcePdf;
                if (w > 0.0)
                {
                    wSum += w;
                    if (RandFromSeed(seed) * wSum < w) { selIndex = idx; selUv = uvp; selTarget = t; }
                }
            }
        }
        if (selIndex != 0xFFFFFFFFu && selTarget > 0.0)
        {
            const bool isTri = (selIndex & LIGHT_TYPE_TRI) != 0u;
            float scale = 1.0;
            uint  uvShade = selUv;
            if (!isTri)
            {
                // A sphere light shades with a fresh area sample; its selection weight used the centre point.
                const LocalLightData l = LoadLocalLight(g_Lights, selIndex);
                scale = l.volumetricScale;
                if (l.radius > 0.0) uvShade = PackUV(float2(RandFromSeed(seed), RandFromSeed(seed)));
            }
            const LightSample ls = ReSampleLight(g_Lights, selIndex, uvShade, x);
            const bool isArea = LightSampleIsArea(g_Lights, selIndex);
            const float3 Tl = LightCastsShadow(g_Lights, selIndex)
                            ? TransmittanceFrom(alpha, x, ls.L, ShadowTMaxFromHit(isArea, ls.dist)) : float3(1.0);
            J += ls.Li * Tl * SegmentTransmittance(x, x + ls.L * ls.dist) * scale * PhaseHG(dot(ls.L, v), g)
               * (wSum / selTarget);
        }
    }

    // Sky: phase-sampled direction, unattenuated by the medium (it stands in for multiple scattering; exact in the
    // albedo-1 furnace). Occluders return 0, so a sealed room stays dark.
    if (ubo.fogScatter.w > 0.0 && SkyReady())
    {
        const float3 Lsky = SamplePhaseHG(v, g, float2(RandFromSeed(seed), RandFromSeed(seed)));
        J += SkyRadiance(Lsky) * TransmittanceFrom(alpha, x, Lsky, 1.0e30) * ubo.fogScatter.w;
    }

    // Clamped below fp16 max: one overflowing froxel would otherwise stay in the history until a view reset.
    const float3 S = min(sigmaS * J * ubo.fogScatter.x, float3(60000.0));
    volInScatter[tid] = float4(all(S == S) ? S : float3(0.0), sigmaT);
}
