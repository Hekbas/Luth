#include "luthpch.h"
#include "luth/resources/MetaFile.h"
#include "luth/resources/AssetDatabase.h"

namespace Luth
{
    // Reads only the "uuid" field, so a sidecar that fails the full Load (old version, missing key) still
    // yields its identity.
    static UUID RecoverUUID(const fs::path& metaPath)
    {
        std::ifstream file(metaPath);
        if (!file.is_open()) return UUID::Invalid();
        try {
            nlohmann::json json;
            file >> json;
            if (json.contains("uuid") && json["uuid"].is_string())
                return UUID::FromString(json["uuid"].get<std::string>());
        }
        catch (...) {}
        return UUID::Invalid();
    }

    UUID MetaFile::Derive(const UUID& owner, const std::string& name)
    {
        const std::string key = owner.ToString() + "/" + name;
        auto fnv = [&](u64 h) {
            for (unsigned char c : key) { h ^= c; h *= 1099511628211ull; }
            return h;
        };
        return UUID(fnv(14695981039346656037ull), fnv(0x9E3779B97F4A7C15ull));
    }

    UUID MetaFile::Create(const fs::path& path, AssetType type, UUID minted)
    {
        const auto metaPath = path.string() + ".meta";

        // A sidecar already on disk owns the asset's identity. Callers reach Create when the database has not
        // registered the path yet (async import order) or the sidecar failed to parse; minting a fresh UUID
        // there orphans every material and scene that references the old one.
        if (fs::exists(metaPath))
        {
            MetaFile existing(UUID::Invalid());
            if (existing.Load(metaPath) && existing.GetUUID().IsValid())
                return existing.GetUUID();

            if (UUID kept = RecoverUUID(metaPath); kept.IsValid())
            {
                if (AssetDatabase::SourcesReadOnly()) return kept;
                MetaFile meta(kept);
                SetDefaultTypeSettings(type, meta);
                LH_LOG(Assets, warn, "MetaFile: '{}' was unreadable; rewrote it keeping UUID {}", metaPath, kept.ToString());
                if (!meta.Save(metaPath)) throw std::runtime_error("Failed to rewrite .meta file");
                return kept;
            }

            std::error_code ec;
            if (!AssetDatabase::SourcesReadOnly()) fs::rename(metaPath, metaPath + ".bad", ec);
            LH_LOG(Assets, error, "MetaFile: '{}' has no recoverable UUID; kept as .meta.bad, minting a new one", metaPath);
        }

        // Nothing is written, so a random id would differ every run and leave an orphan artifact behind each time.
        if (AssetDatabase::SourcesReadOnly())
            return minted.IsValid() ? minted : Derive(UUID::Invalid(), fs::absolute(path).lexically_normal().generic_string());

        const UUID newUuid = minted.IsValid() ? minted : UUID();
        MetaFile meta(newUuid);

        SetDefaultTypeSettings(type, meta);

        if (!meta.Save(metaPath)) {
            throw std::runtime_error("Failed to create .meta file");
        }

        return newUuid;
    }

    void MetaFile::SetDefaultTypeSettings(AssetType type, MetaFile& meta)
    {
        auto& settings = meta.GetTypeSettings();

        switch (type) {
            case AssetType::Texture:
                settings["generate_mipmaps"] = true;
                settings["compression"] = "auto";       // auto | none | bc1 | bc4 | bc5 | bc7
                settings["compression_quality"] = 1;    // 0 fast | 1 normal | 2 high
                settings["wrap_mode"] = 0;   // TextureWrapMode::Repeat
                settings["filter_min"] = 0;  // TextureFilterMode::Linear
                settings["filter_mag"] = 0;  // TextureFilterMode::Linear
                break;

            case AssetType::Model:
                settings["import_normals"] = true;
                settings["import_tangents"] = false;
                settings["optimize_mesh"] = true;
                settings["scale_factor"] = 1.0f;
                settings["up_axis"] = -1;              // -1 = auto-detect
                settings["bake_axis_conversion"] = true;
                settings["skin_mesh_transform"] = 0;   // Auto
                settings["physics_bake"] = 0;          // None; opt-in per model
                break;

            case AssetType::Material:
                settings["shader"] = "Lit";
                settings["blend_mode"] = "Opaque";
                break;

            case AssetType::PhysicsMaterial:
                // No type-specific knobs at the .meta layer; friction/restitution/density live
                // inside the .physmat JSON itself.
                break;

            case AssetType::Shader:
                settings["hot_reload"] = true;
                settings["optimization_level"] = 3;
                break;

            // case AssetType::Directory:
            //     settings["is_folder"] = true;
            //     break;

            default:
                break;
        }
    }

    bool MetaFile::Load(const fs::path& metaPath)
    {
        std::ifstream file(metaPath);
        if (!file.is_open()) return false;

        try {
            nlohmann::json json;
            file >> json;

            // Validate format version
            if (json["version"] != FORMAT_VERSION) return false;

            // Parse UUID from hex string
            std::string uuidStr = json["uuid"].get<std::string>();
            m_UUID = UUID::FromString(uuidStr);

            // Parse dependencies
            m_Dependencies.clear();
            for (const auto& dep : json["dependencies"]) {
                std::string depStr = dep.get<std::string>();
                m_Dependencies.emplace_back(UUID::FromString(depStr));
            }

            // Load type-specific settings
            m_TypeSettings = json["type_settings"];

            return true;
        }
        catch (...) {
            return false;
        }
    }

    bool MetaFile::Save(const fs::path& metaPath) const
    {
        if (AssetDatabase::SourcesReadOnly()) return false;

        nlohmann::json json;
        json["version"] = FORMAT_VERSION;

        json["uuid"] = m_UUID.ToString();

        // Serialize dependencies
        json["dependencies"] = nlohmann::json::array();
        for (const auto& dep : m_Dependencies) {
            json["dependencies"].push_back(dep.ToString());
        }

        // Type-specific settings
        json["type_settings"] = m_TypeSettings;

        // tmp + rename: a reader racing the write (file watcher, concurrent import) never sees a torn sidecar. Two
        // importers can write one sidecar at once (texture role inference vs a baker), so each write gets its own
        // tmp name, and the replace retries while the other writer holds the target. No sleep: this runs on worker
        // fibers, which must never block on the OS (arch/fiber-system.md).
        static std::atomic<u32> s_TmpCounter{ 0 };
        fs::path tmpPath = metaPath;
        tmpPath += ".tmp" + std::to_string(s_TmpCounter.fetch_add(1, std::memory_order_relaxed));
        {
            std::ofstream file(tmpPath);
            if (!file.is_open())
            {
                LH_LOG(Assets, error, "MetaFile::Save: Cannot open file for writing: {0}", tmpPath.string());
                return false;
            }
            file << json.dump(4);
        }
        std::error_code ec;
        for (int attempt = 0; attempt < 64; ++attempt)
        {
            fs::rename(tmpPath, metaPath, ec);
            if (!ec) break;
        }
        if (ec)
        {
            std::error_code ignored;
            fs::remove(tmpPath, ignored);
            LH_LOG(Assets, error, "MetaFile::Save: rename to '{0}' failed: {1}", metaPath.string(), ec.message());
            return false;
        }
        return true;
    }

    void MetaFile::AddDependency(const UUID& dependency) 
    {
        if (std::find(m_Dependencies.begin(), m_Dependencies.end(), dependency) == m_Dependencies.end()) {
            m_Dependencies.push_back(dependency);
        }
    }
}
