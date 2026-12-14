// Post-process composite: chromatic aberration + bloom + exposure correction + vignette + the display transform
// (scene grade, AgX, encode; common/color) + grain + dither. Standalone Set 0 (own PostProcessUBO at b2).
import harness_inject;
import color;
import finite;

[[vk::binding(0, 0)]] Sampler2D u_SceneColor;   // HDR
[[vk::binding(1, 0)]] Sampler2D u_BloomColor;

struct PostProcessUBO
{
    float bloomThreshold, bloomIntensity, exposure, contrast;
    float saturation; int look; float vignetteAmount, vignetteHardness;   // look < 0: data view, no transform
    float grainAmount, peakRatio, chromaticAberration, time;              // peakRatio: display peak / paper white
    int   injectMode;    // harness synthetic input (common/harness_inject); 0 = scene colour
    uint  frameIndex;
    uint2 viewportSize;
    int   transfer;      // TRANSFER_GAMMA22 | TRANSFER_SRGB
    uint  noScrub;       // harness negative control: scene colour keeps NaN/Inf
    uint2 exposureState; // auto exposure: address (lo, hi) of this frame's adapted state; 0 = `exposure` applies
};
[[vk::binding(2, 0)]] ConstantBuffer<PostProcessUBO> pp;

struct FIn { [[vk::location(0)]] float2 uv; };

// R2 quasi-random value per pixel, varied per frame (Roberts; the same sequence the fog's blue-noise bake
// uses). Low-discrepancy so the dither reads as fine grain, not clumped white noise.
float R2Noise(float2 p, uint frame)
{
    const float f = float(frame & 1023u) * 0.61803398875;
    return frac(dot(p, float2(0.75487766625, 0.56984029100)) + 0.5 + f);
}

[shader("fragment")]
float4 main(FIn i) : SV_Target
{
    float2 uv = i.uv;

    // Debug shade modes write display-ready DATA (encoded normals, IDs, [0,1] channels) into
    // SceneColor; a negative look means "skip bloom + grade + curve, just encode".
    if (pp.look < 0)
        return float4(DisplayEncode(u_SceneColor.Sample(uv).rgb, pp.transfer), 1.0);

    float3 color;
    if (pp.injectMode != 0)
    {
        color = HarnessInjectPattern(pp.injectMode, uv);
    }
    else if (pp.chromaticAberration > 0.0)
    {
        float2 dir = uv - float2(0.5);
        float2 offset = dir * length(dir) * pp.chromaticAberration;
        color.r = u_SceneColor.Sample(uv + offset).r;
        color.g = u_SceneColor.Sample(uv).g;
        color.b = u_SceneColor.Sample(uv - offset).b;
        if (pp.noScrub == 0u) color = Finite(color);
    }
    else
    {
        // A texel load, scrubbed: with TAA off this reads the raw scene colour, filtered when that is smaller.
        uint w, h; u_SceneColor.GetDimensions(w, h);
        if (all(uint2(w, h) == pp.viewportSize))
            color = u_SceneColor.Load(int3(min(int2(uv * float2(w, h)), int2(w, h) - 1), 0)).rgb;
        else
            color = u_SceneColor.SampleLevel(uv, 0.0).rgb;
        if (pp.noScrub == 0u) color = Finite(color);
    }

    // Without a bright-pass, bloom is the scattered fraction of a normalised point-spread: lerp, so a
    // uniform field returns itself. A thresholded bloom holds only the highlights, so it adds; a lerp
    // would darken everything below the threshold.
    if (pp.bloomIntensity > 0.0)
    {
        const float3 bloom = u_BloomColor.Sample(uv).rgb;
        color = pp.bloomThreshold > 0.0 ? color + bloom * pp.bloomIntensity
                                        : lerp(color, bloom, pp.bloomIntensity);
    }

    float exposure = pp.exposure;
    if (any(pp.exposureState != uint2(0u)))
        exposure = ((float*)((uint64_t(pp.exposureState.y) << 32) | uint64_t(pp.exposureState.x)))[1];   // displayScale
    color *= exposure;

    // Vignette is a lens falloff, so it scales scene radiance before the curve; after it, it would also
    // bend the tone curve's contrast toward the corners.
    if (pp.vignetteAmount > 0.0)
    {
        float dist = length(uv - float2(0.5)) * 1.414;
        float vig = smoothstep(1.0 - pp.vignetteHardness, 1.0, dist);
        color *= 1.0 - vig * pp.vignetteAmount;
    }

    // One display transform: scene grade, AgX, encode. Grain and dither act on the encoded value so their
    // amplitude is uniform in code values; dither is the last operation before the 8-bit store, triangular at
    // +/-1 LSB, and identical across channels so a neutral input stays neutral per pixel. The triangle is shaped
    // from one R2 draw: R2 is linear in its inputs, so the difference of two offset draws collapses to two
    // values per frame.
    color = DisplayTransform(color, pp.look, pp.contrast, pp.saturation, pp.peakRatio, pp.transfer);
    const float2 px = i.uv * float2(pp.viewportSize);
    if (pp.grainAmount > 0.0)
        color += (R2Noise(px + float2(97.0, 53.0), pp.frameIndex) - 0.5) * pp.grainAmount;
    const float t    = R2Noise(px, pp.frameIndex) * 2.0 - 1.0;
    const float tpdf = sign(t) * (1.0 - sqrt(1.0 - abs(t)));
    color += tpdf * (1.0 / 255.0);
    return float4(color, 1.0);
}
