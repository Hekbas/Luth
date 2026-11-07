#include "luthpch.h"
#include "luth/renderer/resources/TextureBudget.h"
#include "luth/renderer/backend/vulkan/VulkanTexture.h"
#include "luth/resources/AssetManager.h"
#include "luth/resources/AssetDatabase.h"
#include "luth/resources/AssetSerializer.h"
#include "luth/resources/FileSystem.h"
#include "luth/resources/importers/TextureImporter.h"
#include "luth/resources/importers/ModelImporter.h"
#include "luth/resources/importers/MaterialImporter.h"
#include "luth/resources/importers/PhysicsMaterialImporter.h"
#include "luth/resources/importers/ShaderImporter.h"
#include "luth/resources/importers/AnimationClipImporter.h"
#include "luth/physics/PhysicsMaterial.h"
#include "luth/renderer/resources/Texture.h"
#include "luth/renderer/resources/Model.h"
#include "luth/renderer/resources/AnimationClip.h"
#include "luth/renderer/material/Material.h"
#include "luth/renderer/material/MaterialGraphCodegen.h"
#include "luth/jobs/MainThreadPump.h"
#include "luth/renderer/shader/Shader.h"
#include "luth/renderer/backend/vulkan/UploadContext.h"
#include "luth/core/time/Time.h"

#include <emmintrin.h> // _mm_pause (main-thread wait spin)

namespace Luth
{
    std::unordered_map<UUID, std::shared_ptr<Asset>, UUIDHash> AssetManager::s_Assets;
    std::unordered_set<UUID, UUIDHash> AssetManager::s_LoadingAssets;
    std::unordered_set<UUID, UUIDHash> AssetManager::s_ImportingAssets;
    std::unordered_map<AssetType, std::unique_ptr<AssetImporter>> AssetManager::s_Importers;
    std::mutex AssetManager::s_AssetMutex;
    std::mutex AssetManager::s_UploadMutex;
    std::mutex AssetManager::s_ImportMutex;
    std::vector<AssetManager::PendingUpload> AssetManager::s_UploadQueue;
    std::unordered_map<UUID, u32, UUIDHash> AssetManager::s_ReloadTickets;
    std::unordered_set<UUID, UUIDHash> AssetManager::s_ReloadDispatched;
    std::unordered_map<UUID, u32, UUIDHash> AssetManager::s_SourceGeneration;
    std::vector<AssetManager::PendingPublish> AssetManager::s_PendingPublish;
    std::vector<AssetManager::RetiredAsset> AssetManager::s_Retired;
    std::vector<std::pair<u32, AssetManager::ReloadListener>> AssetManager::s_ReloadListeners;
    const void* AssetManager::s_SourceWriter = nullptr;
    u32 AssetManager::s_ActiveCooks = 0;
    u32 AssetManager::s_WritersWaiting = 0;

    // A replaced instance outlives the swap by this many frames: Render(N-1) and the frames still on the GPU may
    // reference its buffers and bindless slot (MAX_FRAMES_IN_FLIGHT plus the pipelined render stage, with margin).
    static constexpr u32 k_RetireFrames = 4;
    // Counts Update calls, one per loop pass that renders (a minimized pass skips both), so the retire window is
    // in rendered frames.
    static u32 s_UpdateFrame = 0;
    // Tickets only go up, across UUIDs, so a stale load can never match a newer request.
    static u32 s_NextTicket = 0;
    // A reload whose uploads never report ready is published anyway after this many frames.
    static constexpr u32 k_MaxPublishWaitFrames = 300;

    // A quiescing engine (shutdown, project switch) drops loads and imports of project assets: the project is
    // going away. Engine assets outlive a project switch and have requesters that ask once, so their work always
    // completes.
    static bool DropForQuiesce(const fs::path& path)
    {
        if (!JobSystem::IsQuiescing()) return false;
        const std::string engine = FileSystem::EngineAssetsPath().lexically_normal().generic_string();
        return !path.lexically_normal().generic_string().starts_with(engine);
    }

    static float s_GCTimer = 0.0f;
    static const float k_GCInterval = 2.0f; // seconds

    void AssetManager::Init()
    {
        s_Importers[AssetType::Texture] = std::make_unique<TextureImporter>();
        s_Importers[AssetType::Model] = std::make_unique<ModelImporter>();
        s_Importers[AssetType::Material] = std::make_unique<MaterialImporter>();
        s_Importers[AssetType::Shader] = std::make_unique<ShaderImporter>();
        s_Importers[AssetType::Animation] = std::make_unique<AnimationClipImporter>();
        s_Importers[AssetType::PhysicsMaterial] = std::make_unique<PhysicsMaterialImporter>();
    }

