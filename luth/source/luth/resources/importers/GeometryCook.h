#pragma once

namespace Luth
{
    struct MeshData;

    // Import-time geometry cook (meshoptimizer): post-transform vertex cache order, vertex fetch order, then
    // for rigid meshes a discrete LOD chain with each level's absolute error in mesh units. Skinned and
    // wind-deformable meshes keep LOD 0: their BLAS is refit per mesh, so a coarser BLAS would need a second
    // deformed buffer. Deterministic: the same source always cooks to the same bytes.
    namespace GeometryCook
    {
        void Cook(MeshData& mesh);
    }
}
