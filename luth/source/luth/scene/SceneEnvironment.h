#pragma once

#include "luth/core/UUID.h"
#include "luth/core/types/LuthMath.h"
#include "luth/renderer/PhotometricUnits.h"

namespace Luth
{
    // Scene-owned lighting environment: the sky that lights and backs the scene, and the camera exposure it
    // was authored for. Units per luth/renderer/PhotometricUnits.h. Copied into the RenderSnapshot each game
    // frame; the render stage never reads the Scene directly.
    struct SceneEnvironment
    {
        struct Sky
        {
            // .hdr environment asset. Invalid = the engine default (textures/environment.hdr). The harness
            // --env flag overrides it for a run.
            UUID hdri = UUID::Invalid();
            f32  intensity   = Units::kLegacyUnitScale;   // nits per HDRI texel unit; lights AND shows the sky
            f32  rotationDeg = 0.0f;                      // yaw about +Y
            // Sun extraction: texels near the brightest one, brighter than this multiple of the map's median
            // luminance, are moved into the sun (0 = keep the HDRI as is).
            f32  sunThreshold = 64.0f;
        } sky;

        struct Exposure
        {
            f32 ev100 = Units::kLegacyReferenceEV100;   // manual camera exposure; project compensation adds on top
        } exposure;

        // The scene's participating medium: sigma_t(y) = extinction * exp(-falloff * (y - baseHeight)) up to
        // baseHeight + height (no medium above), grey, scattering = albedo * sigma_t. Rendered by the froxel fog and
        // the path tracer alike (common/media.slang).
        // Koschmieder: extinction = 3.912 / visibility distance (fog < 1 km, haze 2-5 km).
        struct Fog
        {
            bool enabled    = false;
            f32  extinction = 0.02f;         // 1/m at baseHeight (~200 m visibility)
            f32  baseHeight = 0.0f;          // m
            f32  falloff    = 0.05f;         // 1/m; 0 = homogeneous slab
            f32  height     = 100.0f;        // m above baseHeight where the medium ends
            Vec3 albedo     = Vec3(0.9f);    // single-scattering albedo, linear
            f32  anisotropy = 0.6f;          // Henyey-Greenstein g (water fog ~0.85)
        } fog;
    };
}
