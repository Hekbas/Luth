// ReSTIR DI temporal reuse (Bitterli 2020). Reprojects each pixel to the previous frame via the motion
// vector and merges the previous frame's SPATIAL output (b4: post-spatial history, final visibility
// already folded into W) into this frame's RIS candidate with confidence weights (M-capped). The history
// reservoir self-carries its origin pixel's geometry in the _pad fields (raw depth + oct normal, written
// by the spatial pass), so validation needs no separate previous-frame G-buffer. Reads + writes the
// scratch reservoir in-place. Runs between initial and spatial. AsyncCompute. see arch/rendering-pipeline.md
import globals;
import gbuffer_texel;
import restir_common;       // Reservoir + merge/PCG/oct + the light model
import restir_di_target;    // RestirTargetPdf
import material;
import material_bindings_rt; // RtAlphaConfirm (Set 3 material, Set 4 bindless)
import visibility;           // bias-correction rays

[[vk::binding(0, 1)]] ByteAddressBuffer g_Lights;
[[vk::binding(0, 2)]] Sampler2D u_CurrDepth;
[[vk::binding(1, 2)]] Sampler2D u_CurrNormal;
[[vk::binding(2, 2)]] RWStructuredBuffer<Reservoir> curr;       // scratch: this frame's RIS candidate (read + write)
[[vk::binding(4, 2)]] StructuredBuffer<Reservoir> prevRes;      // last frame's SPATIAL output (persistent history)
[[vk::binding(5, 2)]] Sampler2D u_Motion;
[[vk::binding(7, 2)]] Sampler2D u_SlimRoughness;   // combined diffuse+spec target

struct PC
{
    uint     mCap;             // history clamp multiplier: prev.M <= mCap * curr.M (Bitterli ~20)
    uint     frameSeed;
    float    depthThreshold;   // relative linear-depth tolerance for history validation
    float    normalThreshold;  // min dot(prevN, currN)
    int      gbufferScale;     // 1 = full-res; 2 = half-res DI (G-buffer reads remap to full)
    int      dispatchW;
    int      dispatchH;
    uint     historyValid;     // bit 0: history usable; bit 1: its triangle indices are still current
    GtGeomEntry* geomTable;    // bias-correction visibility rays (cutout alpha test)
};
[[vk::push_constant]] PC pc;

// A reuse domain's visibility of a sample: part of its MIS target, so a blind domain stops claiming it. s was evaluated at
// the de-jittered pos; the ray leaves rayPos, the point the domain's texel rasterized.
float DomainVisibility(float3 pos, float3 rayPos, float3 n, uint lightIndex, LightSample s)
{
    if (!LightCastsShadow(g_Lights, lightIndex)) return 1.0;
    RtAlphaConfirm alpha; alpha.geomTable = pc.geomTable;
    return SeesLight(alpha, rayPos, n, pos + s.L * s.dist) ? 1.0 : 0.0;
}

int2 GbufCoord(int2 p)
{
    return GbufferTexel(p, pc.gbufferScale, int2(ubo.viewportSize));
}

float LinearizeDepth(float d) { return (ubo.nearZ * ubo.farZ) / (ubo.farZ - d * (ubo.farZ - ubo.nearZ)); }

