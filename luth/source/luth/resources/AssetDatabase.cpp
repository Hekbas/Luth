#include "luthpch.h"
#include "luth/resources/AssetDatabase.h"
#include "luth/resources/FileSystem.h"
#include "luth/resources/MetaFile.h"
#include "luth/core/diagnostics/Log.h"
#include "luth/resources/AssetManager.h"
#include "luth/resources/importers/TextureResolver.h"
#include "luth/resources/importers/TextureBaker.h"
#include "luth/jobs/JobSystem.h"
#include <fstream>
#include <nlohmann/json.hpp>

namespace Luth
{
    std::unordered_map<UUID, AssetMetadata, UUIDHash> AssetDatabase::s_Assets;
    std::unordered_map<std::filesystem::path, UUID> AssetDatabase::s_PathToUuid;
    std::mutex AssetDatabase::s_Mutex;
    std::vector<UUID> AssetDatabase::s_DirtyAssets;
    std::unordered_map<UUID, std::vector<UUID>, UUIDHash> AssetDatabase::s_Bakes;

    // A baked map's sidecar carries its recipe ("bake") and names its inputs (dependencies).
    static bool HasBakeRecipe(MetaFile& meta)
    {
        const auto& ts = meta.GetTypeSettings();
        return ts.is_object() && ts.contains("bake") && ts["bake"].is_object();
    }

    std::atomic<bool> AssetDatabase::s_SourcesReadOnly{ false };
    std::atomic<u64>  AssetDatabase::s_Revision{ 0 };

    // The id a model import would give this file, for one found without a sidecar in a model's extraction folder
    // ("<model>_Materials", "<model>_Animations"). Invalid elsewhere, or when the model cannot be told.
    static UUID ExtractedAssetId(const fs::path& path, AssetType type)
    {
        const std::string suffix = type == AssetType::Material ? "_Materials" : type == AssetType::Animation ? "_Animations" : "";
        const std::string dir = path.parent_path().filename().string();
        if (suffix.empty() || dir.size() <= suffix.size() || !dir.ends_with(suffix)) return UUID::Invalid();

        const std::string stem = dir.substr(0, dir.size() - suffix.size());
        UUID owner = UUID::Invalid();
        u32 models = 0;
        std::error_code ec;
        for (const char* ext : { ".fbx", ".obj", ".gltf", ".glb", ".dae", ".blend", ".md5mesh" })
        {
            const fs::path model = path.parent_path().parent_path() / (stem + ext);
            if (!fs::exists(model, ec)) continue;
            ++models;
            MetaFile meta(UUID::Invalid());
            if (meta.Load(model.string() + ".meta")) owner = meta.GetUUID();
        }
        if (models != 1 || !owner.IsValid()) return UUID::Invalid();
        return MetaFile::Derive(owner, (type == AssetType::Material ? "material:" : "") + path.stem().string());
    }

    // Every new path gets its id here. A derived id can belong to a file the user moved or renamed: that file keeps
    // it and the new one gets another.
    UUID AssetDatabase::MintUUID_Unlocked(const fs::path& path, AssetType type, UUID minted)
    {
        if (!minted.IsValid()) minted = ExtractedAssetId(path, type);
        if (auto it = s_Assets.find(minted); it != s_Assets.end() && it->second.Path != path) minted = UUID::Invalid();
        return MetaFile::Create(path, type, minted);
    }

    std::unique_ptr<FileWatcher> AssetDatabase::s_FileWatcher;
    std::vector<std::pair<fs::path, FileWatcher::FileStatus>> AssetDatabase::s_PendingChanges;
    std::mutex AssetDatabase::s_PendingMutex;
    std::vector<AssetDatabase::ChangeCallback> AssetDatabase::s_ChangeCallbacks;
    fs::path AssetDatabase::s_ProjectRoot;
    fs::path AssetDatabase::s_EngineAssetsRoot;
    std::unordered_set<UUID, UUIDHash> AssetDatabase::s_EngineUUIDs;

    std::unordered_map<UUID, u64, UUIDHash> AssetDatabase::s_ArtifactHashes;
    AssetDatabase::KeyMap AssetDatabase::s_SavedEngineKeys;
    u64 AssetDatabase::s_ShaderModules = 0;

    std::unordered_set<UUID, UUIDHash> AssetDatabase::s_SelfWrites;
    std::mutex AssetDatabase::s_SelfWriteMutex;

    // ---- Phase 1: Engine-only init (register shaders, fonts) ----

