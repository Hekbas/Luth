#pragma once

#include "luth/core/types/LuthTypes.h"
#include "luth/core/FrameData.h"
#include "luth/renderer/CameraParams.h"
#include "luth/renderer/lighting/LightTypes.h"
#include "luth/renderer/lighting/SkyExtraction.h"
#include "luth/renderer/rendergraph/RenderGraph.h"
#include "luth/renderer/backend/vulkan/VulkanPipeline.h"
#include "luth/renderer/backend/vulkan/VulkanComputePipeline.h"
#include "luth/renderer/backend/vulkan/VulkanBuffer.h"
#include "luth/renderer/resources/Texture.h"
#include "luth/memory/GPUTaggedPageAllocator.h"
#include "luth/memory/ReservedTagRange.h"

#include <array>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

struct VmaAllocation_T;

namespace Luth
{
    struct EnvAliasEntry;
    class RenderPipeline;
    namespace fs = std::filesystem;

    // Owns Set 3, IBL maps, skybox VB + skybox pipeline.
    // invariant: Init() must precede BuildPipelines(geoLayouts); the latter needs Set 5.
    class LightingSubsystem
    {
    public:
        void Init(RenderPipeline& pipeline, const fs::path& hdrPath);
        void BuildPipelines(const std::vector<VkDescriptorSetLayout>& geoLayouts);
        void Shutdown();

        // Re-bake IBL from a new HDR. Rebuilds the skybox pipeline (prefiltered mip count may change)
        // and rewrites every cached view's Set 0.
        void ReloadSkybox(const fs::path& hdrPath, const std::vector<VkDescriptorSetLayout>& geoLayouts,
                          f32 sunThreshold = 0.0f);
        // The sun the current sky bake extracted (found == false when none or extraction is off).
        const ExtractedSun& GetSkySun() const { return m_SkySun; }
        u32 GetSkyGeneration() const { return m_SkyGeneration; }   // bumped per bake; resets the PT accumulator

        // Hot-reload hook. Returns true if name matched and was handled.
        bool OnShaderReloaded(const std::string& name, const std::vector<u32>& spv,
                              const std::vector<VkDescriptorSetLayout>& geoLayouts);

        // Render-graph contributions.
        RG::ResourceHandle AddSkyboxPass(RG::RenderGraph& rg, RG::ResourceHandle sceneColor, RG::ResourceHandle sceneDepth);

        // Forward+ cluster build. Returns BufferHandles + the underlying SubRegions so consumers can
        // bind the right (buffer, offset, size) triple: BufferHandle stores only the backing VkBuffer
        // pointer; the offset within that backing is in the SubRegion.
        struct ClusterBuildOutputs {
            RG::BufferHandle     aabb;
            RG::BufferHandle     grid;
            Memory::GPUSubRegion aabbRegion;
            Memory::GPUSubRegion gridRegion;
        };
        ClusterBuildOutputs AddClusterBuildPass(RG::RenderGraph& rg);

        // Forward+ light-to-cluster assignment. Reads LightSSBO + Cluster AABB; writes Cluster Grid
        // (atomic offset+count) + LightIndex flat array. Returns the LightIndex handle + SubRegion
        // so UploadLightingResources can bind b2 of the per-view Set 3.
        struct LightAssignOutputs {
            RG::BufferHandle     index;
            Memory::GPUSubRegion indexRegion;
        };
        LightAssignOutputs AddLightAssignPass(RG::RenderGraph& rg, ClusterBuildOutputs cb);

        // Per-frame LightSSBO upload. Allocates from tagged heap, copies the gathered header +
        // point-light array, caches m_LastLightSSBORegion so AddLightAssignPass can bind the
        // same backing for its b0 read. Returns the region for WriteSet3PerView's b0 write.
        Memory::GPUSubRegion UploadLightSSBO(const GatheredLights& lights);

