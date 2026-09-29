#pragma once

#include "luth/renderer/PhotometricUnits.h"

#include "luth/core/types/LuthMath.h"

namespace Luth::Component
{
    struct DirectionalLight {
        Vec3 Color = Vec3(1.0f);
        float Intensity = Units::kLegacyUnitScale;   // illuminance at normal incidence, lux
        bool CastShadows = true;

        // Ray-traced sun shadows: world-space origin offsets for every RT shadow ray.
        float RtOriginEpsilon  = 0.001f;
        float RtNormalEpsilon  = 0.05f;

        float VolumetricScattering = 1.0f;   // art scale on this light's fog in-scatter (1 = physical)
    };

    // Range bounds influence, not brightness; Radius > 0 makes a sphere light of the same power.
    struct PointLight {
        Vec3 Color = Vec3(1.0f);
        float Intensity = Units::kLegacyUnitScale;   // luminous intensity, candela
        float Range = 350.0f;
        float Radius = 0.0f;                         // metres
        bool  CastShadows = true;
        float VolumetricScattering = 1.0f;           // art scale on this light's fog in-scatter (1 = physical)
    };

    // Beam direction is the entity's -Z axis (same convention as DirectionalLight). Cone angles are
    // half-angles from that axis; inner is the full-bright cap, outer the cutoff.
    struct SpotLight {
        Vec3 Color = Vec3(1.0f);
        float Intensity = Units::kLegacyUnitScale;   // luminous intensity, candela
        float Range = 350.0f;
        float InnerConeAngleDeg = 25.0f;
        float OuterConeAngleDeg = 45.0f;
        float Radius = 0.0f;                         // metres
        bool  CastShadows = true;
        float VolumetricScattering = 1.0f;           // art scale on this light's fog in-scatter (1 = physical)
    };
}