    void AssetDatabase::InitEngine(const std::filesystem::path& engineAssetsRoot)
    {
        LH_PROFILE_FUNCTION();
        std::lock_guard<std::mutex> lock(s_Mutex);

        s_EngineAssetsRoot = engineAssetsRoot;
        s_Assets.clear();
        s_PathToUuid.clear();
        s_DirtyAssets.clear();
        s_EngineUUIDs.clear();
        s_SavedEngineKeys = ReadKeys(EngineStatePath());
        for (const auto& [uuid, hash] : s_SavedEngineKeys) s_ArtifactHashes[uuid] = hash;
        s_ShaderModules = ShaderModulesHash();

        if (engineAssetsRoot.empty() || !fs::exists(engineAssetsRoot))
        {
            LH_LOG(Assets, warn, "AssetDatabase: Engine assets root not found: {}", engineAssetsRoot.string());
            return;
        }

        u32 engineAssetCount = 0;
        for (const auto& entry : fs::recursive_directory_iterator(engineAssetsRoot))
        {
            if (!entry.is_regular_file()) continue;
            const auto& path = entry.path();
            if (path.extension() == ".meta") continue;

            AssetType type = FileSystem::ClassifyFileType(path);
            if (type == AssetType::None) continue;

            // Slang modules under common/ + registry/ are pulled in via the compiler's search path, never as
            // standalone shader assets; skip them so the scan never mints a meta + fails to compile an
            // entry-less module (e.g. mat_graph_registry, material_bindings_*).
            if (path.extension() == ".slang")
            {
                const std::string parent = path.parent_path().filename().string();
                if (parent == "common" || parent == "registry") continue;
            }

            UUID uuid = UUID::Invalid();
            fs::path metaPath = path;
            metaPath += ".meta";

            if (fs::exists(metaPath))
            {
                MetaFile meta(UUID::Invalid());
                if (meta.Load(metaPath))
                    uuid = meta.GetUUID();
            }

            if (!uuid.IsValid())
            {
                uuid = MetaFile::Create(path, type);
                LH_LOG(Assets, debug, "AssetDatabase: Generated meta for engine asset {}", path.filename().string());
            }

            s_Assets[uuid] = { path, type };
            s_PathToUuid[path] = uuid;
            s_EngineUUIDs.insert(uuid);
            engineAssetCount++;

            // Check hash and mark dirty if artifact is stale or missing
            if (AssetManager::HasImporter(type))
            {
                fs::path metaP = path; metaP += ".meta";
                u64 currentHash = CalculateAssetHash(path, metaP, type);
                if (s_ArtifactHashes[uuid] != currentHash || !fs::exists(GetArtifactPath(uuid)))
                {
                    s_ArtifactHashes[uuid] = currentHash;
                    fs::path artifact = GetArtifactPath(uuid);
                    if (fs::exists(artifact)) fs::remove(artifact);
                    s_DirtyAssets.push_back(uuid);
                }
            }
        }

        // Ensure engine artifact cache directory exists
        fs::create_directories(FileSystem::EnginePath("Library/Artifacts"));
        std::erase_if(s_ArtifactHashes, [](const auto& entry) { return !s_EngineUUIDs.contains(entry.first); });
        SaveEngineKeys_Unlocked();

        LH_LOG(Assets, info, "AssetDatabase: Registered {} engine assets, {} to cook", engineAssetCount, s_DirtyAssets.size());
    }

    // ---- Phase 2: Load project assets (called when user selects a project) ----

    void AssetDatabase::LoadProject(const std::filesystem::path& projectAssetsRoot)
    {
        LH_PROFILE_FUNCTION();
        std::lock_guard<std::mutex> lock(s_Mutex);

        s_ProjectRoot = fs::absolute(projectAssetsRoot).parent_path();
        // projectAssetsRoot is <project>/assets/, but s_ProjectRoot must be <project>/; take it from
        // FileSystem, which already tracks the project root.
        s_ProjectRoot = FileSystem::ProjectPath();

        s_DirtyAssets.clear();

        if (!fs::exists(projectAssetsRoot))
        {
            LH_LOG(Assets, warn, "AssetDatabase: Project assets root does not exist: {}", projectAssetsRoot.string());
            return;
        }

        // Ensure Library exists for this project
        fs::create_directories(FileSystem::ProjectPath("Library/Artifacts"));
        // Project files written before the engine had its own hold stale engine keys.
        for (const auto& [uuid, hash] : ReadKeys(FileSystem::ProjectPath("Library/State.json")))
            if (!s_EngineUUIDs.contains(uuid)) s_ArtifactHashes[uuid] = hash;
        s_ShaderModules = ShaderModulesHash();

        // Phase 1: Collect all file paths first.
        std::vector<fs::path> metaFiles;
        std::vector<fs::path> assetFiles;

        {
            LH_PROFILE_SCOPE("ScanFiles");
            for (const auto& entry : std::filesystem::recursive_directory_iterator(projectAssetsRoot))
            {
                if (!entry.is_regular_file()) continue;

                const auto& path = entry.path();
                if (path.extension() == ".meta")
                    metaFiles.push_back(path);
                else
                    assetFiles.push_back(path);
            }
        }

        // Files with a sidecar first: their ids are fixed, and a file without one must not take an id in use. Then
        // models, whose ids the extracted files' ids derive from.
        {
            const std::unordered_set<fs::path> sidecars(metaFiles.begin(), metaFiles.end());
            auto rank = [&](const fs::path& p) {
                fs::path meta = p;
                meta += ".meta";
                return sidecars.contains(meta) ? 0 : FileSystem::ClassifyFileType(p) == AssetType::Model ? 1 : 2;
            };
            std::vector<fs::path> ordered;
            ordered.reserve(assetFiles.size());
            for (int r = 0; r < 3; ++r)
                for (const fs::path& p : assetFiles) if (rank(p) == r) ordered.push_back(p);
            assetFiles = std::move(ordered);
        }

        u32 projectAssetCount = 0;

        // Phase 2: Process asset files; create .meta if missing, register in DB.
        for (const auto& path : assetFiles)
        {
            AssetType type = FileSystem::ClassifyFileType(path);
            if (type == AssetType::None) continue;

            UUID uuid = UUID::Invalid();
            fs::path metaPath = path;
            metaPath += ".meta";

            if (fs::exists(metaPath))
            {
                MetaFile meta(UUID::Invalid());
                if (meta.Load(metaPath))
                {
                    uuid = meta.GetUUID();
                    if (type == AssetType::Texture && HasBakeRecipe(meta))
                        RecordBake_Unlocked(uuid, meta.GetDependencies());
                }
                else
                    LH_LOG(Assets, error, "AssetDatabase: Failed to load meta file: {}", metaPath.string());
            }

            if (!uuid.IsValid())
            {
                uuid = MintUUID_Unlocked(path, type);
                LH_LOG(Assets, debug, "AssetDatabase: Generated meta file for {} -> UUID {}", path.filename().string(), uuid.ToString());
            }

            s_Assets[uuid] = { path, type };
            s_PathToUuid[path] = uuid;
            projectAssetCount++;

            // Only check hash/reimport for types that have importers
            if (AssetManager::HasImporter(type))
            {
                u64 currentHash = CalculateAssetHash(path, metaPath, type);
                if (s_ArtifactHashes[uuid] != currentHash || !fs::exists(GetArtifactPath(uuid)))
                {
                    LH_LOG(Assets, debug, "AssetDatabase: Re-importing {}", path.filename().string());
                    s_ArtifactHashes[uuid] = currentHash;
                    fs::path artifact = GetArtifactPath(uuid);
                    if (fs::exists(artifact)) fs::remove(artifact);
                    s_DirtyAssets.push_back(uuid);
                }
            }
        }

        // Phase 3: Delete orphaned .meta files (source asset was deleted)
        for (const auto& path : metaFiles)
        {
            if (SourcesReadOnly()) break;
            fs::path assetPath = path;
            assetPath.replace_extension("");
            if (!fs::exists(assetPath))
            {
                LH_LOG(Assets, warn, "AssetDatabase: Deleting orphaned meta file: {}", path.filename().string());
                fs::remove(path);
            }
        }

        QueueStaleBakes_Unlocked();
        s_Revision.fetch_add(1, std::memory_order_release);

        LH_LOG(Assets, info, "AssetDatabase: Scanned {} project assets", projectAssetCount);
        SaveLibraryState_Unlocked();
    }