        // Per-view Set 3 b0/b1/b2 write. Called from BuildGraph after the cluster + assign passes
        // have produced their outputs. b4-b8 (per-view images) are written at view-alloc time.
        void WriteSet3PerView(const Memory::GPUSubRegion& lightSSBORegion,
                              const Memory::GPUSubRegion& clusterGridRegion,
                              const Memory::GPUSubRegion& lightIndexRegion);

        // Writes Set 3 b4-b8 (sun mask, denoised DI / GI / reflections / DI specular) to every slot of the per-view
        // lightDescSet[]. Called from AllocateViewResources after the descriptor pool has allocated the set.
        void WriteLightSetView(struct ViewResources& vr);

        // Cluster debug viz, gated by ShadeMode::ClustersDensity in BuildGraph. Samples SceneDepth
        // to derive the per-fragment Olsson slice, then reads the per-view cluster grid and heat-maps
        // the lights-per-cluster count over LDR.
        RG::ResourceHandle AddClusterVizPass(RG::RenderGraph& rg, RG::ResourceHandle ldrInput,
                                              RG::ResourceHandle sceneDepth);

        // Per-view depth-sampler write for the ClusterViz pipeline. Stable across frames; called
        // once at AllocateViewResources time + on resize via FrameTargets re-allocation.
        void WriteClusterVizView(struct ViewResources& vr, class FrameTargets& targets);

        VkDescriptorSetLayout GetClusterBuildLayout() const { return m_ClusterBuildSetLayout; }
        VkDescriptorSetLayout GetLightAssignLayout()  const { return m_LightAssignSetLayout; }
        VkDescriptorSetLayout GetClusterVizLayout()   const { return m_ClusterVizDescSetLayout; }

        // ---- Accessors ----
        VkDescriptorSetLayout GetSetLayout() const          { return m_LightSetLayout; }
        // Delegates to the active ViewResources; Set 3 is per-view.
        VkDescriptorSet       GetLightDescSet(u32 slot) const;
        // Depth-prepass + selection pipelines reuse this null-fragment SPV (shadowDepth.slang).
        // Temp accessor; folds away once those pipelines move into Geometry/EditorOverlays.
        const std::vector<u32>& GetShadowFragSpv() const { return m_ShadowFragSpv; }

        const std::shared_ptr<Texture>& GetIrradianceMap()  const { return m_IrradianceMap; }
        const std::shared_ptr<Texture>& GetPrefilteredMap() const { return m_PrefilteredMap; }
        const std::shared_ptr<Texture>& GetEnvironmentMap() const { return m_EnvironmentMap; }
        const std::shared_ptr<Texture>& GetBRDFLut()        const { return m_BRDFLut; }
        const std::shared_ptr<Texture>& GetGlassEnergyLut() const { return m_GlassEnergyLut; }   // Set 0 b10
        const std::shared_ptr<Texture>& GetLtcTable()       const { return m_LtcTable; }   // Set 0 b9, area-light LTCs
        VkSampler                       GetIBLSampler()     const { return m_IBLSampler; }
        bool IsIBLReady() const { return m_IrradianceMap && m_PrefilteredMap && m_EnvironmentMap && m_BRDFLut && m_IBLSampler; }

        // Environment importance table (env_sampling.slang): device address and equirect size, 0 when absent.
        u64 GetEnvTableAddress() const { return m_EnvTableAddress; }
        u32 GetEnvTableWidth()   const { return m_EnvTableW; }
        u32 GetEnvTableHeight()  const { return m_EnvTableH; }

    private:
        void CreateLightSetResources(VkDevice device);
        void LoadIBL(const fs::path& hdrPath, f32 sunThreshold = 0.0f);
        ExtractedSun m_SkySun;
        void UploadEnvTable(const std::vector<EnvAliasEntry>& table, u32 w, u32 h);
        void ReleaseEnvTable();
        VkBuffer      m_EnvTableBuffer = VK_NULL_HANDLE;
        VmaAllocation_T* m_EnvTableAlloc = nullptr;
        u64           m_EnvTableAddress = 0;
        u32           m_EnvTableW = 0, m_EnvTableH = 0;
        u32 m_SkyGeneration = 0;
        void BuildSkyboxPipeline(const std::vector<VkDescriptorSetLayout>& geoLayouts);

