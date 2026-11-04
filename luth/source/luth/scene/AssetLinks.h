#pragma once

#include "luth/core/types/LuthTypes.h"
#include "luth/core/UUID.h"

#include <string>
#include <vector>

namespace Luth
{
    class Scene;

    // A scene names its assets by id, and an id no asset has draws plain white (or nothing) in raster and in the path
    // tracer alike, so no comparison between the two can see it. Every scene open ends in LoadAndCheck, which says it
    // once, with counts. see arch/scene-ecs.md "Asset links"
    namespace AssetLinks
    {
        struct Report
        {
            u32  renderers     = 0;   // mesh renderers in the scene
            u32  deadMaterials = 0;   // renderers whose material id no asset has
            u32  deadModels    = 0;   // renderers whose model id no asset has
            u32  deadTextures  = 0;   // distinct (material, texture id) pairs no asset backs
            u32  texturedMaterials = 0;   // materials that name at least one of them
            u32  failedLoads   = 0;   // distinct assets that exist but could not be loaded
            bool deadSky       = false;
            bool Any() const { return deadMaterials || deadModels || deadTextures || failedLoads || deadSky; }
            std::string Describe() const;
        };

        // Reads ids against the asset database. Texture ids come from resident materials only.
        Report Check(const Scene& scene);

        // Requests every model, material and texture the scene names (materials synchronously). Main thread.
        void Load(Scene& scene);

        // Load, then one error when any id is dead or failed to load. Call it once nothing is loading: an import
        // still queued has not made its materials yet, and a model's load failure is only known then. Main thread.
        Report LoadAndCheck(Scene& scene, const std::string& name);

        struct Relink { UUID entity, before, after; };

        // One entry per renderer with a dead material whose model still knows the mesh's own material.
        std::vector<Relink> PlanMaterialRepair(const Scene& scene);

        // Writes `after` (or `before` when undoing) and loads the materials it names.
        void ApplyMaterials(Scene& scene, const std::vector<Relink>& links, bool undo);
    }
}
