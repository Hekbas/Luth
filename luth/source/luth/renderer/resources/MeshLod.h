#pragma once

#include "luth/core/types/LuthTypes.h"

namespace Luth
{
    // One discrete LOD: an index range into the mesh's GPU index buffer (LOD 0 = MeshData::Indices, the rest =
    // LodIndices appended after it) over the shared vertex buffer, plus the simplifier's error bound in mesh
    // units (0 for LOD 0). Projected error at runtime picks the coarsest LOD under the pixel threshold.
    struct MeshLod
    {
        u32 FirstIndex = 0;
        u32 IndexCount = 0;
        f32 Error      = 0.0f;
    };
}