    // ---- Unload project assets (keeps engine assets intact) ----

    void AssetDatabase::UnloadProject()
    {
        LH_PROFILE_FUNCTION();
        StopWatching();

        std::lock_guard<std::mutex> lock(s_Mutex);

        // Remove all non-engine assets from the registry
        std::vector<UUID> toRemove;
        for (const auto& [uuid, meta] : s_Assets)
        {
            std::string pathStr = meta.Path.string();
            std::string engineStr = s_EngineAssetsRoot.string();
            if (pathStr.rfind(engineStr, 0) != 0) // Not under engine root
                toRemove.push_back(uuid);
        }

        for (const auto& uuid : toRemove)
        {
            s_PathToUuid.erase(s_Assets[uuid].Path);
            s_Assets.erase(uuid);
        }

        s_DirtyAssets.clear();
        std::erase_if(s_ArtifactHashes, [](const auto& entry) { return !s_EngineUUIDs.contains(entry.first); });
        s_Bakes.clear();
        s_ProjectRoot.clear();
        s_Revision.fetch_add(1, std::memory_order_release);

        LH_LOG(Assets, info, "AssetDatabase: Project unloaded, {} engine assets remain", s_Assets.size());
    }

    // ---- Shutdown ----

    void AssetDatabase::Shutdown()
    {
        StopWatching();

        std::lock_guard<std::mutex> lock(s_Mutex);
        s_Assets.clear();
        s_PathToUuid.clear();
        s_DirtyAssets.clear();
        s_ArtifactHashes.clear();
        s_SavedEngineKeys.clear();
        s_ChangeCallbacks.clear();
        s_EngineUUIDs.clear();
        s_Bakes.clear();
    }

    void AssetDatabase::ClearDirtyAssets()
    {
        std::lock_guard<std::mutex> lock(s_Mutex);
        s_DirtyAssets.clear();
    }

    // ---- Queries & Registration ----

    const AssetMetadata& AssetDatabase::GetMetadata(UUID uuid)
    {
        std::lock_guard<std::mutex> lock(s_Mutex);
        static AssetMetadata empty;
        auto it = s_Assets.find(uuid);
        return (it != s_Assets.end()) ? it->second : empty;
    }

    UUID AssetDatabase::GetUUID(const std::filesystem::path& path)
    {
        std::lock_guard<std::mutex> lock(s_Mutex);
        return GetUUID_Unlocked(path);
    }

    UUID AssetDatabase::GetUUID_Unlocked(const std::filesystem::path& path)
    {
        auto it = s_PathToUuid.find(path);
        return (it != s_PathToUuid.end()) ? it->second : UUID::Invalid();
    }

    std::filesystem::path AssetDatabase::GetArtifactPath(UUID uuid)
    {
        if (s_EngineUUIDs.count(uuid))
            return FileSystem::EnginePath("Library/Artifacts") / (uuid.ToString() + ".luth");
        return FileSystem::ProjectPath("Library/Artifacts") / (uuid.ToString() + ".luth");
    }

    bool AssetDatabase::Exists(UUID uuid)
    {
        std::lock_guard<std::mutex> lock(s_Mutex);
        return s_Assets.find(uuid) != s_Assets.end();
    }

    void AssetDatabase::RegisterAsset(const std::filesystem::path& path, UUID uuid, AssetType type)
    {
        std::lock_guard<std::mutex> lock(s_Mutex);
        RegisterAsset_Unlocked(path, uuid, type);
    }

