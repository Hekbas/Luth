#pragma once

#include "luth/core/types/LuthMath.h"

#include <cmath>

namespace Luth
{
    // Froxel fog rendering controls (project render.json). The medium itself is the scene's
    // (SceneEnvironment::Fog), shared with the path tracer; everything here only shapes how the raster renders it.
    struct VolumetricSettings
    {
        // Fog-owned froxel range, independent of the camera planes. Beyond far the medium is integrated in closed
        // form (unshadowed), so far only bounds where shafts and local volumes resolve.
        f32  fogNear = 0.5f;
        f32  fogFar  = 128.0f;

        // Art scales on single scattering (1 = physical). Per-light scales live on the light components.
        f32  scatteringIntensity = 1.0f;   // every source
        f32  skyScattering       = 1.0f;   // the sky term; 0 skips its ray

        // History weight of the fresh froxel sample before integration (1 = no history). Lighting is one stochastic
        // sample per froxel per frame, so this sets both noise and the response time (~1 / alpha frames).
        f32  temporalAlpha = 0.1f;

        // Viz tunables: scaleDensity tunes the density heat-map's bright range, scaleInScatter
        // tunes the radiance overlay, opacity gates how much of the scene shows through.
        f32  vizScaleDensity   = 5.0f;
        f32  vizScaleInScatter = 0.5f;
        f32  vizOpacity        = 0.75f;

        // 3D Worley-FBM noise modulating fog density per voxel (art layer, raster only: the path tracer renders the
        // smooth medium). Scale is world-space frequency (1/m); strength swings density 0..2x around its mean;
        // wind drifts the sample point over time.
        f32  noiseScale    = 0.3f;
        f32  noiseStrength = 0.0f;
        Vec3 noiseWind     = Vec3(0.25f, 0.0f, 0.20f);

        // Blue-noise dither on the composite slice fetch, offset per frame so TAA integrates it.
        bool blueNoiseDither = true;

        // Atlas resolution preset. Changing recreates the per-view atlases + descriptors.
        enum class Quality : u32 { Low = 0, Medium = 1, High = 2 };
        Quality quality = Quality::High;
    };
}

namespace Luth::Volumetric
{
    // Resolves the 3D atlas dimensions for a given quality preset. Used by ViewResources for the
    // atlas allocations and by the subsystem for dispatch dims.
    struct AtlasDims { u32 x, y, z; };
    inline AtlasDims GetAtlasDims(VolumetricSettings::Quality q)
    {
        switch (q) {
            case VolumetricSettings::Quality::Low:    return { 96,  54, 48  };
            case VolumetricSettings::Quality::High:   return { 160, 90, 128 };
            case VolumetricSettings::Quality::Medium:
            default:                                  return { 160, 90, 64  };
        }
    }

    // The fog grid the shaders see (ubo.fogGrid): near, far, log(far / near), slice count. far never exceeds the
    // camera's far plane: froxels beyond it would clamp into the last light cluster.
    inline Vec4 FogGrid(const VolumetricSettings& s, f32 cameraFar, u32 slices)
    {
        const f32 fogNear = Math::Max(s.fogNear, 0.01f);
        const f32 fogFar  = Math::Max(Math::Min(s.fogFar, cameraFar), fogNear * 1.01f);
        return Vec4(fogNear, fogFar, std::log(fogFar / fogNear), static_cast<f32>(slices));
    }
}
