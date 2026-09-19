// SkyExtraction: the sun leaves the HDRI and reappears as an analytic light with exactly the energy it took.

#include <doctest/doctest.h>

#include "luth/renderer/lighting/SkyExtraction.h"

#include <cmath>
#include <vector>

using namespace Luth;

namespace
{
    constexpr u32 W = 512, H = 256;

    // Uniform sky of 1 plus a disk of radiance `sun` and radius `radius` around `dir`.
    std::vector<f32> SkyWithSun(Vec3 dir, f32 radius, f32 sun)
    {
        std::vector<f32> px(size_t(W) * H * 4, 1.0f);
        const f32 cosR = std::cos(radius);
        for (u32 y = 0; y < H; ++y)
            for (u32 x = 0; x < W; ++x)
                if (Math::Dot(SkyExtraction::TexelDirection(x, y, W, H), dir) >= cosR)
                    for (int c = 0; c < 3; ++c) px[(size_t(y) * W + x) * 4 + c] = sun;
        return px;
    }

    // Integral of luminance x solid angle over the whole map (the quantity extraction must conserve).
    f64 Energy(const std::vector<f32>& px)
    {
        f64 e = 0.0;
        for (u32 y = 0; y < H; ++y)
        {
            const f64 dOmega = (2.0 * 3.14159265358979) / W * 3.14159265358979 / H
                             * std::cos(((y + 0.5) / H - 0.5) * 3.14159265358979);
            for (u32 x = 0; x < W; ++x)
            {
                const f32* p = &px[(size_t(y) * W + x) * 4];
                e += (0.2126 * p[0] + 0.7152 * p[1] + 0.0722 * p[2]) * dOmega;
            }
        }
        return e;
    }
}

TEST_CASE("SkyExtraction: removed energy equals the returned sun, direction recovered")
{
    const Vec3 dir = Math::Normalize(Vec3(0.3f, 0.8f, -0.5f));
    std::vector<f32> px = SkyWithSun(dir, 0.04f, 2000.0f);
    const f64 before = Energy(px);

    const ExtractedSun sun = SkyExtraction::Extract(px.data(), W, H, 64.0f);
    REQUIRE(sun.found);
    const f64 after = Energy(px);
    const f64 sunLum = 0.2126 * sun.illuminance.x + 0.7152 * sun.illuminance.y + 0.0722 * sun.illuminance.z;
    CHECK(std::abs((after + sunLum) / before - 1.0) < 1e-5);
    CHECK(Math::Dot(sun.direction, dir) > 0.9999f);
    CHECK(sun.angularRadius == doctest::Approx(0.04).epsilon(0.1));
    // The residual sky is flat at the threshold: nothing bright is left for IBL or GI to double count.
    f32 peak = 0.0f;
    for (size_t i = 0; i < px.size(); i += 4) peak = std::max(peak, px[i + 1]);
    CHECK(peak <= sun.threshold * 1.0001f);
}

TEST_CASE("SkyExtraction: an overcast map and a disabled threshold extract nothing")
{
    std::vector<f32> flat(size_t(W) * H * 4, 1.0f);
    CHECK_FALSE(SkyExtraction::Extract(flat.data(), W, H, 64.0f).found);
    std::vector<f32> px = SkyWithSun(Vec3(0, 1, 0), 0.04f, 2000.0f);
    CHECK_FALSE(SkyExtraction::Extract(px.data(), W, H, 0.0f).found);
}

TEST_CASE("SkyExtraction: a wide bright region is not a sun and is left untouched")
{
    std::vector<f32> px = SkyWithSun(Vec3(0, 1, 0), 0.15f, 500.0f);   // ~8.6 deg: a cloud or a softbox
    const std::vector<f32> before = px;
    CHECK_FALSE(SkyExtraction::Extract(px.data(), W, H, 64.0f).found);
    CHECK(px == before);
}

TEST_CASE("SkyExtraction: a tiny glint is not a sun")
{
    std::vector<f32> px = SkyWithSun(Vec3(1, 0, 0), 0.004f, 200.0f);   // a few texels, far below the sky's energy
    CHECK_FALSE(SkyExtraction::Extract(px.data(), W, H, 64.0f).found);
}
