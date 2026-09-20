#pragma once

#include "luth/core/UUID.h"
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
    };
}
