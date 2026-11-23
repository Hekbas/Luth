// Synthetic HDR inputs for the display-chain fixtures (HarnessRenderSettings::inject). Evaluated in place
// of scene colour by the bloom prefilter and the composite, so the whole post chain sees one known image.
// Mode 1: uniform field L = 1. Mode 2: neutral ramp, 16 stops centred on 18% grey at uv.x = 0.5.
// Mode 3: the same ramp in six saturated hue bands (R Y G C B M) of equal luminance per column.
public float3 HarnessInjectPattern(int mode, float2 uv)
{
    if (mode == 1) return float3(1.0, 1.0, 1.0);

    const float L = 0.18 * exp2(lerp(-8.0, 8.0, saturate(uv.x)));
    if (mode == 2) return float3(L, L, L);

    const float3 hues[6] = { float3(1, 0, 0), float3(1, 1, 0), float3(0, 1, 0),
                             float3(0, 1, 1), float3(0, 0, 1), float3(1, 0, 1) };
    const float3 h = hues[clamp(int(uv.y * 6.0), 0, 5)];
    return h * (L / dot(h, float3(0.2126, 0.7152, 0.0722)));
}

// Finite-scrub gate input (HarnessRenderSettings::injectNonFinite): 1 NaN, 2 +Inf, 3 finite zeros (the control).
public float3 HarnessNonFinite(int mode)
{
    if (mode == 1) return float3(asfloat(0x7FC00000u));
    if (mode == 2) return float3(asfloat(0x7F800000u));
    return float3(0.0);
}

// The injected block: 4x4 texels at the view centre.
public bool HarnessNonFiniteBlock(int2 pixel, int2 size)
{
    const int2 o = pixel - (size / 2 - 2);
    return all(o >= 0) && all(o < 4);
}
