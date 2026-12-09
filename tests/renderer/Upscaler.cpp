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

TEST_CASE("upscaler: a static point seen by a moving camera has no object motion 1 km from the origin")
{
    // float32 twins of the raster (slim G-buffer motion and depth) and of ObjectMotion in taa_resolve.slang.
    const Vec2 size(1920.0f, 1080.0f);
    const Mat4 proj = Math::Perspective(Math::Radians(60.0f), size.x / size.y, 0.01f, 1000.0f);
    auto rel = [&](const Mat4& v) { return Mat4(DMat4(proj) * DMat4(Mat3(v))); };

    f32 worst = 0.0f, worstAbsolute = 0.0f;
    for (int step = 0; step < 64; ++step)   // the view's translation rounds differently at every pose
    {
        const Vec3 eye0 = Vec3(800.0f, 1.6f, 600.0f) + Vec3(0.1f, 0.01f, -0.03f) * static_cast<f32>(step);
        const Vec3 eye1 = eye0 + Vec3(0.1f, 0.01f, -0.03f);   // 6 m/s at 60 Hz
        const Mat4 view0 = Math::LookAt(eye0, eye0 + Vec3(0.3f, -0.1f, -1.0f), Vec3(0.0f, 1.0f, 0.0f));
        const Mat4 view1 = Math::LookAt(eye1, eye1 + Vec3(0.32f, -0.1f, -1.0f), Vec3(0.0f, 1.0f, 0.0f));
        const Mat4 rel0 = rel(view0), rel1 = rel(view1);

        const Mat4 relative = TAA::CameraReprojection(rel0, eye0, rel1, eye1);
        const Mat4 absolute = Mat4(DMat4(proj * view0) * Math::Inverse(DMat4(proj * view1)));   // the failing control

        for (f32 depth : { 1.0f, 3.0f, 10.0f, 30.0f })
            for (f32 x = -0.4f; x <= 0.4f; x += 0.1f)
                for (f32 y = -0.2f; y <= 0.2f; y += 0.1f)
                {
                    const Vec3 p = eye1 + Vec3(0.32f + x, -0.1f + y, -1.0f) * depth;
                    const Vec4 c = rel1 * Vec4(p - eye1, 1.0f), q = rel0 * Vec4(p - eye0, 1.0f);
                    const Vec3 ndc = Vec3(c) / c.w;
                    const Vec2 raster = Vec2(q) / q.w;
                    auto error = [&](const Mat4& m) {
                        const Vec4 r = m * Vec4(ndc, 1.0f);
                        return Math::Length((Vec2(r) / r.w - raster) * 0.5f * size);
                    };
                    worst         = Math::Max(worst, error(relative));
                    worstAbsolute = Math::Max(worstAbsolute, error(absolute));
                }
    }
    MESSAGE("worst px: relative ", worst, ", absolute ", worstAbsolute);
    CHECK(worst < 0.05f);
    CHECK(worstAbsolute > 50.0f * worst);   // about 0.25 px here, which taa_resolve.slang takes for a moving object
}
