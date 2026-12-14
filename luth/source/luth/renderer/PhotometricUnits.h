#pragma once

#include "luth/core/types/LuthTypes.h"

#include <cmath>

// Units contract for every emitter, see arch/rendering-pipeline.md "Units and exposure".
//   DirectionalLight.Intensity  illuminance at normal incidence, lux
//   Point/SpotLight.Intensity   luminous intensity, candela
//   Material emissive           colour (linear) x strength, luminance in nits (cd/m^2)
//   Sky                         HDRI texel value x SkyEnvironment intensity, nits
// Colour multiplies and is not normalised. Exposure follows Frostbite's saturation-based camera model
// (ISO 100, q = 0.65): a scene luminance of 1.2 * 2^EV100 maps to exposed value 1.
//
// Pre-exposure: every emitter is multiplied by the view's exposure before it reaches the GPU (light SSBO,
// sky intensity, material emission at the shading choke points). Transport is linear in emission, so all
// radiance downstream (raster, ReSTIR, RT, path tracer, fog, every history) is already exposed, fits fp16
// at any EV, and every radiance clamp is exposure-relative by construction.
namespace Luth::Units
{
    inline f32 ExposureFromEV100(f32 ev100) { return 1.0f / (1.2f * std::exp2(ev100)); }
    inline f32 EV100FromExposure(f32 exposure) { return -std::log2(1.2f * exposure); }

    // Auto exposure: the metered mean luminance maps to this exposed value, 18% grey (the reflected-light meter
    // constant this implies is K = 100 x 0.18 x 1.2 = 21.6, not the 12.5 that lands a mean at 0.104).
    inline constexpr f32 kMeterMidGrey = 0.18f;

    // Mechanical conversion of pre-photometric content: a unitless emitter value v becomes v * kLegacyUnitScale
    // in the units above, and the scene exposes at kLegacyReferenceEV100, which renders it exactly as before.
    // EV 14 maps the reference scenes' suns and skies to plausible daylight; the artistic re-tune comes later.
    inline constexpr f32 kLegacyReferenceEV100 = 14.0f;
    inline constexpr f32 kLegacyUnitScale      = 1.2f * 16384.0f;   // 1 / ExposureFromEV100(14)
}
