// ReSTIR GI temporal reuse (Ouyang 2021). Reprojects each pixel to the previous frame via the motion
// vector and merges the previous frame's SPATIAL output (b4: post-spatial history, final visibility
// already folded into W) into this frame's fresh candidate, confidence-weighted (Bitterli relative M-cap)
// and age-capped. Because a GI reservoir stores a WORLD-SPACE sample point, reusing the previous sample at
// the current receiver is a reconnection SHIFT: the resampling weight is multiplied by the reconnection
// Jacobian (Eq. 11). Runs between initial and spatial; the merged result stays in the scratch (b2).
// AsyncCompute. see arch/rendering-pipeline.md
import globals;
import gbuffer_texel;
import restir_common;        // OctDecode / PcgHash / RandFromSeed
import restir_gi_common;     // GIReservoir + merge + GiTargetFunction + Jacobian
import restir_gi_rays;       // GiDomainSees, GiDomainTarget, GiPairMis
import visibility;           // TexelSurfacePoint
import material;             // GtGeomEntry

[[vk::binding(0, 2)]] Sampler2D u_CurrDepth;
[[vk::binding(1, 2)]] Sampler2D u_CurrNormal;
[[vk::binding(2, 2)]] RWStructuredBuffer<GIReservoir> curr;     // scratch (initial -> temporal in-place)
[[vk::binding(4, 2)]] StructuredBuffer<GIReservoir> prevRes;    // last frame's SPATIAL output (persistent history)
[[vk::binding(5, 2)]] Sampler2D u_Motion;

struct PC
{
    float4x4 invViewProj;
    uint     mCapMaxAge;       // mCap in low 16 bits, maxReservoirAge in high 16 bits
    uint     frameSeed;
    float    depthThreshold;   // disocclusion tolerance: fraction of view distance
    float    normalThreshold;  // min dot(prevN, currN)
    int      gbufferScale;     // 1 = full-res; 2 = half-res GI (G-buffer reads remap to full)
    int      dispatchW;
    int      dispatchH;
    uint     historyValid;     // 0: the view reset this render (ViewHistory); no temporal merge
    GtGeomEntry* geomTable;    // visibility rays' alpha test
};
[[vk::push_constant]] PC pc;

int2 GiGuide(int2 p)
{
    return GbufferTexel(p, pc.gbufferScale, int2(ubo.viewportSize));
}

float3 TexelPoint(int2 t)
{
    const int2 q = GbufferTexel(t, 1, int2(ubo.viewportSize));   // full-resolution texel: clamps only
    return TexelSurfacePoint(pc.invViewProj, q, u_CurrDepth.Load(int3(q, 0)).r);
}

// Geometric normal of the rasterized surface from the nearer neighbour on each axis, facing the camera; 0 if degenerate.
float3 FaceNormal(int2 t, float3 p)
{
    const float3 xl = p - TexelPoint(t - int2(1, 0)), xr = TexelPoint(t + int2(1, 0)) - p;
    const float3 yu = p - TexelPoint(t - int2(0, 1)), yd = TexelPoint(t + int2(0, 1)) - p;
    const float3 dx = (dot(xl, xl) < dot(xr, xr)) ? xl : xr;
    const float3 dy = (dot(yu, yu) < dot(yd, yd)) ? yu : yd;
    const float3 n  = cross(dx, dy);
    const float  l  = length(n);
    return (l > 1.0e-12) ? n * ((dot(n, ubo.cameraPos - p) >= 0.0 ? 1.0 : -1.0) / l) : float3(0.0);
}

// Where the previous receiver's rays left from: the point its texel rasterized, at the depth of its de-jittered point.
// Only the difference of two unprojections is used, so the rounding of the projected depth cancels. On an advancing
// surface that point now lies inside the mesh, where it sees nothing: it is lifted onto the current face plane.
// invariant: the geometric normal (along the normal-mapped one the lift pushes resting points into their own surface),
// and a bounded distance: where jitter flips a silhouette texel between two surfaces, lifting one point onto the other
// surface claims samples it never saw, which darkens the edge.
float3 PrevRayPoint(float3 visPos, int2 pPix, float3 surfPos, float3 ng)
{
    const float4 h   = mul(ubo.prevViewProjection, float4(visPos, 1.0));
    const float3 ndc = h.xyz / h.w;
    const float2 uv  = (float2(GiGuide(pPix)) + 0.5) / ubo.viewportSize;
    const float4 a   = mul(ubo.prevInvViewProjection, float4(uv * 2.0 - 1.0, ndc.z, 1.0));
    const float4 b   = mul(ubo.prevInvViewProjection, float4(ndc, 1.0));
    const float3 p   = visPos + (a.xyz / a.w - b.xyz / b.w);
    const float lift = dot(surfPos - p, ng);
    return (lift > 0.0 && lift < ubo.rtShadowParams.z) ? p + ng * lift : p;
}