    void AssetManager::Shutdown()
    {
        s_Assets.clear();
        s_LoadingAssets.clear();
        s_ImportingAssets.clear();
        s_Importers.clear();
        s_UploadQueue.clear();
        s_ReloadTickets.clear();
        s_ReloadDispatched.clear();
        s_SourceGeneration.clear();
        s_PendingPublish.clear();
        s_Retired.clear();
        s_SourceWriter = nullptr;
        s_ActiveCooks = 0;
        s_WritersWaiting = 0;
    }

    void AssetManager::LoadAsync(UUID handle)
    {
        LH_PROFILE_FUNCTION();
        // Database lock first and released before the cache lock: RequestReload runs under the database lock and
        // takes the cache lock, so taking them in the other order here could deadlock.
        const AssetMetadata info = AssetDatabase::GetMetadata(handle);

        std::lock_guard<std::mutex> lock(s_AssetMutex);
        if (s_Assets.find(handle) != s_Assets.end()) return;
        if (s_LoadingAssets.find(handle) != s_LoadingAssets.end()) return;

        if (info.Path.empty())
        {
            LH_LOG(Assets, error, "AssetManager: UUID {0} not found in DB", handle.ToString());
            return;
        }

        // Mark as loading to prevent duplicate requests
        s_LoadingAssets.insert(handle);
        
        LoadRequest* req = new LoadRequest{ handle, info.Path, info.Type };

        // Background: disk reads, deserialization and a possible self-import must never queue ahead of a frame
        // stage.
        JobSystem::Execute(LoadJob, req, nullptr, "AssetLoad", JobSystem::Priority::Low);
    }

    std::shared_ptr<Asset> AssetManager::LoadImmediate(UUID handle)
    {
        LH_PROFILE_FUNCTION();

        if (auto asset = GetAsset<Asset>(handle)) return asset;

        const auto& info = AssetDatabase::GetMetadata(handle);
        if (info.Path.empty()) return nullptr;
        s_LoadFailures.insert(handle);   // until it has loaded

        // Ensure the artifact exists (self-import if missing), serialized against any in-flight import
        // of the same UUID so a background ImportDirty and this blocking load never write it twice.
        fs::path artifactPath = AssetDatabase::GetArtifactPath(handle);
        EnsureImported(handle, /*forceReimport*/ false, /*blockIfBusy*/ true);
        if (!fs::exists(artifactPath)) return nullptr;

        // A present-but-incompatible artifact (an older schema after a format-version bump) fails to
        // deserialize; force one regeneration so a schema bump self-heals instead of failing every load.
        auto data = DeserializeArtifact(info.Type, artifactPath);
        if (!data)
        {
            LH_LOG(Assets, warn, "AssetManager: artifact incompatible (schema bump?) -- reimporting {0}", info.Path.string());
            EnsureImported(handle, /*forceReimport*/ true, /*blockIfBusy*/ true);
            data = DeserializeArtifact(info.Type, artifactPath);
        }
        if (!data) return nullptr;

        // Create the asset (main thread).
        auto newAsset = FinalizeAsset(info.Type, data.get(), info.Path);

        if (newAsset) { 
            newAsset->Handle = handle; 
            newAsset->LastAccessedTime = Time::GetTime();
            s_Assets[handle] = newAsset; 
            s_LoadFailures.erase(handle);
        }
        return newAsset;
    }

    void AssetManager::Import(UUID handle)
    {
        LH_PROFILE_FUNCTION();
        // Forced, blocking reimport (editor "Apply", IngestFile). Routed through the guard so it
        // serializes against any concurrent background import of the same UUID.
        EnsureImported(handle, /*forceReimport*/ true, /*blockIfBusy*/ true);
    }

    // ---- Import serialization ----

    bool AssetManager::TryBeginImport(UUID handle)
    {
        std::lock_guard<std::mutex> lock(s_ImportMutex);
        return s_ImportingAssets.insert(handle).second; // true if we newly claimed it
    }

    void AssetManager::EndImport(UUID handle)
    {
        std::lock_guard<std::mutex> lock(s_ImportMutex);
        s_ImportingAssets.erase(handle);
    }

    bool AssetManager::IsImporting(UUID handle)
    {
        std::lock_guard<std::mutex> lock(s_ImportMutex);
        return s_ImportingAssets.find(handle) != s_ImportingAssets.end();
    }

