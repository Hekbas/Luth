#pragma once

#include "luth/core/UUID.h"
#include "luth/resources/Asset.h"
#include "luth/resources/AssetImporter.h"
#include "luth/jobs/JobSystem.h"
#include "luth/core/time/Time.h"

#include <unordered_map>
#include <queue>
#include <mutex>
#include <unordered_set>
#include <memory>
#include <filesystem>
#include <functional>

namespace Luth
{
    // UUID-keyed cache of loaded asset shared_ptrs. Async loads dispatch onto worker fibers; the
    // resulting GPU uploads land in a queue that the main thread drains each frame, where Vulkan
    // handles and bindless-slot binds actually happen. Trim() evicts unreferenced assets, but
    // Scene::HoldAsset keeps live entries pinned across the cycle.
    class AssetManager
    {
    public:
        static void Init();
        static void Shutdown();
        
        // Main Thread: Process upload queue (CPU -> GPU)
        static void Update(); 

        // Thread-safe retrieval. Returns nullptr or placeholder if not loaded.
        template<typename T>
        static std::shared_ptr<T> GetAsset(UUID handle)
        {
            std::lock_guard<std::mutex> lock(s_AssetMutex);
            auto it = s_Assets.find(handle);
            if (it != s_Assets.end()) {
                it->second->LastAccessedTime = Time::GetTime();
                return std::static_pointer_cast<T>(it->second);
            }
            return nullptr;
        }

        // Triggers background loading via JobSystem
        static void LoadAsync(UUID handle);

        // Blocking load (Main Thread). Used by Editor for immediate instantiation.
        static std::shared_ptr<Asset> LoadImmediate(UUID handle);

        // Forces regeneration of the artifact from source (Blocking)
        static void Import(UUID handle);

        // Check status
        static bool IsLoaded(UUID handle);
        static bool IsLoading(UUID handle);

        // True while any async load is still in flight. Lets an offline consumer wait for a fully
        // resident scene instead of capturing a half-streamed frame.
        static bool AnyLoading();
        // The last attempt to load this registered asset failed. Main thread.
        static bool LoadFailed(UUID handle) { return s_LoadFailures.contains(handle); }

        // Returns true if an importer is registered for this asset type
        static bool HasImporter(AssetType type);

        // The registered importer's version (part of the artifact key); 1 when there is none.
        static u32 ImporterVersion(AssetType type);

        // Import all dirty assets from AssetDatabase using the job system (blocking).
        static void ImportDirty();

        // Removes a specific asset from the cache (forces reload on next access)
        static void Evict(UUID handle);

        // A resident (or loading) asset's source changed: re-cook it and reload it with no vacancy. The live
        // instance keeps serving until the new one is ready (GPU uploads retired), then a Material is assigned in
        // place (its identity is what the renderer's slot maps hold) and other types are swapped under the same
        // UUID, the old instance marked superseded and kept alive a few frames. A newer request supersedes an
        // older one; a load that read the pre-change artifact is dropped before it creates anything. Any thread (a
        // model import's role stamp calls it from a worker); safe with AssetDatabase's lock held (touches no
        // database state).
        static void RequestReload(UUID handle);

        // How Update treats a finished load: a first load, the reload it was waiting for, or a stale one to drop
        // before anything is built. Consumes the reload request on Reload.
        enum class UploadClass { Plain, Reload, Drop };
        static UploadClass ClassifyUpload(UUID handle, u32 ticket);

        // The pending reload request's ticket for a UUID, 0 when none.
        static u32 ReloadTicket(UUID handle);

        // Runs fn as a source-writing import would (alone, after running cooks drain): for work outside an
        // importer that writes source-side files, such as redoing a bake. Blocks until the gate is free (worker:
        // yields).
        static void RunSourceWrite(const std::function<void()>& fn);

        // Forgets every pending reload (project unload: the old project's assets must not land in the new one).
        static void ClearReloads();

        // Replaces the cache entry for a UUID with a finalized instance (the reload's last step; also how a
        // CPU-built asset enters the cache). The previous instance, if any, is marked superseded and retired. Main
        // thread.
        static void Publish(UUID handle, std::shared_ptr<Asset> asset);

        // Called on the main thread once a reload replaced a UUID's instance, before the frame's game stage
        // captures anything: prev is the superseded instance, next the live one (an in-place Material reload
        // passes the same instance twice), with no stage running. A listener may resolve and load assets but must not
        // publish one (Publish runs inside the publish-list walk). Returns an id for RemoveReloadListener.
        using ReloadListener = std::function<void(UUID, const std::shared_ptr<Asset>& prev,
                                                  const std::shared_ptr<Asset>& next)>;
        static u32 AddReloadListener(ReloadListener fn);
        static void RemoveReloadListener(u32 id);

        // Drops retired instances older than the in-flight frame window (Update calls it once per rendered frame).
        static void ReleaseRetired(u32 frame);

