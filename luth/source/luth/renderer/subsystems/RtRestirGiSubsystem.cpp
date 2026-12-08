#include "luthpch.h"
#include "luth/renderer/subsystems/RtRestirGiSubsystem.h"
#include "luth/renderer/subsystems/RtSubsystem.h"
#include "luth/renderer/RenderPipeline.h"
#include "luth/renderer/Renderer.h"
#include "luth/renderer/FrameTargets.h"
#include "luth/renderer/settings/RestirGiSettings.h"
#include "luth/renderer/shader/ShaderLibrary.h"
#include "luth/scene/systems/RenderingSystem.h"
#include "luth/renderer/backend/vulkan/VulkanContext.h"
#include "luth/renderer/backend/vulkan/VulkanTexture.h"
#include "luth/renderer/material/MaterialSystem.h"
#include "luth/core/FrameData.h"
#include "luth/core/types/LuthMath.h"

namespace Luth
{
    namespace {
        // Sizes the reservoir allocation only; the GPU layout lives in restir_gi_common.slang's
        // GIReservoir struct; any field change must update both. see arch/rendering-pipeline.md
        struct GPUGIReservoir {
            f32 samplePosX, samplePosY, samplePosZ, W;
            f32 radX, radY, radZ, wSum;
            f32 sampleNormalOctX, sampleNormalOctY; u32 M, age;
            f32 visPosX, visPosY, visPosZ; u32 visNormalPacked;
        };
        static_assert(sizeof(GPUGIReservoir) == 64, "GPUGIReservoir must match restir_gi_common.glsl GIReservoir (64 B)");

        struct GiPC {
            u32  frameSeed;
            f32  secondaryAlbedo;
            f32  maxIndirect;
            i32  gbufferScale;   // 1 = full-res; 2 = half-res GI (G-buffer reads remap to full)
            i32  dispatchW;      // GI working (dispatch) resolution
            i32  dispatchH;
            u64  geomTableBDA;   // geometry-table BDA; stays 8-aligned at offset 24
            f32  confidenceNorm; // SVGF confidence normalizer at offset 32; read only by the shade pass
        };
        static_assert(sizeof(GiPC) == 40, "GiPC must match restir_gi_shade.slang push_constant (initial reads the 32 B prefix)");

        // Temporal-pass push constants inside the shared fixed pcRange (40 B of 128); mCap + maxReservoirAge packed.
        struct GiTemporalPC {
            u32  mCapMaxAge;        // mCap (low 16) | maxReservoirAge (high 16)
            u32  frameSeed;
            f32  depthThreshold;
            f32  normalThreshold;
            i32  gbufferScale;
            i32  dispatchW;
            i32  dispatchH;
            u32  historyValid;      // 0: the view reset this render (ViewHistory); no temporal merge
            u64  geomTableBDA;      // visibility rays' alpha test
        };
        static_assert(sizeof(GiTemporalPC) == 40, "GiTemporalPC must match restir_gi_temporal.slang push_constant");

        // Spatial-pass push constants (shared pcRange). neighbours+radius bit-packed; geomTableBDA
        // feeds the visibility rays' alpha test.
        struct GiSpatialPC {
            u32  neighboursRadius;   // neighbours (low 16) | radius (high 16)
            u32  frameSeed;
            f32  depthThreshold;
            f32  normalThreshold;
            i32  gbufferScale;
            i32  dispatchW;
            i32  dispatchH;
            f32  boilingStrength;    // boiling-filter kill knob, 0 disables (fills the ex-pad; geomTable stays at 32)
            u64  geomTableBDA;
        };
        static_assert(sizeof(GiSpatialPC) == 40, "GiSpatialPC must match restir_gi_spatial.slang push_constant");

        struct GiUpscalePC {
            i32 fullW;
            i32 fullH;
            i32 halfW;
            i32 halfH;
            f32 phiDepth;
            f32 phiNormal;
        };
        static_assert(sizeof(GiUpscalePC) == 24, "GiUpscalePC must match gi_upscale.comp push_constant");

        // Fixed push-constant range shared by the four GI pipelines; 128 B (Vulkan min) leaves headroom
        // for the largest struct (spatial 40 B) plus later growth, mirroring the DI k_RestirPCSize.
        constexpr u32 k_RestirGiPCSize = 128;
    }

    bool RtRestirGiSubsystem::IsEnabled() const
    {
        return m_Pipeline && m_Pipeline->GetSystem().GetRestirGiSettings().enabled && m_Pipeline->ViewFull();
    }

    void RtRestirGiSubsystem::SetEnabled(bool e)
    {
        if (m_Pipeline) m_Pipeline->GetSystem().GetRestirGiSettings().enabled = e;
    }

