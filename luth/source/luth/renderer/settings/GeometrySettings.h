#pragma once

#include "luth/core/types/LuthTypes.h"

namespace Luth
{
    // GPU-driven geometry: two-pass HZB occlusion culling into compacted indirect draws, and discrete LOD selection
    // shared by raster and the TLAS. Read by GeometrySubsystem (cull + draw) and GPUScene (LOD) every frame.
    // see arch/rendering-pipeline.md
    struct GeometrySettings
    {
        bool gpuDriven      = true;    // compacted bucket draws in prepass/slim/forward; off = per-object loop
        bool occlusion      = true;    // two-pass HZB occlusion; off = frustum only (the culling reference)
        bool lod            = true;    // discrete LODs; off = LOD 0 everywhere
        f32  lodErrorPixels = 1.0f;    // coarsest LOD whose projected error stays under this many pixels
        i32  forceLod       = -1;      // >= 0: every instance at this LOD (clamped per mesh); harness and A/B
        bool hzbDebugBias   = false;   // negative control: test against a depth 25 % nearer (must false-cull)
        i32  tlasLodOverride = -1;     // negative control: >= 0 pins the TLAS to this LOD whatever raster draws
    };
}
