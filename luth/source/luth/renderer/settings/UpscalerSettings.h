#pragma once

#include "luth/core/types/LuthTypes.h"

#include <cmath>

namespace Luth
{
    // Internal (G-buffer, lighting, RT) extent as a fraction of the output extent, per axis.
    enum class UpscalerPreset : int { Native = 0, Quality, Balanced, Performance };
    // Legacy = the fixed 3x3 Blackman-Harris resolve with a constant blend; Jittered = the TAAU kernel: samples
    // weighted by their true sub-pixel distance and blended by an accumulated per-pixel sample count.
    enum class UpscalerKernel : int { Legacy = 0, Jittered };

    struct UpscalerSettings
    {
        UpscalerPreset preset = UpscalerPreset::Native;
        UpscalerKernel kernel = UpscalerKernel::Jittered;
        f32  mipOffset    = -0.5f;  // raster mip bias on top of log2(internal / output), at every preset while the view jitters
        bool reactiveMask = true;   // transparents shorten the history they cover (Jittered only)

        f32 Scale() const
        {
            switch (preset)
            {
                case UpscalerPreset::Quality:     return 2.0f / 3.0f;
                case UpscalerPreset::Balanced:    return 0.58f;
                case UpscalerPreset::Performance: return 0.5f;
                default:                          return 1.0f;
            }
        }
    };
}
