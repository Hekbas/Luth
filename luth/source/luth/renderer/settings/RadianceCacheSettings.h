#pragma once

#include "luth/core/types/LuthTypes.h"

namespace Luth
{
    // World-space radiance cache (SHaRC-style spatial hash). Persisted with the render settings under
    // "radianceCache"; see arch/rendering-pipeline.md "World-space lighting".
    struct RadianceCacheSettings
    {
        bool enabled        = true;
        bool roughSpecular  = true;    // reflection pass serves the base lobe above the traced cutoff from the cache
        bool transparents   = true;    // transparent ambient from the cache instead of unoccluded IBL
        bool envSampling    = true;    // environment importance sampling (MIS) at ray hits
        u32  log2Entries    = 22;      // 40 B per entry: 2^22 = 160 MiB
        f32  sceneScale     = 50.0f;   // voxels per metre at level 0 (voxel = 2^level / sceneScale)
        i32  levelBias      = 0;
        u32  updateTile     = 5;       // one update path per tile x tile pixels (at least)
        u32  maxUpdatePaths = 32768;   // per-frame path budget: entries need world-space density, not one per pixel tile
        u32  maxPathVertices = 4;
        u32  accumulationFrames = 10;  // running-mean window in updates; with feedback convergence takes ~window/(1-albedo)
        u32  staleFrames    = 128;     // entries without samples for this many updates are evicted
        u32  minSamples     = 1;       // a query trusts an entry with at least this many samples
        f32  fireflyClamp   = 256.0f;  // exposed-luminance clamp on each radiance sample (the path's one control)
    };
}
