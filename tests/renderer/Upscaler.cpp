#include <doctest/doctest.h>

#include "luth/renderer/TaaJitter.h"
#include "luth/renderer/settings/UpscalerSettings.h"

#include <cmath>

using namespace Luth;

TEST_CASE("upscaler: every preset gives an output pixel the same number of jittered samples")
{
    // out 2560 wide: samples per output pixel over one cycle = phases x (in / out)^2, 8 at Native.
    for (UpscalerPreset p : { UpscalerPreset::Native, UpscalerPreset::Quality, UpscalerPreset::Balanced, UpscalerPreset::Performance })
    {
        UpscalerSettings s;
        s.preset = p;
        const u32 out = 2560, in = static_cast<u32>(std::lround(out * s.Scale()));
        const f32 ratio   = static_cast<f32>(in) / static_cast<f32>(out);
        const f32 samples = TAA::PhaseCount(in, out) * ratio * ratio;
        CHECK(samples >= 7.9f);
        CHECK(samples < 8.5f);
    }
    CHECK(TAA::PhaseCount(960, 960) == 8);
    CHECK(TAA::PhaseCount(1707, 2560) == 18);
    CHECK(TAA::PhaseCount(1280, 2560) == 32);
}

TEST_CASE("upscaler: the N-phase sequence extends the legacy one and stays inside the pixel")
{
    for (u64 f = 0; f < 16; ++f)
    {
        const Vec2 a = TAA::SampleHalton(f), b = TAA::SampleHaltonN(f, 8);
        CHECK(std::abs(a.x - b.x) < 1e-6f);
        CHECK(std::abs(a.y - b.y) < 1e-6f);
    }
    for (u64 f = 0; f < 32; ++f)
    {
        const Vec2 j = TAA::SampleHaltonN(f, 32);
        CHECK(std::abs(j.x) <= 0.5f);
        CHECK(std::abs(j.y) <= 0.5f);
    }
}
