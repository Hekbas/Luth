// Auto-exposure meter: histogram of log2 scene luminance (absolute nits) over the image the post chain reads.
// Each bin keeps a count and the summed position of its samples inside the bin, so a bin's mean is exact and a
// uniform field meters to its own luminance, not to a bin centre. Black and non-finite pixels are not metered.
// see arch/rendering-pipeline.md "Auto exposure"
import finite;

[[vk::binding(0, 0)]] Sampler2D u_Src;

static const uint BINS = 256;
static const uint FRACTION_SCALE = 63;   // keeps 8K x 63 inside 32 bits

struct PC
{
    uint* counts;          // BINS counts, then BINS position sums
    float invPreExposure;  // the stored image is pre-exposed
    float minLog2;         // log2 nits of bin 0's lower edge
    float binsPerStop;
    uint  _pad;
};
[[vk::push_constant]] PC pc;

groupshared uint gsCount[BINS];
groupshared uint gsFraction[BINS];

[shader("compute")]
[numthreads(16, 16, 1)]
void main(uint3 tid : SV_DispatchThreadID, uint gi : SV_GroupIndex)
{
    gsCount[gi] = 0u;
    gsFraction[gi] = 0u;
    GroupMemoryBarrierWithGroupSync();

    uint w, h; u_Src.GetDimensions(w, h);
    if (tid.x < w && tid.y < h)
    {
        const float lum = dot(Finite(u_Src.Load(int3(int2(tid.xy), 0)).rgb), float3(0.2126, 0.7152, 0.0722));
        if (lum > 0.0)
        {
            const float p = clamp((log2(lum * pc.invPreExposure) - pc.minLog2) * pc.binsPerStop, 0.0, float(BINS) - 0.001);
            const uint  b = uint(p);
            InterlockedAdd(gsCount[b], 1u);
            InterlockedAdd(gsFraction[b], uint(frac(p) * float(FRACTION_SCALE) + 0.5));
        }
    }
    GroupMemoryBarrierWithGroupSync();

    if (gsCount[gi] > 0u)
    {
        InterlockedAdd(pc.counts[gi], gsCount[gi]);
        InterlockedAdd(pc.counts[BINS + gi], gsFraction[gi]);
    }
}
