// Clamped-energy accounting. Each path has exactly one declared firefly clamp; it reports the luminance it saw
// and the luminance it removed, so the bias a clamp introduces is a logged number, not a guess. Values are
// pre-exposed, so the fraction is exposure-independent. Layout per path: { seen u64, removed u64 } in 1/256
// units, 64-bit counts emulated with a carry into the high word (no int64 atomics on the device).
// GlobalSubsystem binds this view's slot at Set 0 binding 8 and reads it back MAX_FRAMES_IN_FLIGHT later.

[[vk::binding(8, 0)]] RWByteAddressBuffer g_ClampStats;

public static const uint CLAMP_DI_SPEC = 0u;
public static const uint CLAMP_GI      = 1u;
public static const uint CLAMP_REFL    = 2u;
public static const uint CLAMP_PT      = 3u;
public static const uint CLAMP_CACHE   = 4u;

void ClampStatsAdd64(uint offset, uint v)
{
    if (v == 0u) return;
    uint old;
    g_ClampStats.InterlockedAdd(offset, v, old);
    if (old + v < old) g_ClampStats.InterlockedAdd(offset + 4u, 1u, old);   // carry
}

// Call from every lane that evaluated the clamp (pass 0 when nothing was removed). Wave-reduced first so the
// atomics cost one pair per wave.
public void ReportClamp(uint path, float seenLum, float removedLum)
{
    // isnan guard: max() leaves a NaN undefined in SPIR-V, and uint(NaN) is undefined too.
    const float seen    = WaveActiveSum(isnan(seenLum)    ? 0.0 : max(seenLum, 0.0));
    const float removed = WaveActiveSum(isnan(removedLum) ? 0.0 : max(removedLum, 0.0));
    if (WaveIsFirstLane())
    {
        ClampStatsAdd64(path * 16u,      uint(min(seen    * 256.0, 4.0e9)));
        ClampStatsAdd64(path * 16u + 8u, uint(min(removed * 256.0, 4.0e9)));
    }
}

// Luminance-preserving-hue clamp to `cap` that reports what it removed. cap <= 0 disables the clamp (still
// counts what it saw).
public float3 ClampAndReport(uint path, float3 v, float lum, float cap)
{
    float removed = 0.0;
    if (cap > 0.0 && lum > cap) { v *= cap / lum; removed = lum - cap; }
    ReportClamp(path, lum, removed);
    return v;
}
