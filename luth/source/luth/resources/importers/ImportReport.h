#pragma once

#include "luth/renderer/material/Material.h"
#include "luth/core/UUID.h"

#include <filesystem>
#include <string>
#include <vector>

namespace Luth
{
    // Side-channel result from ModelImporter for textures Assimp couldn't resolve. The editor's
    // TextureRemapDialog reads ImportReport, lets the user point at the missing files, then
    // re-runs the import with the resolved paths bound to UserProvidedPath.
    struct UnresolvedTexture
    {
        std::string MaterialName;
        fs::path    MaterialPath;  // Path to the .mat file on disk
        std::string OriginalPath;  // Raw path Assimp reported, or "missing asset <id>" for a dead id
        MapType     Type = MapType::Diffuse;
        UUID        DeadId = UUID::Invalid();   // the material names this texture id and no asset has it

        // Filled in by the user via the remap dialog
        fs::path    UserProvidedPath;
    };

    // A texture layout the importer routed to a reduced-fidelity fallback (e.g. a separate metal+rough
    // bake that failed). Non-fatal: surfaced so the user knows fidelity dropped and can supply a fix.
    struct DegradedTexture
    {
        std::string MaterialName;
        fs::path    MaterialPath;
        std::string Reason;
    };

    // A texture bound by naming convention rather than by the source file: a guess the user should be able to see.
    struct AutoBoundTexture
    {
        std::string MaterialName;
        fs::path    MaterialPath;
        fs::path    TexturePath;
        MapType     Type = MapType::Diffuse;
    };

    struct ImportReport
    {
        fs::path ModelPath;
        std::vector<UnresolvedTexture> Unresolved;
        std::vector<DegradedTexture> Degraded;
        std::vector<AutoBoundTexture> AutoBound;
        u32 Deferred = 0;   // side files still owed: the sources are read-only (a headless capture), or a write failed
        u32 Serial   = 0;   // one per published report: a reimport of the same model is a new report

        bool HasUnresolved() const { return !Unresolved.empty(); }
        bool HasDegraded()   const { return !Degraded.empty(); }
        bool HasAutoBound()  const { return !AutoBound.empty(); }
        void Clear() { ModelPath.clear(); Unresolved.clear(); Degraded.clear(); AutoBound.clear(); Deferred = 0; }
    };
}
