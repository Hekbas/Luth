#pragma once

#include "luth/core/UUID.h"
#include "luth/resources/Asset.h"

#include <nlohmann/json.hpp>

namespace Luth
{
    // The .meta sidecar that pairs with each source asset to pin its UUID, type, per-type import
    // settings, and dependency list. AssetDatabase reads or creates one for every registered
    // asset; importers consult m_TypeSettings to drive things like texture wrap / filter modes.
    class MetaFile
    {
    public:
        explicit MetaFile(const UUID& uuid) : m_UUID(uuid) {}

        // Metadata operations
        // `minted`: the UUID to give a new sidecar (derived ids keep generated assets stable across fresh imports);
        // invalid = random. An existing sidecar always wins.
        static UUID Create(const fs::path& path, AssetType type, UUID minted = UUID::Invalid());
        // An id that follows from its owner and a name: FNV-1a over "<owner>/<name>", two seeds for the two halves.
        static UUID Derive(const UUID& owner, const std::string& name);
        static void SetDefaultTypeSettings(AssetType type, MetaFile& meta);

        bool Load(const fs::path& metaPath);
        bool Save(const fs::path& metaPath) const;

        // Property access
        const UUID& GetUUID() const { return m_UUID; }
        nlohmann::json& GetTypeSettings() { return m_TypeSettings; }

        // Dependency tracking
        void AddDependency(const UUID& dependency);
        void ClearDependencies() { m_Dependencies.clear(); }
        const std::vector<UUID>& GetDependencies() const { return m_Dependencies; }

    private:
        UUID m_UUID;
        std::vector<UUID> m_Dependencies;
        nlohmann::json m_TypeSettings;

        static constexpr int FORMAT_VERSION = 1;
    };
}