    void AssetDatabase::RecordBake(UUID baked, const std::vector<UUID>& inputs)
    {
        std::lock_guard<std::mutex> lock(s_Mutex);
        RecordBake_Unlocked(baked, inputs);
    }

    void AssetDatabase::RecordBake_Unlocked(UUID baked, const std::vector<UUID>& inputs)
    {
        if (!baked.IsValid()) return;
        s_Bakes[baked] = inputs;
    }

    std::vector<UUID> AssetDatabase::BakesUsing(UUID input)
    {
        std::lock_guard<std::mutex> lock(s_Mutex);
        return BakesUsing_Unlocked(input);
    }

    std::vector<UUID> AssetDatabase::BakesUsing_Unlocked(UUID input)
    {
        std::vector<UUID> bakes;
        for (const auto& [baked, inputs] : s_Bakes)
            if (std::find(inputs.begin(), inputs.end(), input) != inputs.end())
                bakes.push_back(baked);
        return bakes;
    }

    void AssetDatabase::QueueRebake(UUID baked)
    {
        // A job of its own, under the import gate as a source writer (it writes a PNG and a .meta), so it never
        // runs beside a model import baking the same map. Takes no database lock here: callers may hold it.
        UUID* req = new UUID(baked);
        JobSystem::Execute([](JobSystem::JobArgs args) {
            UUID* id = static_cast<UUID*>(args.data);
            AssetManager::RunSourceWrite([id] {
                if (!TextureBaker::Rebake(*id))
                    LH_LOG(Assets, warn, "AssetDatabase: could not redo bake {} (no recipe or an input is gone)",
                           id->ToString());
            });
            delete id;
        }, req, nullptr, "Rebake", JobSystem::Priority::Low);
    }

    void AssetDatabase::QueueStaleBakes_Unlocked()
    {
        std::error_code ec;
        for (const auto& [baked, inputs] : s_Bakes)
        {
            auto bakedIt = s_Assets.find(baked);
            if (bakedIt == s_Assets.end()) continue;
            const auto bakedTime = fs::last_write_time(bakedIt->second.Path, ec);
            if (ec) { ec.clear(); continue; }
            for (const UUID& input : inputs)
            {
                auto inIt = s_Assets.find(input);
                if (inIt == s_Assets.end()) continue;
                const auto inputTime = fs::last_write_time(inIt->second.Path, ec);
                if (!ec && inputTime > bakedTime)
                {
                    const std::string map = bakedIt->second.Path.filename().string(), in = inIt->second.Path.filename().string();
                    if (SourcesReadOnly())   // a bake writes a PNG beside the model
                        LH_LOG(Assets, warn, "AssetDatabase: '{}' is older than its input '{}' and the sources are read-only:"
                               " this run uses the old bake", map, in);
                    else
                    {
                        LH_LOG(Assets, info, "AssetDatabase: '{}' is older than its input '{}'; baking it again", map, in);
                        QueueRebake(baked);
                    }
                    break;
                }
                ec.clear();
            }
        }
    }

    UUID AssetDatabase::GetOrCreateUUID(const std::filesystem::path& path, AssetType type, UUID minted)
    {
        std::lock_guard<std::mutex> lock(s_Mutex);
        if (UUID known = GetUUID_Unlocked(path); known.IsValid()) return known;
        const UUID uuid = MintUUID_Unlocked(path, type, minted);
        RegisterAsset_Unlocked(path, uuid, type);
        return uuid;
    }

    void AssetDatabase::RegisterAsset_Unlocked(const std::filesystem::path& path, UUID uuid, AssetType type)
    {
        s_Assets[uuid] = { path, type };
        s_PathToUuid[path] = uuid;
        s_Revision.fetch_add(1, std::memory_order_release);
    }

    void AssetDatabase::UnregisterAsset(UUID uuid)
    {
        std::lock_guard<std::mutex> lock(s_Mutex);
        UnregisterAsset_Unlocked(uuid);
    }

    void AssetDatabase::UnregisterAsset_Unlocked(UUID uuid)
    {
        auto it = s_Assets.find(uuid);
        if (it != s_Assets.end())
        {
            s_PathToUuid.erase(it->second.Path);
            s_Assets.erase(it);
            s_Revision.fetch_add(1, std::memory_order_release);
        }
    }

    // ---- Library State Persistence ----

    fs::path AssetDatabase::EngineStatePath() { return FileSystem::EnginePath("Library/State.json"); }

    AssetDatabase::KeyMap AssetDatabase::ReadKeys(const fs::path& path)
    {
        KeyMap keys;
        std::ifstream file(path);
        if (!file.is_open()) return keys;

        // A missing key only costs a cook, so an unreadable file is reported and dropped.
        const nlohmann::json json = nlohmann::json::parse(file, nullptr, /*allow_exceptions*/ false);
        if (!json.is_object())
        {
            LH_LOG(Assets, warn, "AssetDatabase: '{}' is unreadable; cooking its assets again", path.string());
            return keys;
        }
        for (const auto& [key, value] : json.items())
            if (value.is_number_unsigned()) keys[UUID::FromString(key)] = value.get<u64>();
        return keys;
    }

