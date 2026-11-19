// Temporal resolve, two kernels. Jittered (TAAU): internal-extent samples weighted by their true sub-pixel distance
// to the output pixel, blended into an output-extent history by its accumulated sample count (history alpha).
// Legacy: Karis14 YCoCg-clip TAA at one extent. 3x3 -> YCoCg -> rounded min/max -> chroma narrow -> closest-depth
// motion (matrix-reprojected sky fallback) -> off-screen reject -> Catmull-Rom history + NaN sanitize ->
// clip_aabb -> luma feedback -> Karis 1/(1+luma)-weighted HDR blend. see arch/rendering-pipeline.md
import taa;
import finite;

[[vk::binding(0, 0)]] Sampler2D currentColor;
[[vk::binding(1, 0)]] Sampler2D motionVectors;
[[vk::binding(2, 0)]] Sampler2D historyPrev;
[[vk::binding(3, 0)]] Sampler2D sceneDepth;
[[vk::binding(4, 0)]] Sampler2D reactiveMask;   // transparent share the motion vectors miss
[[vk::binding(5, 0)]] Sampler2D highlightPrev;  // held highlight: luma, its surface's view depth, longest gap, age (< 0: an object moves here)

struct PC
{
    float4x4 skyReproj;      // un-jittered prevVP * inv(currVP); reprojects depth == 1 (no raster motion)
    float    temporalAlpha;
    float    historyScale;   // preExposure / last frame's: the history is stored pre-exposed
    uint     historyValid;   // 0: the view reset this render (ViewHistory); no history to blend
    uint     noClip;         // harness negative control: blend the history unclamped (it must ghost)
    uint     noScrub;        // harness negative control: current taps keep NaN/Inf
    uint     jittered;
    float    jitterX, jitterY;   // current jitter (px): texel t holds the scene at t + 0.5 + jitter
    uint     reactiveValid;
    uint     jitterCycle;        // phases in the jitter sequence
    float    depthA, depthB;     // depth = A + B / view depth; B == 0: no parallax test (orthographic, harness control)
};
[[vk::push_constant]] PC taa;

struct FIn { [[vk::location(0)]] float2 uv; };
struct FOut
{
    [[vk::location(0)]] float4 color     : SV_Target0;
    [[vk::location(1)]] float4 highlight : SV_Target1;
};

// Kernel widths as exp(-k d^2). Output: d in output pixels, narrow enough to resolve detail the internal grid
// aliases. Fill: d in internal pixels, a smooth spatial upscale for pixels with no history yet.
static const float TAAU_K_OUTPUT = 4.0;
static const float TAAU_K_FILL   = 1.5;
static const float TAAU_FILL_MIN = 0.25;   // sample count below which the fill estimate carries the rest
// Mean of one native frame's kernel weight sum (pi / K_OUTPUT): turns temporalAlpha into a sample-count cap.
static const float TAAU_FRAME_WEIGHT = 0.785;
static const float TAAU_STILL_CLIP = 0.2;
static const float REACTIVE_MAX = 0.9;
// Highlights: a light thinner than a texel is missing from most frames' samples, and clipping to those frames erases it.
// Its luma is held for as long as it has recently gone unsampled, at most one jitter cycle (every sub-pixel position
// tried): a light that most frames hit is let go at once when it moves or turns off.
static const float HIGHLIGHT_ISOLATED = 2.0;   // times the mean of the other 8 samples to count as one
static const float HIGHLIGHT_STRONG   = 4.0;   // above this the pixel also averages over twice the samples
static const float HIGHLIGHT_REFRESH  = 0.5;   // share of the held luma that renews it
static const float HIGHLIGHT_DRIFT    = 0.5;   // output pixels its surface may part from this pixel since it was last hit
static const float OBJECT_MOVES       = 0.25;  // output pixels a frame

// Screen motion of texel t beyond what the camera explains, in output pixels.
float ObjectMotion(int2 t, float2 inSize, float2 outSize)
{
    const float depth = sceneDepth.Load(int3(t, 0)).r;
    if (depth >= 1.0) return 0.0;
    const float2 uv = (float2(t) + 0.5 + float2(taa.jitterX, taa.jitterY)) / inSize;
    const float4 q  = mul(taa.skyReproj, float4(uv * 2.0 - 1.0, depth, 1.0));
    if (q.w <= 0.0) return 1e3;
    const float2 cameraMotion = uv - ((q.xy / q.w) * 0.5 + 0.5);
    return length((motionVectors.Load(int3(t, 0)).rg * 0.5 - cameraMotion) * outSize);
}

