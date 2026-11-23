// ReSTIR GI spatial reuse (Ouyang 2021) with pairwise MIS (Lin 2022). Merges each pixel's
// temporal-output reservoir (b2, read-only) with a few disk neighbours into a SEPARATE spatial output (b6);
// neighbours read un-modified, never in-place. Each reused neighbour is reweighted by the reconnection
// Jacobian (Eq. 11) and weighted by the target x visibility both pixels give it, before selection.
// Every sample in the output is in sight of its receiver:
// the output IS next frame's temporal history, so occluded samples stop persisting. A groupwide boiling
// filter then resets outlier reservoirs before the store (main has NO early returns: its barriers need
// every thread). AsyncCompute; shade reads b6. see arch/rendering-pipeline.md
import globals;
import gbuffer_texel;
import restir_common;        // OctDecode / PcgHash / RandFromSeed
import restir_gi_common;     // GIReservoir + GiTargetFunction + Jacobian
import restir_gi_rays;       // GiDomainSees, GiDomainTarget, GiPairMis
import visibility;           // TexelSurfacePoint
import material;             // GtGeomEntry

[[vk::binding(0, 2)]] Sampler2D u_SceneDepth;
[[vk::binding(1, 2)]] Sampler2D u_SlimNormal;
[[vk::binding(2, 2)]] StructuredBuffer<GIReservoir> inRes;        // temporal out
[[vk::binding(6, 2)]] RWStructuredBuffer<GIReservoir> outRes;     // spatial out

struct PC
{
    float4x4 invViewProj;
    uint     neighboursRadius;   // neighbours (low 16) | radius px (high 16)
    uint     frameSeed;
    float    depthThreshold;     // relative linear-depth tolerance
    float    normalThreshold;    // min dot(neighbourN, currN)
    int      gbufferScale;
    int      dispatchW;
    int      dispatchH;
    float    boilingStrength;    // boiling-filter kill knob, 0 disables (fills the pre-pointer pad)
    GtGeomEntry* geomTable;      // visibility rays' alpha test; stays 8-aligned at offset 96
};
[[vk::push_constant]] PC pc;

int2 GiGuide(int2 p)
{
    return GbufferTexel(p, pc.gbufferScale, int2(ubo.viewportSize));
}

static const uint GI_MAX_NEIGHBOURS = 8u;

float LinearizeDepth(float d) { return (ubo.nearZ * ubo.farZ) / (ubo.farZ - d * (ubo.farZ - ubo.nearZ)); }

// Boiling filter (RTXDI): average the NONZERO reservoir weights across the 8x8 threadgroup and kill any
// reservoir whose weight exceeds avg * mult, mult = 10/strength - 9 (strength 0.2 -> ~41x). One rare
// over-bright reservoir otherwise persists as history and spreads through reuse (the boiling blobs).
// invariant: EVERY thread of the group calls this exactly once (group barriers inside); dead threads
// (out-of-bounds / sky) pass weight 0 so they neither shift the average nor get killed.
static const uint BOIL_GROUP = 64u;   // must match [numthreads] (8 * 8)
groupshared float gs_BoilWeight[BOIL_GROUP];
groupshared uint  gs_BoilCount[BOIL_GROUP];

bool BoilingKillsReservoir(uint gtIdx, float weight)
{
    gs_BoilWeight[gtIdx] = weight;
    gs_BoilCount[gtIdx]  = (weight > 0.0) ? 1u : 0u;
    GroupMemoryBarrierWithGroupSync();
    for (uint s = BOIL_GROUP / 2u; s > 0u; s >>= 1u)
    {
        if (gtIdx < s)
        {
            gs_BoilWeight[gtIdx] += gs_BoilWeight[gtIdx + s];
            gs_BoilCount[gtIdx]  += gs_BoilCount[gtIdx + s];
        }
        GroupMemoryBarrierWithGroupSync();
    }
    if (pc.boilingStrength <= 0.0 || gs_BoilCount[0] == 0u) return false;
    float avg  = gs_BoilWeight[0] / float(gs_BoilCount[0]);
    float mult = 10.0 / clamp(pc.boilingStrength, 1e-6, 1.0) - 9.0;
    return weight > avg * mult;
}

