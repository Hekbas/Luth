// Radiance cache resolve: folds the frame's accumulated samples into each entry as a running mean whose history
// weight is capped at `window` updates (a light change settles within the window; decay counts updates, not time),
// converts exposed to absolute radiance, evicts entries no path reached for `staleMax` updates, and clears the
// accumulation for the next update. One thread per entry. see arch/rendering-pipeline.md
static const float CACHE_RADIANCE_SCALE = 256.0;   // radiance_cache.slang

struct PC
{
    uint64_t* keys;
    uint4*    accum;
    uint4*    resolved;
    uint      capacity;
    uint      window;          // accumulation frames (<= 255)
    uint      staleMax;        // updates without samples before eviction (<= 255)
    float     invPreExposure;  // the updating view's exposed -> absolute
    uint      resetHistory;    // 1 after a lighting change: every entry restarts from this update's samples
    uint      _pad;
};
[[vk::push_constant]] PC pc;

[shader("compute")]
[numthreads(256, 1, 1)]   // 2^22 entries / 256 stays under the 65535 group limit
void main(uint3 tid : SV_DispatchThreadID)
{
    const uint i = tid.x;
    if (i >= pc.capacity || pc.keys[i] == 0ull) return;

    const uint4 acc = pc.accum[i];
    uint4 e = pc.resolved[i];
    uint samples = e.w & 0xFFFFu, frames = (e.w >> 16) & 0xFFu, stale = e.w >> 24;
    // A lighting change: old light must not survive in entries no path reaches (they turn untrusted until sampled).
    if (pc.resetHistory != 0u) { samples = 0u; frames = 0u; }

    // invariant: frames count updates, sampled or not (SHaRC), so the window is time: a sparsely sampled entry's
    // history ages while it waits, and its next sample is not outweighed by samples many updates old.
    frames = min(frames + 1u, 255u);
    if (acc.w == 0u)
    {
        if (++stale >= pc.staleMax)
        {
            pc.keys[i] = 0ull;
            pc.resolved[i] = uint4(0u);
        }
        else pc.resolved[i].w = samples | (frames << 16) | (stale << 24);
        return;
    }

    float prevN = float(samples);
    if (frames > pc.window) { prevN *= float(pc.window) / float(frames); frames = pc.window; }
    const float curN = float(acc.w);
    const float3 cur = float3(acc.xyz) / (CACHE_RADIANCE_SCALE * curN) * pc.invPreExposure;
    const float3 prev = asfloat(e.xyz);
    const float3 L = (prev * prevN + cur * curN) / (prevN + curN);
    const uint total = min(uint(prevN + curN + 0.5), 0xFFFFu);

    pc.resolved[i] = uint4(asuint(L), total | (frames << 16));
    pc.accum[i] = uint4(0u);
}
