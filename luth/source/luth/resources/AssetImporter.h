#pragma once

#include "luth/resources/Asset.h"
#include <filesystem>
#include <memory>

namespace Luth
{
    // Base type for the in-memory asset payload an importer produces. CPU-side only; concrete
    // subclasses (TextureAssetData, ModelAssetData, ...) hold the decoded data the loader path
    // hands to the GPU upload step. AssetData survives just long enough to upload through
    // UploadContext; the loaded Asset holds GPU handles after that.
    struct AssetData
    {
        virtual ~AssetData() = default;
    };

    // Per-asset-type importer interface. Each concrete importer turns a source file into a
    // binary artifact under <project>/Library/. Import runs on a worker fiber and must not touch
    // the Vulkan context; GPU uploads happen at load time, not at import time.
    class AssetImporter
    {
    public:
        virtual ~AssetImporter() = default;

        // Runs on Worker Thread. Reads source, processes, and writes binary artifact to destination.
        // Must NOT touch Vulkan context.
        virtual bool Import(const std::filesystem::path& source, const std::filesystem::path& destination) = 0;

        // Part of the artifact key: bump it when the importer's output changes for the same source and settings, and
        // every artifact it made re-cooks. Version 1 leaves the key as it was before versions existed.
        virtual u32 Version() const { return 1; }

        // True for an importer that also writes source-side files (extracted materials, textures and clips, other
        // assets' settings). Those imports run one at a time, before any other cook of the batch (ImportDirty).
        virtual bool WritesSourceAssets() const { return false; }
    };
}