[shader("compute")]
[numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID, uint gtIdx : SV_GroupIndex)
{
    int2 pixel = int2(tid.xy);
    int2 size  = int2(pc.dispatchW, pc.dispatchH);

    // No early returns past here: BoilingKillsReservoir's barriers need the whole group. Out-of-bounds
    // and sky threads stay 'dead' (skip the resampling work, stream weight 0) but reach the barriers.
    bool inBounds = pixel.x < size.x && pixel.y < size.y;
    uint flatIdx  = inBounds ? uint(pixel.y) * uint(size.x) + uint(pixel.x) : 0u;

    GIReservoir canonical; GIReservoirReset(canonical);
    float depth = 1.0;
    if (inBounds)
    {
        depth     = u_SceneDepth.Load(int3(GiGuide(pixel), 0)).r;
        canonical = inRes[flatIdx];
        canonical.W = FiniteW(canonical.W);
    }
    bool alive = inBounds && depth < 1.0;   // sky passes canonical through unfiltered

    GIReservoir c; GIReservoirReset(c);
    float3 worldPos = float3(0.0);
    float3 surfPos  = float3(0.0);
    float2 octN     = float2(0.0);
    if (alive)
    {
        octN = u_SlimNormal.Load(int3(GiGuide(pixel), 0)).rg;
        float3 N        = OctDecode(octN);
        float2 uv       = (float2(pixel) + 0.5) / float2(size);
        float2 uvR      = DejitterReconUV(uv, ubo.taaParams.zw);   // un-jittered recon; see globals
        float4 worldH   = mul(pc.invViewProj, float4(uvR * 2.0 - 1.0, depth, 1.0));
        worldPos        = worldH.xyz / worldH.w;
        surfPos         = TexelSurfacePoint(pc.invViewProj, GiGuide(pixel), depth);
        float  linDepth = LinearizeDepth(depth);

        const uint  neighbours = min(pc.neighboursRadius & 0xFFFFu, GI_MAX_NEIGHBOURS);
        const float radius     = float(pc.neighboursRadius >> 16);

        uint seed = PassSeed(flatIdx, pc.frameSeed, 4u);

        // IGN-rotated Vogel disk (Jimenez 2014): blue-noise neighbour placement decorrelates the reuse set
        // between adjacent pixels (matches the DI spatial pass).
        uint   fo  = pc.frameSeed & 63u;
        float2 pf  = float2(pixel + int2(int(fo) * 5, int(fo) * 7));
        float  rot = frac(52.9829189 * frac(0.06711056 * pf.x + 0.00583715 * pf.y)) * 6.28318530718;

        // Gather the usable neighbours first: every MIS weight below needs their total confidence.
        uint   domFlat[GI_MAX_NEIGHBOURS];
        float3 domPos[GI_MAX_NEIGHBOURS];    // de-jittered point: targets and shift
        float3 domSurf[GI_MAX_NEIGHBOURS];   // rasterized point: rays
        float3 domN[GI_MAX_NEIGHBOURS];
        uint   domCount = 0u;
        uint   mNeighbours = 0u;
        for (uint i = 0u; i < neighbours; ++i)
        {
            float ang = rot + (float(i) + 0.5) * 2.39996322973;   // golden-angle spiral
            float rad = radius * sqrt((float(i) + 0.5) / float(max(neighbours, 1u)));
            int2  q   = pixel + int2(int(round(cos(ang) * rad)), int(round(sin(ang) * rad)));
            if (q.x < 0 || q.y < 0 || q.x >= size.x || q.y >= size.y || (q.x == pixel.x && q.y == pixel.y)) continue;

            float qDepth = u_SceneDepth.Load(int3(GiGuide(q), 0)).r;
            if (qDepth >= 1.0) continue;
            float3 qN = OctDecode(u_SlimNormal.Load(int3(GiGuide(q), 0)).rg);
            if (dot(qN, N) < pc.normalThreshold) continue;                       // normal reject
            float qLin = LinearizeDepth(qDepth);
            if (abs(qLin - linDepth) > pc.depthThreshold * linDepth) continue;   // depth reject

            uint qFlat = uint(q.y) * uint(size.x) + uint(q.x);
            uint qM    = inRes[qFlat].M;
            if (qM == 0u) continue;   // gate on confidence only (RTXDI): a zero-W neighbour still owes its M to the weights

            float2 qUv  = (float2(q) + 0.5) / float2(size);
            float2 qUvR = DejitterReconUV(qUv, ubo.taaParams.zw);   // match the canonical de-jitter
            float4 qWh  = mul(pc.invViewProj, float4(qUvR * 2.0 - 1.0, qDepth, 1.0));
            domFlat[domCount] = qFlat; domPos[domCount] = qWh.xyz / qWh.w; domN[domCount] = qN;
            domSurf[domCount] = TexelSurfacePoint(pc.invViewProj, GiGuide(q), qDepth);
            mNeighbours += qM;
            domCount += 1u;
        }

        // invariant: pairwise MIS. A neighbour's sample shares its weight with this pixel only, and this pixel's sample with
        // the confidence-weighted mean over the neighbours, so the weights sum to 1 at any sample this pixel can use. Each
        // weight is fixed before selection: dividing by the winner's domains afterwards has the same mean, but a sample few
        // domains can produce then carries the whole wSum and shows as a speckle. see arch/rendering-pipeline.md
        c = canonical;
        c.wSum = 0.0;
        const float pCanon = (canonical.W > 0.0)
                           ? GiTargetFunction(canonical.samplePos, canonical.sampleRadiance, worldPos, N) : 0.0;
        const float mCanon = float(canonical.M);
        const float mN     = float(mNeighbours);
        float canonMis = (domCount == 0u) ? 1.0 : 0.0;
        for (uint d = 0u; d < domCount; ++d)
        {
            GIReservoir nr = inRes[domFlat[d]];
            nr.W = FiniteW(nr.W);
            const float share = float(nr.M) / mN;
            c.M += nr.M;

            if (pCanon > 0.0)
                canonMis += share * GiPairMis(pCanon * mCanon, mN * GiDomainTarget(pc.geomTable, canonical, worldPos,
                                                                                   domPos[d], domSurf[d], domN[d], domN[d]));

            const float jac  = GiReconnectionJacobian(worldPos, domPos[d], nr.samplePos, OctDecode(nr.sampleNormalOct));
            const float pHat = (nr.W > 0.0 && GiShiftValid(jac))
                             ? GiTargetFunction(nr.samplePos, nr.sampleRadiance, worldPos, N) : 0.0;
            const float rnd  = RandFromSeed(seed);
            if (pHat <= 0.0 || !GiDomainSees(pc.geomTable, surfPos, N, nr.samplePos)) continue;
            // Its own domain needs no ray: temporal only lets samples through that their receiver sees.
            const float pOwn = GiTargetFunction(nr.samplePos, nr.sampleRadiance, domPos[d], domN[d]);
            const float w    = share * GiPairMis(mN * pOwn, pHat * mCanon) * pHat * jac * nr.W;
            c.wSum += w;
            if (w > 0.0 && rnd * c.wSum <= w)
            {
                c.samplePos = nr.samplePos; c.sampleRadiance = nr.sampleRadiance;
                c.sampleNormalOct = nr.sampleNormalOct; c.age = nr.age;
            }
        }
        const float wCanon = canonMis * pCanon * canonical.W;
        c.wSum += wCanon;
        if (wCanon > 0.0 && RandFromSeed(seed) * c.wSum <= wCanon)
        {
            c.samplePos = canonical.samplePos; c.sampleRadiance = canonical.sampleRadiance;
            c.sampleNormalOct = canonical.sampleNormalOct; c.age = canonical.age;
        }

        const float selTgt = (c.wSum > 0.0) ? GiTargetFunction(c.samplePos, c.sampleRadiance, worldPos, N) : 0.0;
        c.W = (selTgt > 0.0) ? FiniteW(c.wSum / selTgt) : 0.0;
    }

    // Boiling weight is luminance(sampleRadiance) * W (RTXDI GI convention): W alone misses the radiance
    // magnitude that actually makes a blob bright. Kill = full reset (M = 0 keeps the samplePos invariant).
    if (BoilingKillsReservoir(gtIdx, alive ? Luminance(c.sampleRadiance) * c.W : 0.0)) GIReservoirReset(c);

    if (alive)
    {
        // Receiver geometry self-carry for next frame's temporal validation. Written on a boiling reset
        // too (harmless: temporal gates history on M > 0 first).
        c.visPos          = worldPos;
        c.visNormalPacked = f32tof16(octN.x) | (f32tof16(octN.y) << 16u);
        outRes[flatIdx] = c;
    }
    else if (inBounds)
        outRes[flatIdx] = canonical;   // sky: pass the temporal reservoir through untouched
}