    void AssetManager::WaitWhileImporting(UUID handle)
    {
        // V1: never poll while holding s_ImportMutex. Worker fibers yield so the owning import fiber can
        // run; the main thread (V2-isolated, no JobContext, YieldFiber is a no-op there) busy-spins.
        const bool onWorker = (JobSystem::GetCurrentJobContext() != nullptr);
        while (IsImporting(handle))
        {
            if (onWorker) JobSystem::YieldFiber();
            else          _mm_pause();
        }
    }

    void AssetManager::EnsureImported(UUID handle, bool forceReimport, bool blockIfBusy)
    {
        // Acquire the per-UUID import token, or wait for the in-flight owner. Invariant: holding the
        // token means we are the sole importer AND it is actively running, so a waiter blocks on one
        // asset (this handle), never on the whole dispatch queue.
        while (!TryBeginImport(handle))
        {
            if (!blockIfBusy) return;                    // fire-and-forget: the owner is running it
            WaitWhileImporting(handle);
            if (!forceReimport && fs::exists(AssetDatabase::GetArtifactPath(handle)))
                return;                                  // owner produced it; nothing left to do
            // else: owner failed to produce it, or we must force -> loop to claim the token ourselves
        }

        // RAII release: the token must clear on every exit, including an importer throw (caught below).
        struct ReleaseGuard { UUID h; ~ReleaseGuard() { EndImport(h); } } releaseGuard{ handle };

        const auto& info = AssetDatabase::GetMetadata(handle);
        if (info.Path.empty()) return;

        fs::path artifactPath = AssetDatabase::GetArtifactPath(handle);
        if (!forceReimport && fs::exists(artifactPath)) return; // a racing reader already produced it

        auto it = s_Importers.find(info.Type);
        if (it == s_Importers.end()) return;             // Font/Scene etc. have no importer

        const bool writesSource = it->second->WritesSourceAssets();
        const bool counted = EnterImportGate(writesSource);
        struct GateGuard { bool w, c; ~GateGuard() { LeaveImportGate(w, c); } } gateGuard{ writesSource, counted };

        // A source change that lands while this import runs bumps the generation: the artifact just written came
        // from the older source, so cook again (otherwise the stale artifact survives until the next launch).
        for (u32 attempt = 0; attempt < 4; ++attempt)
        {
            u32 generation = 0;
            {
                std::lock_guard<std::mutex> lock(s_ImportMutex);
                generation = s_SourceGeneration[handle];
            }
            // Generations are per process; the stamp also sees a change another process is cooking into the same
            // Library, where this older artifact could land last under the newer key.
            const u64 stamp = AssetDatabase::SourceStamp(info.Path, info.Type);

            // Catch importer exceptions here: a throw must not unwind across the fiber's asm context-switch
            // boundary (FiberEntryPoint has no catch), which would terminate the process.
            try
            {
                if (!it->second->Import(info.Path, artifactPath))
                    LH_LOG(Assets, error, "Failed to import asset: {0}", info.Path.string());
            }
            catch (const std::exception& e)
            {
                LH_LOG(Assets, error, "Importer threw for {0}: {1}", info.Path.string(), e.what());
            }
            catch (...)
            {
                LH_LOG(Assets, error, "Importer threw (unknown) for {0}", info.Path.string());
            }

            const bool sameSource = AssetDatabase::SourceStamp(info.Path, info.Type) == stamp;
            std::lock_guard<std::mutex> lock(s_ImportMutex);
            if (sameSource && s_SourceGeneration[handle] == generation) break;
            LH_LOG(Assets, info, "AssetManager: {0} changed during its import; cooking again", info.Path.filename().string());
        }
    }

    // A writer waits for running cooks to drain and holds new ones off (s_WritersWaiting), so it never stamps a
    // .meta a cook has already read; cooks wait while a writer runs. Returns whether this cook was counted.
    bool AssetManager::EnterImportGate(bool writesSource)
    {
        // Identity: the job context (the main thread has its own; a foreign thread has none).
        const void* me = JobSystem::GetCurrentJobContext();
        const void* id = me ? me : &s_SourceWriter;
        bool announced = false;
        while (true)
        {
            {
                std::lock_guard<std::mutex> lock(s_ImportMutex);
                if (writesSource)
                {
                    if (!announced) { ++s_WritersWaiting; announced = true; }
                    if (!s_SourceWriter && s_ActiveCooks == 0)
                    {
                        --s_WritersWaiting;
                        s_SourceWriter = id;
                        return false;
                    }
                }
                else if (s_SourceWriter == id)
                {
                    return false;   // a writer's own nested cook
                }
                else if (!s_SourceWriter && s_WritersWaiting == 0)
                {
                    ++s_ActiveCooks;
                    return true;
                }
            }
            // V1: never wait while holding s_ImportMutex. YieldFiber is a no-op off the pool (main thread), so
            // pause too.
            JobSystem::YieldFiber();
            _mm_pause();
        }
    }

