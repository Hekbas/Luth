#pragma once

#include "luth/renderer/settings/GTAOSettings.h"

namespace Luth
{
    enum class TonemapOperator : int {
        Linear     = 0,
        Reinhard   = 1,
        ACES       = 2,
        Uncharted2 = 3,
        AgX        = 4,
        AgXPunchy  = 5
    };

    struct PostProcessSettings
    {
        // Bloom
        float bloomThreshold  = 0.0f;   // <= 0: no bright-pass, every pixel scatters
        // Scattered fraction of the normalised bloom PSF; the composite lerps toward it so energy is kept.
        // Saved files from the additive model carry "bloomStrength", which no longer maps to anything.
        float bloomIntensity  = 0.04f;
        float bloomRadius     = 1.0f;  // scatter: upsample tent spread (wider = softer, broader halo)

        // Tone mapping. AgX (Rec.2020-wrapped, neutral-preserving) is the one operator with a path to white;
        // the per-channel ACES fit clips saturated emitters to flat primaries.
        TonemapOperator tonemapOp = TonemapOperator::AgX;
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
        int   tonemapOp;            // 20
        float vignetteAmount;       // 24
        float vignetteHardness;     // 28

        float grainAmount;          // 32
        float _pad0;                // 36
        float chromaticAberration;  // 40
        float time;                 // 44

        int   injectMode;           // 48  harness synthetic input; see HarnessRenderSettings
        u32   frameIndex;           // 52  dither + grain sequence
        u32   viewportSize[2];      // 56
        // Total: 64 bytes
    };
}