        // Reloads requested but not yet published (tests, the editor's status).
        static u32 PendingReloads();

        // Unloads assets only referenced by the AssetManager. Returns the count evicted; force=true skips the 5s
        // timeout.
        static u32 Trim(bool force = false);

    private:
        struct LoadRequest {
            UUID Handle;
            std::filesystem::path Path;
            AssetType Type;
            u32 Ticket = 0;   // reload ticket (0 = plain load)
        };

        // Fire-and-forget import payload; the job owns it and deletes it (mirrors LoadRequest).
        struct ImportRequest {
            UUID Handle;
        };

        struct PendingUpload {
            UUID Handle;
            std::unique_ptr<AssetData> Data;
            AssetType Type;
            u32 Ticket = 0;
        };

        // A finalized reload waiting for its GPU uploads to retire before it replaces the live instance.
        struct PendingPublish {
            UUID Handle;
            std::shared_ptr<Asset> Asset;
            u32 Frames = 0;
        };

        struct RetiredAsset {
            std::shared_ptr<Asset> Asset;
            u32 Frame = 0;
        };

        static void DispatchReloads();
        static void PublishReadyReloads();
        static bool IsGpuReady(const Asset& asset);

        static void LoadJob(JobSystem::JobArgs args);
        static void ImportJob(JobSystem::JobArgs args);

        // In-flight import serialization. s_ImportingAssets holds the UUIDs currently being cooked so
        // exactly one importer writes a given artifact at a time; every import entry point (ImportDirty
        // job, LoadJob, LoadImmediate, Import) routes through EnsureImported. Invariant: token held =>
        // that import is actively running (never merely queued), so a waiter blocks on one asset, not
        // the whole queue. TryBeginImport claims the token (false if already held); EndImport releases;
        // WaitWhileImporting cooperatively waits (worker yields, main spins) without holding s_ImportMutex.
        static bool TryBeginImport(UUID handle);
        static void EndImport(UUID handle);
        static bool IsImporting(UUID handle);
        static void WaitWhileImporting(UUID handle);
        static void EnsureImported(UUID handle, bool forceReimport, bool blockIfBusy);

        // Shared helpers: DeserializeArtifact is thread-safe; FinalizeAsset must run on the main thread
        // (creates GPU resources).
        static std::unique_ptr<AssetData> DeserializeArtifact(AssetType type, const std::filesystem::path& artifactPath);
        static std::shared_ptr<Asset> FinalizeAsset(AssetType type, AssetData* data, const std::filesystem::path& sourcePath);

        static std::unordered_map<UUID, std::shared_ptr<Asset>, UUIDHash> s_Assets;
        static std::unordered_set<UUID, UUIDHash> s_LoadingAssets;
        static inline std::unordered_set<UUID, UUIDHash> s_LoadFailures;   // main thread only
        static void RefreshDeadMaps();
        static std::unordered_set<UUID, UUIDHash> s_ImportingAssets;
        static std::unordered_map<AssetType, std::unique_ptr<AssetImporter>> s_Importers;

        static std::mutex s_AssetMutex;
        static std::mutex s_UploadMutex;
        // Dedicated lock for s_ImportingAssets: WaitWhileImporting polls it per spin, kept off s_AssetMutex
        // so it never contends with GetAsset/Update/Trim on the hot asset-cache path.
        static std::mutex s_ImportMutex;
        static std::vector<PendingUpload> s_UploadQueue;

        // Reload state. s_ReloadTickets / s_ReloadDispatched under s_AssetMutex; the publish and retire lists are
        // main-thread only. s_SourceGeneration (under s_ImportMutex) counts source changes per UUID, so an import
        // that started before a change runs again (EnsureImported).
        static std::unordered_map<UUID, u32, UUIDHash> s_ReloadTickets;
        static std::unordered_set<UUID, UUIDHash> s_ReloadDispatched;
        static std::unordered_map<UUID, u32, UUIDHash> s_SourceGeneration;
        static std::vector<PendingPublish> s_PendingPublish;
        static std::vector<RetiredAsset> s_Retired;
        static std::vector<std::pair<u32, ReloadListener>> s_ReloadListeners;   // main thread only
        static void NotifyReloaded(UUID handle, const std::shared_ptr<Asset>& prev, const std::shared_ptr<Asset>& next);

        // Source-writing imports (ModelImporter: extracted materials, textures, clips, role stamps in other metas)
        // run one at a time, and no other cook runs while one does, so no cook reads a .meta a model import is
        // about to stamp. The owner is the importing fiber's (or thread's) job context. Under s_ImportMutex.
        static const void* s_SourceWriter;
        static u32 s_ActiveCooks;
        static u32 s_WritersWaiting;
        static bool EnterImportGate(bool writesSource);
        static void LeaveImportGate(bool writesSource, bool counted);
    };
}