    void AssetManager::RunSourceWrite(const std::function<void()>& fn)
    {
        EnterImportGate(/*writesSource*/ true);
        struct Leave { ~Leave() { LeaveImportGate(true, false); } } leave;
        fn();
    }

    void AssetManager::LeaveImportGate(bool writesSource, bool counted)
    {
        std::lock_guard<std::mutex> lock(s_ImportMutex);
        if (writesSource) s_SourceWriter = nullptr;
        else if (counted) --s_ActiveCooks;
    }

    bool AssetManager::HasImporter(AssetType type)
    {
        return s_Importers.find(type) != s_Importers.end();
    }

    u32 AssetManager::ImporterVersion(AssetType type)
    {
        auto it = s_Importers.find(type);
        return it == s_Importers.end() ? 1u : it->second->Version();
    }

    bool AssetManager::IsLoaded(UUID handle)
    {
        std::lock_guard<std::mutex> lock(s_AssetMutex);
        return s_Assets.find(handle) != s_Assets.end();
    }

    bool AssetManager::IsLoading(UUID handle)
    {
        std::lock_guard<std::mutex> lock(s_AssetMutex);
        return s_LoadingAssets.find(handle) != s_LoadingAssets.end();
    }

    void AssetManager::RefreshDeadMaps()
    {
        static u64 s_Database = ~0ull, s_Maps = ~0ull;
        const u64 database = AssetDatabase::Revision(), maps = Material::MapRevision();
        if (database == s_Database && maps == s_Maps) return;
        s_Database = database;
        s_Maps = maps;

        std::vector<std::shared_ptr<Asset>> materials;
        {
            std::lock_guard<std::mutex> lock(s_AssetMutex);
            for (const auto& [id, asset] : s_Assets)
                if (asset->GetType() == AssetType::Material) materials.push_back(asset);
        }
        for (const auto& m : materials) static_cast<Material*>(m.get())->RefreshDeadEmissiveMap();
    }

    bool AssetManager::AnyLoading()
    {
        std::lock_guard<std::mutex> lock(s_AssetMutex);
        return !s_LoadingAssets.empty();
    }

    void AssetManager::Evict(UUID handle)
    {
        std::lock_guard<std::mutex> lock(s_AssetMutex);
        s_Assets.erase(handle);
        s_LoadingAssets.erase(handle);
    }

    u32 AssetManager::Trim(bool force)
    {
        LH_PROFILE_FUNCTION();
        std::lock_guard<std::mutex> lock(s_AssetMutex);
        f32 currentTime = Time::GetTime();
        const f32 timeout = 5.0f;
        u32 evicted = 0;

        for (auto it = s_Assets.begin(); it != s_Assets.end(); )
        {
            if (it->second.use_count() == 1 &&
                (force || (currentTime - it->second->LastAccessedTime > timeout)))
            {
                it = s_Assets.erase(it);
                ++evicted;
            }
            else
            {
                ++it;
            }
        }
        return evicted;
    }

    void AssetManager::ImportDirty()
    {
        LH_PROFILE_FUNCTION();

        const auto& dirtyAssets = AssetDatabase::GetDirtyAssets();
        if (dirtyAssets.empty()) return;

        // Fire-and-forget: one job per dirty asset, no WaitForCounter -- the main thread never blocks on
        // the import storm (cold Bistro = hundreds of texture bakes). The token is claimed inside the job
        // when it starts (not here), so a main-thread reader for a still-queued asset wins TryBeginImport
        // and imports that one inline instead of stalling on the whole queue. IsImporting skips assets
        // already actively importing (LoadProject dispatches, then the next frame sees the same
        // still-uncleared dirty set before ClearDirtyAssets runs).
        u32 dispatched = 0;
        for (UUID handle : dirtyAssets)
        {
            if (IsImporting(handle)) continue;
            ImportRequest* req = new ImportRequest{ handle };
            JobSystem::Execute(ImportJob, req, nullptr, "AssetImport", JobSystem::Priority::Low);
            ++dispatched;
        }
        if (dispatched > 0)
            LH_LOG(Assets, info, "Importing {} assets (async)...", dispatched);
    }

