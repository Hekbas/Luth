#pragma once

#include "luth/renderer/settings/GTAOSettings.h"

namespace Luth
{
    // The one display transform is AgX (common/color.slang); a look is a variation on it, not another curve.
    enum class DisplayLook : int { None = 0, Punchy = 1 };
    // Display encode. Gamma 2.2 matches most SDR monitors and inverts AgX's internal decode exactly.
    enum class DisplayTransfer : int { Gamma22 = 0, Srgb = 1 };

    struct PostProcessSettings
    {
        // Bloom
        float bloomThreshold  = 0.0f;   // <= 0: no bright-pass, every pixel scatters
        // Scattered fraction of the normalised bloom PSF; the composite lerps toward it so energy is kept.
        // Saved files from the additive model carry "bloomStrength", which no longer maps to anything.
        float bloomIntensity  = 0.04f;
        float bloomRadius     = 1.0f;  // scatter: upsample tent spread (wider = softer, broader halo)

        // Display transform: scene grade (contrast, saturation) -> AgX (Rec.2020-wrapped, neutral-preserving,
        // a path to white) -> encode. Written against peak / paper white so an HDR swapchain is a parameter;
        // SDR runs both at 100 nits (ratio 1).
        DisplayLook     look            = DisplayLook::None;
        DisplayTransfer displayTransfer = DisplayTransfer::Gamma22;
        float           paperWhiteNits  = 100.0f;
        float           peakNits        = 100.0f;
        // Display grade in stops on top of the scene's EV100. Not part of pre-exposure, so it never moves a
        // clamp. see PhotometricUnits.h
        float exposureCompensation = 0.0f;
        float contrast   = 1.0f;
        float saturation = 1.0f;

        // Effects
        float vignetteAmount      = 0.0f;
        float vignetteHardness    = 0.5f;
        float grainAmount         = 0.0f;
        float chromaticAberration = 0.0f;

        // Specular antialiasing (Tokuyoshi 2019). Default-on; at sigma 0.5 it's a no-op on flat
        // surfaces and only kicks in where screen-space normal curvature would alias the BRDF.
        bool  specularAaEnabled = true;
        float specularAaSigma   = 0.5f;

        // Temporal antialiasing (Karis 2014 YCoCg-clip recipe). taaTemporalAlpha is the
        // current-frame feedback weight (0.1 = 90% history, Karis default).
        bool  taaEnabled       = true;
        float taaTemporalAlpha = 0.1f;

        // Ambient occlusion (GTAO)
        GTAOSettings gtao;
    };

    // GPU-side UBO layout (std140 compatible, matches postprocess.frag)
    struct PostProcessUBO
    {
        float bloomThreshold;       // 0
        float bloomIntensity;       // 4
        float exposure;             // 8   exposure / preExposure: what the composite still applies
        float contrast;             // 12

        float saturation;           // 16
        int   look;                 // 20  < 0: data debug view, encode only
        float vignetteAmount;       // 24
        float vignetteHardness;     // 28

        float grainAmount;          // 32
        float peakRatio;            // 36  display peak / paper white (1 = SDR)
        float chromaticAberration;  // 40
        float time;                 // 44

        int   injectMode;           // 48  harness synthetic input; see HarnessRenderSettings
        u32   frameIndex;           // 52  dither + grain sequence
        u32   viewportSize[2];      // 56
        i32   transfer;             // 64  DisplayTransfer
        u32   noScrub;              // 68  harness finite-scrub negative control
        u64   exposureState;        // 72  auto exposure: address of the view's ExposureState; 0 = `exposure` applies
        // Total: 80 bytes
    };
}
