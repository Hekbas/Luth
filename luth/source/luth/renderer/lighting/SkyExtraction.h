#pragma once

#include "luth/core/types/LuthMath.h"

namespace Luth
{
    // A sun moved out of an HDRI into an analytic directional light, so its energy exists exactly once.
    // Units are the HDRI's own (texel value x steradian); SceneEnvironment.sky.intensity turns them into lux.
    struct ExtractedSun
    {
        bool  found = false;
        Vec3  direction{ 0.0f, 1.0f, 0.0f };   // toward the sun, in the equirect's (unrotated) frame
        Vec3  illuminance{ 0.0f };            // perpendicular illuminance, rgb
        f32   angularRadius = 0.0f;           // radians, disk-equivalent of the extracted region
        f32   threshold = 0.0f;               // the texel luminance the region was clamped to
    };

    namespace SkyExtraction
    {
        // In place on a linear RGBA32F equirect in the IBL bake's memory layout (row 0 = south pole, u = 0 at
        // phi = -pi; see equirect_to_cubemap.slang). Around the brightest (3x3-smoothed) texel, the connected
        // region brighter than thresholdRatio x the map's median luminance, within maxAngle of the seed, is
        // scaled down to the threshold (chroma kept) and the removed energy becomes the sun. Energy is
        // conserved by construction: what leaves the texels is exactly the returned illuminance (solid angle
        // per texel includes the cos(latitude) term). A region wider than maxRadiusRad (disk-equivalent) is not a
        // sun and is left untouched, as is one carrying under half a median sky's illuminance. thresholdRatio <= 0
        // disables extraction.
        ExtractedSun Extract(f32* rgba, u32 width, u32 height, f32 thresholdRatio, f32 maxAngleRad = 0.1745f,
                             f32 maxRadiusRad = 0.0524f);

        // Direction of texel centre (x, y) in the layout above.
        Vec3 TexelDirection(u32 x, u32 y, u32 width, u32 height);
    }
}