    void AssetManager::ImportJob(JobSystem::JobArgs args)
    {
        LH_PROFILE_FUNCTION();
        ImportRequest* req = (ImportRequest*)args.data;
        // Dirty => artifact absent, so no force; non-blocking, so if another entry point already owns
        // this import we bail rather than wait (it is being produced). A dropped import (DropForQuiesce) leaves
        // the artifact absent, so the asset is dirty again when its project next loads.
        if (!DropForQuiesce(AssetDatabase::GetMetadata(req->Handle).Path))
            EnsureImported(req->Handle, /*forceReimport*/ false, /*blockIfBusy*/ false);
        delete req;
    }

    // ---- Shared helpers ----

    std::unique_ptr<AssetData> AssetManager::DeserializeArtifact(AssetType type, const fs::path& artifactPath)
    {
        LH_PROFILE_FUNCTION();
        if (type == AssetType::Texture) {
            auto d = std::make_unique<TextureAssetData>();
            if (AssetSerializer::DeserializeTexture(artifactPath, *d)) return d;
        }
        else if (type == AssetType::Model) {
            auto d = std::make_unique<ModelAssetData>();
            if (AssetSerializer::DeserializeModel(artifactPath, *d)) return d;
        }
        else if (type == AssetType::Material) {
            auto d = std::make_unique<MaterialAssetData>();
            if (AssetSerializer::DeserializeMaterial(artifactPath, *d)) return d;
        }
        else if (type == AssetType::Shader) {
            auto d = std::make_unique<ShaderAssetData>();
            if (AssetSerializer::DeserializeShader(artifactPath, *d)) return d;
        }
        else if (type == AssetType::Animation) {
            auto d = std::make_unique<AnimationAssetData>();
            if (AssetSerializer::DeserializeAnimation(artifactPath, *d)) return d;
        }
        else if (type == AssetType::PhysicsMaterial) {
            auto d = std::make_unique<PhysicsMaterialAssetData>();
            if (AssetSerializer::DeserializePhysicsMaterial(artifactPath, *d)) return d;
        }
        return nullptr;
    }

    std::shared_ptr<Asset> AssetManager::FinalizeAsset(AssetType type, AssetData* data, const fs::path& sourcePath)
    {
        LH_PROFILE_FUNCTION();
        if (type == AssetType::Texture) {
            auto* d = static_cast<TextureAssetData*>(data);
            // Pre-baked BCn uploads the stored mip chain directly; uncompressed keeps the blit-mip path. The texture
            // budget may skip a BCn chain's top mips (an offset into the stored chain) to stay under the VRAM budget.
            const bool compressed = GetTextureFormatInfo(d->Format).compressed;
            const u64 fullBytes = compressed ? (u64)d->Pixels.size() : u64(d->Width) * d->Height * 4u * 4u / 3u;
            const TextureBudget::Plan plan = TextureBudget::Reserve(d->Format, d->Width, d->Height, d->MipLevels,
                                                                    fullBytes, compressed);
            std::shared_ptr<Texture> tex;
            if (compressed)
            {
                const u64 skipBytes = fullBytes - plan.bytes;
                tex = Texture::Create(std::max(1u, d->Width >> plan.skipMips), std::max(1u, d->Height >> plan.skipMips),
                                      d->Format, d->Pixels.data() + skipBytes, plan.bytes,
                                      d->MipLevels - plan.skipMips, d->Settings);
            }
            else tex = Texture::Create(d->Width, d->Height, d->Format, d->Pixels.data(), d->Settings);
            if (auto vk = std::dynamic_pointer_cast<VKTexture>(tex)) vk->SetBudgetBytes(plan.bytes);
            else TextureBudget::Release(plan.bytes);
            return tex;
        }
        else if (type == AssetType::Model) {
            auto* d = static_cast<ModelAssetData*>(data);
            if (d->IsSkinned)
                return Model::Create(d->Meshes, d->Materials, d->SkeletonData, d->AnimationClipUUIDs, true);
            auto model = Model::Create(d->Meshes, d->Materials);
            model->SetSceneGraph(std::move(d->Nodes), std::move(d->Cameras), std::move(d->Lights));
            return model;
        }
        else if (type == AssetType::Material) {
            auto* d = static_cast<MaterialAssetData*>(data);
            auto material = std::make_shared<Material>();
            material->Deserialize(d->JsonData);
            return material;
        }
        else if (type == AssetType::Shader) {
            auto* d = static_cast<ShaderAssetData*>(data);
            return Shader::Create(d->Stage, d->SpirV, sourcePath);
        }
        else if (type == AssetType::Animation) {
            auto* d = static_cast<AnimationAssetData*>(data);
            return std::make_shared<AnimationClip>(d->Clip);
        }
        else if (type == AssetType::PhysicsMaterial) {
            auto* d = static_cast<PhysicsMaterialAssetData*>(data);
            auto mat = std::make_shared<PhysicsMaterial>();
            mat->Deserialize(d->JsonData);
            return mat;
        }
        return nullptr;
    }