    void RtRestirGiSubsystem::Init(RenderPipeline& pipeline)
    {
        LH_PROFILE_FUNCTION();
        m_Pipeline = &pipeline;
        VkDevice device = VulkanContext::Get().GetDevice();

        // Linear clamp-to-edge, same shape as the DI pass sampler for SceneDepth/SlimNormal.
        VkSamplerCreateInfo sampCI{ VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
        sampCI.magFilter    = VK_FILTER_LINEAR;
        sampCI.minFilter    = VK_FILTER_LINEAR;
        sampCI.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        sampCI.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        sampCI.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        sampCI.mipmapMode   = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        vkCreateSampler(device, &sampCI, nullptr, &m_Sampler);

        // Set 2 (pass-local). b0 depth sampler, b1
        // slimNormal sampler, b2 reservoir SCRATCH (initial -> temporal in-place, r/w SSBO), b3 GI
        // storage image, b4 reservoir HISTORY = the spatial buffer (read SSBO), b5 motion sampler,
        // b6 spatial-output reservoir (same buffer as b4), b7 confidence image. All stable per-view.
        VkDescriptorSetLayoutBinding bindings[8]{};
        bindings[0].binding         = 0;
        bindings[0].descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        bindings[0].descriptorCount = 1;
        bindings[0].stageFlags      = VK_SHADER_STAGE_COMPUTE_BIT;
        bindings[1].binding         = 1;
        bindings[1].descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        bindings[1].descriptorCount = 1;
        bindings[1].stageFlags      = VK_SHADER_STAGE_COMPUTE_BIT;
        bindings[2].binding         = 2;
        bindings[2].descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        bindings[2].descriptorCount = 1;
        bindings[2].stageFlags      = VK_SHADER_STAGE_COMPUTE_BIT;
        bindings[3].binding         = 3;
        bindings[3].descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        bindings[3].descriptorCount = 1;
        bindings[3].stageFlags      = VK_SHADER_STAGE_COMPUTE_BIT;
        bindings[4].binding         = 4;
        bindings[4].descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        bindings[4].descriptorCount = 1;
        bindings[4].stageFlags      = VK_SHADER_STAGE_COMPUTE_BIT;
        bindings[5].binding         = 5;
        bindings[5].descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        bindings[5].descriptorCount = 1;
        bindings[5].stageFlags      = VK_SHADER_STAGE_COMPUTE_BIT;
        bindings[6].binding         = 6;
        bindings[6].descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        bindings[6].descriptorCount = 1;
        bindings[6].stageFlags      = VK_SHADER_STAGE_COMPUTE_BIT;
        bindings[7].binding         = 7;
        bindings[7].descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        bindings[7].descriptorCount = 1;
        bindings[7].stageFlags      = VK_SHADER_STAGE_COMPUTE_BIT;

        // b2/b4 are now stable per-view (written at WriteView time like the rest); the UAB flags stay
        // so a resize-time rewrite while older cycled slots are still in flight remains legal
        // (VUID-vkUpdateDescriptorSets-None-03047).
        VkDescriptorBindingFlags bindingFlags[8] = {
            0,                                            // b0 depth sampler
            0,                                            // b1 normal sampler
            VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT,  // b2 reservoir scratch
            0,                                            // b3 GI storage image
            VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT,  // b4 reservoir history (spatial buffer)
            0,                                            // b5 motion sampler
            0,                                            // b6 spatial output reservoir
            0,                                            // b7 confidence storage image
        };
        VkDescriptorSetLayoutBindingFlagsCreateInfo bindingFlagsCI{
            VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO };
        bindingFlagsCI.bindingCount  = 8;
        bindingFlagsCI.pBindingFlags = bindingFlags;

        VkDescriptorSetLayoutCreateInfo layoutCI{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
        layoutCI.pNext        = &bindingFlagsCI;
        layoutCI.flags        = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT;
        layoutCI.bindingCount = 8;
        layoutCI.pBindings    = bindings;
        vkCreateDescriptorSetLayout(device, &layoutCI, nullptr, &m_SetLayout);

        if (auto sh = ShaderLibrary::LoadEngine("shaders/restir_gi_initial.slang"))
            m_InitialSpv = sh->GetSpirV();
        if (auto sh = ShaderLibrary::LoadEngine("shaders/restir_gi_temporal.slang"))
            m_TemporalSpv = sh->GetSpirV();
        if (auto sh = ShaderLibrary::LoadEngine("shaders/restir_gi_spatial.slang"))
            m_SpatialSpv = sh->GetSpirV();
        if (auto sh = ShaderLibrary::LoadEngine("shaders/restir_gi_shade.slang"))
            m_ShadeSpv = sh->GetSpirV();
        if (m_InitialSpv.empty() || m_TemporalSpv.empty() || m_SpatialSpv.empty() || m_ShadeSpv.empty())
        {
            LH_LOG(Renderer, error, "RtRestirGiSubsystem: failed to load restir_gi_initial/temporal/spatial/shade.comp SPIR-V");
            return;
        }

        // Sets: 0 = global (UBO b0 + TLAS b6), 1 = light SSBO, 2 = pass-local (shade layout).
        const std::vector<VkDescriptorSetLayout> layouts = {
            m_Pipeline->GetGlobal().GetSetLayout(),
            m_Pipeline->GetLighting().GetSetLayout(),
            m_SetLayout,
        };
        // The three tracing passes add set 3 = Material SSBO + set 4 = bindless textures (secondary-hit
        // material fetch; the reuse passes' alpha test). Shade traces no rays and keeps the 3-set layout.
        const std::vector<VkDescriptorSetLayout> initialLayouts = {
            m_Pipeline->GetGlobal().GetSetLayout(),
            m_Pipeline->GetLighting().GetSetLayout(),
            m_SetLayout,
            MaterialSystem::GetDescriptorSetLayout(),
            VulkanContext::Get().GetBindlessSet().GetLayout(),
        };
        VkPushConstantRange pcRange{ VK_SHADER_STAGE_COMPUTE_BIT, 0, k_RestirGiPCSize };

        m_InitialPipeline = std::make_unique<VKComputePipeline>(
            m_InitialSpv, initialLayouts, std::vector<VkPushConstantRange>{ pcRange });
        m_TemporalPipeline = std::make_unique<VKComputePipeline>(
            m_TemporalSpv, initialLayouts, std::vector<VkPushConstantRange>{ pcRange });
        m_SpatialPipeline = std::make_unique<VKComputePipeline>(
            m_SpatialSpv, initialLayouts, std::vector<VkPushConstantRange>{ pcRange });
        m_ShadePipeline = std::make_unique<VKComputePipeline>(
            m_ShadeSpv, layouts, std::vector<VkPushConstantRange>{ pcRange });

        // Reservoir debug-viz graphics pipeline (ShadeMode::RestirGiReservoir). One set: b0 depth
        // sampler, b1 spatial-reservoir SSBO. Fullscreen triangle -> heat-map blended over LDR.
        {
            VkDescriptorSetLayoutBinding vb[2]{};
            vb[0].binding = 0; vb[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; vb[0].descriptorCount = 1; vb[0].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
            vb[1].binding = 1; vb[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;          vb[1].descriptorCount = 1; vb[1].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
            VkDescriptorSetLayoutCreateInfo vci{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
            vci.bindingCount = 2; vci.pBindings = vb;
            vkCreateDescriptorSetLayout(device, &vci, nullptr, &m_ReservoirVizSetLayout);

            if (auto sh = ShaderLibrary::LoadEngine("shaders/fullscreen.slang"))              m_FullscreenVertSpv   = sh->GetSpirV();
            if (auto sh = ShaderLibrary::LoadEngine("shaders/restir_gi_reservoir_viz.slang")) m_ReservoirVizFragSpv = sh->GetSpirV();
            if (!m_FullscreenVertSpv.empty() && !m_ReservoirVizFragSpv.empty())
            {
                std::vector<VkDescriptorSetLayout> vlayouts = { m_ReservoirVizSetLayout };
                VkPushConstantRange vpc{ VK_SHADER_STAGE_FRAGMENT_BIT, 0, 24 };  // vec2 viewport + vec2 reservoir + mCap + ageCap
                PipelineConfig cfg;
                cfg.colorFormats       = { VK_FORMAT_R8G8B8A8_UNORM };
                cfg.depthFormat        = VK_FORMAT_UNDEFINED;
                cfg.depthTest          = false;
                cfg.depthWrite         = false;
                cfg.blendEnabled       = true;
                cfg.cullMode           = VK_CULL_MODE_NONE;
                cfg.pushConstantRanges = { vpc };
                m_ReservoirVizPipeline = std::make_unique<VKPipeline>(
                    cfg, m_FullscreenVertSpv, m_ReservoirVizFragSpv, vlayouts);
            }
        }

        // Half-res GI bilateral-upscale pipeline. Set 0 = global UBO (nearZ/farZ); Set 1 = b0 half-res GI
        // sampler, b1 depth sampler, b2 normal sampler, b3 full-res svgfGiDenoised storage.
        {
            VkDescriptorSetLayoutBinding ub[4]{};
            ub[0].binding = 0; ub[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; ub[0].descriptorCount = 1; ub[0].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
            ub[1].binding = 1; ub[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; ub[1].descriptorCount = 1; ub[1].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
            ub[2].binding = 2; ub[2].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; ub[2].descriptorCount = 1; ub[2].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
            ub[3].binding = 3; ub[3].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;          ub[3].descriptorCount = 1; ub[3].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
            VkDescriptorSetLayoutCreateInfo uci{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
            uci.bindingCount = 4; uci.pBindings = ub;
            vkCreateDescriptorSetLayout(device, &uci, nullptr, &m_UpscaleSetLayout);

            if (auto sh = ShaderLibrary::LoadEngine("shaders/bilateral_upscale.slang")) m_UpscaleSpv = sh->GetSpirV();
            if (!m_UpscaleSpv.empty())
            {
                const std::vector<VkDescriptorSetLayout> ulayouts = {
                    m_Pipeline->GetGlobal().GetSetLayout(),
                    m_UpscaleSetLayout,
                };
                VkPushConstantRange upc{ VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(GiUpscalePC) };
                m_UpscalePipeline = std::make_unique<VKComputePipeline>(
                    m_UpscaleSpv, ulayouts, std::vector<VkPushConstantRange>{ upc });
            }
        }
    }

    void RtRestirGiSubsystem::Shutdown()
    {
        LH_PROFILE_FUNCTION();
        VkDevice device = VulkanContext::Get().GetDevice();
        m_InitialPipeline.reset();
        m_TemporalPipeline.reset();
        m_SpatialPipeline.reset();
        m_ShadePipeline.reset();
        m_UpscalePipeline.reset();
        m_ReservoirVizPipeline.reset();
        if (m_Sampler)               vkDestroySampler(device, m_Sampler, nullptr);
        if (m_SetLayout)             vkDestroyDescriptorSetLayout(device, m_SetLayout, nullptr);
        if (m_UpscaleSetLayout)      vkDestroyDescriptorSetLayout(device, m_UpscaleSetLayout, nullptr);
        if (m_ReservoirVizSetLayout) vkDestroyDescriptorSetLayout(device, m_ReservoirVizSetLayout, nullptr);
        m_Sampler               = VK_NULL_HANDLE;
        m_SetLayout             = VK_NULL_HANDLE;
        m_UpscaleSetLayout      = VK_NULL_HANDLE;
        m_ReservoirVizSetLayout = VK_NULL_HANDLE;
        m_InitialSpv.clear();
        m_TemporalSpv.clear();
        m_SpatialSpv.clear();
        m_ShadeSpv.clear();
        m_UpscaleSpv.clear();
        m_FullscreenVertSpv.clear();
        m_ReservoirVizFragSpv.clear();
        m_Pipeline = nullptr;
    }

    bool RtRestirGiSubsystem::OnShaderReloaded(const std::string& name, const std::vector<u32>& spv)
    {
        LH_PROFILE_FUNCTION();
        if (m_SetLayout == VK_NULL_HANDLE || !m_Pipeline) return false;

        // Reservoir debug-viz graphics pipeline (its own frag + the shared fullscreen vert). Rebuilt
        // with the same config as Init; the old pipeline defers a frame (an in-flight frame may bind it).
        if ((name == "restir_gi_reservoir_viz.slang" || name == "fullscreen.slang") && m_ReservoirVizSetLayout != VK_NULL_HANDLE)
        {
            if (name == "restir_gi_reservoir_viz.slang") m_ReservoirVizFragSpv = spv;
            else                                        m_FullscreenVertSpv   = spv;
            if (m_ReservoirVizPipeline)
                VulkanContext::Get().PushDeletion([p = m_ReservoirVizPipeline.release()]() { delete p; });
            std::vector<VkDescriptorSetLayout> vlayouts = { m_ReservoirVizSetLayout };
            VkPushConstantRange vpc{ VK_SHADER_STAGE_FRAGMENT_BIT, 0, 24 };
            PipelineConfig cfg;
            cfg.colorFormats       = { VK_FORMAT_R8G8B8A8_UNORM };
            cfg.depthFormat        = VK_FORMAT_UNDEFINED;
            cfg.depthTest          = false;
            cfg.depthWrite         = false;
            cfg.blendEnabled       = true;
            cfg.cullMode           = VK_CULL_MODE_NONE;
            cfg.pushConstantRanges = { vpc };
            m_ReservoirVizPipeline = std::make_unique<VKPipeline>(
                cfg, m_FullscreenVertSpv, m_ReservoirVizFragSpv, vlayouts);
            return true;
        }

        if (name == "bilateral_upscale.slang" && m_UpscaleSetLayout != VK_NULL_HANDLE)
        {
            m_UpscaleSpv = spv;
            if (auto* raw = m_UpscalePipeline.release(); raw)
                VulkanContext::Get().PushDeletion([raw]() { delete raw; });
            const std::vector<VkDescriptorSetLayout> ulayouts = {
                m_Pipeline->GetGlobal().GetSetLayout(), m_UpscaleSetLayout };
            VkPushConstantRange upc{ VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(GiUpscalePC) };
            m_UpscalePipeline = std::make_unique<VKComputePipeline>(
                m_UpscaleSpv, ulayouts, std::vector<VkPushConstantRange>{ upc });
            return true;
        }

        const bool isInitial  = (name == "restir_gi_initial.slang");
        const bool isTemporal = (name == "restir_gi_temporal.slang");
        const bool isSpatial  = (name == "restir_gi_spatial.slang");
        const bool isShade    = (name == "restir_gi_shade.slang");
        if (!isInitial && !isTemporal && !isSpatial && !isShade) return false;

        const std::vector<VkDescriptorSetLayout> layouts = {
            m_Pipeline->GetGlobal().GetSetLayout(),
            m_Pipeline->GetLighting().GetSetLayout(),
            m_SetLayout,
        };
        // Initial, temporal + spatial keep their 5-set layout (Material + bindless), mirroring Init.
        std::vector<VkDescriptorSetLayout> initialLayouts = layouts;
        initialLayouts.push_back(MaterialSystem::GetDescriptorSetLayout());
        initialLayouts.push_back(VulkanContext::Get().GetBindlessSet().GetLayout());
        VkPushConstantRange pcRange{ VK_SHADER_STAGE_COMPUTE_BIT, 0, k_RestirGiPCSize };

        auto deferComp = [](std::unique_ptr<VKComputePipeline>& p) {
            if (auto* raw = p.release(); raw)
                VulkanContext::Get().PushDeletion([raw]() { delete raw; });
        };

        if (isInitial)
        {
            m_InitialSpv = spv;
            deferComp(m_InitialPipeline);
            m_InitialPipeline = std::make_unique<VKComputePipeline>(
                m_InitialSpv, initialLayouts, std::vector<VkPushConstantRange>{ pcRange });
        }
        else if (isTemporal)
        {
            m_TemporalSpv = spv;
            deferComp(m_TemporalPipeline);
            m_TemporalPipeline = std::make_unique<VKComputePipeline>(
                m_TemporalSpv, initialLayouts, std::vector<VkPushConstantRange>{ pcRange });
        }
        else if (isSpatial)
        {
            m_SpatialSpv = spv;
            deferComp(m_SpatialPipeline);
            m_SpatialPipeline = std::make_unique<VKComputePipeline>(
                m_SpatialSpv, initialLayouts, std::vector<VkPushConstantRange>{ pcRange });
        }
        else
        {
            m_ShadeSpv = spv;
            deferComp(m_ShadePipeline);
            m_ShadePipeline = std::make_unique<VKComputePipeline>(
                m_ShadeSpv, layouts, std::vector<VkPushConstantRange>{ pcRange });
        }
        return true;
    }

    void RtRestirGiSubsystem::WriteView(ViewResources& vr, FrameTargets& targets)
    {
        LH_PROFILE_FUNCTION();
        if (vr.restirGiDescSet[0] == VK_NULL_HANDLE) return;
        if (!targets.GetSceneDepth() || !targets.GetSlimNormal() || !targets.GetSlimMotion() || !vr.restirGiDI
            || !vr.restirGiConfidence) return;
        if (!vr.restirGiSpatial.buffer || !vr.restirGiReservoir.buffer) return;

        VkDevice device = VulkanContext::Get().GetDevice();

        const VkImageView depthView  = std::static_pointer_cast<VKTexture>(targets.GetSceneDepth())->GetImageView();
        const VkImageView normalView = std::static_pointer_cast<VKTexture>(targets.GetSlimNormal())->GetImageView();
        const VkImageView motionView = std::static_pointer_cast<VKTexture>(targets.GetSlimMotion())->GetImageView();
        const VkImageView giView     = std::static_pointer_cast<VKTexture>(vr.restirGiDI)->GetImageView();

        VkDescriptorImageInfo depthInfo{};
        depthInfo.sampler     = m_Sampler;
        depthInfo.imageView   = depthView;
        depthInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

        VkDescriptorImageInfo normalInfo{};
        normalInfo.sampler     = m_Sampler;
        normalInfo.imageView   = normalView;
        normalInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

        VkDescriptorImageInfo motionInfo{};
        motionInfo.sampler     = m_Sampler;
        motionInfo.imageView   = motionView;
        motionInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

        VkDescriptorImageInfo giInfo{};
        giInfo.imageView   = giView;
        giInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;

        VkDescriptorImageInfo confInfo{};
        confInfo.imageView   = std::static_pointer_cast<VKTexture>(vr.restirGiConfidence)->GetImageView();
        confInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;

        // b2 scratch reservoir (initial -> temporal in-place, same-frame lifetime only) + b4 temporal
        // history + b6 spatial output. b4 and b6 alias the SAME per-view buffer: temporal reads last
        // frame's spatial result (b4) before spatial overwrites it (b6); the RG emits the WAR barrier.
        VkDescriptorBufferInfo scratchInfo{
            vr.restirGiReservoir.buffer, vr.restirGiReservoir.offset, vr.restirGiReservoir.size };
        VkDescriptorBufferInfo spatialInfo{
            vr.restirGiSpatial.buffer, vr.restirGiSpatial.offset, vr.restirGiSpatial.size };

        // All Set 2 bindings are stable per-view now (b2/b4 stopped ping-ponging with the post-spatial
        // history topology); rewritten only on view alloc/resize.
        VkWriteDescriptorSet writes[8 * MAX_FRAMES_IN_FLIGHT]{};
        u32 n = 0;
        for (u32 slot = 0; slot < MAX_FRAMES_IN_FLIGHT; ++slot)
        {
            VkDescriptorSet set = vr.restirGiDescSet[slot];
            if (set == VK_NULL_HANDLE) continue;

            writes[n] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
            writes[n].dstSet          = set;
            writes[n].dstBinding      = 0;
            writes[n].descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            writes[n].descriptorCount = 1;
            writes[n].pImageInfo      = &depthInfo;
            ++n;

            writes[n] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
            writes[n].dstSet          = set;
            writes[n].dstBinding      = 2;
            writes[n].descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            writes[n].descriptorCount = 1;
            writes[n].pBufferInfo     = &scratchInfo;
            ++n;

            writes[n] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
            writes[n].dstSet          = set;
            writes[n].dstBinding      = 4;
            writes[n].descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            writes[n].descriptorCount = 1;
            writes[n].pBufferInfo     = &spatialInfo;
            ++n;

            writes[n] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
            writes[n].dstSet          = set;
            writes[n].dstBinding      = 1;
            writes[n].descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            writes[n].descriptorCount = 1;
            writes[n].pImageInfo      = &normalInfo;
            ++n;

            writes[n] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
            writes[n].dstSet          = set;
            writes[n].dstBinding      = 3;
            writes[n].descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            writes[n].descriptorCount = 1;
            writes[n].pImageInfo      = &giInfo;
            ++n;

            writes[n] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
            writes[n].dstSet          = set;
            writes[n].dstBinding      = 5;
            writes[n].descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            writes[n].descriptorCount = 1;
            writes[n].pImageInfo      = &motionInfo;
            ++n;

            writes[n] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
            writes[n].dstSet          = set;
            writes[n].dstBinding      = 6;
            writes[n].descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            writes[n].descriptorCount = 1;
            writes[n].pBufferInfo     = &spatialInfo;
            ++n;

            writes[n] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
            writes[n].dstSet          = set;
            writes[n].dstBinding      = 7;
            writes[n].descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            writes[n].descriptorCount = 1;
            writes[n].pImageInfo      = &confInfo;
            ++n;
        }
        vkUpdateDescriptorSets(device, n, writes, 0, nullptr);
    }

    RtRestirGiSubsystem::Outputs RtRestirGiSubsystem::AddPasses(RG::RenderGraph& rg,
                                                                RG::ResourceHandle sceneDepth,
                                                                RG::ResourceHandle slimNormal,
                                                                RG::ResourceHandle slimMotion)
    {
        LH_PROFILE_FUNCTION();
        const RestirGiSettings& settings = m_Pipeline->GetSystem().GetRestirGiSettings();
        if (!IsEnabled() || !m_InitialPipeline || !m_TemporalPipeline || !m_SpatialPipeline || !m_ShadePipeline) return {};

        ViewResources* preflightVr = m_Pipeline ? m_Pipeline->GetCurrentViewResources() : nullptr;
        if (!preflightVr || !preflightVr->restirGiDI
            || !preflightVr->restirGiReservoir.buffer || !preflightVr->restirGiSpatial.buffer) return {};
        if (m_Pipeline->GetRt().GetTlas() == VK_NULL_HANDLE) return {};

        const u32 frameAbs = static_cast<u32>(Renderer::GetFrameData()->GetRenderFrameIndex());

        // Post-spatial history topology: initial + temporal share the single SCRATCH reservoir (b2,
        // same-frame lifetime); the SPATIAL buffer doubles as temporal history (read at b4) and
        // spatial output (written at b6), persisting across frames. No ping-pong, no parity swap.
        const Memory::GPUSubRegion scratchRes = preflightVr->restirGiReservoir;
        const Memory::GPUSubRegion spatialRes = preflightVr->restirGiSpatial;

        // Initial/shade share GiPC, temporal + spatial each use
        // their own PC (all inside the shared fixed pcRange, different fields).
        // GI working resolution (half when RestirGiSettings::halfResolution): derive from restirGiDI's
        // extent (the alloc-time sizing source of truth). G-buffer reads remap to full res in-shader.
        auto giTex0 = std::static_pointer_cast<VKTexture>(preflightVr->restirGiDI);
        const i32 giW2    = giTex0 ? static_cast<i32>(giTex0->GetWidth())  : static_cast<i32>(preflightVr->width);
        const i32 giH2    = giTex0 ? static_cast<i32>(giTex0->GetHeight()) : static_cast<i32>(preflightVr->height);
        const i32 giScale = ((u32)giW2 == preflightVr->width && (u32)giH2 == preflightVr->height) ? 1 : 2;

        GiPC pc{};
        pc.frameSeed       = Renderer::GetFrameData()->GetSeedFrameIndex();
        pc.secondaryAlbedo = settings.secondaryAlbedo;
        pc.maxIndirect     = settings.maxIndirect;
        pc.confidenceNorm  = settings.confidenceNorm;
        pc.gbufferScale    = giScale;
        pc.dispatchW       = giW2;
        pc.dispatchH       = giH2;
        // Geometry-table BDA read at preflight, paired with the same m_LastResult that GlobalSubsystem
        // binds to Set 0 b6, so the table's instanceCustomIndex mapping matches the bound TLAS. Zero
        // until the first real TLAS build (only the empty TLAS exists -> all rays miss -> never deref'd).
        pc.geomTableBDA    = m_Pipeline->GetRt().GetGeometryTableBDA();

        GiTemporalPC tpc{};
        tpc.mCapMaxAge      = (settings.temporalMCap & 0xFFFFu) | ((settings.maxReservoirAge & 0xFFFFu) << 16);
        tpc.frameSeed       = Renderer::GetFrameData()->GetSeedFrameIndex();
        tpc.depthThreshold  = settings.temporalDepthThreshold;
        tpc.normalThreshold = settings.temporalNormalThreshold;
        tpc.gbufferScale    = giScale;
        tpc.dispatchW       = giW2;
        tpc.dispatchH       = giH2;
        tpc.geomTableBDA    = m_Pipeline->GetRt().GetGeometryTableBDA();
        tpc.historyValid    = preflightVr->history.Valid(HistoryChannel::RestirGi) ? 1u : 0u;
        preflightVr->history.Written(HistoryChannel::RestirGi);

        GiSpatialPC spc{};
        spc.neighboursRadius = (settings.spatialNeighbours & 0xFFFFu) | ((settings.spatialRadius & 0xFFFFu) << 16);
        spc.frameSeed        = Renderer::GetFrameData()->GetSeedFrameIndex();
        spc.depthThreshold   = settings.spatialDepthThreshold;
        spc.normalThreshold  = settings.spatialNormalThreshold;
        spc.boilingStrength  = settings.boilingStrength;
        spc.gbufferScale     = giScale;
        spc.dispatchW        = giW2;
        spc.dispatchH        = giH2;
        spc.geomTableBDA     = m_Pipeline->GetRt().GetGeometryTableBDA();

        // Initial pass: cosine-sampled 1-bounce path + single-light NEE, writes the SCRATCH reservoir
        // at b2. The scratch buffer is imported ONCE here; its handle threads through temporal
        // (read+write) and spatial (read) so the RG chains the barriers. Undefined import is correct:
        // fully overwritten, no cross-frame read.
        struct GiInitialData {
            RG::ResourceHandle depth;
            RG::ResourceHandle normal;
            RG::BufferHandle   reservoir;
        };
        RG::BufferHandle reservoirHandle{};
        rg.AddComputePass<GiInitialData>(
            "GiInitial",
            RG::QueueFamily::AsyncCompute,
            [&, this](GiInitialData& data, RG::RenderPassBuilder& builder) {
                if (sceneDepth.IsValid()) data.depth  = builder.ReadStorageImage(sceneDepth);
                if (slimNormal.IsValid()) data.normal = builder.ReadStorageImage(slimNormal);

                RG::BufferDesc bd{ "RestirGiReservoirScratch", scratchRes.size, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT };
                data.reservoir  = rg.ImportBuffer(bd, (void*)scratchRes.buffer, RG::ResourceState::Undefined);
                data.reservoir  = builder.WriteBuffer(data.reservoir);
                reservoirHandle = data.reservoir;
            },
            [this, pc](GiInitialData&, RG::RenderPassContext& ctx) {
                VkCommandBuffer cmd = ctx.commandBuffer;
                ViewResources*  vr  = m_Pipeline->GetCurrentViewResources();
                if (!vr || vr->restirGiDescSet[0] == VK_NULL_HANDLE) return;

                // AS-build -> AS-read barrier. dstStageMask is COMPUTE_SHADER (NOT RAY_TRACING):
                // rayQuery executes in the compute stage; a RAY_TRACING dst here is a TDR trap.
                VkMemoryBarrier2 asBarrier{ VK_STRUCTURE_TYPE_MEMORY_BARRIER_2 };
                asBarrier.srcStageMask  = VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR;
                asBarrier.srcAccessMask = VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
                asBarrier.dstStageMask  = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
                asBarrier.dstAccessMask = VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR;
                VkDependencyInfo asDep{ VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
                asDep.memoryBarrierCount = 1;
                asDep.pMemoryBarriers    = &asBarrier;
                vkCmdPipelineBarrier2(cmd, &asDep);

                const u32 slot = static_cast<u32>(Renderer::GetFrameData()->GetRenderFrameIndex()) % MAX_FRAMES_IN_FLIGHT;
                m_InitialPipeline->Bind(cmd);
                // Set 3 = Material SSBO (render-frame slot, same convention as the PBR pass), Set 4 =
                // bindless textures, for the secondary-hit material fetch. Both only deref'd on a
                // committed hit, so a stale/empty slot on a miss is harmless.
                VkDescriptorSet sets[5] = {
                    vr->globalDescriptorSet[slot],
                    vr->lightDescSet[slot],
                    vr->restirGiDescSet[slot],
                    MaterialSystem::GetDescriptorSet(slot),
                    VulkanContext::Get().GetBindlessSet().GetSet(),
                };
                vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                    m_InitialPipeline->GetLayout(), 0, 5, sets, 0, nullptr);
                PushFixedRange<k_RestirGiPCSize>(cmd, m_InitialPipeline->GetLayout(), VK_SHADER_STAGE_COMPUTE_BIT, pc);

                const u32 groupX = (static_cast<u32>(pc.dispatchW) + 7) / 8;
                const u32 groupY = (static_cast<u32>(pc.dispatchH) + 7) / 8;
                vkCmdDispatch(cmd, groupX, groupY, 1);
            });

        // Temporal pass: reprojects via motion + merges last frame's SPATIAL output (the history) into
        // the scratch candidate in-place, reweighted by the reconnection Jacobian. The history is the
        // per-view spatial buffer, imported ONCE here in the state it was LEFT in last frame
        // (StorageBufferWrite, NOT Undefined: the RG only makes last frame's write available if the
        // read barrier's src carries a real access mask; Undefined -> srcAccessMask=0 -> no
        // availability -> stale read, temporal never accumulates. see arch/rendering-pipeline.md).
        // Its handle threads into spatial's WriteBuffer so the RG emits the temporal-read ->
        // spatial-write WAR barrier on the same node (re-importing would alias distinct nodes).
        // SCRATCH threads through reservoirHandle (read+write): initial->temporal RAW barrier.
        // Its ray needs no AS barrier of its own: the initial pass's AS-build -> COMPUTE barrier covers this queue.
        struct GiTemporalData {
            RG::ResourceHandle depth;
            RG::ResourceHandle normal;
            RG::ResourceHandle motion;
            RG::BufferHandle   reservoirCurr;
            RG::BufferHandle   reservoirPrev;
        };
        RG::BufferHandle spatialHandle{};
        rg.AddComputePass<GiTemporalData>(
            "GiTemporal",
            RG::QueueFamily::AsyncCompute,
            [&, this](GiTemporalData& data, RG::RenderPassBuilder& builder) {
                if (sceneDepth.IsValid()) data.depth  = builder.ReadStorageImage(sceneDepth);
                if (slimNormal.IsValid()) data.normal = builder.ReadStorageImage(slimNormal);
                if (slimMotion.IsValid()) data.motion = builder.ReadStorageImage(slimMotion);

                RG::BufferDesc histBd{ "RestirGiReservoirSpatial", spatialRes.size, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT };
                spatialHandle      = rg.ImportBuffer(histBd, (void*)spatialRes.buffer, RG::ResourceState::StorageBufferWrite);
                data.reservoirPrev = builder.ReadBuffer(spatialHandle);

                data.reservoirCurr = builder.ReadBuffer(reservoirHandle);
                data.reservoirCurr = builder.WriteBuffer(data.reservoirCurr);
                reservoirHandle    = data.reservoirCurr;
            },
            [this, tpc](GiTemporalData&, RG::RenderPassContext& ctx) {
                VkCommandBuffer cmd = ctx.commandBuffer;
                ViewResources*  vr  = m_Pipeline->GetCurrentViewResources();
                if (!vr || vr->restirGiDescSet[0] == VK_NULL_HANDLE) return;

                const u32 slot = static_cast<u32>(Renderer::GetFrameData()->GetRenderFrameIndex()) % MAX_FRAMES_IN_FLIGHT;
                m_TemporalPipeline->Bind(cmd);
                VkDescriptorSet sets[5] = {
                    vr->globalDescriptorSet[slot],
                    vr->lightDescSet[slot],
                    vr->restirGiDescSet[slot],
                    MaterialSystem::GetDescriptorSet(slot),
                    VulkanContext::Get().GetBindlessSet().GetSet(),
                };
                vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                    m_TemporalPipeline->GetLayout(), 0, 5, sets, 0, nullptr);
                PushFixedRange<k_RestirGiPCSize>(cmd, m_TemporalPipeline->GetLayout(), VK_SHADER_STAGE_COMPUTE_BIT, tpc);

                const u32 groupX = (static_cast<u32>(tpc.dispatchW) + 7) / 8;
                const u32 groupY = (static_cast<u32>(tpc.dispatchH) + 7) / 8;
                vkCmdDispatch(cmd, groupX, groupY, 1);
            });

        // Spatial pass: merges each pixel's temporal-output reservoir (b2, read-only) with a few random
        // disk neighbours into the spatial/history buffer (b6), each reused neighbour reweighted by the
        // reconnection Jacobian and a pairwise MIS weight: two visibility rays per neighbour
        // (5-set layout: Material + Bindless for the alpha test; the initial pass's
        // AS-build -> COMPUTE barrier covers this same-queue trace). Reads b2 read-only (neighbour reads
        // must see un-modified values, never in-place). The scratch handle ends here:
        // ReadBuffer(reservoirHandle) is its last consumer (temporal->spatial RAW barrier). WriteBuffer
        // on the SAME node temporal read (spatialHandle) yields the WAR barrier; the result persists
        // as next frame's history.
        struct GiSpatialData {
            RG::ResourceHandle depth;
            RG::ResourceHandle normal;
            RG::BufferHandle   reservoirIn;
            RG::BufferHandle   reservoirOut;
        };
        rg.AddComputePass<GiSpatialData>(
            "GiSpatial",
            RG::QueueFamily::AsyncCompute,
            [&, this](GiSpatialData& data, RG::RenderPassBuilder& builder) {
                if (sceneDepth.IsValid()) data.depth  = builder.ReadStorageImage(sceneDepth);
                if (slimNormal.IsValid()) data.normal = builder.ReadStorageImage(slimNormal);

                data.reservoirIn  = builder.ReadBuffer(reservoirHandle);
                data.reservoirOut = builder.WriteBuffer(spatialHandle);
                spatialHandle     = data.reservoirOut;
            },
            [this, spc](GiSpatialData&, RG::RenderPassContext& ctx) {
                VkCommandBuffer cmd = ctx.commandBuffer;
                ViewResources*  vr  = m_Pipeline->GetCurrentViewResources();
                if (!vr || vr->restirGiDescSet[0] == VK_NULL_HANDLE) return;

                const u32 slot = static_cast<u32>(Renderer::GetFrameData()->GetRenderFrameIndex()) % MAX_FRAMES_IN_FLIGHT;
                m_SpatialPipeline->Bind(cmd);
                VkDescriptorSet sets[5] = {
                    vr->globalDescriptorSet[slot],
                    vr->lightDescSet[slot],
                    vr->restirGiDescSet[slot],
                    MaterialSystem::GetDescriptorSet(slot),
                    VulkanContext::Get().GetBindlessSet().GetSet(),
                };
                vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                    m_SpatialPipeline->GetLayout(), 0, 5, sets, 0, nullptr);
                PushFixedRange<k_RestirGiPCSize>(cmd, m_SpatialPipeline->GetLayout(), VK_SHADER_STAGE_COMPUTE_BIT, spc);

                const u32 groupX = (static_cast<u32>(spc.dispatchW) + 7) / 8;
                const u32 groupY = (static_cast<u32>(spc.dispatchH) + 7) / 8;
                vkCmdDispatch(cmd, groupX, groupY, 1);
            });

        // Shade pass: reads the SPATIAL-output reservoir (b6, threaded via spatialHandle so the RG
        // inserts the spatial->shade barrier) + depth/normal, writes the demodulated GI image. The
        // shader's b6 is the spatial result, bound per-view by WriteView; do NOT rebind here.
        struct GiShadeData {
            RG::ResourceHandle depth;
            RG::ResourceHandle normal;
            RG::ResourceHandle gi;
            RG::ResourceHandle confidence;
            RG::BufferHandle   reservoir;
        };
        Outputs out;
        rg.AddComputePass<GiShadeData>(
            "GiShade",
            RG::QueueFamily::AsyncCompute,
            [&, this](GiShadeData& data, RG::RenderPassBuilder& builder) {
                if (sceneDepth.IsValid()) data.depth  = builder.ReadStorageImage(sceneDepth);
                if (slimNormal.IsValid()) data.normal = builder.ReadStorageImage(slimNormal);
                data.reservoir = builder.ReadBuffer(spatialHandle);

                ViewResources* vr = m_Pipeline->GetCurrentViewResources();
                auto giTex = std::static_pointer_cast<VKTexture>(vr->restirGiDI);
                RG::TextureDesc desc;
                desc.name   = "RestirGiDI";
                desc.width  = giTex->GetWidth();
                desc.height = giTex->GetHeight();
                desc.format = RG::TextureFormat::RGBA16_Float;
                data.gi  = rg.ImportResource(desc,
                    (void*)giTex->GetImage(), (void*)giTex->GetImageView(),
                    RG::ResourceState::Undefined);
                data.gi  = builder.WriteStorageImage(data.gi);
                out.gi   = data.gi;

                auto confTex = std::static_pointer_cast<VKTexture>(vr->restirGiConfidence);
                RG::TextureDesc confDesc;
                confDesc.name   = "RestirGiConfidence";
                confDesc.width  = confTex->GetWidth();
                confDesc.height = confTex->GetHeight();
                confDesc.format = RG::TextureFormat::R16_Float;
                data.confidence = builder.WriteStorageImage(rg.ImportResource(confDesc,
                    (void*)confTex->GetImage(), (void*)confTex->GetImageView(), RG::ResourceState::Undefined));
                out.confidence  = data.confidence;
            },
            [this, pc](GiShadeData&, RG::RenderPassContext& ctx) {
                VkCommandBuffer cmd = ctx.commandBuffer;
                ViewResources*  vr  = m_Pipeline->GetCurrentViewResources();
                if (!vr || vr->restirGiDescSet[0] == VK_NULL_HANDLE) return;

                const u32 slot = static_cast<u32>(Renderer::GetFrameData()->GetRenderFrameIndex()) % MAX_FRAMES_IN_FLIGHT;
                m_ShadePipeline->Bind(cmd);
                VkDescriptorSet sets[3] = {
                    vr->globalDescriptorSet[slot],
                    vr->lightDescSet[slot],
                    vr->restirGiDescSet[slot],
                };
                vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                    m_ShadePipeline->GetLayout(), 0, 3, sets, 0, nullptr);
                PushFixedRange<k_RestirGiPCSize>(cmd, m_ShadePipeline->GetLayout(), VK_SHADER_STAGE_COMPUTE_BIT, pc);

                const u32 groupX = (static_cast<u32>(pc.dispatchW) + 7) / 8;
                const u32 groupY = (static_cast<u32>(pc.dispatchH) + 7) / 8;
                vkCmdDispatch(cmd, groupX, groupY, 1);
            });

        return out;
    }

    void RtRestirGiSubsystem::WriteReservoirVizView(ViewResources& vr, FrameTargets& targets)
    {
        LH_PROFILE_FUNCTION();
        if (vr.giReservoirVizDescSet == VK_NULL_HANDLE) return;
        if (!targets.GetSceneDepth() || !vr.restirGiSpatial.buffer) return;

        VkDescriptorImageInfo depthInfo{};
        depthInfo.sampler     = m_Sampler;
        depthInfo.imageView   = std::static_pointer_cast<VKTexture>(targets.GetSceneDepth())->GetImageView();
        depthInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

        VkDescriptorBufferInfo resInfo{
            vr.restirGiSpatial.buffer, vr.restirGiSpatial.offset, vr.restirGiSpatial.size };

        VkWriteDescriptorSet w[2]{};
        w[0] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
        w[0].dstSet = vr.giReservoirVizDescSet; w[0].dstBinding = 0;
        w[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; w[0].descriptorCount = 1; w[0].pImageInfo = &depthInfo;
        w[1] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
        w[1].dstSet = vr.giReservoirVizDescSet; w[1].dstBinding = 1;
        w[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; w[1].descriptorCount = 1; w[1].pBufferInfo = &resInfo;
        vkUpdateDescriptorSets(VulkanContext::Get().GetDevice(), 2, w, 0, nullptr);
    }

    RG::ResourceHandle RtRestirGiSubsystem::AddReservoirVizPass(RG::RenderGraph& rg,
                                                               RG::ResourceHandle ldrInput,
                                                               RG::ResourceHandle sceneDepth)
    {
        LH_PROFILE_FUNCTION();
        if (!m_ReservoirVizPipeline) return ldrInput;
        ViewResources* preflightVr = m_Pipeline ? m_Pipeline->GetCurrentViewResources() : nullptr;
        if (!preflightVr || preflightVr->giReservoirVizDescSet == VK_NULL_HANDLE
            || !preflightVr->restirGiSpatial.buffer) return ldrInput;

        // Settings captured by value -> stable at record time. mCap approximates the max merged M
        // (temporal cap x the spatial neighbour fan-in + the pixel's own sample).
        const RestirGiSettings& s = m_Pipeline->GetSystem().GetRestirGiSettings();

        struct VizData { RG::ResourceHandle output; RG::ResourceHandle depth; };
        RG::ResourceHandle outHandle{};
        rg.AddPass<VizData>("GiReservoirVizPass",
            [&, ldrInput, sceneDepth](VizData& d, RG::RenderPassBuilder& builder) {
                VkClearValue clearVal{ { { 0.f, 0.f, 0.f, 1.f } } };
                d.output = builder.Write(ldrInput, VK_ATTACHMENT_LOAD_OP_LOAD, VK_ATTACHMENT_STORE_OP_STORE, clearVal);
                if (sceneDepth.IsValid()) d.depth = builder.Read(sceneDepth);
                outHandle = d.output;
            },
            [this, s](VizData&, RG::RenderPassContext& ctx) {
                ViewResources* vr = m_Pipeline->GetCurrentViewResources();
                if (!vr || vr->giReservoirVizDescSet == VK_NULL_HANDLE) return;
                VkCommandBuffer cmd = ctx.commandBuffer;

                m_ReservoirVizPipeline->Bind(cmd);
                VkDescriptorSet sets[1] = { vr->giReservoirVizDescSet };
                vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                    m_ReservoirVizPipeline->GetLayout(), 0, 1, sets, 0, nullptr);

                struct VizPC { float vx, vy, resW, resH, mCap, ageCap; } pc{};
                pc.vx     = static_cast<float>(vr->outputWidth);
                pc.vy     = static_cast<float>(vr->outputHeight);
                auto giTex = std::static_pointer_cast<VKTexture>(vr->restirGiDI);
                pc.resW   = giTex ? static_cast<float>(giTex->GetWidth())  : static_cast<float>(vr->width);
                pc.resH   = giTex ? static_cast<float>(giTex->GetHeight()) : static_cast<float>(vr->height);
                pc.mCap   = static_cast<float>(s.temporalMCap * (s.spatialNeighbours + 1u) + 1u);
                pc.ageCap = static_cast<float>(s.maxReservoirAge);
                vkCmdPushConstants(cmd, m_ReservoirVizPipeline->GetLayout(),
                    VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(VizPC), &pc);

                VkViewport vp{}; vp.width = (float)vr->outputWidth; vp.height = (float)vr->outputHeight; vp.maxDepth = 1.0f;
                vkCmdSetViewport(cmd, 0, 1, &vp);
                VkRect2D sc{}; sc.extent = { vr->outputWidth, vr->outputHeight };
                vkCmdSetScissor(cmd, 0, 1, &sc);
                vkCmdDraw(cmd, 3, 1, 0, 0);
            });
        return outHandle;
    }

    void RtRestirGiSubsystem::WriteUpscaleView(ViewResources& vr, FrameTargets& targets)
    {
        LH_PROFILE_FUNCTION();
        if (vr.giUpscaleDescSet == VK_NULL_HANDLE) return;
        if (!vr.svgfGiHalf || !vr.svgfGiDenoised || !targets.GetSceneDepth() || !targets.GetSlimNormal()) return;

        VkDescriptorImageInfo halfInfo{ m_Sampler,
            std::static_pointer_cast<VKTexture>(vr.svgfGiHalf)->GetImageView(), VK_IMAGE_LAYOUT_GENERAL };
        VkDescriptorImageInfo depthInfo{ m_Sampler,
            std::static_pointer_cast<VKTexture>(targets.GetSceneDepth())->GetImageView(), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
        VkDescriptorImageInfo normalInfo{ m_Sampler,
            std::static_pointer_cast<VKTexture>(targets.GetSlimNormal())->GetImageView(), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
        VkDescriptorImageInfo outInfo{ VK_NULL_HANDLE,
            std::static_pointer_cast<VKTexture>(vr.svgfGiDenoised)->GetImageView(), VK_IMAGE_LAYOUT_GENERAL };

        VkWriteDescriptorSet w[4]{};
        for (u32 i = 0; i < 4; ++i)
        {
            w[i] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
            w[i].dstSet = vr.giUpscaleDescSet; w[i].dstBinding = i; w[i].descriptorCount = 1;
        }
        w[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; w[0].pImageInfo = &halfInfo;
        w[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; w[1].pImageInfo = &depthInfo;
        w[2].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; w[2].pImageInfo = &normalInfo;
        w[3].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;          w[3].pImageInfo = &outInfo;
        vkUpdateDescriptorSets(VulkanContext::Get().GetDevice(), 4, w, 0, nullptr);
    }

    RG::ResourceHandle RtRestirGiSubsystem::AddUpscalePass(RG::RenderGraph& rg, RG::ResourceHandle giHalf,
                                                           RG::ResourceHandle sceneDepth, RG::ResourceHandle slimNormal)
    {
        LH_PROFILE_FUNCTION();
        if (!m_UpscalePipeline || !giHalf.IsValid()) return giHalf;
        ViewResources* preflightVr = m_Pipeline ? m_Pipeline->GetCurrentViewResources() : nullptr;
        if (!preflightVr || preflightVr->giUpscaleDescSet == VK_NULL_HANDLE || !preflightVr->svgfGiDenoised)
            return giHalf;

        struct UpData { RG::ResourceHandle half, depth, normal, out; };
        RG::ResourceHandle outHandle{};
        rg.AddComputePass<UpData>(
            "GiUpscale",
            RG::QueueFamily::AsyncCompute,
            [&, this](UpData& data, RG::RenderPassBuilder& builder) {
                data.half = builder.ReadStorageImageGeneral(giHalf);  // svgfGiHalf stays GENERAL (atrous imageStore)
                if (sceneDepth.IsValid()) data.depth  = builder.ReadStorageImage(sceneDepth);
                if (slimNormal.IsValid()) data.normal = builder.ReadStorageImage(slimNormal);

                ViewResources* vr = m_Pipeline->GetCurrentViewResources();
                auto outTex = std::static_pointer_cast<VKTexture>(vr->svgfGiDenoised);
                RG::TextureDesc desc;
                desc.name   = "SvgfGiDenoised";
                desc.width  = outTex->GetWidth();
                desc.height = outTex->GetHeight();
                desc.format = RG::TextureFormat::RGBA16_Float;
                data.out = rg.ImportResource(desc, (void*)outTex->GetImage(), (void*)outTex->GetImageView(),
                                             RG::ResourceState::Undefined);
                data.out  = builder.WriteStorageImage(data.out);
                outHandle = data.out;
            },
            [this](UpData&, RG::RenderPassContext& ctx) {
                VkCommandBuffer cmd = ctx.commandBuffer;
                ViewResources*  vr  = m_Pipeline->GetCurrentViewResources();
                if (!vr || vr->giUpscaleDescSet == VK_NULL_HANDLE || !vr->svgfGiDenoised || !vr->svgfGiHalf) return;

                const u32 slot = static_cast<u32>(Renderer::GetFrameData()->GetRenderFrameIndex()) % MAX_FRAMES_IN_FLIGHT;
                m_UpscalePipeline->Bind(cmd);
                VkDescriptorSet sets[2] = { vr->globalDescriptorSet[slot], vr->giUpscaleDescSet };
                vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                    m_UpscalePipeline->GetLayout(), 0, 2, sets, 0, nullptr);

                auto full = std::static_pointer_cast<VKTexture>(vr->svgfGiDenoised);
                auto half = std::static_pointer_cast<VKTexture>(vr->svgfGiHalf);
                const RestirGiSettings& s = m_Pipeline->GetSystem().GetRestirGiSettings();
                GiUpscalePC pc{};
                pc.fullW = (i32)full->GetWidth();  pc.fullH = (i32)full->GetHeight();
                pc.halfW = (i32)half->GetWidth();  pc.halfH = (i32)half->GetHeight();
                pc.phiDepth  = s.spatialDepthThreshold;
                pc.phiNormal = 32.0f;
                vkCmdPushConstants(cmd, m_UpscalePipeline->GetLayout(),
                    VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(GiUpscalePC), &pc);

                const u32 gx = (full->GetWidth()  + 7) / 8;
                const u32 gy = (full->GetHeight() + 7) / 8;
                vkCmdDispatch(cmd, gx, gy, 1);
            });
        return outHandle;
    }
}
