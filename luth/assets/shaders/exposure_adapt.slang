// Auto-exposure adaptation: the trimmed mean of the histogram (exposure_histogram.slang) gives the target EV100, and
// the view's eye moves toward it. The state stays on the GPU for this frame's composite; the same values go to the
// CPU ring, which picks the pre-exposure of a later frame. see arch/rendering-pipeline.md "Auto exposure"
static const uint  BINS = 256;
static const float FRACTION_SCALE = 63.0;

struct ExposureState   // AutoExposureSubsystem.cpp
{
    float adaptedEV;
    float displayScale;   // what the composite multiplies the pre-exposed image by
    float _pad0, _pad1;
};

struct ExposureReadback   // Luth::AutoExposure::Readback
{
    float adaptedEV;
    float targetEV;
    uint  metered;        // pixels that were not black
    uint  renderIndex;    // written last in the struct: 0 = never written
};

struct PC
{
    ExposureState*    state;
    uint*             counts;
    ExposureReadback* readback;
    float minLog2;
    float binsPerStop;
    float lowFraction;      // metered share of the histogram, from dark to bright
    float highFraction;
    float log2MidGrey;      // log2(0.18 x 1.2): the metered mean lands on exposed 0.18
    float bias;             // stops, positive brightens
    float minEV;
    float maxEV;
    float fallbackEV;       // the eye when its state is void and there is nothing to meter
    float blendUp;          // 1 - exp(-dt x speed), target above the eye
    float blendDown;
    float displayGain;      // 2^compensation / (1.2 x pre-exposure)
    uint  flags;            // SNAP: go to the target at once; VOID: the state holds nothing from this view
    uint  renderIndex;
};
[[vk::push_constant]] PC pc;

static const uint SNAP = 1u, VOID = 2u;

[shader("compute")]
[numthreads(1, 1, 1)]
void main()
{
    uint total = 0u;
    for (uint i = 0u; i < BINS; ++i) total += pc.counts[i];

    const float prev    = pc.state.adaptedEV;
    const bool  hasPrev = (pc.flags & VOID) == 0u && prev == prev && abs(prev) < 1.0e4;
    float target = hasPrev ? prev : pc.fallbackEV;   // nothing to meter: the eye holds
    if (total > 0u)
    {
        const float lo = pc.lowFraction * float(total), hi = pc.highFraction * float(total);
        float below = 0.0, sum = 0.0, weight = 0.0;
        for (uint b = 0u; b < BINS; ++b)
        {
            const uint n = pc.counts[b];
            if (n == 0u) continue;
            const float take = min(below + float(n), hi) - max(below, lo);
            if (take > 0.0)
            {
                sum    += take * (float(b) + float(pc.counts[BINS + b]) / (FRACTION_SCALE * float(n)));
                weight += take;
            }
            below += float(n);
        }
        if (weight > 0.0)
        {
            const float meanLog2 = pc.minLog2 + sum / weight / pc.binsPerStop;
            target = clamp(meanLog2 - pc.log2MidGrey - pc.bias, pc.minEV, pc.maxEV);
        }
    }

    const float adapted = hasPrev && (pc.flags & SNAP) == 0u ? prev + (target - prev) * (target > prev ? pc.blendUp : pc.blendDown) : target;
    pc.state.adaptedEV    = adapted;
    pc.state.displayScale = pc.displayGain * exp2(-adapted);

    pc.readback.adaptedEV   = adapted;
    pc.readback.targetEV    = target;
    pc.readback.metered     = total;
    pc.readback.renderIndex = pc.renderIndex;
}
