#pragma once

#include "luth/core/UUID.h"
#include "luth/resources/Asset.h"
#include "luth/resources/FileWatcher.h"
#include <atomic>
#include <filesystem>
#include <functional>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <mutex>
#include <vector>

namespace Luth
{
    // UUID-to-path index for engine and project assets. Two-phase lifecycle: InitEngine registers
    // built-ins (engine shaders, fonts) at startup, then LoadProject scans the user's .luthproj
    // assets directory once selected. File-watching invalidates entries on external edits;
    // subscribers see batched dirty-UUID lists through ChangeCallback.
    struct AssetMetadata
    {
        std::filesystem::path Path;
        AssetType Type = AssetType::None;
        bool IsLoaded = false;
    };

    class AssetDatabase
    {
    public:
        // Engine-only init: register engine-internal assets (shaders, fonts). No project needed.
        // Call at startup before any project is loaded.
        static void InitEngine(const std::filesystem::path& engineAssetsRoot);

        // Scan a project's assets directory and register everything found. Safe to call multiple
        // times (project switching); UnloadProject is the matching teardown.
        static void LoadProject(const std::filesystem::path& projectAssetsRoot);

        // Clear project-specific assets while keeping the engine built-ins intact. Used during
        // project switching to preserve shader/font state across the swap.
        static void UnloadProject();

        static void Shutdown();

        // Queries
        static const AssetMetadata& GetMetadata(UUID uuid);
        static UUID GetUUID(const std::filesystem::path& path);
        static std::filesystem::path GetArtifactPath(UUID uuid);
        static bool Exists(UUID uuid);
        // What a cook of `path` reads from disk (mtimes and sizes; for a shader, the shared modules too), without the
        // .meta, which an importer may stamp itself. Takes no lock.
        static u64 SourceStamp(const fs::path& path, AssetType type);

        // Snapshot of registered source paths of a given asset type, taken under s_Mutex (the registry accessor is
        // otherwise unsynchronized). Backs the importer's project-wide texture index.
        static std::vector<std::filesystem::path> GetPathsOfType(AssetType type);

        // Registry Management
        static void RegisterAsset(const std::filesystem::path& path, UUID uuid, AssetType type);

        // The path's UUID, minting its .meta (MetaFile::Create: an existing sidecar wins; `minted` seeds a new
        // one) and registering it when the path is new. Check, create and register happen under one lock, so two
        // importers (or an importer and the file watcher's hot-add) can never mint two UUIDs for one path.
        static UUID GetOrCreateUUID(const std::filesystem::path& path, AssetType type, UUID minted = UUID::Invalid());

        // A baked texture (TextureBaker) made from `inputs`. An edit to any input re-runs the bake's recipe
        // (stored in its .meta), and a scan that finds an input newer than its bake does the same. Recorded from
        // the baked map's .meta at scan (when it carries a recipe) and by the baker whenever it writes one.
        static void RecordBake(UUID baked, const std::vector<UUID>& inputs);

        // The baked maps made from `input` (empty for a texture nothing was baked from).
        static std::vector<UUID> BakesUsing(UUID input);
        static void UnregisterAsset(UUID uuid);

        static const std::unordered_map<UUID, AssetMetadata, UUIDHash>& GetRegistry() { return s_Assets; }
        static const std::vector<UUID>& GetDirtyAssets() { return s_DirtyAssets; }
        static void ClearDirtyAssets();

        // Copy a source file into the project assets directory, create the .meta sidecar, register
        // in the database, and run import if a matching importer exists. For model assets this
        // also discovers and copies adjacent textures so the import lands self-contained.
        static void IngestFile(const std::filesystem::path& sourcePath, const std::filesystem::path& destDir);

        // Fire-and-forget IngestFile on a worker: the copy (hundreds of MB for a model + textures) and
        // the import (Assimp + texture bakes) must not block the app loop. Used by the drag-drop handler.
        static void IngestFileAsync(const std::filesystem::path& sourcePath, const std::filesystem::path& destDir);

        // Hot reload: file system watching
        using ChangeCallback = std::function<void()>;
        static void StartWatching();
        static void StopWatching();
        static void ProcessPendingChanges();
        static void AddChangeCallback(ChangeCallback cb);