// Where a surface seen through uv now was a render ago, given its view depth then; z becomes its depth now (0: behind
// the camera). Along the ray clip = w (ndc, A, 1) + (0, 0, B, 0), so the old depth fixes w.
float2 PreviousUv(float2 uv, inout float z)
{
    const float4 a = mul(taa.skyReproj, float4(uv * 2.0 - 1.0, taa.depthA, 1.0));
    const float4 b = mul(taa.skyReproj, float4(0.0, 0.0, taa.depthB, 0.0));
    const float  w = a.w > 1e-6 ? (z - b.w) / a.w : 0.0;
    const float2 prev = (w * a.xy + b.xy) / max(z, 1e-6) * 0.5 + 0.5;
    z = max(w, 0.0);
    return prev;
}

FOut ResolveJittered(float2 uv)
{
    uint w, h;   currentColor.GetDimensions(w, h);
    uint ow, oh; historyPrev.GetDimensions(ow, oh);
    const float2 inSize  = float2(w, h);
    const float2 outSize = float2(ow, oh);
    const float2 ratio   = outSize / inSize;
    const float2 p       = uv * inSize - float2(taa.jitterX, taa.jitterY);   // in the jittered texel grid
    const int2   c       = clamp(int2(floor(p)), int2(0), int2(w, h) - 1);

    // 1. One pass over the 3x3 internal samples: both reconstructions, colour bounds, closest depth, reactivity.
    float3 sumOut = float3(0.0), sumFill = float3(0.0), sum = float3(0.0);
    float3 lo = float3(1e9), hi = float3(-1e9);
    float  wOut = 0.0, wFill = 0.0, minDepth = 1e9, reactive = 0.0;
    int2   closest = c, brightest = c;
    for (int y = -1; y <= 1; ++y)
    for (int x = -1; x <= 1; ++x)
    {
        const int2 t = clamp(c + int2(x, y), int2(0), int2(w, h) - 1);
        float3 rgb = currentColor.Load(int3(t, 0)).rgb;
        if (taa.noScrub == 0u) rgb = Finite(rgb);
        const float3 ycc = RGB_YCoCg(rgb);
        const float2 d   = float2(t) + 0.5 - p;
        const float  a   = exp(-TAAU_K_OUTPUT * dot(d * ratio, d * ratio));
        const float  f   = exp(-TAAU_K_FILL * dot(d, d));
        sumOut  += ycc * a; wOut  += a;
        sumFill += ycc * f; wFill += f;
        sum += ycc;
        if (ycc.x > hi.x) brightest = t;
        lo = min(lo, ycc); hi = max(hi, ycc);
        const float z = sceneDepth.Load(int3(t, 0)).r;
        if (z < minDepth) { minDepth = z; closest = t; }
        if (taa.reactiveValid != 0u) reactive = max(reactive, reactiveMask.Load(int3(t, 0)).r);
    }
    const float3 fill = sumFill / wFill;

    // 2. Reprojection: the closest surface's motion, or the un-jittered camera pair where nothing rasterized.
    const float2 motion = motionVectors.Load(int3(closest, 0)).rg * 0.5;
    float2 prevUv = uv - motion;
    if (minDepth >= 1.0)
    {
        const float4 pC = mul(taa.skyReproj, float4(uv * 2.0 - 1.0, 1.0, 1.0));
        if (pC.w > 0.0) prevUv = (pC.xy / pC.w) * 0.5 + 0.5;
    }

    const float moved  = saturate(length((uv - prevUv) * outSize));
    const bool  onScreen = taa.historyValid != 0u && all(prevUv >= float2(0.0)) && all(prevUv <= float2(1.0));

    // 3. The held highlight. Moving objects and moving refractions never hold one: it would trail behind them.
    const float others = max((sum.x - hi.x) / 8.0, 1e-3);
    float       seen   = hi.x > HIGHLIGHT_ISOLATED * others ? hi.x : 0.0;
    if (seen > 0.0 && (reactive * moved > 0.1 || ObjectMotion(brightest, inSize, outSize) > OBJECT_MOVES)) seen = 0.0;
    const float cycle = float(taa.jitterCycle);
    const float seenZ = taa.depthB / min(sceneDepth.Load(int3(brightest, 0)).r - taa.depthA, -1e-9);
    float4 held = float4(seen, min(seenZ, 6e4), cycle, 0.0);   // a new one gets the benefit of the doubt: a whole cycle
    bool   vacated = false;   // another surface was here a render ago: whatever it left in the history goes at once
    if (onScreen)
    {
        const int2 hp   = clamp(int2(prevUv * outSize), int2(0), int2(ow, oh) - 1);   // never filtered: y is packed
        float4     prev = highlightPrev.Load(int3(hp, 0));
        prev.x *= taa.historyScale * (1.0 - reactive * moved);
        vacated = prev.w < 0.0;
        if (vacated) prev.w = -prev.w - 1.0;
        const float gap = prev.z;         // longest recent run of frames that missed it
        const float age = prev.w + 1.0;   // frames since one hit it, this one included
        // Parallax: a pixel the light just uncovered reprojects to where the light was. Its surface lands elsewhere now.
        if (prev.x > 0.0 && taa.depthB != 0.0)
        {
            const float2 from = PreviousUv(uv, prev.y);
            if (prev.y <= 0.0 || length((from - prevUv) * outSize) * age > HIGHLIGHT_DRIFT) { prev.x = 0.0; vacated = true; }
        }
        if (prev.x > 0.0 && seen >= HIGHLIGHT_REFRESH * prev.x)
            held = float4(max(seen, prev.x), held.y, max(age, gap - 1.0), 0.0);
        else if (prev.x > 0.0 && age <= min(gap + 1.0, cycle))
            held = float4(prev.x, prev.y, gap, age);
    }
    if (ObjectMotion(closest, inSize, outSize) > OBJECT_MOVES) held.w = -held.w - 1.0;

    // 4. History, clamped to the neighbourhood's colour bounds; n = samples it holds.
    const float nMax = TAAU_FRAME_WEIGHT * ratio.x / max(taa.temporalAlpha, 1e-3)
                     * (held.x > HIGHLIGHT_STRONG * others ? 2.0 : 1.0);
    float3 hist = fill;
    float  n    = 0.0;
    if (onScreen)
    {
        hist = RGB_YCoCg(SampleHistoryCatmullRom(historyPrev, prevUv, 1.0 / outSize) * taa.historyScale);
        n    = min(historyPrev.SampleLevel(prevUv, 0.0).a, nMax);
        if (any(isnan(hist)) || any(isinf(hist)) || isnan(n)) { hist = fill; n = 0.0; }
        if (taa.noClip == 0u)
        {
            // Per channel, not towards the box centre: with one bright sample in the box that centre is itself bright.
            float3 clipped = clamp(hist, lo, hi);
            if (hist.x > hi.x && held.x > hi.x) clipped = hist * min(held.x / hist.x, 1.0);
            // What the clip removed is evidence the history is stale: drop that share of its samples.
            const float stale = saturate(abs(hist.x - clipped.x) / max(max(abs(hist.x), abs(clipped.x)), 1e-3));
            n   *= (1.0 - stale * stale) * (1.0 - min(reactive, REACTIVE_MAX) * max(stale, moved));
            // A still pixel's sub-pixel detail is absent from most frames' 3x3 samples, so only pull it part of the way;
            // a real lighting change is large, and the sample count above already dropped it.
            hist = lerp(hist, clipped, vacated ? 1.0 : max(moved, lerp(TAAU_STILL_CLIP, 1.0, smoothstep(0.25, 0.75, stale))));
        }
    }

    // 5. Sample-count blend, linear: a tonemap weight would darken every pixel that mixes a light with its surround.
    const float  wPrior = max(TAAU_FILL_MIN - n - wOut, 0.0);
    const float3 cur    = wOut > 1e-5 ? sumOut / wOut : fill;
    const float3 result = (hist * n + cur * wOut + fill * wPrior) / max(n + wOut + wPrior, 1e-6);

    FOut o;
    o.color     = float4(max(YCoCg_RGB(result), float3(0.0)), min(n + wOut, nMax));
    o.highlight = held;
    return o;
}

