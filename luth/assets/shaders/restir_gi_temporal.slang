// ReSTIR GI temporal reuse (Ouyang 2021). Reprojects each pixel to the previous frame via the motion
// vector and merges the previous frame's SPATIAL output (b4: post-spatial history, final visibility
// already folded into W) into this frame's fresh candidate, confidence-weighted (Bitterli relative M-cap)
// and age-capped. Because a GI reservoir stores a WORLD-SPACE sample point, reusing the previous sample at
// the current receiver is a reconnection SHIFT: the resampling weight is multiplied by the reconnection
// Jacobian (Eq. 11). Runs between initial and spatial; the merged result stays in the scratch (b2).
// AsyncCompute. see arch/rendering-pipeline.md
import globals;
import restir_common;        // OctDecode / PcgHash / RandFromSeed
import restir_gi_common;     // GIReservoir + merge + GiTargetFunction + Jacobian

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
};
[[vk::push_constant]] PC pc;

int2 GiGuide(int2 p)
{
    if (pc.gbufferScale == 1) return p;
    float2 uv   = (float2(p) + 0.5) / float2(pc.dispatchW, pc.dispatchH);
    int2   full = int2(ubo.viewportSize);
    return clamp(int2(uv * float2(full)), int2(0), full - int2(1));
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

    const uint mCap   = pc.mCapMaxAge & 0xFFFFu;
    const uint maxAge = pc.mCapMaxAge >> 16;

    uint seed = PcgHash(flatIdx ^ (pc.frameSeed * 2246822519u));

    // RTXDI BASIC over two domains: this receiver (canonical) and the reprojected previous receiver
    // (pr.visPos, self-carried). Streaming weights fold the reconnection Jacobian; the final W re-evaluates
    // the winner's SAMPLE at both receivers (no Jacobian in the denominator, matching the GI spatial pass).
    GIReservoir c; GIReservoirReset(c);
    int    selDomain = -1;
    float3 prevPos   = float3(0.0);
    float3 prevN     = float3(0.0);
    uint   Mprev     = 0u;

    // Canonical: this frame's candidate at this pixel (identity shift, no Jacobian). Seeds even at w=0
    // (confident-zero invariant: M>0 => samplePos valid).
    if (r.M > 0u)
    {
        float pHatCurr = GiTargetFunction(r.samplePos, r.sampleRadiance, worldPos, N);
        c.wSum += pHatCurr * r.W * float(r.M);
        c.M    += r.M;
        c.samplePos = r.samplePos; c.sampleRadiance = r.sampleRadiance;
        c.sampleNormalOct = r.sampleNormalOct; c.age = r.age;
        selDomain = 0;
    }

    // Reproject (TAA convention: motion is NDC delta; UV offset = motion * 0.5).
    float2 prevUV = uv - u_Motion.Load(int3(GiGuide(pixel), 0)).rg * 0.5;
    if (all(prevUV >= float2(0.0)) && all(prevUV <= float2(1.0)))
    {
        int2 pPix = clamp(int2(prevUV * float2(size)), int2(0), size - int2(1));
        GIReservoir pr = prevRes[uint(pPix.y) * uint(size.x) + uint(pPix.x)];
        pr.sampleRadiance *= ubo.exposureParams.y;   // stored pre-exposed; W is scale-free and stays
        pr.W = GiFiniteW(pr.W);

        float3 pN = OctDecode(float2(f16tof32(pr.visNormalPacked & 0xFFFFu), f16tof32(pr.visNormalPacked >> 16u)));
        bool valid = pc.historyValid != 0u && pr.M > 0u
                  && pr.age < maxAge
                  && dot(pN, N) > pc.normalThreshold
                  && length(pr.visPos - worldPos) < pc.depthThreshold * length(worldPos - ubo.cameraPos);

        if (valid)
        {
            float3 sampleN = OctDecode(pr.sampleNormalOct);
            float  jac     = GiReconnectionJacobian(worldPos, pr.visPos, pr.samplePos, sampleN);
            if (GiValidateJacobian(jac))
            {
                float pHatPrev = GiTargetFunction(pr.samplePos, pr.sampleRadiance, worldPos, N);
                Mprev   = min(pr.M, mCap * max(r.M, 1u));
                prevPos = pr.visPos; prevN = pN;
                float w = (pHatPrev * jac) * pr.W * float(Mprev);
                c.wSum += w; c.M += Mprev;
                // Force-seed if nothing seeded yet (canonical missed, r.M==0): preserves the M>0 => samplePos
                // valid invariant even when the prev streams w==0 (the visibility layer will trust samplePos).
                float rnd = RandFromSeed(seed);
                if (selDomain < 0 || (c.wSum > 0.0 && rnd * c.wSum <= w))
                {
                    c.samplePos = pr.samplePos; c.sampleRadiance = pr.sampleRadiance;
                    c.sampleNormalOct = pr.sampleNormalOct; c.age = pr.age + 1u;
                    selDomain = 1;
                }
            }
        }
    }

    // BASIC finalize: winner's sample re-evaluated at each receiver (x that domain's M). No Jacobian here
    // (it rides only the streaming weight). selTgt = winner at the canonical receiver.
    float selTgt = GiTargetFunction(c.samplePos, c.sampleRadiance, worldPos, N);
    float piSum  = selTgt * float(r.M);
    float selPi  = (selDomain == 0) ? selTgt : 0.0;
    if (Mprev > 0u)
    {
        float psPrev = GiTargetFunction(c.samplePos, c.sampleRadiance, prevPos, prevN);
        piSum += psPrev * float(Mprev);
        if (selDomain == 1) selPi = psPrev;
    }
    c.W = (selTgt > 0.0 && piSum > 0.0 && c.M > 0u && selDomain >= 0) ? GiBasicW(c.wSum, selPi, selTgt, piSum) : 0.0;

    c.visPos          = worldPos;
    c.visNormalPacked = f32tof16(octN.x) | (f32tof16(octN.y) << 16u);
    curr[flatIdx] = c;
}
