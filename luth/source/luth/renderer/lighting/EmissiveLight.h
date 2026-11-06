#pragma once

#include "luth/renderer/material/Material.h"

namespace Luth
{
    // Per-instance predicate: may this mesh instance become an emissive AREA LIGHT? The gatherer applies it
    // and records which instances actually produced triangles; TlasBuilder sets the geometry-table emitter
    // bit from that record, so DI and GI never both count, or both drop, an instance's emission.
    // The two GLOBAL gates (feature enabled, ReSTIR DI enabled) are applied by the callers; this is the
    // per-instance part only. Skinned/deformable are excluded: their CPU bind-pose triangles would cast
    // light + shadows from the wrong place (the deformed positions live GPU-only). see arch/rendering-pipeline.md
    inline bool IsEmissiveLightMaterial(const Material& mat, bool isSkinned, bool isDeformable)
    {
        if (isSkinned || isDeformable) return false;
        const Vec3 le = mat.GetEmissiveColor() * mat.GetEmissiveStrength();
        return (le.x + le.y + le.z) > 0.0f && !mat.HasDeadEmissiveMap();
    }
}