[shader("compute")]
[numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID)
{
    int2 pixel = int2(tid.xy);
    int2 size  = int2(pc.dispatchW, pc.dispatchH);
    if (pixel.x >= size.x || pixel.y >= size.y) return;
    uint flatIdx = uint(pixel.y) * uint(size.x) + uint(pixel.x);

    float depth = u_CurrDepth.Load(int3(GiGuide(pixel), 0)).r;
    if (depth >= 1.0) return;   // sky; leave the (empty) candidate untouched

    GIReservoir r   = curr[flatIdx];   // this frame's fresh candidate (from initial)
    float2 octN     = u_CurrNormal.Load(int3(GiGuide(pixel), 0)).rg;
    float3 N        = OctDecode(octN);
    float2 uv       = (float2(pixel) + 0.5) / float2(size);
    float2 uvR      = DejitterReconUV(uv, ubo.taaParams.zw);   // un-jittered recon; see globals
    float4 worldH   = mul(pc.invViewProj, float4(uvR * 2.0 - 1.0, depth, 1.0));
    float3 worldPos = worldH.xyz / worldH.w;
    const float3 surfPos = TexelSurfacePoint(pc.invViewProj, GiGuide(pixel), depth);

    const uint mCap   = pc.mCapMaxAge & 0xFFFFu;
    const uint maxAge = pc.mCapMaxAge >> 16;

    uint seed = PcgHash(flatIdx ^ (pc.frameSeed * 2246822519u));

    // Two domains: this receiver and the reprojected previous one (pr.visPos, self-carried). Each candidate carries its
    // own MIS weight into the stream.
    // invariant: visPos is the de-jittered point the stored W is expressed at. Shifting from any other point puts a
    // Jacobian other than 1 on a static receiver, and it compounds every frame. see arch/rendering-pipeline.md
    GIReservoir c = r;
    c.wSum = 0.0;

    // Reproject (TAA convention: motion is NDC delta; UV offset = motion * 0.5).
    GIReservoir pr; GIReservoirReset(pr);
    uint   Mprev   = 0u;
    float3 prevN   = float3(0.0);
    float3 prevRay = float3(0.0);
    float2 prevUV  = uv - u_Motion.Load(int3(GiGuide(pixel), 0)).rg * 0.5;
    if (all(prevUV >= float2(0.0)) && all(prevUV <= float2(1.0)))
    {
        int2 pPix = clamp(int2(prevUV * float2(size)), int2(0), size - int2(1));
        pr = prevRes[uint(pPix.y) * uint(size.x) + uint(pPix.x)];
        pr.sampleRadiance *= ubo.exposureParams.y;   // stored pre-exposed; W is scale-free and stays
        pr.W = FiniteW(pr.W);

        prevN = OctDecode(float2(f16tof32(pr.visNormalPacked & 0xFFFFu), f16tof32(pr.visNormalPacked >> 16u)));
        bool valid = pc.historyValid != 0u && pr.M > 0u
                  && pr.age < maxAge
                  && dot(prevN, N) > pc.normalThreshold
                  && length(pr.visPos - worldPos) < pc.depthThreshold * length(worldPos - ubo.cameraPos);
        if (valid)
        {
            Mprev   = min(pr.M, mCap * max(r.M, 1u));
            prevRay = PrevRayPoint(pr.visPos, pPix, surfPos, FaceNormal(GiGuide(pixel), surfPos));
        }
    }

    // invariant: the previous domain is priced by the same test for both candidates. Trusting history and testing only
    // the fresh sample lets both claim full weight where the two disagree, and the error grows every frame.
    {
        float pHat = (r.W > 0.0) ? GiTargetFunction(r.samplePos, r.sampleRadiance, worldPos, N) : 0.0;
        if (pHat > 0.0)
        {
            float m = 1.0;
            if (Mprev > 0u)
            {
                float pPrev = GiDomainTarget(pc.geomTable, r, worldPos, pr.visPos, prevRay, prevN, N);
                m = GiPairMis(pHat * float(r.M), pPrev * float(Mprev));
            }
            c.wSum = m * pHat * r.W;
        }
    }
    if (Mprev > 0u)
    {
        c.M += Mprev;
        float jac  = GiReconnectionJacobian(worldPos, pr.visPos, pr.samplePos, OctDecode(pr.sampleNormalOct));
        float pHat = (pr.W > 0.0 && GiShiftValid(jac))
                   ? GiTargetFunction(pr.samplePos, pr.sampleRadiance, worldPos, N) : 0.0;
        float w    = 0.0;
        if (pHat > 0.0)
        {
            float pPrev = GiDomainTarget(pc.geomTable, pr, worldPos, pr.visPos, prevRay, prevN, N);
            w = GiPairMis(pPrev * float(Mprev), pHat * float(r.M)) * pHat * jac * pr.W;
        }
        c.wSum += w;
        // Seeds when the fresh candidate is empty (r.M == 0), so M > 0 still means a valid samplePos.
        float rnd = RandFromSeed(seed);
        if (r.M == 0u || (w > 0.0 && rnd * c.wSum <= w))
        {
            c.samplePos = pr.samplePos; c.sampleRadiance = pr.sampleRadiance;
            c.sampleNormalOct = pr.sampleNormalOct; c.age = pr.age + 1u;
        }
    }

    // invariant: what leaves this pass is in sight of its own receiver. Spatial prices a neighbour's domain with the same
    // ray and relies on it. M is kept: occlusion is information, not invalidation.
    const float selTgt = (c.wSum > 0.0) ? GiTargetFunction(c.samplePos, c.sampleRadiance, worldPos, N) : 0.0;
    c.W = (selTgt > 0.0 && GiDomainSees(pc.geomTable, surfPos, N, c.samplePos)) ? FiniteW(c.wSum / selTgt) : 0.0;

    c.visPos          = worldPos;
    c.visNormalPacked = f32tof16(octN.x) | (f32tof16(octN.y) << 16u);
    curr[flatIdx] = c;
}
