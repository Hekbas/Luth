#pragma once

#include "luth/core/types/LuthTypes.h"
#include "luth/core/UUID.h"

#include <string>
#include <vector>

namespace Luth
{
    class Scene;
    class Model;

    // Keeps a scene's instances of a model in step with a reload that changed its meshes. A MeshRenderer names its
    // mesh by index, and a re-import can reorder, drop or add meshes: every renderer is moved to the index its
    // mesh has in the new model (matched by name), a mesh that is gone leaves its renderer drawing nothing, and a
    // new mesh is added to each instance at its node. see arch/asset-pipeline.md "Reload without a vacancy"
    namespace ModelReload
    {
        // A renderer's mesh after the reload removed it: MeshIndex past every model's mesh count, so nothing
        // draws.
        inline constexpr u32 k_NoMesh = ~0u;

        // prev index -> next index, -1 where the mesh is gone. Meshes match by name and, among meshes sharing a
        // name, by their order, so an unnamed or duplicated mesh keeps its rank.
        std::vector<i32> MapMeshes(const std::vector<std::string>& prev, const std::vector<std::string>& next);

        // True when a reload changed the model's mesh list (names or order), so Apply has renderers to move.
        bool ChangesMeshes(const Model& prev, const Model& next);

        // The material the model itself gives this mesh; invalid past its meshes.
        UUID DefaultMaterial(const Model& m, u32 mesh);

        struct Result
        {
            u32 remapped = 0;   // renderers moved to another index
            u32 removed  = 0;   // renderers whose mesh is gone
            u32 added    = 0;   // renderers created for new meshes
            u32 unplaced = 0;   // new meshes an instance could not take (its hierarchy no longer matches the model)
        };

        // Applies a reload of `model` (prev -> next) to every MeshRenderer in the scene. Main thread, between
        // stages. Nothing changes when the mesh list is the same.
        Result Apply(Scene& scene, UUID model, const Model& prev, const Model& next);
    }
}
