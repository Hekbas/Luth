// Radiance cache update (SHaRC-style): one camera path per tile of pixels. Each surface vertex the path records gets
// an irradiance estimate on its face: direct irradiance (one light sample, sun, environment sample) plus pi x the
// radiance its cosine-sampled continuation brings back, where a deeper vertex returns its unsampled emission plus its
// fully rough albedo x irradiance / pi. The vertex then records its own outgoing radiance the same way. From the second
// vertex on a trusted entry ends the path with its cached radiance, so each frame adds a bounce: feedback, not a fixed
// depth. Samples accumulate in the updating view's exposed units; radiance_cache_resolve folds them into the absolute
// entries. AsyncCompute, once per frame. see arch/rendering-pipeline.md
import globals;
import clamp_stats;
import restir_common;
import restir_gi_common;
import material;
import material_bindings_rt;
import brdf;
import hit_shading;
import sky;
import visibility;
import radiance_cache;

[[vk::binding(0, 1)]] ByteAddressBuffer g_Lights;

static const uint  MAX_VERTICES = 6u;
static const float UPDATE_PI = 3.14159265358979;

struct PC
{
    uint*        accum;          // uint4 per entry: rgb fixed point (CACHE_RADIANCE_SCALE), sample count
    GtGeomEntry* geomTable;
    uint         frameSeed;
    uint         tile;           // one path per tile x tile pixels
    uint         tilesX;
    uint         tilesY;
    uint         maxVertices;    // recorded surface vertices per path (<= MAX_VERTICES)
    float        fireflyClamp;   // exposed luminance cap per recorded sample
    float2       viewSize;
    uint         trustCache;     // 0 on a lighting change: every entry holds old light, so no path ends on one
};
[[vk::push_constant]] PC pc;

void Accumulate(uint entry, float3 v, inout uint seed)
{
    // Per-channel bound (4x the luminance clamp, 2^18 at the default) keeps a frame's fixed-point sum inside 32 bits
    // for 16k samples per entry; stochastic rounding keeps it unbiased. A clamp <= 0 means none: 2^20 then.
    v = min(v, float3(pc.fireflyClamp > 0.0 ? pc.fireflyClamp * 4.0 : 4096.0));
    uint3 q = uint3(v * CACHE_RADIANCE_SCALE + float3(RandFromSeed(seed), RandFromSeed(seed), RandFromSeed(seed)));
    uint o;
    if (q.x != 0u) InterlockedAdd(pc.accum[entry * 4u + 0u], q.x, o);
    if (q.y != 0u) InterlockedAdd(pc.accum[entry * 4u + 1u], q.y, o);
    if (q.z != 0u) InterlockedAdd(pc.accum[entry * 4u + 2u], q.z, o);
    InterlockedAdd(pc.accum[entry * 4u + 3u], 1u, o);
}

[shader("compute")]
[numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID)
{
    if (tid.x >= pc.tilesX || tid.y >= pc.tilesY) return;
    uint seed = PassSeed(tid.y * pc.tilesX + tid.x, pc.frameSeed, 11u);

    float2 px  = float2(tid.xy * pc.tile) + float2(RandFromSeed(seed), RandFromSeed(seed)) * float(pc.tile);
    px = min(px, pc.viewSize - 0.5);
    float2 ndc = px / pc.viewSize * 2.0 - 1.0;
    float3 ro = ubo.cameraPos;
    float3 rd = CameraRayDir(ndc);

    uint   entry[MAX_VERTICES];
    float3 sum[MAX_VERTICES];      // irradiance estimate of vertex j
    float3 rho[MAX_VERTICES];      // its fully rough albedo
    float3 own[MAX_VERTICES];      // its unsampled emission
    float3 weight[MAX_VERTICES];   // product of the fully rough albedos between vertex j and the current ray
    uint   n = 0u;
    float  cosPrev = 0.0;          // cosine of the current ray at the vertex it left (its sky MIS weight)
    const uint maxV = min(pc.maxVertices, MAX_VERTICES);

    for (uint k = 0u; k <= maxV; ++k)
    {
        RayQuery<RAY_FLAG_NONE> rq;
        const bool hit = TraceCacheRay(pc.geomTable, ro, rd, rq);
        if (n > 0u)   // the camera ray carries no light to a vertex
        {
            const float3 tint = CacheRayTint(pc.geomTable, rq, ro, rd);
            for (uint j = 0u; j < n; ++j) weight[j] *= tint;
        }
        if (!hit)
        {
            const float3 Esky = UPDATE_PI * SkyRadiance(rd) * EnvMisWeightForCosine(rd, cosPrev);
            for (uint j = 0u; j < n; ++j) sum[j] += weight[j] * Esky;
            break;
        }
        const uint inst = rq.CommittedInstanceID();
        HitSurface hs = FetchHitSurface(pc.geomTable, inst, rq.CommittedPrimitiveIndex(),
                                        rq.CommittedTriangleBarycentrics(), rq.CommittedObjectToWorld3x4(), rd,
                                        ro + rd * rq.CommittedRayT());
        const float3 Eu = UnsampledEmission(pc.geomTable, inst, hs);
        const float3 emitted = UPDATE_PI * Eu;   // as irradiance at the vertices behind
        const float3 albedo = FullyRoughAlbedo(HitSurfaceBRDF(hs, -rd));
        const uint64_t key = CacheKey(hs.pos, hs.ng);

        // Feedback: past the first bounce a trusted entry stands in for the rest of the path (half the time at the
        // first bounce, so entries seen only off screen keep receiving samples).
        const bool last = (k == maxV);
        if (pc.trustCache != 0u && (k >= 2u || last || (k == 1u && RandFromSeed(seed) < 0.5)))
        {
            uint ci = CacheFind(key);
            float3 Lc;   // already emission + albedo x irradiance / pi
            if (ci != CACHE_INVALID && CacheLoad(ci, Lc))
            {
                for (uint j = 0u; j < n; ++j) sum[j] += weight[j] * (UPDATE_PI * Lc);
                break;
            }
        }
        if (last)
        {
            for (uint j = 0u; j < n; ++j) sum[j] += weight[j] * emitted;
            break;
        }

        const float3 Ed = HitIrradianceDirect(g_Lights, pc.geomTable, hs.pos, hs.ng, seed);
        for (uint j = 0u; j < n; ++j) { sum[j] += weight[j] * (emitted + albedo * Ed); weight[j] *= albedo; }
        entry[n] = CacheInsert(key); sum[n] = Ed; weight[n] = float3(1.0); rho[n] = albedo; own[n] = Eu; ++n;

        float pdf;
        const float3 d = SampleCosHemisphere(hs.ng, float2(RandFromSeed(seed), RandFromSeed(seed)), pdf);
        cosPrev = dot(hs.ng, d);
        ro = HitRayOrigin(hs.pos, hs.ng);
        rd = d;
    }

    for (uint j = 0u; j < n; ++j)
    {
        const float3 L = own[j] + rho[j] * sum[j] * (1.0 / UPDATE_PI);
        float3 v = ClampAndReport(CLAMP_CACHE, L, Luminance(L), pc.fireflyClamp);
        if (entry[j] != CACHE_INVALID && all(isfinite(v))) Accumulate(entry[j], max(v, float3(0.0)), seed);
    }
}