    // ---- Async loading ----

    void AssetManager::LoadJob(JobSystem::JobArgs args)
    {
        LH_PROFILE_FUNCTION();

        LoadRequest* req = (LoadRequest*)args.data;
        LH_PROFILE_TAG("Asset", req->Path.string().c_str());

        // A dropped load (DropForQuiesce) still pushes the empty upload below, which clears the loading flag.
        std::unique_ptr<AssetData> data = nullptr;
        if (!DropForQuiesce(req->Path))
        {
            // Ensure the artifact exists (self-import if missing), serialized against any in-flight import
            // of the same UUID. Worker fiber -> waits by yielding, never becomes a second writer.
            fs::path artifactPath = AssetDatabase::GetArtifactPath(req->Handle);
            EnsureImported(req->Handle, /*forceReimport*/ false, /*blockIfBusy*/ true);

            // Load from the artifact.
            if (fs::exists(artifactPath))
                data = DeserializeArtifact(req->Type, artifactPath);

            // Schema-bump self-heal (mirrors LoadImmediate): a present-but-incompatible artifact fails to
            // deserialize; force one reimport so async/material-referenced assets migrate instead of vanishing.
            if (!data && fs::exists(artifactPath))
            {
                LH_LOG(Assets, warn, "AssetManager: artifact incompatible (schema bump?) -- reimporting {0}", req->Path.string());
                EnsureImported(req->Handle, /*forceReimport*/ true, /*blockIfBusy*/ true);
                data = DeserializeArtifact(req->Type, artifactPath);
            }
        }

        // Push to upload queue regardless of success to clear the loading flag on main thread
        {
            std::lock_guard<std::mutex> lock(s_UploadMutex);
            s_UploadQueue.push_back({ req->Handle, std::move(data), req->Type, req->Ticket });
        }

        delete req;
    }

    void AssetManager::Update()
    {
        LH_PROFILE_FUNCTION();

        // Automatic Garbage Collection
        s_GCTimer += Time::UnscaledDeltaTime();
        if (s_GCTimer >= k_GCInterval)
        {
            Trim();
            s_GCTimer = 0.0f;
        }

        // Idle frames must still tick; upload fences retire 1-2 frames after the ctor pushed.
        UploadContext::Get().DrainPendingBinds();

        ++s_UpdateFrame;
        ReleaseRetired(s_UpdateFrame);
        PublishReadyReloads();
        DispatchReloads();

        // In-place reloads are announced after s_UploadMutex is released (a listener may load or resolve assets).
        std::vector<std::shared_ptr<Asset>> inPlace;
        {
            std::lock_guard<std::mutex> lock(s_UploadMutex);
            for (auto& upload : s_UploadQueue)
            {
                std::shared_ptr<Asset> newAsset = nullptr;

                // Reload ticketing: a plain load that read the artifact before a source change, or a reload
                // superseded by a newer change, is dropped before it creates anything (no GPU resources made and
                // thrown away).
                const UploadClass kind = ClassifyUpload(upload.Handle, upload.Ticket);
                if (kind == UploadClass::Drop) continue;
                const bool isReload = kind == UploadClass::Reload;

                if (upload.Data)
                {
                    newAsset = FinalizeAsset(upload.Type, upload.Data.get(), {});

                    // Material-specific: load texture dependencies
                    if (upload.Type == AssetType::Material && newAsset)
                    {
                        auto* material = static_cast<Material*>(newAsset.get());
                        for (const auto& map : material->GetTextures())
                        {
                            if (map.Uuid.IsValid())
                                LoadAsync(map.Uuid);
                        }
                    }

                    // Model-specific: async-load the model's animation clips so AnimationSystem can sample them
                    // next frame.
                    if (upload.Type == AssetType::Model && newAsset)
                    {
                        auto* model = static_cast<Model*>(newAsset.get());
                        for (const auto& clipUUID : model->GetAnimationClipUUIDs())
                        {
                            if (clipUUID.IsValid())
                                LoadAsync(clipUUID);
                        }
                    }
                }

                if (newAsset)
                {
                    newAsset->Handle = upload.Handle;
                    newAsset->LastAccessedTime = Time::GetTime();
                }

                if (newAsset) s_LoadFailures.erase(upload.Handle);
                else          s_LoadFailures.insert(upload.Handle);

                std::shared_ptr<Asset> live;
                {
                    std::lock_guard<std::mutex> assetLock(s_AssetMutex);
                    s_LoadingAssets.erase(upload.Handle);
                    if (auto it = s_Assets.find(upload.Handle); it != s_Assets.end()) live = it->second;
                    // Only a first load inserts; a plain load never replaces a live instance (a reload does,
                    // below).
                    if (newAsset && !live)
                        s_Assets[upload.Handle] = newAsset;
                }

                if (!newAsset || !isReload || !live) continue;

                if (upload.Type == AssetType::Material && live->GetType() == AssetType::Material)
                {
                    // In place: the renderer's material slots hold this instance by UUID, so the live object takes
                    // the new data (between stages, on the main thread) instead of being replaced.
                    auto* target = static_cast<Material*>(live.get());
                    *target = *static_cast<Material*>(newAsset.get());
                    target->Handle = upload.Handle;
                    target->SetGeneration(target->Generation() + 1);
                    // A graph material's shader is generated from its graph: lower the reloaded graph again (the
                    // renderer compiles a material only on first sight). Shaders are keyed by graph structure, so
                    // a changed graph gets a new shader and an unchanged one reuses its own. Posted, so the
                    // compile runs on the main thread outside s_UploadMutex (a LoadJob finishing meanwhile must
                    // not block on it).
                    if (target->HasGraph())
                    {
                        std::shared_ptr<Material> keep(live, target);
                        MainThreadPump::Post([keep]() { MaterialGraphCodegen::GenerateAndCompile(*keep); });
                    }
                    LH_LOG(Assets, info, "AssetManager: reloaded {0} in place", upload.Handle.ToString());
                    inPlace.push_back(live);
                }
                else
                {
                    s_PendingPublish.push_back({ upload.Handle, newAsset, 0 });
                }
            }
            s_UploadQueue.clear();
        }
        for (const auto& asset : inPlace) NotifyReloaded(asset->Handle, asset, asset);

        RefreshDeadMaps();   // last: a material this update loaded must not glow for its first frame
    }