    bool AssetDatabase::WriteKeys(const fs::path& path, const KeyMap& keys)
    {
        nlohmann::json json = nlohmann::json::object();
        for (const auto& [uuid, hash] : keys) json[uuid.ToString()] = hash;

        // tmp + rename: an editor and a capture can share one Library, and a reader must never see half a file.
        fs::path tmp = path;
        tmp += ".tmp" + std::to_string(GetCurrentProcessId());
        {
            std::ofstream file(tmp);
            if (file.is_open()) file << json.dump(4);
            if (!file) { LH_LOG(Assets, warn, "AssetDatabase: cannot write '{}'", tmp.string()); return false; }
        }
        std::error_code ec;
        fs::rename(tmp, path, ec);
        if (ec)
        {
            LH_LOG(Assets, warn, "AssetDatabase: cannot replace '{}': {}", path.string(), ec.message());
            fs::remove(tmp, ec);
            return false;
        }
        return true;
    }

    void AssetDatabase::SaveEngineKeys_Unlocked()  // caller must hold s_Mutex
    {
        KeyMap now;
        for (const auto& entry : s_ArtifactHashes)
            if (s_EngineUUIDs.contains(entry.first)) now.insert(entry);
        if (now == s_SavedEngineKeys) return;

        KeyMap file = ReadKeys(EngineStatePath());
        if (file.empty()) file = now;   // gone or unreadable: nothing to merge with
        for (const auto& [uuid, hash] : now)
            if (auto it = s_SavedEngineKeys.find(uuid); it == s_SavedEngineKeys.end() || it->second != hash) file[uuid] = hash;
        for (const auto& entry : s_SavedEngineKeys)
            if (!now.contains(entry.first)) file.erase(entry.first);
        if (WriteKeys(EngineStatePath(), file)) s_SavedEngineKeys = std::move(now);
    }

    void AssetDatabase::SaveLibraryState_Unlocked()  // caller must hold s_Mutex
    {
        SaveEngineKeys_Unlocked();
        if (!FileSystem::HasProject()) return;
        KeyMap keys;
        for (const auto& entry : s_ArtifactHashes)
            if (!s_EngineUUIDs.contains(entry.first)) keys.insert(entry);
        WriteKeys(FileSystem::ProjectPath("Library/State.json"), keys);
    }

    // Shared Slang modules are imports, not assets, so no key of their own records an edit to one.
    u64 AssetDatabase::ShaderModulesHash()
    {
        u64 hash = 0;
        for (const char* dir : { "shaders/common", "shaders/registry" })
        {
            std::error_code ec;
            for (const auto& entry : fs::directory_iterator(FileSystem::EngineAssetsPath(dir), ec))
            {
                if (entry.path().extension() != ".slang") continue;
                const auto time = entry.last_write_time(ec);
                const u64  size = entry.file_size(ec);
                // Summed: directory order is unspecified. The name is in, so a rename counts.
                u64 file = std::hash<std::string>{}(entry.path().filename().string());
                file = (file ^ static_cast<u64>(time.time_since_epoch().count())) * 1099511628211ULL;
                file = (file ^ size) * 1099511628211ULL;
                hash += file;
            }
        }
        return hash;
    }

    u64 AssetDatabase::SourceStamp(const fs::path& path, AssetType type)
    {
        std::error_code ec;
        const auto time = fs::last_write_time(path, ec);
        u64 stamp = static_cast<u64>(time.time_since_epoch().count()) * 1099511628211ULL ^ fs::file_size(path, ec);
        if (type == AssetType::Shader) stamp = stamp * 1099511628211ULL ^ ShaderModulesHash();
        return stamp;
    }

    u64 AssetDatabase::CalculateAssetHash(const fs::path& source, const fs::path& meta, AssetType type)
    {
        // FNV-1a over timestamps and file size; order-dependent, no information loss.
        u64 hash = 14695981039346656037ULL;  // FNV-1a offset basis
        auto mix = [&hash](u64 val) {
            const u8* bytes = reinterpret_cast<const u8*>(&val);
            for (size_t i = 0; i < sizeof(u64); ++i) {
                hash ^= bytes[i];
                hash *= 1099511628211ULL;  // FNV-1a prime
            }
        };

        if (fs::exists(source)) {
            mix(static_cast<u64>(fs::last_write_time(source).time_since_epoch().count()));
            mix(fs::file_size(source));
        }
        if (fs::exists(meta)) {
            mix(static_cast<u64>(fs::last_write_time(meta).time_since_epoch().count()));
        }
        // Version 1 leaves the key as it was, so existing artifacts stay valid until an importer bumps its version.
        if (const u32 version = AssetManager::ImporterVersion(type); version > 1)
            mix(version);
        if (type == AssetType::Shader)
            mix(s_ShaderModules);

        return hash;
    }

    // ---- File Ingestion (drag-and-drop, external import) ----

    static bool IsImageExtension(const fs::path& ext)
    {
        static const std::unordered_set<std::string> s_Exts = {
            ".png", ".jpg", ".jpeg", ".tga", ".bmp", ".tiff", ".tif"
        };
        std::string lower = ext.string();
        for (auto& c : lower) c = (char)std::tolower((unsigned char)c);
        return s_Exts.contains(lower);
    }

    // Minimal percent-decode for glTF URIs (handles %20 etc.); leaves malformed escapes intact.
    static std::string PercentDecode(const std::string& s)
    {
        auto hex = [](char c) -> int {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            if (c >= 'A' && c <= 'F') return c - 'A' + 10;
            return -1;
        };
        std::string out;
        out.reserve(s.size());
        for (size_t i = 0; i < s.size(); ++i) {
            if (s[i] == '%' && i + 2 < s.size()) {
                int hi = hex(s[i + 1]), lo = hex(s[i + 2]);
                if (hi >= 0 && lo >= 0) { out.push_back(static_cast<char>(hi * 16 + lo)); i += 2; continue; }
            }
            out.push_back(s[i]);
        }
        return out;
    }

