#pragma once

#include "luth/core/types/LuthTypes.h"

#include <filesystem>

namespace Luth
{
    // Scores a rendered image against a reference. Both inputs are LINEAR radiance, RGBA32F, same size.
    //
    // Linear, not tonemapped, on purpose: ACES crushes a 500-nit firefly to white in the test AND the
    // reference, so a comparison of display-encoded images measures near-zero error in exactly the place
    // the complaint lives. The PNG a capture also writes is for human eyes; these numbers come off the
    // HDR scene colour. see the arc notes in docs/development
    namespace ImageMetrics
    {
        struct Result
        {
            u32 width = 0, height = 0;

            // Rousselle relative MSE: mean of (t-r)^2 / (r^2 + eps). Normalising by reference intensity
            // stops bright regions from owning the score, which plain MSE cannot avoid in HDR.
            f64 relMSE = 0.0;
            f64 mse    = 0.0;
            f64 psnr   = 0.0;   // dB against the reference's own peak luminance

            // Fireflies are SPARSE outliers, so a mean flattens them. These two are the numbers that
            // actually track "it sparkles": the tail of the per-pixel relative-error distribution.
            f64 p99RelErr  = 0.0;
            f64 p999RelErr = 0.0;
            f64 maxRelErr  = 0.0;

            // SSIM over 8x8 windows on Reinhard-tonemapped luminance. Catches the opposite failure from
            // the percentiles: a denoiser that scores well on relMSE by smearing detail away.
            f64 ssim = 0.0;

            // Exposure sanity: a large ratio means the two images disagree on energy, and every other
            // number here is then measuring that offset rather than noise.
            f64 refMeanLum  = 0.0;
            f64 testMeanLum = 0.0;
        };

        // Scoring region: a disc in UV with its radius as a fraction of image HEIGHT, so it stays round at
        // any aspect. r <= 0 means the whole frame. Fixtures put a sphere under it so grazing angles count.
        struct Roi
        {
            f32 cx = 0.5f, cy = 0.5f, r = 0.0f;
            bool Contains(u32 x, u32 y, u32 w, u32 h) const;
        };

        // Closed-form scoring: the image against a value physics dictates (a white furnace returns 1, a
        // sealed box 1/(1-albedo)), not against another render that may share the same mistake.
        struct AbsResult
        {
            u32 pixels = 0;
            f64 expected    = 0.0;
            f64 meanLum     = 0.0;
            f64 meanRelErr  = 0.0;   // signed (mean - expected) / expected: the energy verdict
            f64 meanAbsRelErr = 0.0; // per-pixel |L - E| / E averaged: catches cancelling errors
            f64 p99AbsRelErr  = 0.0;
            f64 minLum = 0.0, maxLum = 0.0;
        };

        // channels must be 4 (RGBA32F) for both buffers.
        Result Compare(const f32* test, const f32* ref, u32 w, u32 h, const Roi& roi = {});
        AbsResult Absolute(const f32* img, u32 w, u32 h, f64 expected, const Roi& roi = {});

        // False-colour per-pixel relative error, log-scaled so both a 5% bias and a 50x firefly are
        // visible in one image. Written as 8-bit PNG because it is for looking at, not measuring.
        bool WriteErrorMap(const std::filesystem::path& path,
                           const f32* test, const f32* ref, u32 w, u32 h);

        // Appends the result as a JSON object to the file at `path`, in the shape FrameBenchmark writes
        // so a sweep can parse both with one reader. Overwrites any existing file.
        // Either result may be null: a closed-form fixture has no reference image, a plain A/B no expectation.
        bool WriteJson(const std::filesystem::path& path, const Result* r, const AbsResult* a,
                       const std::filesystem::path& testPath,
                       const std::filesystem::path& refPath);
    }
}