    u32 AssetManager::AddReloadListener(ReloadListener fn)
    {
        static u32 s_NextListener = 0;
        s_ReloadListeners.push_back({ ++s_NextListener, std::move(fn) });
        return s_NextListener;
    }

    void AssetManager::RemoveReloadListener(u32 id)
    {
        std::erase_if(s_ReloadListeners, [id](const auto& l) { return l.first == id; });
    }

    void AssetManager::NotifyReloaded(UUID handle, const std::shared_ptr<Asset>& prev,
                                      const std::shared_ptr<Asset>& next)
    {
        // A copy: a listener may add or remove listeners.
        const auto listeners = s_ReloadListeners;
        for (const auto& [id, fn] : listeners) fn(handle, prev, next);
    }

    // ---- Reload ----

    void AssetManager::RequestReload(UUID handle)
    {
        {
            std::lock_guard<std::mutex> lock(s_ImportMutex);
            ++s_SourceGeneration[handle];
        }
        std::lock_guard<std::mutex> lock(s_AssetMutex);
        // Only what is resident or on its way: an edit to an asset nobody loaded just re-cooks.
        if (s_Assets.find(handle) == s_Assets.end() && s_LoadingAssets.find(handle) == s_LoadingAssets.end())
            return;
        s_ReloadTickets[handle] = ++s_NextTicket;
        s_ReloadDispatched.erase(handle);   // the newer ticket needs its own load
    }

    AssetManager::UploadClass AssetManager::ClassifyUpload(UUID handle, u32 ticket)
    {
        std::lock_guard<std::mutex> lock(s_AssetMutex);
        auto it = s_ReloadTickets.find(handle);
        if (ticket != 0)
        {
            // A reload load: only the latest request's is used; an older one (or one whose request is gone) read
            // an artifact that is already stale.
            if (it == s_ReloadTickets.end() || it->second != ticket) return UploadClass::Drop;
            s_ReloadTickets.erase(it);
            s_ReloadDispatched.erase(handle);
            return UploadClass::Reload;
        }
        if (it != s_ReloadTickets.end())
        {
            // A plain load that read the artifact before the change; the reload load delivers instead.
            s_LoadingAssets.erase(handle);
            return UploadClass::Drop;
        }
        return UploadClass::Plain;
    }

    u32 AssetManager::ReloadTicket(UUID handle)
    {
        std::lock_guard<std::mutex> lock(s_AssetMutex);
        auto it = s_ReloadTickets.find(handle);
        return it == s_ReloadTickets.end() ? 0u : it->second;
    }

