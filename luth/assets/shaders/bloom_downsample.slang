// Bloom pyramid downsample: Jimenez "Next Gen Post Processing in CoD:AW" 13-tap filter.
// The scene -> mip0 step sets prefilter: a Karis average over the 5 box groups (firefly suppression that
// stays a weighted MEAN, so a uniform field passes unchanged) and an optional soft-knee bright-pass.
// Later mip[i] -> mip[i+1] steps run the plain 13-tap. see arch/rendering-pipeline.md (PostProcess).

import harness_inject;
import finite;

[[vk::binding(0, 0)]] Sampler2D u_Src;
[[vk::binding(1, 0)]] [[vk::image_format("rgba16f")]] RWTexture2D<float4> u_Dst;

struct PC
{
    float2 srcTexel;   // 1 / sourceResolution; tap spacing (source is 2x the dest extent)
    int2   dstSize;    // dest extent, for the dispatch bounds + UV denominator
    float  threshold;  // bright-pass cutoff (prefilter only); <= 0 disables it
    float  knee;       // soft-knee half-width (prefilter only)
    uint   prefilter;  // 1 -> apply threshold + Karis on the scene -> mip0 step
    int    inject;     // harness synthetic input on the prefilter step (see common/harness_inject)
    uint   noScrub;    // harness negative control: the prefilter keeps NaN/Inf
};
[[vk::push_constant]] PC pc;

static const float3 LUMA = float3(0.2126, 0.7152, 0.0722);

// Bilinear over four texel loads, each scrubbed finite: the hardware filter would blend a NaN into its neighbours
// before any scrub could run. Clamp-to-edge, matching the bloom sampler.
float3 FiniteBilinear(float2 uv)
{
    uint w, h; u_Src.GetDimensions(w, h);
    const int2   hi = int2(w, h) - 1;
    const float2 p  = uv * float2(w, h) - 0.5;
    const int2   i0 = int2(floor(p));
    const float2 f  = p - floor(p);
    const float3 a = Finite(u_Src.Load(int3(clamp(i0,              int2(0), hi), 0)).rgb);
    const float3 b = Finite(u_Src.Load(int3(clamp(i0 + int2(1, 0), int2(0), hi), 0)).rgb);
    const float3 c = Finite(u_Src.Load(int3(clamp(i0 + int2(0, 1), int2(0), hi), 0)).rgb);
    const float3 d = Finite(u_Src.Load(int3(clamp(i0 + int2(1, 1), int2(0), hi), 0)).rgb);
    return lerp(lerp(a, b, f.x), lerp(c, d, f.x), f.y);
}

// The prefilter tap reads the harness pattern instead of scene colour when injecting, so the box/Karis
// math runs on a known input exactly as it would on a frame. It reads scene colour scrubbed (TAA off feeds it
// the raw image); later mips read the finite mip chain.
float3 Tap(float2 uv)
{
    if (pc.prefilter != 0u && pc.inject != 0) return HarnessInjectPattern(pc.inject, uv);
    if (pc.prefilter != 0u && pc.noScrub == 0u) return FiniteBilinear(uv);
    return u_Src.SampleLevel(uv, 0).rgb;
}

// Karis weight: bright groups contribute less, so one firefly can't dominate the average.
float KarisWeight(float3 c) { return 1.0 / (1.0 + dot(c, LUMA)); }

[shader("compute")]
[numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID)
{
    if (int(tid.x) >= pc.dstSize.x || int(tid.y) >= pc.dstSize.y) return;
    float2 uv = (float2(tid.xy) + 0.5) / float2(pc.dstSize);
    float2 t  = pc.srcTexel;

    // 13 bilinear taps: a..i = outer 3x3 (2-texel spacing), j..m = inner 2x2 (1-texel).
    float3 a = Tap(uv + t * float2(-2, -2));
    float3 b = Tap(uv + t * float2( 0, -2));
    float3 c = Tap(uv + t * float2( 2, -2));
    float3 d = Tap(uv + t * float2(-2,  0));
    float3 e = Tap(uv + t * float2( 0,  0));
    float3 f = Tap(uv + t * float2( 2,  0));
    float3 g = Tap(uv + t * float2(-2,  2));
    float3 h = Tap(uv + t * float2( 0,  2));
    float3 i = Tap(uv + t * float2( 2,  2));
    float3 j = Tap(uv + t * float2(-1, -1));
    float3 k = Tap(uv + t * float2( 1, -1));
    float3 l = Tap(uv + t * float2(-1,  1));
    float3 m = Tap(uv + t * float2( 1,  1));

    float3 result;
    if (pc.prefilter != 0u)
    {
        // 5 box groups (each a 2x2 mean) with the CoD kernel weights (center 0.5, corners 0.125). The Karis
        // weight comes from each box's own mean, and the sum is divided by the total weight: a weighted
        // average that damps a lone firefly without compressing a broad bright area.
        float3 g0 = (a + b + d + e) * 0.25;
        float3 g1 = (b + c + e + f) * 0.25;
        float3 g2 = (d + e + g + h) * 0.25;
        float3 g3 = (e + f + h + i) * 0.25;
        float3 g4 = (j + k + l + m) * 0.25;
        float w0 = 0.125 * KarisWeight(g0), w1 = 0.125 * KarisWeight(g1), w2 = 0.125 * KarisWeight(g2);
        float w3 = 0.125 * KarisWeight(g3), w4 = 0.5 * KarisWeight(g4);
        result = (g0 * w0 + g1 * w1 + g2 * w2 + g3 * w3 + g4 * w4) / (w0 + w1 + w2 + w3 + w4);

        // Optional soft-knee bright-pass (Unity recipe), off by default: physically every pixel scatters.
        if (pc.threshold > 0.0)
        {
            float br   = dot(result, LUMA);
            float soft = clamp(br - pc.threshold + pc.knee, 0.0, 2.0 * pc.knee);
            soft       = soft * soft / (4.0 * pc.knee + 1e-4);
            result    *= max(soft, br - pc.threshold) / max(br, 1e-4);
            result     = max(result, 0.0);
        }
    }
    else
    {
        // Plain CoD 13-tap: center box 0.5, four outer boxes 0.125 each (weights sum to 1).
        result  = e * 0.125;
        result += (a + c + g + i) * 0.03125;
        result += (b + d + f + h) * 0.0625;
        result += (j + k + l + m) * 0.125;
    }

    u_Dst[tid.xy] = float4(result, 1.0);
}
