// Oracle self-test for the reference files every --compare gate reads: PFM must round-trip exactly, and the RGBE
// path's known low bias stays documented by a test rather than rediscovered in a gate reading.

#include <doctest/doctest.h>

#include "luth/resources/Image.h"
#include "luth/tools/ScreenshotHarness.h"

#include <filesystem>
#include <vector>

using namespace Luth;
namespace fs = std::filesystem;

namespace
{
    // Deterministic non-trivial HDR content: three decades of luminance, unequal channels, no exact powers of 2.
    std::vector<f32> MakeImage(u32 w, u32 h)
    {
        std::vector<f32> px(static_cast<size_t>(w) * h * 4);
        for (u32 y = 0; y < h; ++y)
            for (u32 x = 0; x < w; ++x)
            {
                f32* p = &px[(static_cast<size_t>(y) * w + x) * 4];
                const f32 base = 0.013f * static_cast<f32>(1 + x * 7 + y * 131);
                p[0] = base; p[1] = base * 0.61f; p[2] = base * 0.237f; p[3] = 1.0f;
            }
        return px;
    }

    double MeanRatio(const std::vector<f32>& a, const std::vector<f32>& b)
    {
        double sa = 0.0, sb = 0.0;
        for (size_t i = 0; i < a.size(); ++i)
            if ((i & 3u) != 3u) { sa += a[i]; sb += b[i]; }
        return sa / sb;
    }
}

TEST_CASE("Image: PFM reference round-trips bit-exact and keeps orientation [smoke]")
{
    constexpr u32 W = 37, H = 23;
    const std::vector<f32> src = MakeImage(W, H);
    const fs::path path = fs::temp_directory_path() / "luth_test_roundtrip.pfm";
    REQUIRE(ScreenshotHarness::WriteHdrFile(path, src.data(), W, H));

    const Image::LoadResultF img = Image::LoadHDR(path);
    REQUIRE(img.valid);
    REQUIRE(img.width == W);
    REQUIRE(img.height == H);
    CHECK(img.pixels == src);
    fs::remove(path);
}

TEST_CASE("Image: RGBE references read low, the bias PFM removes [smoke]")
{
    constexpr u32 W = 37, H = 23;
    const std::vector<f32> src = MakeImage(W, H);
    const fs::path path = fs::temp_directory_path() / "luth_test_roundtrip.hdr";
    REQUIRE(ScreenshotHarness::WriteHdrFile(path, src.data(), W, H));

    const Image::LoadResultF img = Image::LoadHDR(path);
    REQUIRE(img.valid);
    const double ratio = MeanRatio(img.pixels, src);
    // Mantissa truncation without re-centring: on average half an 8-bit LSB, more on the short-mantissa channels.
    CHECK(ratio < 0.999);
    CHECK(ratio > 0.98);
    fs::remove(path);
}