        // Editor self-write hint: the next file-change event for this asset is the editor saving its
        // own in-memory state; skip the reimport (which would evict the live instance being edited).
        static void SuppressNextReimport(const UUID& uuid);

        // Source files, sidecars and extracted assets are never written while set (a headless capture measures a
        // project, it must not edit it). Imports still cook artifacts into Library; what they would have written
        // beside the sources is counted in ImportReport::Deferred.
        static void SetSourcesReadOnly(bool readOnly) { s_SourcesReadOnly.store(readOnly, std::memory_order_relaxed); }
        static bool SourcesReadOnly() { return s_SourcesReadOnly.load(std::memory_order_relaxed); }

        // Counts changes to the set of registered assets.
        static u64 Revision() { return s_Revision.load(std::memory_order_acquire); }

        // Drops the saved artifact key, so the next project load imports the asset again.
        static void ForgetArtifactKey(UUID uuid);

    private:
        // Artifact keys persist per root: <engine>/Library/State.json and <project>/Library/State.json, each
        // holding only its own assets.
        static fs::path EngineStatePath();
        using KeyMap = std::unordered_map<UUID, u64, UUIDHash>;
        static KeyMap ReadKeys(const fs::path& path);   // empty when missing or unreadable
        static bool WriteKeys(const fs::path& path, const KeyMap& keys);
        // Writes only what this process changed, over what the file holds now: another process may have cooked since.
        static void SaveEngineKeys_Unlocked();
        static KeyMap s_SavedEngineKeys;   // the engine keys as last read or written here; empty before InitEngine
        static void SaveLibraryState_Unlocked();
        static u64 CalculateAssetHash(const fs::path& source, const fs::path& meta, AssetType type);
        static u64 ShaderModulesHash();
        static u64 s_ShaderModules;   // ShaderModulesHash, refreshed once per scan and per change batch

        // _Unlocked variants: caller must hold s_Mutex
        static UUID GetUUID_Unlocked(const fs::path& path);
        static void RegisterAsset_Unlocked(const fs::path& path, UUID uuid, AssetType type);
        static void UnregisterAsset_Unlocked(UUID uuid);

        static std::unordered_map<UUID, AssetMetadata, UUIDHash> s_Assets;
        static std::unordered_map<std::filesystem::path, UUID> s_PathToUuid;
        static std::vector<UUID> s_DirtyAssets;

        static std::unordered_map<UUID, std::vector<UUID>, UUIDHash> s_Bakes;   // baked texture -> its inputs
        static void RecordBake_Unlocked(UUID baked, const std::vector<UUID>& inputs);
        static std::vector<UUID> BakesUsing_Unlocked(UUID input);
        // After a scan: a bake older than one of its inputs is redone.
        static void QueueStaleBakes_Unlocked();
        // Re-runs a bake's recipe on a background job (TextureBaker::Rebake under the import gate).
        static void QueueRebake(UUID baked);
        static std::unordered_map<UUID, u64, UUIDHash> s_ArtifactHashes;
        static std::mutex s_Mutex;

        // File watcher state
        static std::atomic<bool> s_SourcesReadOnly;
        static std::atomic<u64>  s_Revision;
        static UUID MintUUID_Unlocked(const std::filesystem::path& path, AssetType type, UUID minted = UUID::Invalid());
        static std::unique_ptr<FileWatcher> s_FileWatcher;
        static std::vector<std::pair<fs::path, FileWatcher::FileStatus>> s_PendingChanges;
        static std::mutex s_PendingMutex;
        static std::vector<ChangeCallback> s_ChangeCallbacks;

        // Self-write suppression (see SuppressNextReimport); consumed in ProcessPendingChanges.
        static std::unordered_set<UUID, UUIDHash> s_SelfWrites;
        static std::mutex s_SelfWriteMutex;
        static bool ConsumeSelfWrite(const UUID& uuid);

        static fs::path s_ProjectRoot;
        static fs::path s_EngineAssetsRoot;
        static std::unordered_set<UUID, UUIDHash> s_EngineUUIDs;
    };
}