    // glTF (text .gltf) keeps geometry in a sibling binary buffer named by buffers[].uri; Assimp loads
    // it directly (not via the texture resolver), so it must sit next to the model or import fails.
    // Copy each external (non-data:) buffer, preserving its relative subpath under destDir. (.glb
    // embeds its buffer; .obj/.fbx have no such manifest.)
    static void CopyGltfBuffers(const fs::path& srcGltf, const fs::path& destDir)
    {
        std::ifstream in(srcGltf);
        if (!in.is_open()) return;

        nlohmann::json gltf;
        try { in >> gltf; }
        catch (...) { LH_LOG(Assets, warn, "CopyGltfBuffers: cannot parse {0}", srcGltf.filename().string()); return; }

        if (!gltf.contains("buffers")) return;
        for (const auto& buf : gltf["buffers"]) {
            if (!buf.contains("uri") || !buf["uri"].is_string()) continue;
            std::string uri = buf["uri"].get<std::string>();
            if (uri.empty() || uri.rfind("data:", 0) == 0) continue; // embedded data URI

            fs::path rel = fs::path(PercentDecode(uri));
            fs::path src = srcGltf.parent_path() / rel;
            fs::path dst = destDir / rel;
            std::error_code ec;
            if (!fs::exists(src, ec)) {
                LH_LOG(Assets, warn, "CopyGltfBuffers: referenced buffer missing: {0}", src.string());
                continue;
            }
            fs::create_directories(dst.parent_path(), ec);
            fs::copy_file(src, dst, fs::copy_options::overwrite_existing, ec);
            if (ec) LH_LOG(Assets, warn, "CopyGltfBuffers: copy failed {0}: {1}", src.string(), ec.message());
        }
    }

    // glTF references its textures by relative URI, often deeply nested (e.g. objects/props/x/foo.png). Copy each
    // referenced image PRESERVING that relative path under destDir, so the imported glTF resolves it directly at any
    // depth. Embedded (buffer-view / data:) images are skipped; so are formats the engine can't load (e.g. .dds),
    // since materials reference the loadable siblings the glTF also lists.
    static void CopyGltfImages(const fs::path& srcGltf, const fs::path& destDir)
    {
        std::ifstream in(srcGltf);
        if (!in.is_open()) return;

        nlohmann::json gltf;
        try { in >> gltf; }
        catch (...) { LH_LOG(Assets, warn, "CopyGltfImages: cannot parse {0}", srcGltf.filename().string()); return; }

        if (!gltf.contains("images")) return;
        int copied = 0, missing = 0;
        for (const auto& img : gltf["images"]) {
            if (!img.contains("uri") || !img["uri"].is_string()) continue;   // buffer-view image (embedded)
            std::string uri = img["uri"].get<std::string>();
            if (uri.empty() || uri.rfind("data:", 0) == 0) continue;         // embedded data URI

            fs::path rel = fs::path(PercentDecode(uri));
            if (!IsImageExtension(rel.extension())) continue;                 // skip .dds etc. the engine can't load
            fs::path src = srcGltf.parent_path() / rel;
            fs::path dst = destDir / rel;
            std::error_code ec;
            if (!fs::exists(src, ec)) { ++missing; continue; }
            fs::create_directories(dst.parent_path(), ec);
            fs::copy_file(src, dst, fs::copy_options::skip_existing, ec);
            if (!ec) ++copied;
            else LH_LOG(Assets, warn, "CopyGltfImages: copy failed {0}: {1}", src.string(), ec.message());
        }
        if (copied || missing)
            LH_LOG(Assets, info, "CopyGltfImages: copied {0} texture(s) (paths preserved), {1} referenced file(s) missing", copied, missing);
    }

    std::vector<fs::path> AssetDatabase::GetPathsOfType(AssetType type)
    {
        std::vector<fs::path> paths;
        std::lock_guard<std::mutex> lock(s_Mutex);
        paths.reserve(s_Assets.size());
        for (const auto& [uuid, meta] : s_Assets)
            if (meta.Type == type)
                paths.push_back(meta.Path);
        return paths;
    }

