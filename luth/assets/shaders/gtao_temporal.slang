// GTAO temporal accumulation: reprojects the previous render's AO through the surface motion and blends it with
// the spatially denoised AO by sample count (1/n, floor 1/16), so the per-frame noise rotation averages out instead
// of reaching TAA (which an upscaler would not denoise). History taps whose stored view depth disagrees with this
// pixel's (disocclusion, a teleport, a moved object) are dropped; with none left the pixel restarts at n = 1.
// Depth cannot see an occluder that moved beside an unchanged surface. There the AO changes the same way over a whole
// neighbourhood, while noise changes it both ways: where the mean change stands out, the pixel forgets its samples.
// History texel: (ao, view-space depth, n, 0). Half-res like the AO.
[[vk::binding(0, 0)]] Sampler2D u_SpatialAO;     // gtao_denoise output, this render
[[vk::binding(1, 0)]] Sampler2D u_LinearDepth;   // half-res view depth (gtao_depth_prefilter)
[[vk::binding(2, 0)]] Sampler2D u_Motion;        // full-res slim motion: curr - prev NDC, de-jittered
[[vk::binding(3, 0)]] [[vk::image_format("rgba16f")]] RWTexture2D<float4> u_HistoryPrev;
[[vk::binding(4, 0)]] [[vk::image_format("rgba16f")]] RWTexture2D<float4> u_HistoryCurr;
[[vk::binding(5, 0)]] [[vk::image_format("r8")]]      RWTexture2D<float>  u_FinalAO;

struct PC
{
    uint  historyValid;   // 0: the view reset this render (ViewHistory), or temporal accumulation is off
    float maxSamples;     // n cap: the slowest blend is 1 / maxSamples
    float depthTolerance; // relative view-depth difference beyond which a history tap is another surface
    float changeSigma;    // mean AO change that counts, in standard deviations of the neighbourhood; 0 = never
};
[[vk::push_constant]] PC pc;

static const float AO_CHANGE_MIN  = 0.01;   // mean change beyond the noise allowance: none of the history is dropped,
static const float AO_CHANGE_FULL = 0.03;   // and all but AO_CHANGE_N samples
static const float AO_CHANGE_N    = 2.0;

// How far this render's AO left the history around the pixel: 0 = noise, 1 = an occluder moved. prev is the history
// texel the pixel came from; its neighbours moved alike, or their depth tells them apart.
float OccluderChange(int2 coord, int2 prev, int2 size, float z)
{
    float m1 = 0.0, m2 = 0.0, w = 0.0;
    for (int y = -2; y <= 2; ++y)
    for (int x = -2; x <= 2; ++x)
    {
        const int2   q  = clamp(coord + int2(x, y), int2(0), size - 1);
        const float  zq = u_LinearDepth.Load(int3(q, 0)).r;
        const float4 hs = u_HistoryPrev[clamp(prev + int2(x, y), int2(0), size - 1)];
        const float  tolerance = pc.depthTolerance * max(z, 1e-3);
        if (hs.z <= 0.0 || abs(zq - z) > tolerance || abs(hs.y - zq) > tolerance) continue;
        const float d = u_SpatialAO.Load(int3(q, 0)).r - hs.x;
        m1 += d; m2 += d * d; w += 1.0;
    }
    if (w < 1.0) return 0.0;
    m1 /= w; m2 /= w;
    const float change = abs(m1) - pc.changeSigma * sqrt(max(m2 - m1 * m1, 0.0));
    return saturate((change - AO_CHANGE_MIN) / (AO_CHANGE_FULL - AO_CHANGE_MIN));
}

[shader("compute")]
[numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID)
{
    const int2 coord = int2(tid.xy);
    uint w, h; u_SpatialAO.GetDimensions(w, h);
    const int2 size = int2(w, h);
    if (any(coord >= size)) return;

    const float ao = u_SpatialAO.Load(int3(coord, 0)).r;
    const float z  = u_LinearDepth.Load(int3(coord, 0)).r;
    const float2 uv     = (float2(coord) + 0.5) / float2(size);
    const float2 prevUv = uv - u_Motion.SampleLevel(uv, 0.0).rg * 0.5;

    float history = 0.0, prevN = 0.0, wSum = 0.0;
    if (pc.historyValid != 0u && all(prevUv >= 0.0) && all(prevUv <= 1.0))
    {
        // Bilinear over the four history texels, each kept only if it saw the same surface.
        const float2 p  = prevUv * float2(size) - 0.5;
        const int2   i0 = int2(floor(p));
        const float2 f  = p - floor(p);
        const float  bw[4] = { (1.0 - f.x) * (1.0 - f.y), f.x * (1.0 - f.y), (1.0 - f.x) * f.y, f.x * f.y };
        const int2   off[4] = { int2(0, 0), int2(1, 0), int2(0, 1), int2(1, 1) };
        for (int t = 0; t < 4; ++t)
        {
            const float4 hs = u_HistoryPrev[clamp(i0 + off[t], int2(0), size - 1)];
            const float  wt = (hs.z > 0.0 && abs(hs.y - z) <= pc.depthTolerance * max(z, 1e-3)) ? bw[t] : 0.0;
            history += hs.x * wt;
            prevN   += hs.z * wt;
            wSum    += wt;
        }
    }

    // A partly rejected footprint keeps the surviving taps' mean; prevN, weighted by the surviving bilinear weight,
    // shrinks with it, so a half-disoccluded pixel converges faster than a fully reprojected one.
    const bool  keep   = wSum > 1e-3;
    float n      = 1.0;
    float result = ao;
    if (keep)
    {
        n = min(prevN + 1.0, pc.maxSamples);
        if (pc.changeSigma > 0.0)
            n = min(n, lerp(pc.maxSamples, AO_CHANGE_N, OccluderChange(coord, int2(floor(prevUv * float2(size))), size, z)));
        result = lerp(history / wSum, ao, 1.0 / n);
    }
    u_HistoryCurr[coord] = float4(result, z, n, 0.0);
    u_FinalAO[coord]     = result;
}