    void AssetManager::ClearReloads()
    {
        std::lock_guard<std::mutex> lock(s_AssetMutex);
        s_ReloadTickets.clear();
        s_ReloadDispatched.clear();
        s_PendingPublish.clear();
        std::lock_guard<std::mutex> importLock(s_ImportMutex);
        s_SourceGeneration.clear();
    }

    void AssetManager::DispatchReloads()
    {
        std::vector<std::pair<UUID, u32>> ready;
        {
            std::lock_guard<std::mutex> lock(s_AssetMutex);
            for (const auto& [handle, ticket] : s_ReloadTickets)
                if (!s_ReloadDispatched.contains(handle)) ready.push_back({ handle, ticket });
        }
        for (const auto& [handle, ticket] : ready)
        {
            // The load re-cooks first if the artifact is gone (EnsureImported: it waits for an import already
            // running and cooks again if the source changed meanwhile), so it never reads a stale artifact.
            const auto info = AssetDatabase::GetMetadata(handle);

            {
                std::lock_guard<std::mutex> lock(s_AssetMutex);
                auto it = s_ReloadTickets.find(handle);
                if (it == s_ReloadTickets.end() || it->second != ticket) continue;
                if (info.Path.empty())
                {
                    s_ReloadTickets.erase(it);   // deleted meanwhile: nothing to reload
                    continue;
                }
                s_ReloadDispatched.insert(handle);
                s_LoadingAssets.insert(handle);   // so no plain load is dispatched alongside it
            }
            LoadRequest* req = new LoadRequest{ handle, info.Path, info.Type, ticket };
            JobSystem::Execute(LoadJob, req, nullptr, "AssetReload", JobSystem::Priority::Low);
        }
    }

    bool AssetManager::IsGpuReady(const Asset& asset)
    {
        switch (asset.GetType())
        {
            case AssetType::Texture:
            {
                // The bindless slot is assigned once the upload retires (UINT32_MAX until then; 0 is the null
                // texture); until then materials would sample white.
                const u32 slot = static_cast<const Texture&>(asset).GetBindlessIndex();
                return slot != 0 && slot != UINT32_MAX;
            }
            case AssetType::Model:
            {
                const u64 done = UploadContext::Get().CompletedUploadValue();
                for (const auto& mesh : static_cast<const Model&>(asset).GetMeshes())
                {
                    if (!mesh) continue;
                    auto vb = mesh->GetVertexBuffer();
                    auto ib = mesh->GetIndexBuffer();
                    if ((vb && vb->GetUploadFence() > done) || (ib && ib->GetUploadFence() > done)) return false;
                }
                return true;
            }
            default:
                return true;
        }
    }

    void AssetManager::PublishReadyReloads()
    {
        for (size_t i = 0; i < s_PendingPublish.size(); )
        {
            auto& pending = s_PendingPublish[i];
            const bool ready = IsGpuReady(*pending.Asset) || ++pending.Frames > k_MaxPublishWaitFrames;
            bool superseded = false;
            {
                std::lock_guard<std::mutex> lock(s_AssetMutex);
                superseded = s_ReloadTickets.contains(pending.Handle);   // a newer change is already on its way
            }
            if (superseded)
            {
                s_Retired.push_back({ std::move(pending.Asset), s_UpdateFrame });
            }
            else if (ready)
            {
                Publish(pending.Handle, std::move(pending.Asset));
                LH_LOG(Assets, info, "AssetManager: reloaded {0}", pending.Handle.ToString());
            }
            else
            {
                ++i;
                continue;
            }
            s_PendingPublish.erase(s_PendingPublish.begin() + i);
        }
    }

    void AssetManager::Publish(UUID handle, std::shared_ptr<Asset> asset)
    {
        if (!asset) return;
        asset->Handle = handle;
        std::shared_ptr<Asset> previous;
        {
            std::lock_guard<std::mutex> lock(s_AssetMutex);
            auto& slot = s_Assets[handle];
            previous = std::move(slot);
            if (previous) asset->SetGeneration(previous->Generation() + 1);   // before any reader can see it
            slot = asset;
            s_LoadingAssets.erase(handle);
        }
        if (previous)
        {
            previous->MarkSuperseded();
            NotifyReloaded(handle, previous, asset);
            s_Retired.push_back({ std::move(previous), s_UpdateFrame });
        }
    }

    void AssetManager::ReleaseRetired(u32 frame)
    {
        std::erase_if(s_Retired, [frame](const RetiredAsset& r) { return frame >= r.Frame + k_RetireFrames; });
    }

    u32 AssetManager::PendingReloads()
    {
        std::lock_guard<std::mutex> lock(s_AssetMutex);
        return (u32)(s_ReloadTickets.size() + s_PendingPublish.size());
    }
}
