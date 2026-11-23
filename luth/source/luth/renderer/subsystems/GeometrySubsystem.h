#pragma once

#include "luth/core/types/LuthMath.h"
#include "luth/core/UUID.h"
#include "luth/core/FrameData.h"
#include "luth/renderer/CameraParams.h"
#include "luth/renderer/lighting/LightTypes.h"
#include "luth/renderer/rendergraph/RenderGraph.h"
#include "luth/renderer/backend/vulkan/VulkanPipeline.h"
#include "luth/renderer/backend/vulkan/VulkanComputePipeline.h"
#include "luth/renderer/pipeline/PipelineManager.h"
#include "luth/memory/GPUTaggedPageAllocator.h"
#include "luth/memory/ReservedTagRange.h"
#include "luth/renderer/GPUScene.h"
#include "luth/renderer/material/Material.h"

#include <entt/entt.hpp>
#include <array>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace Luth
{
    class Material;
    class RenderPipeline;
    struct RenderSnapshot;
    struct GeometryOutput;
    struct SlimGBufferOutput;
    struct DrawList;
    struct ViewResources;
    class FrameTargets;

    // Render-graph handles of one view's GPU-driven cull state, threaded from the early cull to the last reader.
    struct CullHandles
    {
        RG::BufferHandle commands, counts, visibility, flags, hzb;
        bool             active = false;   // false: the passes take the per-object path
        bool             hzbBuilt = false; // this frame's pyramid exists (else the late cull is frustum only)
    };

    // Push constants of cull_instances.slang / cull_compact.slang (BDA pointers + scalars).
    struct CullInstancesPC
    {
        u64 view = 0, objects = 0, items = 0, visibility = 0, flags = 0, hzb = 0;
        u32 itemCount = 0, phase = 0, options = 0, pad = 0;
    };
    struct CullCompactPC
    {
        u64 objects = 0, items = 0, buckets = 0, flags = 0, commands = 0, counts = 0, stats = 0;
        u32 itemCapacity = 0, bucketCapacity = 0, phase = 0, pad = 0;
    };

    // One draw bucket: the items sharing every piece of draw state, drawn with one indirect-count call per pass.
    // invariant: items of a bucket are contiguous and in draw-list order (the compaction keeps that order).
    struct CullBucket
    {
        bool               cutout   = false;
        bool               deformed = false;
        Material::CullMode cullMode = Material::CullMode::Back;
        bool               mirrored = false;
        UUID               frag     = UUID::Invalid();
        u32                vbChunk  = ~0u;   // ~0: deformed (no vertex buffer bound)
        u32                ibChunk  = 0;
        u32                first    = 0;
        u32                count    = 0;
    };

    // Owns Set 5 (per-draw GPU object SSBO + indirect args), the cull compute pipeline, the PBR + depth-prepass
    // graphics pipelines, the per-frame entity<->SSBO mapping, and the geometry-side render-graph passes
    // (cull / depth-prepass / forward PBR).
    // invariant: Init() must precede BuildPipelines(geoLayouts); the Set 5 layout is created in Init and
    // consumed by the shared geoLayouts vector.
    class GeometrySubsystem
    {
    public:
        void Init(RenderPipeline& pipeline);
        void BuildPipelines(const std::vector<VkDescriptorSetLayout>& geoLayouts);
        void Shutdown();

        bool OnShaderReloaded(const std::string& name, const std::vector<u32>& spv,
                              const std::vector<VkDescriptorSetLayout>& geoLayouts);

        // Per-render-stage: rebuild Object + Indirect regions in the GPU tagged heap and rewrite Set 5 + cull descriptors.
        // Also selects each instance's LOD for this frame (finest over `lodCameras`), shared by raster and the TLAS.
        void BuildGPUObjectBuffer(const RenderSnapshot& snapshot, std::span<const GPUScene::LodCamera> lodCameras);
        u32  EnsureMaterialRegistered(std::shared_ptr<Material> material);

        // Commands between two per-object indirect regions (one per view) this frame: the object capacity,
        // rounded up so it rarely changes. Set by BuildGPUObjectBuffer before any view records.
        static u32 GetIndirectStride();

        // Render-graph contributions.
        void AddCullPass(RG::RenderGraph& rg,
                         RG::BufferHandle objectBuffer, RG::BufferHandle indirectBuffer,
                         const std::array<Vec4, 6>& frustumPlanes, u32 destOffset,
                         const char* passName);
        // GPU-driven cull: per frame BuildCullBatches (after the draw list), per view EnsureCullView, then the early
        // cull, early prepass, HZB, late cull and late prepass. Without an active cull the passes keep the
        // per-object loop (frame-debugger capture, gpuDriven off, nothing to draw).
        void        BuildCullBatches(const DrawList& drawList);
        void        EnsureCullView(ViewResources& vr, FrameTargets& targets);
        void        ReleaseCullView(ViewResources& vr);
        CullHandles AddCullEarlyPass(RG::RenderGraph& rg, RG::BufferHandle objectBuffer);
        RG::ResourceHandle AddHzbPass(RG::RenderGraph& rg, RG::ResourceHandle sceneDepth, CullHandles& cull);
        void        AddCullLatePass(RG::RenderGraph& rg, RG::BufferHandle objectBuffer, CullHandles& cull);
        GPUScene&   GetGPUScene() { return m_Scene; }
        const std::vector<CullBucket>& GetCullBuckets() const { return m_Buckets; }

        // phase: 0 = per-object (no cull), 1 = early list (clears depth), 2 = late list (loads depth).
        RG::ResourceHandle AddDepthPrepass(RG::RenderGraph& rg, RG::BufferHandle indirectBufferHandle,
                                           const CullHandles* cull = nullptr, u32 phase = 0,
                                           RG::ResourceHandle depthIn = {});
        SlimGBufferOutput  AddSlimGBufferPass(RG::RenderGraph& rg,
                                              RG::BufferHandle indirectBufferHandle,
                                              RG::ResourceHandle sceneDepth,
                                              const CullHandles* cull = nullptr);
        GeometryOutput     AddGeometryPass(RG::RenderGraph& rg,
                                           RG::BufferHandle indirectBufferHandle,
                                           RG::ResourceHandle sceneDepth,
                                           RG::ResourceHandle gtaoFinalAO,
                                           RG::ResourceHandle rtShadowMask,
                                           RG::ResourceHandle diHandle,
                                           RG::ResourceHandle giDIHandle,
                                           RG::ResourceHandle reflHandle,
                                           RG::ResourceHandle diSpecHandle,
                                           const CullHandles* cull = nullptr);

        // ---- Accessors ----
        VkDescriptorSetLayout       GetSet5Layout()         const { return m_ObjectSSBODescLayout; }
        VkDescriptorSet             GetObjectSSBODescSet(u32 slot) const { return m_ObjectSSBODescSet[slot]; }
        const Memory::GPUSubRegion& GetObjectRegion()       const { return m_ObjectRegion; }
        const Memory::GPUSubRegion& GetIndirectRegion()     const { return m_IndirectRegion; }
        u32                         GetGPUObjectCount()     const { return m_GPUObjectCount; }

        const std::unordered_map<entt::entity, u32>&   GetEntityToSSBOIndex() const { return m_EntityToSSBOIndex; }
        const std::vector<entt::entity>&               GetEntityLookup() const { return m_EntityLookup; }

        PipelineManager&        GetGeoPipelineManager()        { return m_GeoPipelineManager; }
        PipelineManager&        GetGeoSkinnedPipelineManager() { return m_GeoSkinnedPipelineManager; }
        const std::vector<u32>& GetPBRVertSpv()        const { return m_PBRVertSpv; }
        const std::vector<u32>& GetPBRFragSpv()        const { return m_PBRFragSpv; }
        const std::vector<u32>& GetPBRSkinnedVertSpv() const { return m_PBRSkinnedVertSpv; }
        VKPipeline*             GetDepthPrepassPipeline()        const { return m_DepthPrepassPipeline.get(); }
        VKPipeline*             GetDepthPrepassSkinnedPipeline() const { return m_DepthPrepassSkinnedPipeline.get(); }
        VKPipeline*             GetSlimGBufferPipeline()         const { return m_SlimGBufferPipeline.get(); }
        VKPipeline*             GetSlimGBufferSkinnedPipeline()  const { return m_SlimGBufferSkinnedPipeline.get(); }

    private:
        void InitObjectSSBO();
        void InitCullPipeline();
        void InitGpuCulling();
        void ShutdownGpuCulling();

        // Records one indirect-count draw per bucket of `list` (0 early, 1 late, 2 main) whose cutout flag matches.
        // `bind` binds the bucket's pipeline when it differs from the last one and returns false to skip the bucket.
        void DrawBucketList(VkCommandBuffer cmd, const ViewResources& vr, u32 list, bool cutout,
                            const std::function<bool(const CullBucket&)>& bind) const;
        void BuildPBRPipelines(const std::vector<VkDescriptorSetLayout>& geoLayouts);
        void BuildDepthPrepassPipelines(const std::vector<VkDescriptorSetLayout>& geoLayouts);
        void BuildSlimGBufferPipelines(const std::vector<VkDescriptorSetLayout>& geoLayouts);

        // Maps a node-graph material's fragment-shader UUID to its SPIR-V (cached). Invalid -> the stock
        // m_PBRFragSpv; an unresolved UUID also falls back to stock so a not-yet-loaded graph never stalls.
        const std::vector<u32>& ResolveFragSpv(const UUID& fragShaderUUID);

        RenderPipeline* m_Pipeline = nullptr;

        // Set 5: GPUObjectData SSBO descriptor (graphics).
        VkDescriptorPool      m_ObjectSSBODescPool   = VK_NULL_HANDLE;
        VkDescriptorSetLayout m_ObjectSSBODescLayout = VK_NULL_HANDLE;
        std::array<VkDescriptorSet, MAX_FRAMES_IN_FLIGHT> m_ObjectSSBODescSet{};

        // Per-render-stage regions (allocated each frame from tagged heap).
        Memory::GPUSubRegion m_ObjectRegion{};
        Memory::GPUSubRegion m_IndirectRegion{};
        u32                  m_GPUObjectCount = 0;

        // Material registry: game stage only (EnsureMaterialRegistered); the render stage reads the slot
        // from MeshDrawSnapshot. Entity->SSBO index is rebuilt each render stage.
        std::unordered_map<UUID, u32, UUIDHash>   m_MaterialSlotMap;
        std::unordered_map<entt::entity, u32>     m_EntityToSSBOIndex;
        std::vector<entt::entity>                 m_EntityLookup;

        // Frame N-1's worldMatrix per entity (motion vectors). Rebuilt by atomic-replace at end of
        // BuildGPUObjectBuffer: despawned entities drop, newly-spawned fall back to current model on
        // next frame. Render-side state; gameplay never touches it.
        struct PrevModel { Mat4 model; u64 teleportEpoch; };
        std::unordered_map<entt::entity, PrevModel> m_PrevModelByEntity;
        // Per-mesh max wind multipliers (strength, gust, detail); key folds model UUID and mesh index.
        std::unordered_map<u64, Vec3>             m_WindMulMax;

        // Cull compute pipeline + descriptor.
        std::unique_ptr<VKComputePipeline> m_CullPipeline;
        VkDescriptorPool                   m_CullDescPool   = VK_NULL_HANDLE;
        VkDescriptorSetLayout              m_CullDescLayout = VK_NULL_HANDLE;
        std::array<VkDescriptorSet, MAX_FRAMES_IN_FLIGHT> m_CullDescSet{};

        // Depth-prepass pipelines + SPV.
        std::unique_ptr<VKPipeline> m_DepthPrepassPipeline;
        std::unique_ptr<VKPipeline> m_DepthPrepassSkinnedPipeline;
        std::vector<u32>            m_DepthPrepassVertSpv;
        std::vector<u32>            m_DepthPrepassSkinnedVertSpv;

        // Slim G-buffer pipelines + SPV. Opaque: depth-EQUAL against prepass depth, no depth write.
        // Cutout: shares the shaders but tests LESS_OR_EQUAL + writes its own depth (the opaque-only
        // prepass omits cutout) + alpha-tests in slim_gbuffer.slang, so RT shadows/reflections + GTAO
        // reconstruct from the holed cutout surface, not the geometry behind it. Full PBR vtx stride.
        std::unique_ptr<VKPipeline> m_SlimGBufferPipeline;
        std::unique_ptr<VKPipeline> m_SlimGBufferSkinnedPipeline;
        std::unique_ptr<VKPipeline> m_SlimGBufferCutoutPipeline;
        std::unique_ptr<VKPipeline> m_SlimGBufferCutoutSkinnedPipeline;
        std::vector<u32>            m_SlimGBufferVertSpv;
        std::vector<u32>            m_SlimGBufferSkinnedVertSpv;
        std::vector<u32>            m_SlimGBufferFragSpv;

        // PBR pipeline managers (shader-mode-keyed; lazy build).
        PipelineManager  m_GeoPipelineManager;
        PipelineManager  m_GeoSkinnedPipelineManager;
        std::vector<u32> m_PBRVertSpv;
        std::vector<u32> m_PBRFragSpv;
        std::vector<u32> m_PBRSkinnedVertSpv;

        // GPU-driven cull state. Items and buckets are rebuilt per frame from the draw list; the GPU copy of the
        // items/buckets lives in this frame's tagged-heap regions.
        GPUScene                m_Scene;
        std::vector<CullBucket> m_Buckets;
        u32                     m_CullItemCount = 0;
        Memory::GPUSubRegion    m_CullItemsRegion{};
        Memory::GPUSubRegion    m_BucketRegion{};
        std::vector<Vec4>       m_ObjBoxMin, m_ObjBoxMax;   // per GPU object, object space, conservative
        std::unique_ptr<VKComputePipeline> m_CullInstancesPipeline;
        std::unique_ptr<VKComputePipeline> m_CullCompactPipeline;
        std::unique_ptr<VKComputePipeline> m_HzbPipeline;
        VkDescriptorSetLayout   m_HzbDescLayout = VK_NULL_HANDLE;
        VkDescriptorPool        m_HzbDescPool   = VK_NULL_HANDLE;
        Memory::ReservedTagRange m_CullTags{ 0xFFFD0000u, 0x10000u };
        // The early pass's push constants, reused by the late pass of the same view (phase 1 + stats slot).
        struct LateCull { CullInstancesPC inst; CullCompactPC compact; u32 itemGroups = 0, bucketCount = 0; u64 stats = 0; };
        LateCull                m_LateCull;

        // Shaded-wireframe overlay: flat line-polygon pipelines redrawn over the lit fill (static + skinned).
        std::unique_ptr<VKPipeline> m_WireframeOverlayPipeline;
        std::unique_ptr<VKPipeline> m_WireframeOverlaySkinnedPipeline;
        std::vector<u32>            m_WireframeOverlayFragSpv;

        // Per-material node-graph fragment SPIR-V, keyed by the material's graph-shader UUID. Populated
        // lazily from ShaderLibrary in ResolveFragSpv; the stock pbr fragment is never stored here.
        std::unordered_map<UUID, std::vector<u32>, UUIDHash> m_GraphFragSpv;

        // Materials whose graph compile has been requested this run (once-guard for the lazy codegen trigger
        // in EnsureMaterialRegistered). Game stage only; the compile itself runs on the main-thread pump.
        std::unordered_set<UUID, UUIDHash> m_GraphCompiled;
    };
}
