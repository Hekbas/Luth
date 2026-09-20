// Shared colour science: luminance, transfer functions, gamut conversion and the engine's one display transform
// (AgX). Every pass that turns scene radiance into display codes goes through DisplayTransform so the composite,
// the frame-debugger preview and any later HDR path agree. see arch/rendering-pipeline.md "Units and exposure"

public float Luminance709(float3 c) { return dot(c, float3(0.2126, 0.7152, 0.0722)); }

// Exact IEC 61966-2-1 piecewise sRGB.
public float3 SrgbOetf(float3 l)
{
    l = max(l, float3(0.0));
    return select(l <= 0.0031308, l * 12.92, 1.055 * pow(l, float3(1.0 / 2.4)) - 0.055);
}
public float3 SrgbEotf(float3 v)
{
    v = max(v, float3(0.0));
    return select(v <= 0.04045, v / 12.92, pow((v + 0.055) / 1.055, float3(2.4)));
}

// Display encodes. Pure 2.2 matches most SDR monitors and is the exact inverse of AgX's internal decode;
// piecewise sRGB is the explicit alternative (DisplayTransfer setting).
public static const int TRANSFER_GAMMA22 = 0;
public static const int TRANSFER_SRGB    = 1;
public float3 DisplayEncode(float3 displayLinear, int transfer)
{
    displayLinear = saturate(displayLinear);
    return (transfer == TRANSFER_SRGB) ? SrgbOetf(displayLinear) : pow(displayLinear, float3(1.0 / 2.2));
}

// Row-vector convention: mul(v, M). invariant: every matrix maps grey to grey, i.e. each column sums to 1; the
// harness neutral-ramp fixture (common/harness_inject, mode 2) fails if one is transposed.
static const float3x3 Rec709ToRec2020 = float3x3(
    float3(0.6274039, 0.0690973, 0.0163914),
    float3(0.3292830, 0.9195404, 0.0880133),
    float3(0.0433131, 0.0113623, 0.8955953));
static const float3x3 Rec2020ToRec709 = float3x3(
    float3( 1.6604910, -0.1245505, -0.0181508),
    float3(-0.5876411,  1.1328999, -0.1005789),
    float3(-0.0728499, -0.0083494,  1.1187297));
static const float3x3 AgXInset = float3x3(
    float3(0.856627153315983,  0.137318972929847,  0.11189821299995),
    float3(0.0951212405381588, 0.761241990602591,  0.0767994186031903),
    float3(0.0482516061458583, 0.101439036467562,  0.811302368396859));
static const float3x3 AgXOutset = float3x3(
    float3( 1.1271005818144368,   -0.1413297634984383,  -0.14132976349843826),
    float3(-0.11060664309660323,   1.157823702216272,   -0.11060664309660294),
    float3(-0.016493938717834573, -0.016493938717834257, 1.2519364065950405));
static const float AgxMinEv = -12.47393;
static const float AgxMaxEv = 4.026069;

// Wrensch polynomial fit of the Blender 4 AgX sigmoid.
float3 AgxSigmoid(float3 x)
{
    float3 x2 = x * x;
    float3 x4 = x2 * x2;
    return 15.5 * x4 * x2 - 40.14 * x4 * x + 31.96 * x4 - 6.868 * x2 * x + 0.4298 * x2 + 0.1191 * x - 0.00232;
}

float3 AgxLookPunchy(float3 v)
{
    const float luma = dot(v, float3(0.2126, 0.7152, 0.0722));
    v = pow(v, float3(1.35));   // slope 1.0, power 1.35
    return luma + 1.4 * (v - luma);
}

public static const int LOOK_NONE   = 0;
public static const int LOOK_PUNCHY = 1;

// Scene-referred exposed Rec.709 radiance -> display-linear Rec.709, relative to paper white. peakRatio is the
// display peak over paper white: 1 for SDR (the Blender AgX range exactly); above 1 the log window grows at the
// top by log2(peakRatio) stops and the output scales to the peak, the hook an HDR swapchain needs. AgX is
// defined on Rec.2020 primaries, hence the wrap around the inset and outset.
public float3 AgX(float3 color, int look, float peakRatio)
{
    const float headroom = log2(max(peakRatio, 1.0));
    const float maxEv    = AgxMaxEv + headroom;
    color = mul(color, Rec709ToRec2020);
    color = mul(color, AgXInset);
    color = max(color, float3(1e-10));
    color = clamp((log2(color) - AgxMinEv) / (maxEv - AgxMinEv), 0.0, 1.0);
    color = AgxSigmoid(color);
    if (look == LOOK_PUNCHY) color = AgxLookPunchy(color);
    color = mul(color, AgXOutset);
    color = pow(max(color, float3(0.0)), float3(2.2));   // the sigmoid lives in a 2.2-encoded space
    color = mul(color, Rec2020ToRec709);
    return saturate(color) * max(peakRatio, 1.0);
}

// Scene-referred grade, before the curve: contrast pivots on mid grey in log2 (on luminance, so hue is kept)
// and saturation lerps toward luminance. Identity at contrast 1, saturation 1.
public float3 SceneGrade(float3 color, float contrast, float saturation)
{
    const float l = Luminance709(color);
    if (contrast != 1.0 && l > 1e-6)
        color *= (0.18 * pow(l / 0.18, contrast)) / l;
    return max(lerp(float3(Luminance709(color)), color, saturation), float3(0.0));
}

// The display transform: grade, curve, encode. Returns encoded display codes in [0, 1] (SDR).
public float3 DisplayTransform(float3 exposed, int look, float contrast, float saturation, float peakRatio, int transfer)
{
    const float3 displayLinear = AgX(SceneGrade(exposed, contrast, saturation), look, peakRatio);
    return DisplayEncode(displayLinear / max(peakRatio, 1.0), transfer);
}