        RenderPipeline* m_Pipeline = nullptr;

        // Set 3. m_LightSetLayout shared across views; per-view lightDescSet[] lives on ViewResources and is
        // allocated from vr.descPool in AllocateViewResources.
        VkSampler                m_SunShadowMaskSampler = VK_NULL_HANDLE;  // Set 3 binding 4: RT sun shadow mask (linear, clamp-to-edge, no compare)
        VkDescriptorSetLayout    m_LightSetLayout = VK_NULL_HANDLE;

        // Null-fragment SPV for the depth-only pipelines.
        std::vector<u32>            m_ShadowFragSpv;

        // IBL.
        std::shared_ptr<Texture> m_IrradianceMap;
        std::shared_ptr<Texture> m_PrefilteredMap;
        std::shared_ptr<Texture> m_EnvironmentMap;
        std::shared_ptr<Texture> m_BRDFLut;
        std::shared_ptr<Texture> m_GlassEnergyLut;
        std::shared_ptr<Texture> m_LtcTable;
        VkSampler                m_IBLSampler = VK_NULL_HANDLE;

        // Skybox.
        std::unique_ptr<VKPipeline>     m_SkyboxPipeline;
        std::shared_ptr<VKVertexBuffer> m_SkyboxVB;
        std::vector<u32>                m_SkyboxVertSpv;
        std::vector<u32>                m_SkyboxFragSpv;

        // Forward+ compute pipelines. Layouts shared across views; per-view descriptor sets live
        // on ViewResources because the cluster grid + AABB buffers are per-view tagged-heap regions.
        std::unique_ptr<VKComputePipeline> m_ClusterBuildPipeline;
        VkDescriptorSetLayout              m_ClusterBuildSetLayout = VK_NULL_HANDLE;
        std::vector<u32>                   m_ClusterBuildSpv;

        std::unique_ptr<VKComputePipeline> m_LightAssignPipeline;
        VkDescriptorSetLayout              m_LightAssignSetLayout = VK_NULL_HANDLE;
        std::vector<u32>                   m_LightAssignSpv;

        // Cluster debug viz. Two-set pipeline: set 0 owns the depth sampler (stable per-view, written
        // by WriteClusterVizView); set 1 reuses the Set 3 lightDescSet for its cluster grid read.
        std::unique_ptr<VKPipeline> m_ClusterVizPipeline;
        VkDescriptorSetLayout       m_ClusterVizDescSetLayout = VK_NULL_HANDLE;
        VkSampler                   m_ClusterVizDepthSampler  = VK_NULL_HANDLE;
        std::vector<u32>            m_FullscreenVertSpv;
        std::vector<u32>            m_ClusterVizFragSpv;

        // Latest per-frame LightSSBO region from UploadLightingResources. AddLightAssignPass binds
        // the same VkBuffer to binding 0 of the LightAssign compute set.
        Memory::GPUSubRegion m_LastLightSSBORegion{};

        // tris[] then alias[] of the gathered lights, shared by every view. While they keep changing (a moving
        // emitter) each frame writes a per-frame region; the first frame they hold still writes the persistent one,
        // and from then on nothing is copied. see arch/rendering-pipeline.md
        void UploadLightTables(const GatheredLights& lights, u32 frame);
        void ReleaseLightTables();
        Memory::ReservedTagRange m_LightTableTags{ 0xFFFC0000u, 0x10000u };
        Memory::GPUSubRegion     m_LightTables{};
        u64                      m_LightTablesAddress = 0;
        u32                      m_LightTablesTag     = 0;        // 0 = m_LightTables is this frame's region
        u32                      m_LightTablesEpoch   = ~0u;      // GatheredLights::tableEpoch it holds
        u32                      m_LightTablesFrame   = ~0u;
    };
}