[shader("fragment")]
FOut main(FIn i)
{
    if (taa.jittered != 0u) return ResolveJittered(i.uv);

    FOut o;
    o.highlight = float4(0.0);

    uint w, h; currentColor.GetDimensions(w, h);
    float2 invSize = 1.0 / float2(w, h);

    // 1. Closest-depth velocity dilation in 3x3.
    float2 closestUv = i.uv;
    float  minDepth  = 1e9;
    for (int y = -1; y <= 1; ++y)
    for (int x = -1; x <= 1; ++x)
    {
        float2 sUv = i.uv + float2(x, y) * invSize;
        float  d   = sceneDepth.Sample(sUv).r;
        if (d < minDepth) { minDepth = d; closestUv = sUv; }
    }
    float2 motion = motionVectors.Sample(closestUv).rg * 0.5;
    float2 prevUv = i.uv - motion;

    // Sky fallback: depth == 1 rasterizes no motion vector, so a rotating camera smears the skybox.
    // Reproject through the un-jittered VP pair instead; w <= 0 (behind camera) keeps the raster path.
    if (minDepth >= 1.0)
    {
        float4 pC = mul(taa.skyReproj, float4(i.uv * 2.0 - 1.0, 1.0, 1.0));
        if (pC.w > 0.0) prevUv = (pC.xy / pC.w) * 0.5 + 0.5;
    }

    // 2. 3x3 current neighbourhood in YCoCg + Blackman-Harris reconstructed center. Texel loads, each scrubbed
    //    finite: this is the upscaler input, so nothing non-finite reaches the history or bloom.
    const int2 pixel = int2(i.uv * float2(w, h));
    float3 ycc[9];
    float3 currentBH = float3(0.0);
    int idx = 0;
    for (int y = -1; y <= 1; ++y)
    for (int x = -1; x <= 1; ++x)
    {
        float3 rgb = currentColor.Load(int3(clamp(pixel + int2(x, y), int2(0), int2(w, h) - 1), 0)).rgb;
        if (taa.noScrub == 0u) rgb = Finite(rgb);
        ycc[idx]   = RGB_YCoCg(rgb);
        currentBH += ycc[idx] * k_BlackmanHarris3x3[idx];
        ++idx;
    }

    // 3. Rounded min/max (box + plus average).
    float3 minBox = ycc[0], maxBox = ycc[0];
    for (int j = 1; j < 9; ++j) { minBox = min(minBox, ycc[j]); maxBox = max(maxBox, ycc[j]); }
    float3 minPlus = min(min(min(min(ycc[4], ycc[1]), ycc[3]), ycc[5]), ycc[7]);
    float3 maxPlus = max(max(max(max(ycc[4], ycc[1]), ycc[3]), ycc[5]), ycc[7]);
    float3 aabbMin = 0.5 * (minBox + minPlus);
    float3 aabbMax = 0.5 * (maxBox + maxPlus);

    // 4. Chroma narrow.
    float chromaExtent = 0.25 * 0.5 * (aabbMax.x - aabbMin.x);
    float2 chromaCenter = ycc[4].yz;
    aabbMin.yz = chromaCenter - float2(chromaExtent);
    aabbMax.yz = chromaCenter + float2(chromaExtent);

    // 5. Off-screen UV rejection (disocclusion) and the view's reset: the current frame alone.
    if (taa.historyValid == 0u || prevUv.x < 0.0 || prevUv.x > 1.0 || prevUv.y < 0.0 || prevUv.y > 1.0)
    {
        o.color = float4(max(YCoCg_RGB(currentBH), float3(0.0)), 1.0);
        return o;
    }

    // 6. History: Catmull-Rom resample (bilinear-only resampling low-passes the EMA every frame), NaN/inf
    //    sanitize (a poisoned texel otherwise sticks in the feedback loop and spreads via the taps), clip.
    float3 historyYCC = RGB_YCoCg(SampleHistoryCatmullRom(historyPrev, prevUv, invSize) * taa.historyScale);
    if (any(isnan(historyYCC)) || any(isinf(historyYCC))) historyYCC = currentBH;
    float4 aabbCenter = float4(0.5 * (aabbMin + aabbMax), 1.0);
    float4 clipped    = taa.noClip != 0u ? float4(historyYCC, 1.0)
                                         : clip_aabb(aabbMin, aabbMax, float4(historyYCC, 1.0), aabbCenter);

    // 7. Luma-distance feedback weight (Karis anti-flicker).
    float lumCurr   = currentBH.x;
    float lumHist   = clipped.x;
    float lumDiff   = abs(lumCurr - lumHist);
    float lumScale  = max(max(lumCurr, lumHist), 0.2);
    float lumWeight = clamp(1.0 - lumDiff / lumScale, 0.0, 1.0);
    float feedback  = lerp(0.2, taa.temporalAlpha, lumWeight * lumWeight);

    // 8. Karis HDR anti-flicker blend: 1/(1+luma) tonemap weights keep a single bright HDR spike from
    //    dominating the linear EMA (unweighted, highlights pulse and sit above the stable mean).
    float wC = feedback         / (1.0 + max(currentBH.x, 0.0));
    float wH = (1.0 - feedback) / (1.0 + max(clipped.x, 0.0));
    float3 result = (currentBH * wC + clipped.xyz * wH) / max(wC + wH, 1e-6);
    // Clamp: chroma-narrowed clip + Catmull-Rom undershoot can go slightly negative, and this image
    // feeds bloom's Karis average + the next frame's history.
    o.color = float4(max(YCoCg_RGB(result), float3(0.0)), 1.0);
    return o;
}
