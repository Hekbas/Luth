#include "luthpch.h"
#include "luth/renderer/lighting/SkyExtraction.h"

#include <algorithm>
#include <cmath>
#include <vector>

namespace Luth::SkyExtraction
{
    static f32 Lum(const f32* p) { return 0.2126f * p[0] + 0.7152f * p[1] + 0.0722f * p[2]; }

    Vec3 TexelDirection(u32 x, u32 y, u32 width, u32 height)
    {
        const f32 phi   = ((x + 0.5f) / width - 0.5f) * Math::TwoPi<f32>;
        const f32 theta = ((y + 0.5f) / height - 0.5f) * Math::Pi<f32>;
        return Vec3(std::cos(theta) * std::cos(phi), std::sin(theta), std::cos(theta) * std::sin(phi));
    }

    ExtractedSun Extract(f32* rgba, u32 width, u32 height, f32 thresholdRatio, f32 maxAngleRad, f32 maxRadiusRad)
    {
        LH_PROFILE_FUNCTION();
        ExtractedSun sun;
        if (!rgba || width < 4 || height < 4 || thresholdRatio <= 0.0f) return sun;

        const size_t n = size_t(width) * height;
        std::vector<f32> lum(n);
        for (size_t i = 0; i < n; ++i) lum[i] = Lum(rgba + i * 4);

        std::vector<f32> sorted = lum;
        std::nth_element(sorted.begin(), sorted.begin() + n / 2, sorted.end());
        const f32 median = sorted[n / 2];
        if (median <= 0.0f) return sun;
        const f32 threshold = thresholdRatio * median;

        // Seed: brightest 3x3 mean, so a lone hot pixel cannot outrank the disk. u wraps; v clamps.
        auto at = [&](i32 x, i32 y) -> f32 {
            x = (x % i32(width) + i32(width)) % i32(width);
            y = std::clamp(y, 0, i32(height) - 1);
            return lum[size_t(y) * width + size_t(x)];
        };
        f32 best = 0.0f; u32 sx = 0, sy = 0;
        for (u32 y = 0; y < height; ++y)
            for (u32 x = 0; x < width; ++x)
            {
                if (lum[size_t(y) * width + x] <= threshold) continue;
                f32 s = 0.0f;
                for (i32 dy = -1; dy <= 1; ++dy)
                    for (i32 dx = -1; dx <= 1; ++dx) s += at(i32(x) + dx, i32(y) + dy);
                if (s > best) { best = s; sx = x; sy = y; }
            }
        if (best <= 0.0f) return sun;

        // Flood the connected region above the threshold, bounded to maxAngle around the seed.
        const Vec3   seedDir = TexelDirection(sx, sy, width, height);
        const f32    cosMax  = std::cos(maxAngleRad);
        const f64    dPhi    = Math::TwoPi<f64> / width, dTheta = Math::Pi<f64> / height;
        std::vector<u8> visited(n, 0);
        std::vector<std::pair<u32, u32>> stack{ { sx, sy } };
        visited[size_t(sy) * width + sx] = 1;
        f64 e[3] = {}, dirSum[3] = {}, omega = 0.0;
        std::vector<std::pair<size_t, Vec3>> touched;   // original texels, restored if the region is rejected
        while (!stack.empty())
        {
            const auto [x, y] = stack.back();
            stack.pop_back();
            const size_t i = size_t(y) * width + x;
            f32* p = rgba + i * 4;
            const Vec3 d = TexelDirection(x, y, width, height);
            const f64 dOmega = dPhi * dTheta * std::cos(((y + 0.5) / height - 0.5) * Math::Pi<f64>);
            const f32 keep = threshold / lum[i];
            touched.push_back({ i, Vec3(p[0], p[1], p[2]) });
            f64 removedLum = 0.0;
            for (int c = 0; c < 3; ++c)
            {
                const f64 removed = f64(p[c]) * (1.0 - keep);
                e[c] += removed * dOmega;
                p[c] *= keep;
            }
            removedLum = f64(lum[i] - threshold) * dOmega;
            for (int c = 0; c < 3; ++c) dirSum[c] += removedLum * d[c];
            omega += dOmega;

            for (i32 dy = -1; dy <= 1; ++dy)
                for (i32 dx = -1; dx <= 1; ++dx)
                {
                    const i32 ny = i32(y) + dy;
                    if (ny < 0 || ny >= i32(height)) continue;
                    const u32 nx = u32((i32(x) + dx + i32(width)) % i32(width));
                    const size_t j = size_t(ny) * width + nx;
                    if (visited[j] || lum[j] <= threshold) continue;
                    if (Math::Dot(TexelDirection(nx, u32(ny), width, height), seedDir) < cosMax) continue;
                    visited[j] = 1;
                    stack.push_back({ nx, u32(ny) });
                }
        }

        // A sun is compact. A region wider than maxRadius is a bright cloud, a softbox or a window: leave the
        // HDRI as authored rather than turn it into a hard-shadowing delta light.
        const f32 radius = f32(std::acos(std::clamp(1.0 - omega / Math::TwoPi<f64>, -1.0, 1.0)));
        const Vec3 dir{ f32(dirSum[0]), f32(dirSum[1]), f32(dirSum[2]) };
        // And it matters: a speck carrying less than half the illuminance of a median-bright sky (pi x median) is
        // a glint or a lamp in the photo, not something worth a shadow-casting light.
        const f64 eLum = 0.2126 * e[0] + 0.7152 * e[1] + 0.0722 * e[2];
        const bool tooWeak = eLum < 0.5 * Math::Pi<f64> * median;
        if (radius > maxRadiusRad || tooWeak || Math::Length(dir) <= 0.0f)
        {
            for (const auto& [i, v] : touched) { rgba[i * 4] = v.x; rgba[i * 4 + 1] = v.y; rgba[i * 4 + 2] = v.z; }
            LH_LOG(Renderer, info, "SkyExtraction: brightest region ({:.2f} deg, {:.3g} of a median sky's illuminance) "
                   "is not a sun; kept in the sky", Math::Degrees(radius), eLum / (Math::Pi<f64> * median));
            return sun;
        }
        sun.found         = true;
        sun.direction     = Math::Normalize(dir);
        sun.illuminance   = Vec3(f32(e[0]), f32(e[1]), f32(e[2]));
        sun.angularRadius = radius;
        sun.threshold     = threshold;
        return sun;
    }
}