[shader("compute")]
[numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID)
{
    int2 pixel = int2(tid.xy);
    int2 size  = int2(pc.dispatchW, pc.dispatchH);
    if (pixel.x >= size.x || pixel.y >= size.y) return;
    uint flatIdx = uint(pixel.y) * uint(size.x) + uint(pixel.x);

    float depth = u_CurrDepth.Load(int3(GbufCoord(pixel), 0)).r;
    if (depth >= 1.0) return;   // sky; leave the (empty) candidate untouched

    Reservoir r     = curr[flatIdx];   // this frame's RIS candidate (visibility folded by restir_initial)
    float2 octN     = u_CurrNormal.Load(int3(GbufCoord(pixel), 0)).rg;
    float3 N        = OctDecode(octN);
    float2 uv       = (float2(pixel) + 0.5) / float2(size);
    float2 uvR      = DejitterReconUV(uv, ubo.taaParams.zw);   // un-jittered recon; see globals
    float3 worldPos = ClipToWorld(float3(uvR * 2.0 - 1.0, depth));
    float3 V        = normalize(ubo.cameraPos - worldPos);
    const float3 surfPos = TexelSurfacePoint(GbufCoord(pixel), depth);
    float  rough    = u_SlimRoughness.Load(int3(GbufCoord(pixel), 0)).r;

    // Reproject (TAA convention: motion is NDC delta; UV offset = motion * 0.5).
    float2 prevUV = uv - u_Motion.Load(int3(GbufCoord(pixel), 0)).rg * 0.5;

    Reservoir pr; ReservoirReset(pr);
    int2 pPix   = int2(0, 0);
    bool inBnds = all(prevUV >= float2(0.0)) && all(prevUV <= float2(1.0));
    bool geomValid = false;
    if (inBnds)
    {
        pPix = clamp(int2(prevUV * float2(size)), int2(0), size - int2(1));
        pr   = prevRes[uint(pPix.y) * uint(size.x) + uint(pPix.x)];
        pr.W = FiniteW(pr.W);
        // Validate against the previous reservoir's stored geometry (pad0 = raw depth, pad1/2 = oct). A
        // NO_LIGHT prev is still a valid BASIC domain (it owes its M to piSum), so the light-index test is
        // kept separate below: gate domain inclusion on confidence, not on the realized sample (RTXDI).
        float currLin = LinearizeDepth(depth);
        geomValid = (pc.historyValid & 1u) != 0u && pr.M > 0u
                 && abs(currLin - LinearizeDepth(pr.histDepth)) < pc.depthThreshold * currLin
                 && dot(OctDecode(UnpackOctN(pr.histOctN)), N) > pc.normalThreshold;
    }
    bool lightValid = geomValid && pr.lightIndex != RESTIR_NO_LIGHT && LightIndexValid(g_Lights, pr.lightIndex)
                   && (((pr.lightIndex & LIGHT_TYPE_TRI) == 0u) || (pc.historyValid & 2u) != 0u);

    uint seed = PassSeed(flatIdx, pc.frameSeed, 1u);

    // RTXDI BASIC (generalized balance heuristic) over two domains: this pixel (canonical) and the
    // reprojected previous surface. Streaming weights use each candidate's target at the canonical pixel;
    // the final W re-evaluates the WINNER's light at BOTH surfaces (x that domain's M), so a domain whose
    // target vanishes at the winner is excluded instead of paying full 1/M confidence (the edge darkening).
    // Reconstructing the ACTUAL previous surface is what separates this from biased 1/M: approximate it by
    // the current surface and psPrev == psCurr, collapsing BASIC back to 1/M.
    Reservoir c; ReservoirReset(c);
    int selDomain = -1;
    const float canonTgt = RestirSampleTarget(g_Lights, r.lightIndex, r.uvPacked, worldPos, N, V, rough);
    if (ReservoirMergeSel(c, r.lightIndex, r.uvPacked, canonTgt, r.W, r.M, RandFromSeed(seed))) selDomain = 0;

    float3 prevPos = float3(0.0);
    float3 prevRay = float3(0.0);
    float3 prevN   = float3(0.0);
    float3 prevV   = float3(0.0);
    uint   Mprev   = 0u;
    if (geomValid)
    {
        // Reconstruct at the prev texel CENTRE (not the jittered prevUV) so the point matches the geometry
        // the reservoir stored at pPix.
        float2 pUv = (float2(pPix) + 0.5) / float2(size);
        float2 pUvR = DejitterReconUV(pUv, ubo.prevJitter.xy);   // prev-frame jitter for the prev surface
        prevN   = OctDecode(UnpackOctN(pr.histOctN));
        prevPos = PrevClipToWorld(float3(pUvR * 2.0 - 1.0, pr.histDepth));
        // histDepth is that texel's own depth, so its rasterized point needs no de-jitter.
        const float2 rUv = (float2(GbufCoord(pPix)) + 0.5) / ubo.viewportSize;
        prevRay = LiftToSurface(PrevClipToWorld(float3(rUv * 2.0 - 1.0, pr.histDepth)), surfPos,
                                TexelFaceNormal(u_CurrDepth, GbufCoord(pixel), surfPos));
        prevV   = normalize(ubo.prevCameraPos.xyz - prevPos);
        Mprev   = min(pr.M, pc.mCap * max(r.M, 1u));   // Bitterli relative history clamp

        if (lightValid)
        {
            // Streaming weight: prev's light target at THIS (canonical) pixel.
            LightSample sp = ReSampleLight(g_Lights, pr.lightIndex, pr.uvPacked, worldPos);
            float  pHat = RestirTargetPdf(N, V, sp.L, sp.Li, rough);
            if (ReservoirMergeSel(c, pr.lightIndex, pr.uvPacked, pHat, pr.W, Mprev, RandFromSeed(seed))) selDomain = 1;
        }
        else
        {
            c.M += Mprev;   // confident-zero prev: count its M in the denominator, stream no sample
        }
    }

    // BASIC finalize: piSum sums the winner's target at each domain; selTgt is the winner at the canonical
    // pixel. No accepted prev -> selPi == selTgt and piSum == selTgt * M -> W == canonical.W (passthrough).
    float Wout = 0.0;
    if (c.lightIndex != RESTIR_NO_LIGHT && c.M > 0u)
    {
        LightSample sc = ReSampleLight(g_Lights, c.lightIndex, c.uvPacked, worldPos);
        float  psCurr  = RestirTargetPdf(N, V, sc.L, sc.Li, rough);   // selTgt (winner at canonical, unshadowed)
        // Balance heuristic over target x visibility per domain; the final ray is cast in spatial.
        float  piCurr  = (psCurr > 0.0) ? psCurr * DomainVisibility(worldPos, surfPos, N, c.lightIndex, sc) : 0.0;
        float  piSum   = piCurr * float(r.M);
        float  selPi   = (selDomain == 0) ? piCurr : 0.0;
        if (geomValid)
        {
            LightSample sp2 = ReSampleLight(g_Lights, c.lightIndex, c.uvPacked, prevPos);
            float  psPrev   = RestirTargetPdf(prevN, prevV, sp2.L, sp2.Li, rough);   // winner at prev surface
            float  piPrev   = (psPrev > 0.0) ? psPrev * DomainVisibility(prevPos, prevRay, prevN, c.lightIndex, sp2) : 0.0;
            piSum += piPrev * float(Mprev);
            if (selDomain == 1) selPi = piPrev;
        }
        Wout = (psCurr > 0.0 && piSum > 0.0) ? RestirBoundedW(c.wSum, selPi, psCurr, piSum, sc, N) : 0.0;
    }
    c.W = Wout;
    // Geometry self-carry moved to the spatial pass tail: THAT buffer is the history now, not this one.
    curr[flatIdx] = c;
}
