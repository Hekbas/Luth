#include "luthpch.h"
#include "luth/resources/importers/GeometryCook.h"
#include "luth/renderer/resources/Model.h"

#include <meshoptimizer/meshoptimizer.h>

namespace Luth::GeometryCook
{
    namespace
    {
        // Chain shape: each LOD targets half the triangles of LOD 0's previous level. A level that removes less
        // than 15 % of its predecessor is not worth a BLAS and a draw bucket, so the chain stops there.
        constexpr u32 k_MaxExtraLods      = 4;
        constexpr f32 k_MinReduction      = 0.85f;
        constexpr f32 k_MaxErrorOfExtent  = 0.05f;   // hard cap: never simplify past 5 % of the mesh extent
        constexpr u32 k_MinIndexCount     = 3 * 32;  // tiny props stay LOD 0: a coarser draw saves nothing

        template <typename V>
        void OptimizeOrder(std::vector<V>& vertices, std::vector<u32>& indices)
        {
            if (indices.empty() || vertices.empty()) return;
            meshopt_optimizeVertexCache(indices.data(), indices.data(), indices.size(), vertices.size());
            // Fetch order also drops vertices no triangle references, so the count can shrink.
            const size_t used = meshopt_optimizeVertexFetch(vertices.data(), indices.data(), indices.size(),
                                                            vertices.data(), vertices.size(), sizeof(V));
            vertices.resize(used);
        }
    }

    void Cook(MeshData& mesh)
    {
        LH_PROFILE_FUNCTION();
        mesh.LodIndices.clear();
        mesh.Lods.clear();

        if (mesh.IsSkinned) OptimizeOrder(mesh.SkinnedVertices, mesh.Indices);
        else                OptimizeOrder(mesh.Vertices, mesh.Indices);

        const u32 lod0Count = static_cast<u32>(mesh.Indices.size());
        mesh.Lods.push_back({ 0u, lod0Count, 0.0f });
        if (mesh.IsSkinned || mesh.IsDeformable || lod0Count < k_MinIndexCount || mesh.Vertices.empty()) return;

        const f32* positions = &mesh.Vertices[0].Position.x;
        const f32* normals   = &mesh.Vertices[0].Normal.x;
        const size_t vcount  = mesh.Vertices.size();
        const f32 extent     = meshopt_simplifyScale(positions, vcount, sizeof(Vertex));
        const f32 errorCap   = extent * k_MaxErrorOfExtent;
        const f32 normalWeights[3] = { 1.0f, 1.0f, 1.0f };
        // Borders lock because one model's submeshes split at material edges: a moved border vertex would open a
        // crack against the neighbour. Error is absolute (mesh units) so the runtime scales it by the instance,
        // and clamped so a normal discontinuity cannot inflate it past the positional scale (LOD selection reads it).
        const u32 options = meshopt_SimplifyLockBorder | meshopt_SimplifyErrorAbsolute | meshopt_SimplifyErrorClamped;

        std::vector<u32> scratch(lod0Count);
        u32 prevCount = lod0Count;
        for (u32 level = 1; level <= k_MaxExtraLods; ++level)
        {
            // Every level simplifies LOD 0 (not its predecessor), so its error is measured against the real surface.
            const size_t target = (static_cast<size_t>(lod0Count) >> level) / 3 * 3;
            if (target < 3) break;
            f32 error = 0.0f;
            const size_t count = meshopt_simplifyWithAttributes(scratch.data(), mesh.Indices.data(), lod0Count,
                positions, vcount, sizeof(Vertex), normals, sizeof(Vertex), normalWeights, 3, nullptr,
                target, errorCap, options, &error);
            if (count == 0 || static_cast<f32>(count) > k_MinReduction * static_cast<f32>(prevCount)) break;

            meshopt_optimizeVertexCache(scratch.data(), scratch.data(), count, vcount);
            const u32 first = lod0Count + static_cast<u32>(mesh.LodIndices.size());
            mesh.LodIndices.insert(mesh.LodIndices.end(), scratch.begin(), scratch.begin() + count);
            // Monotone by construction: a later level never claims less error than the one before it.
            mesh.Lods.push_back({ first, static_cast<u32>(count), std::max(error, mesh.Lods.back().Error) });
            prevCount = static_cast<u32>(count);
        }
    }
}