    void AssetDatabase::IngestFile(const fs::path& sourcePath, const fs::path& destDir)
    {
        LH_PROFILE_FUNCTION();
        try {
            if (!fs::exists(sourcePath)) {
                LH_LOG(Assets, error, "IngestFile: source not found: {0}", sourcePath.string());
                return;
            }

            AssetType resType = FileSystem::ClassifyFileType(sourcePath);
            if (resType == AssetType::None) {
                LH_LOG(Assets, warn, "IngestFile: unsupported file type: {0}", sourcePath.string());
                return;
            }

            fs::path destPath = destDir / sourcePath.filename();
            FileSystem::CreateDirectories(destDir);
            fs::copy_file(sourcePath, destPath, fs::copy_options::overwrite_existing);
            LH_LOG(Assets, info, "Imported {0} to {1}", sourcePath.filename().string(), destPath.string());

            // For model assets, bring the textures across alongside the model.
            if (resType == AssetType::Model) {
                std::string ext = sourcePath.extension().string();
                for (auto& c : ext) c = (char)std::tolower((unsigned char)c);

                if (ext == ".gltf") {
                    // glTF references its .bin buffer + textures by relative URI; copy both preserving the relative
                    // paths so the imported glTF resolves them directly however deeply they nest (objects/, textures/).
                    CopyGltfBuffers(sourcePath, destDir);
                    CopyGltfImages(sourcePath, destDir);
                }
                else {
                    // FBX/OBJ reference textures by filename, so gather images from the model folder and its common
                    // texture subdirs (RECURSIVELY, to catch nested layouts) into a flat <model>_Textures/.
                    fs::path texDestDir = destDir / (sourcePath.stem().string() + "_Textures");
                    fs::path srcDir = sourcePath.parent_path();

                    std::vector<fs::path> scanDirs;
                    for (const char* sub : k_CommonTextureDirs) {
                        fs::path candidate = srcDir / sub;
                        if (fs::exists(candidate) && fs::is_directory(candidate))
                            scanDirs.push_back(candidate);
                    }

                    bool copiedAny = false;
                    auto copyImg = [&](const fs::path& p) {
                        if (!IsImageExtension(p.extension())) return;
                        if (!copiedAny) { fs::create_directories(texDestDir); copiedAny = true; }
                        fs::path imgDest = texDestDir / p.filename();
                        std::error_code ec;
                        if (!fs::exists(imgDest)) fs::copy_file(p, imgDest, fs::copy_options::skip_existing, ec);
                    };
                    // Model-folder root non-recursively (don't drag in a sibling model's images), then each common
                    // texture dir recursively (its nested subfolders hold this model's textures).
                    for (const auto& entry : fs::directory_iterator(srcDir))
                        if (entry.is_regular_file()) copyImg(entry.path());
                    for (const auto& dir : scanDirs)
                        for (const auto& entry : fs::recursive_directory_iterator(dir, fs::directory_options::skip_permission_denied))
                            if (entry.is_regular_file()) copyImg(entry.path());

                    if (copiedAny)
                        LH_LOG(Assets, info, "Copied adjacent textures to {0}", texDestDir.filename().string());
                }
            }

            UUID newUuid = GetOrCreateUUID(destPath, resType);

            if (AssetManager::HasImporter(resType))
                AssetManager::Import(newUuid);

            LH_LOG(Assets, info, "Created asset {0} with UUID {1}", destPath.filename().string(), newUuid.ToString());

            // Notify subscribers now: pre-registration makes the watcher's later Created event a dedup no-op.
            for (auto& cb : s_ChangeCallbacks)
                cb();
        }
        catch (const fs::filesystem_error& err) {
            LH_LOG(Assets, error, "IngestFile failed: {0} - {1}", sourcePath.string(), err.what());
        }
        catch (const std::exception& ex) {
            LH_LOG(Assets, error, "IngestFile error: {0} - {1}", sourcePath.string(), ex.what());
        }
    }

    void AssetDatabase::IngestFileAsync(const fs::path& sourcePath, const fs::path& destDir)
    {
        // Whole ingest runs on a worker: the copy + import are the freeze, and everything IngestFile
        // touches off the main thread is already safe -- RegisterAsset/MetaFile are s_Mutex-locked, and
        // the change callbacks only stage flags / enqueue on the MainThread event bus / push under a SpinLock.
        struct IngestReq { fs::path Src; fs::path Dest; };
        IngestReq* req = new IngestReq{ sourcePath, destDir };
        JobSystem::Execute([](JobSystem::JobArgs args) {
            IngestReq* r = (IngestReq*)args.data;
            AssetDatabase::IngestFile(r->Src, r->Dest);
            delete r;
        }, req, nullptr, "IngestFile", JobSystem::Priority::Low);
    }

    // ---- File System Watching ----

    void AssetDatabase::StartWatching()
    {
        if (s_FileWatcher) return;
        if (s_ProjectRoot.empty()) return;

        s_FileWatcher = std::make_unique<FileWatcher>(1.0f);
        s_FileWatcher->AddWatch(s_ProjectRoot);

        // Also watch engine assets so that engine shader edits trigger reimport
        if (!s_EngineAssetsRoot.empty() && fs::exists(s_EngineAssetsRoot))
            s_FileWatcher->AddWatch(s_EngineAssetsRoot);

        s_FileWatcher->SetCallback([](const fs::path& path, FileWatcher::FileStatus status) {
            if (path.extension() == ".meta") return;
            if (path.string().find("Library") != std::string::npos) return;
            // <project>/.luth holds editor state (autosaves, thumbnails, settings), not assets: ingesting an
            // autosave minted a .meta beside it and registered it as a scene.
            const std::string state = (s_ProjectRoot / ".luth").lexically_normal().generic_string() + "/";
            if (path.lexically_normal().generic_string().starts_with(state)) return;

            std::lock_guard<std::mutex> lock(s_PendingMutex);
            s_PendingChanges.push_back({ path, status });
        });

        s_FileWatcher->Start(true);
        LH_LOG(Assets, info, "AssetDatabase: File watcher started on '{}'", s_ProjectRoot.string());
    }

    void AssetDatabase::StopWatching()
    {
        if (s_FileWatcher) {
            s_FileWatcher->Stop();
            s_FileWatcher.reset();
        }
    }

    void AssetDatabase::AddChangeCallback(ChangeCallback cb)
    {
        s_ChangeCallbacks.push_back(std::move(cb));
    }

    void AssetDatabase::ForgetArtifactKey(UUID uuid)
    {
        std::lock_guard<std::mutex> lock(s_Mutex);
        if (s_ArtifactHashes.erase(uuid) > 0) SaveLibraryState_Unlocked();
    }

    void AssetDatabase::SuppressNextReimport(const UUID& uuid)
    {
        std::lock_guard<std::mutex> lock(s_SelfWriteMutex);
        s_SelfWrites.insert(uuid);
    }

    bool AssetDatabase::ConsumeSelfWrite(const UUID& uuid)
    {
        std::lock_guard<std::mutex> lock(s_SelfWriteMutex);
        return s_SelfWrites.erase(uuid) > 0;
    }

    void AssetDatabase::ProcessPendingChanges()
    {
        LH_PROFILE_FUNCTION();
        std::vector<std::pair<fs::path, FileWatcher::FileStatus>> batch;
        {
            std::lock_guard<std::mutex> lock(s_PendingMutex);
            if (s_PendingChanges.empty()) return;
            batch.swap(s_PendingChanges);
        }

        bool anyChange = false;

        {
            std::lock_guard<std::mutex> lock(s_Mutex);
            s_ShaderModules = ShaderModulesHash();

            for (auto& [path, status] : batch)
            {
                // Replaced, not deleted (an editor or git swapping the file between two polls): dropping the sidecar
                // here would give the same file a new identity.
                std::error_code existsEc;
                if (status == FileWatcher::FileStatus::Deleted && fs::exists(path, existsEc))
                    status = FileWatcher::FileStatus::Modified;
                if (status == FileWatcher::FileStatus::Created)
                {
                    AssetType type = FileSystem::ClassifyFileType(path);
                    if (type == AssetType::None) continue;
                    if (GetUUID_Unlocked(path).IsValid()) continue;

                    UUID uuid = UUID::Invalid();
                    fs::path metaPath = path; metaPath += ".meta";
                    if (fs::exists(metaPath)) {
                        MetaFile meta(UUID::Invalid());
                        if (meta.Load(metaPath))
                            uuid = meta.GetUUID();
                    }
                    if (!uuid.IsValid())
                        uuid = MintUUID_Unlocked(path, type);

                    RegisterAsset_Unlocked(path, uuid, type);
                    LH_LOG(Assets, info, "AssetDatabase: Hot-added '{}'", path.filename().string());

                    if (AssetManager::HasImporter(type))
                        s_DirtyAssets.push_back(uuid);

                    anyChange = true;
                }
                else if (status == FileWatcher::FileStatus::Modified)
                {
                    UUID uuid = GetUUID_Unlocked(path);
                    if (!uuid.IsValid()) continue;

                    fs::path metaPath = path; metaPath += ".meta";
                    const auto typeIt = s_Assets.find(uuid);
                    const AssetType modifiedType = typeIt != s_Assets.end() ? typeIt->second.Type : AssetType::None;
                    u64 newHash = CalculateAssetHash(path, metaPath, modifiedType);

                    // Editor-originated write (autosave): the in-memory asset is the source of truth; a
                    // reimport would evict the live instance the inspector edits. Consume BEFORE the
                    // hash-dedup early-out so a deduped event can't leak the token, and refresh the
                    // recorded hash so a later genuine external edit still reimports.
                    if (ConsumeSelfWrite(uuid)) { s_ArtifactHashes[uuid] = newHash; continue; }

                    if (s_ArtifactHashes[uuid] == newHash) continue;
                    s_ArtifactHashes[uuid] = newHash;

                    fs::path artifact = GetArtifactPath(uuid);
                    if (fs::exists(artifact)) fs::remove(artifact);

                    // Re-cook and reload with no vacancy: the resident instance keeps serving until its
                    // replacement is ready (see AssetManager::RequestReload).
                    AssetManager::RequestReload(uuid);

                    s_DirtyAssets.push_back(uuid);

                    // A texture other maps were baked from: redo those bakes from their recipes.
                    for (const UUID& baked : BakesUsing_Unlocked(uuid))
                    {
                        if (SourcesReadOnly())
                        {
                            LH_LOG(Assets, warn, "AssetDatabase: '{}' feeds a baked map and the sources are read-only: this "
                                   "run uses the old bake", path.filename().string());
                            break;
                        }
                        LH_LOG(Assets, info, "AssetDatabase: '{}' feeds a baked map; baking it again",
                               path.filename().string());
                        QueueRebake(baked);
                    }
                    LH_LOG(Assets, info, "AssetDatabase: Hot-modified '{}', queued for reimport", path.filename().string());
                    anyChange = true;
                }
                else if (status == FileWatcher::FileStatus::Deleted)
                {
                    UUID uuid = GetUUID_Unlocked(path);
                    if (!uuid.IsValid()) continue;

                    fs::path artifact = GetArtifactPath(uuid);
                    if (fs::exists(artifact)) fs::remove(artifact);

                    fs::path metaPath = path; metaPath += ".meta";
                    if (!SourcesReadOnly() && fs::exists(metaPath)) fs::remove(metaPath);

                    UnregisterAsset_Unlocked(uuid);
                    LH_LOG(Assets, info, "AssetDatabase: Hot-removed '{}'", path.filename().string());
                    anyChange = true;
                }
            }

            if (anyChange)
                SaveLibraryState_Unlocked();
        }

        // Callbacks run outside s_Mutex to avoid holding the lock during user code
        if (anyChange) {
            for (auto& cb : s_ChangeCallbacks)
                cb();
        }
    }
}