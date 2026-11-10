#include "luthpch.h"
#include "luth/renderer/subsystems/LightingSubsystem.h"
#include "luth/renderer/settings/HarnessRenderSettings.h"
#include "luth/renderer/RenderPipeline.h"
#include "luth/renderer/Renderer.h"
#include "luth/scene/systems/RenderingSystem.h"
#include "luth/scene/systems/LightingSystem.h"
#include "luth/scene/systems/SystemRegistry.h"
#include "luth/renderer/material/MaterialSystem.h"
#include "luth/renderer/material/Material.h"
#include "luth/renderer/material/MaterialLayoutGuard.h"
#include "luth/resources/FileSystem.h"
#include "luth/renderer/resources/BoneMatrixBuffer.h"
#include "luth/renderer/resources/Model.h"
#include "luth/renderer/lighting/IBLPrecompute.h"
#include "luth/renderer/shader/ShaderLibrary.h"
#include "luth/renderer/draw/DrawCommand.h"
#include "luth/renderer/backend/vulkan/VulkanContext.h"
#include "luth/renderer/backend/vulkan/VulkanTexture.h"
#include "luth/renderer/backend/vulkan/UploadContext.h"
#include "luth/renderer/backend/vulkan/VulkanBuffer.h"
#include "luth/renderer/backend/vulkan/VulkanAllocator.h"
#include <vma/vk_mem_alloc.h>
#include "luth/core/FrameData.h"
#include "luth/core/RenderSnapshot.h"
#include "luth/jobs/JobSystem.h"
#include "luth/memory/GPUTaggedPageAllocator.h"

namespace Luth
{
    namespace
    {
#include "luth/renderer/lighting/LtcTable.inl"
    }

    void LightingSubsystem::Init(RenderPipeline& pipeline, const fs::path& hdrPath)
    {
        LH_PROFILE_FUNCTION();
        m_Pipeline = &pipeline;
        VkDevice device = VulkanContext::Get().GetDevice();

        // Area-light LTC table (common/ltc.slang): fitted offline, immutable, bound on Set 0 b9 for every view.
        {
            TextureSettings ts;
            ts.GenerateMipmaps = false;
            ts.WrapMode  = TextureWrapMode::ClampToEdge;
            ts.MinFilter = TextureFilterMode::Linear;
            ts.MagFilter = TextureFilterMode::Linear;
            m_LtcTable = Texture::Create(k_LtcSize, k_LtcSize, TextureFormat::RGBA32F, k_LtcTable,
                                         sizeof(k_LtcTable), 1, ts);
            m_LtcTable->SetDebugName("LtcTable");
            // Bound directly (not bindless): the boot-time upload must land before the first frame samples it.
            if (const u64 f = std::static_pointer_cast<VKTexture>(m_LtcTable)->GetUploadFence())
                UploadContext::Get().WaitForUpload(f);
        }

        // invariant: every consumer reads the light buffer through lights.slang; check its records at boot.
        {
            using G = MaterialLayoutGuard::CppField;
            const fs::path lightsSlang = FileSystem::EngineAssetsPath("shaders/common/lights.slang");
            static constexpr G kLocal[] = {
                { "position", offsetof(LocalLightData, position) }, { "range", offsetof(LocalLightData, range) },
                { "intensity", offsetof(LocalLightData, intensity) }, { "flags", offsetof(LocalLightData, flags) },
                { "direction", offsetof(LocalLightData, direction) }, { "cosOuter", offsetof(LocalLightData, cosOuter) },
                { "cosInner", offsetof(LocalLightData, cosInner) }, { "radius", offsetof(LocalLightData, radius) },
                { "stableId", offsetof(LocalLightData, stableId) },
                { "volumetricScale", offsetof(LocalLightData, volumetricScale) },
            };
            static constexpr G kTri[] = {
                { "v0", offsetof(TriLightData, v0) }, { "area", offsetof(TriLightData, area) },
                { "e1", offsetof(TriLightData, e1) }, { "e2", offsetof(TriLightData, e2) },
                { "avgLe", offsetof(TriLightData, avgLe) },
            };
            static constexpr G kHeader[] = {
                { "dirLight", offsetof(LightBufferHeader, dirLight) }, { "localCount", offsetof(LightBufferHeader, localCount) },
                { "triCount", offsetof(LightBufferHeader, triCount) }, { "totalPower", offsetof(LightBufferHeader, totalPower) },
                { "aliasCount", offsetof(LightBufferHeader, aliasCount) }, { "triAddress", offsetof(LightBufferHeader, triAddress) },
                { "aliasAddress", offsetof(LightBufferHeader, aliasAddress) },
                { "preExposure", offsetof(LightBufferHeader, preExposure) },
            };
            MaterialLayoutGuard::Validate(lightsSlang, "LocalLightData", kLocal, sizeof(LocalLightData));
            MaterialLayoutGuard::Validate(lightsSlang, "TriLightData", kTri, sizeof(TriLightData));
            MaterialLayoutGuard::Validate(lightsSlang, "LightBufferHeader", kHeader, sizeof(LightBufferHeader));
        }

        auto loadSpv = [](const char* relPath) -> std::vector<u32> {
            auto sh = ShaderLibrary::LoadEngine(relPath);
            return sh ? sh->GetSpirV() : std::vector<u32>{};
        };
        m_ShadowFragSpv = loadSpv("shaders/shadowDepth.slang");   // the depth-only pipelines' null fragment
        if (m_ShadowFragSpv.empty())
        {
            LH_LOG(Renderer, error, "LightingSubsystem: shadowDepth.slang SPIR-V empty after asset load!");
            return;
        }

        CreateLightSetResources(device);
        LoadIBL(hdrPath);

        // Forward+ cluster build pipeline. Layout has 2 SSBO bindings (AABB write, Grid write).
        // UAB matches GTAO main's pattern: per-render-stage descriptor rewrites need it to
        // dodge validation 03047 when the previous frame's cmd buffer is still pending.
        {
            VkDescriptorSetLayoutBinding bindings[2] = {};
            bindings[0].binding         = 0;
            bindings[0].descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            bindings[0].descriptorCount = 1;
            bindings[0].stageFlags      = VK_SHADER_STAGE_COMPUTE_BIT;
            bindings[1].binding         = 1;
            bindings[1].descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            bindings[1].descriptorCount = 1;
            bindings[1].stageFlags      = VK_SHADER_STAGE_COMPUTE_BIT;

            VkDescriptorBindingFlags bindingFlags[2] = {
                VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT,
                VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT,
            };
            VkDescriptorSetLayoutBindingFlagsCreateInfo bindingFlagsCI{
                VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO };
            bindingFlagsCI.bindingCount  = 2;
            bindingFlagsCI.pBindingFlags = bindingFlags;

            VkDescriptorSetLayoutCreateInfo layoutCI{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
            layoutCI.pNext        = &bindingFlagsCI;
            layoutCI.flags        = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT;
            layoutCI.bindingCount = 2;
            layoutCI.pBindings    = bindings;
            vkCreateDescriptorSetLayout(device, &layoutCI, nullptr, &m_ClusterBuildSetLayout);

            // Push constant: invProjection + viewportSize + _pad + nearZ + farZ + uvec2 tiles = 96 B.
            VkPushConstantRange pcRange{ VK_SHADER_STAGE_COMPUTE_BIT, 0, 96 };

            m_ClusterBuildSpv = loadSpv("shaders/cluster_build.slang");
            if (m_ClusterBuildSpv.empty())
            {
                LH_LOG(Renderer, error, "LightingSubsystem: failed to load cluster_build.slang!");
                return;
            }
            m_ClusterBuildPipeline = std::make_unique<VKComputePipeline>(
                m_ClusterBuildSpv,
                std::vector<VkDescriptorSetLayout>{ m_ClusterBuildSetLayout },
                std::vector<VkPushConstantRange>{ pcRange });
        }

        // Forward+ light-to-cluster assignment pipeline. 5 SSBO bindings; UAB for the per-frame
        // descriptor rewrites that happen inside RecordView.
        {
            VkDescriptorSetLayoutBinding bindings[5] = {};
            for (u32 i = 0; i < 5; ++i)
            {
                bindings[i].binding         = i;
                bindings[i].descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                bindings[i].descriptorCount = 1;
                bindings[i].stageFlags      = VK_SHADER_STAGE_COMPUTE_BIT;
            }

            VkDescriptorBindingFlags bindingFlags[5] = {
                VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT,
                VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT,
                VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT,
                VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT,
                VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT,
            };
            VkDescriptorSetLayoutBindingFlagsCreateInfo bindingFlagsCI{
                VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO };
            bindingFlagsCI.bindingCount  = 5;
            bindingFlagsCI.pBindingFlags = bindingFlags;

            VkDescriptorSetLayoutCreateInfo layoutCI{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
            layoutCI.pNext        = &bindingFlagsCI;
            layoutCI.flags        = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT;
            layoutCI.bindingCount = 5;
            layoutCI.pBindings    = bindings;
            vkCreateDescriptorSetLayout(device, &layoutCI, nullptr, &m_LightAssignSetLayout);

            // Push constant: mat4 view + u32 localLightCount + u32 _pad + u32 maxLightsPerCluster + u32 _pad = 80 B.
            VkPushConstantRange pcRange{ VK_SHADER_STAGE_COMPUTE_BIT, 0, 80 };

            m_LightAssignSpv = loadSpv("shaders/light_assign.slang");
            if (m_LightAssignSpv.empty())
            {
                LH_LOG(Renderer, error, "LightingSubsystem: failed to load light_assign.slang!");
                return;
            }
            m_LightAssignPipeline = std::make_unique<VKComputePipeline>(
                m_LightAssignSpv,
                std::vector<VkDescriptorSetLayout>{ m_LightAssignSetLayout },
                std::vector<VkPushConstantRange>{ pcRange });
        }

        // Cluster debug viz pipeline. Two descriptor sets: set 0 = depth sampler (per-view stable),
        // set 1 = m_LightSetLayout (per-view x per-frame, the existing lightDescSet; only b1 read).
        {
            VkSamplerCreateInfo sampCI{ VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
            sampCI.magFilter    = VK_FILTER_NEAREST;
            sampCI.minFilter    = VK_FILTER_NEAREST;
            sampCI.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            sampCI.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            sampCI.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            sampCI.mipmapMode   = VK_SAMPLER_MIPMAP_MODE_NEAREST;
            vkCreateSampler(device, &sampCI, nullptr, &m_ClusterVizDepthSampler);

            VkDescriptorSetLayoutBinding sbinding{};
            sbinding.binding         = 0;
            sbinding.descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            sbinding.descriptorCount = 1;
            sbinding.stageFlags      = VK_SHADER_STAGE_FRAGMENT_BIT;

            VkDescriptorSetLayoutCreateInfo slayoutCI{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
            slayoutCI.bindingCount = 1;
            slayoutCI.pBindings    = &sbinding;
            vkCreateDescriptorSetLayout(device, &slayoutCI, nullptr, &m_ClusterVizDescSetLayout);

            m_FullscreenVertSpv = loadSpv("shaders/fullscreen.slang");
            m_ClusterVizFragSpv = loadSpv("shaders/cluster_viz.slang");
            if (!m_FullscreenVertSpv.empty() && !m_ClusterVizFragSpv.empty())
            {
                std::vector<VkDescriptorSetLayout> layouts = { m_ClusterVizDescSetLayout, m_LightSetLayout };
                VkPushConstantRange pcRange{ VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16 };  // vec2 viewport + nearZ + farZ
                PipelineConfig cfg;
                cfg.colorFormats       = { VK_FORMAT_R8G8B8A8_UNORM };
                cfg.depthFormat        = VK_FORMAT_UNDEFINED;
                cfg.depthTest          = false;
                cfg.depthWrite         = false;
                cfg.blendEnabled       = true;
                cfg.cullMode           = VK_CULL_MODE_NONE;
                cfg.pushConstantRanges = { pcRange };
                m_ClusterVizPipeline = std::make_unique<VKPipeline>(
                    cfg, m_FullscreenVertSpv, m_ClusterVizFragSpv, layouts);
            }
        }
    }

    void LightingSubsystem::BuildPipelines(const std::vector<VkDescriptorSetLayout>& geoLayouts)
    {
        LH_PROFILE_FUNCTION();
        BuildSkyboxPipeline(geoLayouts);
    }

    void LightingSubsystem::Shutdown()
    {
        LH_PROFILE_FUNCTION();
        VkDevice device = VulkanContext::Get().GetDevice();

        m_SkyboxPipeline.reset();
        m_SkyboxVB.reset();

        m_IrradianceMap.reset();
        m_PrefilteredMap.reset();
        m_EnvironmentMap.reset();
        m_BRDFLut.reset();
        m_GlassEnergyLut.reset();
        m_LtcTable.reset();
        ReleaseEnvTable();
        ReleaseLightTables();
        if (m_IBLSampler) { vkDestroySampler(device, m_IBLSampler, nullptr); m_IBLSampler = VK_NULL_HANDLE; }

        if (m_SunShadowMaskSampler) { vkDestroySampler(device, m_SunShadowMaskSampler, nullptr); m_SunShadowMaskSampler = VK_NULL_HANDLE; }

        if (m_LightSetLayout) { vkDestroyDescriptorSetLayout(device, m_LightSetLayout, nullptr); m_LightSetLayout = VK_NULL_HANDLE; }

        m_ClusterBuildPipeline.reset();
        if (m_ClusterBuildSetLayout)
        {
            vkDestroyDescriptorSetLayout(device, m_ClusterBuildSetLayout, nullptr);
            m_ClusterBuildSetLayout = VK_NULL_HANDLE;
        }

        m_LightAssignPipeline.reset();
        if (m_LightAssignSetLayout)
        {
            vkDestroyDescriptorSetLayout(device, m_LightAssignSetLayout, nullptr);
            m_LightAssignSetLayout = VK_NULL_HANDLE;
        }

        m_ClusterVizPipeline.reset();
        if (m_ClusterVizDescSetLayout)
        {
            vkDestroyDescriptorSetLayout(device, m_ClusterVizDescSetLayout, nullptr);
            m_ClusterVizDescSetLayout = VK_NULL_HANDLE;
        }
        if (m_ClusterVizDepthSampler)
        {
            vkDestroySampler(device, m_ClusterVizDepthSampler, nullptr);
            m_ClusterVizDepthSampler = VK_NULL_HANDLE;
        }
    }

    void LightingSubsystem::ReloadSkybox(const fs::path& hdrPath, const std::vector<VkDescriptorSetLayout>& geoLayouts,
                                         f32 sunThreshold)
    {
        LH_PROFILE_FUNCTION();
        VkDevice device = VulkanContext::Get().GetDevice();
        vkDeviceWaitIdle(device);

        if (m_IBLSampler) { vkDestroySampler(device, m_IBLSampler, nullptr); m_IBLSampler = VK_NULL_HANDLE; }
        LoadIBL(hdrPath, sunThreshold);

        // Skybox pipeline depends on prefiltered mip count; rebuild.
        m_SkyboxPipeline.reset();
        BuildSkyboxPipeline(geoLayouts);

        LH_LOG(Renderer, info, "Skybox reloaded from '{}'", hdrPath.string());
    }

    bool LightingSubsystem::OnShaderReloaded(const std::string& name, const std::vector<u32>& spv,
                                             const std::vector<VkDescriptorSetLayout>& geoLayouts)
    {
        LH_PROFILE_FUNCTION();
        auto deferGfx = [](std::unique_ptr<VKPipeline>& p) {
            if (auto* raw = p.release(); raw)
                VulkanContext::Get().PushDeletion([raw]() { delete raw; });
        };
        auto deferComp = [](std::unique_ptr<VKComputePipeline>& p) {
            if (auto* raw = p.release(); raw)
                VulkanContext::Get().PushDeletion([raw]() { delete raw; });
        };

        if (name == "cluster_build.slang" && m_ClusterBuildSetLayout)
        {
            m_ClusterBuildSpv = spv;
            deferComp(m_ClusterBuildPipeline);
            VkPushConstantRange pc{ VK_SHADER_STAGE_COMPUTE_BIT, 0, 96 };
            m_ClusterBuildPipeline = std::make_unique<VKComputePipeline>(m_ClusterBuildSpv,
                std::vector<VkDescriptorSetLayout>{ m_ClusterBuildSetLayout },
                std::vector<VkPushConstantRange>{ pc });
            return true;
        }
        if (name == "light_assign.slang" && m_LightAssignSetLayout)
        {
            m_LightAssignSpv = spv;
            deferComp(m_LightAssignPipeline);
            VkPushConstantRange pc{ VK_SHADER_STAGE_COMPUTE_BIT, 0, 80 };
            m_LightAssignPipeline = std::make_unique<VKComputePipeline>(m_LightAssignSpv,
                std::vector<VkDescriptorSetLayout>{ m_LightAssignSetLayout },
                std::vector<VkPushConstantRange>{ pc });
            return true;
        }
        if ((name == "cluster_viz.slang" || name == "fullscreen.slang") && m_ClusterVizDescSetLayout)
        {
            if (name == "cluster_viz.slang") m_ClusterVizFragSpv = spv;
            else                            m_FullscreenVertSpv = spv;
            deferGfx(m_ClusterVizPipeline);
            if (!m_FullscreenVertSpv.empty() && !m_ClusterVizFragSpv.empty())
            {
                std::vector<VkDescriptorSetLayout> layouts = { m_ClusterVizDescSetLayout, m_LightSetLayout };
                VkPushConstantRange pcRange{ VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16 };
                PipelineConfig cfg;
                cfg.colorFormats = { VK_FORMAT_R8G8B8A8_UNORM };
                cfg.depthFormat  = VK_FORMAT_UNDEFINED;
                cfg.depthTest    = false; cfg.depthWrite = false;
                cfg.blendEnabled = true;
                cfg.cullMode     = VK_CULL_MODE_NONE;
                cfg.pushConstantRanges = { pcRange };
                m_ClusterVizPipeline = std::make_unique<VKPipeline>(
                    cfg, m_FullscreenVertSpv, m_ClusterVizFragSpv, layouts);
            }
            return true;
        }

        if (name == "skybox_vert.slang")      m_SkyboxVertSpv = spv;
        else if (name == "skybox.slang")      m_SkyboxFragSpv = spv;
        else return false;

        deferGfx(m_SkyboxPipeline);
        BuildSkyboxPipeline(geoLayouts);
        return true;
    }

    VkDescriptorSet LightingSubsystem::GetLightDescSet(u32 slot) const
    {
        // Set 3 lives on the active ViewResources. Replay paths with a null view return VK_NULL_HANDLE.
        auto* vr = m_Pipeline ? m_Pipeline->GetCurrentViewResources() : nullptr;
        if (!vr) return VK_NULL_HANDLE;
        return vr->lightDescSet[slot];
    }

    void LightingSubsystem::WriteLightSetView(ViewResources& vr)
    {
        LH_PROFILE_FUNCTION();
        if (vr.lightDescSet[0] == VK_NULL_HANDLE) return;

        // Binding 4 (RT sun shadow mask): per-view. The mask image view comes from vr.sunShadowMask (allocated in
        // RecreateViewTextures); the forward pass reads it only while the sun casts shadows (rtShadowParams.x).
        // Layout is SHADER_READ_ONLY_OPTIMAL; the RG transitions it from the RT pass's GENERAL via the Read.
        VkDescriptorImageInfo maskImgInfo{};
        if (vr.sunShadowMask)
        {
            auto vkMask = std::static_pointer_cast<VKTexture>(vr.sunShadowMask);
            maskImgInfo.sampler     = m_SunShadowMaskSampler;
            maskImgInfo.imageView   = vkMask->GetImageView();
            maskImgInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        }

        // Binding 5 (ReSTIR DI): per-view demodulated diffuse irradiance, post-denoise. Bound to
        // vr.svgfDenoised (the denoiser output), not vr.restirDI: the denoiser owns this slot whenever
        // ReSTIR is on (it passes the raw DI through when denoising is toggled off), so the bind is
        // static and the A/B is denoise-vs-raw with no descriptor swap. Reused mask sampler (linear
        // clamp-to-edge). pbr.frag reads it only when restirParams.x > 0.5; the denoise pass leaves the
        // image in GENERAL, the GeometryPass Read transitions it to SHADER_READ_ONLY_OPTIMAL.
        VkDescriptorImageInfo diImgInfo{};
        if (vr.svgfDenoised)
        {
            auto vkDI = std::static_pointer_cast<VKTexture>(vr.svgfDenoised);
            diImgInfo.sampler     = m_SunShadowMaskSampler;
            diImgInfo.imageView   = vkDI->GetImageView();
            diImgInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        }

        // Binding 6 (ReSTIR GI): post-denoise GI irradiance. Bound to vr.svgfGiDenoised (the GI
        // denoiser owns this slot, mirroring b5/DI): the bind is static and the A/B is denoise-vs-raw
        // with no descriptor swap (the denoiser passes the raw GI through when disabled). Same reused
        // mask sampler. pbr.frag adds it only when restirParams.y > 0.5; the GeometryPass Read
        // transitions it from the denoiser's GENERAL to SHADER_READ_ONLY_OPTIMAL.
        VkDescriptorImageInfo giImgInfo{};
        if (vr.svgfGiDenoised)
        {
            auto vkGI = std::static_pointer_cast<VKTexture>(vr.svgfGiDenoised);
            giImgInfo.sampler     = m_SunShadowMaskSampler;
            giImgInfo.imageView   = vkGI->GetImageView();
            giImgInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        }

        // Binding 7 (RT reflections): post-denoise specular radiance. Bound to vr.svgfSpecDenoised
        // (the specular denoiser owns the slot, mirroring b5/b6). pbr.frag composites it into the split-sum
        // specular IBL when reflParams.x > 0.5; the GeometryPass Read transitions it to SHADER_READ_ONLY.
        VkDescriptorImageInfo reflImgInfo{};
        if (vr.svgfSpecDenoised)
        {
            auto vkRefl = std::static_pointer_cast<VKTexture>(vr.svgfSpecDenoised);
            reflImgInfo.sampler     = m_SunShadowMaskSampler;
            reflImgInfo.imageView   = vkRefl->GetImageView();
            reflImgInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        }

        // Binding 8: post-denoise ReSTIR-DI specular. Bound to vr.svgfDiSpecDenoised; pbr.frag
        // adds it under restirParams.z. GeometryPass's Read transitions it to SHADER_READ_ONLY.
        VkDescriptorImageInfo diSpecImgInfo{};
        if (vr.svgfDiSpecDenoised)
        {
            auto vkDiSpec = std::static_pointer_cast<VKTexture>(vr.svgfDiSpecDenoised);
            diSpecImgInfo.sampler     = m_SunShadowMaskSampler;
            diSpecImgInfo.imageView   = vkDiSpec->GetImageView();
            diSpecImgInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        }

        VkDevice device = VulkanContext::Get().GetDevice();
        VkWriteDescriptorSet writes[MAX_FRAMES_IN_FLIGHT * 5] = {};
        u32 writeCount = 0;
        for (u32 s = 0; s < MAX_FRAMES_IN_FLIGHT; ++s)
        {
            if (maskImgInfo.imageView != VK_NULL_HANDLE)
            {
                writes[writeCount] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
                writes[writeCount].dstSet          = vr.lightDescSet[s];
                writes[writeCount].dstBinding      = 4;
                writes[writeCount].descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                writes[writeCount].descriptorCount = 1;
                writes[writeCount].pImageInfo      = &maskImgInfo;
                ++writeCount;
            }

            if (diImgInfo.imageView != VK_NULL_HANDLE)
            {
                writes[writeCount] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
                writes[writeCount].dstSet          = vr.lightDescSet[s];
                writes[writeCount].dstBinding      = 5;
                writes[writeCount].descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                writes[writeCount].descriptorCount = 1;
                writes[writeCount].pImageInfo      = &diImgInfo;
                ++writeCount;
            }

            if (giImgInfo.imageView != VK_NULL_HANDLE)
            {
                writes[writeCount] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
                writes[writeCount].dstSet          = vr.lightDescSet[s];
                writes[writeCount].dstBinding      = 6;
                writes[writeCount].descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                writes[writeCount].descriptorCount = 1;
                writes[writeCount].pImageInfo      = &giImgInfo;
                ++writeCount;
            }

            if (reflImgInfo.imageView != VK_NULL_HANDLE)
            {
                writes[writeCount] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
                writes[writeCount].dstSet          = vr.lightDescSet[s];
                writes[writeCount].dstBinding      = 7;
                writes[writeCount].descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                writes[writeCount].descriptorCount = 1;
                writes[writeCount].pImageInfo      = &reflImgInfo;
                ++writeCount;
            }

            if (diSpecImgInfo.imageView != VK_NULL_HANDLE)
            {
                writes[writeCount] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
                writes[writeCount].dstSet          = vr.lightDescSet[s];
                writes[writeCount].dstBinding      = 8;
                writes[writeCount].descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                writes[writeCount].descriptorCount = 1;
                writes[writeCount].pImageInfo      = &diSpecImgInfo;
                ++writeCount;
            }
        }
        vkUpdateDescriptorSets(device, writeCount, writes, 0, nullptr);
    }

    void LightingSubsystem::ReleaseLightTables()
    {
        if (m_LightTablesTag != 0)
        {
            Memory::GPUTaggedPageAllocator::Get().FreeTagAndDestroy(m_LightTablesTag);
            m_LightTableTags.Release(m_LightTablesTag);
        }
        m_LightTables = {};
        m_LightTablesTag = 0;
        m_LightTablesAddress = 0;
        m_LightTablesEpoch = ~0u;
    }

    void LightingSubsystem::UploadLightTables(const GatheredLights& lights, u32 frame)
    {
        const u64 triBytes = lights.tris.size()  * sizeof(TriLightData);
        const u64 bytes    = triBytes + lights.alias.size() * sizeof(LightAliasEntry);
        const bool held    = m_LightTablesEpoch == lights.tableEpoch;
        if (held && (m_LightTablesTag != 0 || m_LightTablesFrame == frame)) return;   // persistent, or another view's

        LH_PROFILE_FUNCTION();
        ReleaseLightTables();
        m_LightTablesEpoch = lights.tableEpoch;
        m_LightTablesFrame = frame;
        if (bytes == 0) return;

        auto& heap = Memory::GPUTaggedPageAllocator::Get();
        if (held)
        {
            m_LightTablesTag = m_LightTableTags.Mint();
            m_LightTables = heap.AllocateLargeTagged(m_LightTablesTag, bytes, 16);
        }
        else
            m_LightTables = heap.Allocate(JobSystem::GetCurrentJobContext()->GpuCache, bytes, 16);
        if (!m_LightTables.buffer) return;
        auto* dst = static_cast<u8*>(m_LightTables.mappedPtr);
        std::memcpy(dst, lights.tris.data(), triBytes);
        std::memcpy(dst + triBytes, lights.alias.data(), bytes - triBytes);
        heap.FlushRegion(m_LightTables);
        VkBufferDeviceAddressInfo ai{ VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO };
        ai.buffer = m_LightTables.buffer;
        m_LightTablesAddress = vkGetBufferDeviceAddress(VulkanContext::Get().GetDevice(), &ai) + m_LightTables.offset;
    }

    // Allocates LightSSBO from the tagged heap and copies the header + local lights; the header points at the
    // triangle and alias tables (UploadLightTables).
    // Returns the region; the BuildGraph caller threads it through WriteSet3PerView, and
    // m_LastLightSSBORegion is cached for AddLightAssignPass's b0 binding.
    Memory::GPUSubRegion LightingSubsystem::UploadLightSSBO(const GatheredLights& lights)
    {
        LH_PROFILE_FUNCTION();
        Memory::GPUSubRegion region{};
        auto* jobCtx = JobSystem::GetCurrentJobContext();
        if (!jobCtx) return region;
        const u32 frameAbs = static_cast<u32>(Renderer::GetFrameData()->GetRenderFrameIndex());
        jobCtx->GpuCache.CurrentTag = frameAbs;

        auto& heap = Memory::GPUTaggedPageAllocator::Get();
        const u64 localBytes = lights.locals.size() * sizeof(LocalLightData);
        const u64 triBytes   = lights.tris.size()   * sizeof(TriLightData);
        const u64 ssboSize   = sizeof(LightBufferHeader) + localBytes;
        UploadLightTables(lights, frameAbs);
        const bool tables = m_LightTablesAddress != 0;
        region = heap.Allocate(jobCtx->GpuCache, ssboSize, 16);
        if (!region.buffer) return {};

        // Header at 0, locals[] after it (lights.slang reads this layout).
        // Pre-exposure happens here, per view, on the copy: the gathered lights are shared by every view and
        // cached by the emissive gatherer, and every GPU reader (raster, ReSTIR, RT, PT, fog) reads this
        // buffer. Power and radiance scale together so the alias pdf (power / total) is unchanged.
        // invariant: build each record on the stack and store it whole. The region is write-combined: reading it
        // back (a *= on the mapped pointer) costs microseconds per record.
        const ViewResources* vr = m_Pipeline->GetCurrentViewResources();
        const f32 pre = (vr && vr->exposure.preExposure > 0.0f) ? vr->exposure.preExposure : 1.0f;

        LightBufferHeader header{};
        header.dirLight            = lights.dirLight;
        header.dirLight.intensity *= pre;
        header.localCount          = static_cast<u32>(lights.locals.size());
        header.triCount            = tables ? static_cast<u32>(lights.tris.size()) : 0u;
        header.totalPower          = lights.alias.empty() ? 0.0f : lights.totalPower * pre;
        header.aliasCount          = tables ? static_cast<u32>(lights.alias.size()) : 0u;
        header.triAddress          = m_LightTablesAddress;
        header.aliasAddress        = tables ? m_LightTablesAddress + triBytes : 0u;
        header.preExposure         = pre;
        std::memcpy(region.mappedPtr, &header, sizeof(header));
        auto* locals = reinterpret_cast<LocalLightData*>(static_cast<u8*>(region.mappedPtr) + sizeof(LightBufferHeader));
        for (size_t i = 0; i < lights.locals.size(); ++i)
        {
            LocalLightData l = lights.locals[i];
            l.intensity *= pre;
            locals[i] = l;
        }
        heap.FlushRegion(region);
        m_LastLightSSBORegion = region;
        return region;
    }

    void LightingSubsystem::WriteSet3PerView(const Memory::GPUSubRegion& lightSSBORegion,
                                             const Memory::GPUSubRegion& clusterGridRegion,
                                             const Memory::GPUSubRegion& lightIndexRegion)
    {
        LH_PROFILE_FUNCTION();
        const u32 frameAbs = static_cast<u32>(Renderer::GetFrameData()->GetRenderFrameIndex());
        const u32 slot     = frameAbs % MAX_FRAMES_IN_FLIGHT;

        ViewResources* vr = m_Pipeline->GetCurrentViewResources();
        if (!vr || vr->lightDescSet[slot] == VK_NULL_HANDLE) return;
        if (!lightSSBORegion.buffer || !clusterGridRegion.buffer || !lightIndexRegion.buffer) return;

        VkDescriptorBufferInfo lightBi{ lightSSBORegion.buffer,   lightSSBORegion.offset,   lightSSBORegion.size   };
        VkDescriptorBufferInfo gridBi { clusterGridRegion.buffer, clusterGridRegion.offset, clusterGridRegion.size };
        VkDescriptorBufferInfo indexBi{ lightIndexRegion.buffer,  lightIndexRegion.offset,  lightIndexRegion.size  };

        VkWriteDescriptorSet writes[3] = {};
        for (u32 i = 0; i < 3; ++i)
        {
            writes[i] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
            writes[i].dstSet          = vr->lightDescSet[slot];
            writes[i].dstBinding      = i;
            writes[i].descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            writes[i].descriptorCount = 1;
        }
        writes[0].pBufferInfo = &lightBi;
        writes[1].pBufferInfo = &gridBi;
        writes[2].pBufferInfo = &indexBi;
        vkUpdateDescriptorSets(VulkanContext::Get().GetDevice(), 3, writes, 0, nullptr);
    }

    // ---- Internal: Set 3 layout + the sun-mask sampler ----
    void LightingSubsystem::CreateLightSetResources(VkDevice device)
    {
        LH_PROFILE_FUNCTION();
        // Sun shadow mask sampler (Set 3 binding 4), also reused by b5-b8: linear clamp-to-edge, no compare.
        VkSamplerCreateInfo maskSamplerInfo{ VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
        maskSamplerInfo.magFilter    = VK_FILTER_LINEAR;
        maskSamplerInfo.minFilter    = VK_FILTER_LINEAR;
        maskSamplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        maskSamplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        maskSamplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        maskSamplerInfo.mipmapMode   = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        vkCreateSampler(device, &maskSamplerInfo, nullptr, &m_SunShadowMaskSampler);

        // Set 3 layout: b0 = LightSSBO (lights.slang buffer), b1 = ClusterGridSSBO, b2 = LightIndexSSBO, b4 = RT sun
        // shadow mask (R8), b5 = ReSTIR DI demodulated irradiance, b6 = ReSTIR GI demodulated indirect diffuse,
        // b7 = RT reflections, b8 = ReSTIR DI specular. b3 is unused (it held the retired cascade shadow array).
        const u32 numbers[8] = { 0, 1, 2, 4, 5, 6, 7, 8 };
        VkDescriptorSetLayoutBinding bindings[8] = {};
        for (u32 i = 0; i < 8; ++i)
        {
            bindings[i].binding         = numbers[i];
            bindings[i].descriptorCount = 1;
            bindings[i].descriptorType  = (i < 3) ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            bindings[i].stageFlags      = VK_SHADER_STAGE_FRAGMENT_BIT;
        }
        // COMPUTE on b0 so the ReSTIR DI passes + rt_sun_shadows can read the light buffer (lights.slang) when this
        // layout binds as their Set 1. The cluster grid + light index stay fragment-only.
        bindings[0].stageFlags |= VK_SHADER_STAGE_COMPUTE_BIT;
        bindings[3].stageFlags |= VK_SHADER_STAGE_RAYGEN_BIT_KHR;   // b4: raygen may also read for ReSTIR DI

        // b0/b1/b2 are SSBOs rebound per-frame and are bound by BOTH graphics passes (PBR fragment)
        // AND the AsyncCompute RT raygen (set=1 in the RT pipeline-layout). The cycled-slot protocol
        // alone is no longer sufficient: the second pending reference from the compute submission
        // means vkUpdateDescriptorSets sees the set as in-use even when writing the "next" slot.
        // UAB on the rewritten bindings satisfies VUID-vkUpdateDescriptorSets-None-03047 cleanly.
        // b4-b8 (samplers) stay flag-less; they're per-view stable, not rewritten per frame.
        VkDescriptorBindingFlags bindingFlags[8] = {
            VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT,  // b0 LightSSBO
            VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT,  // b1 ClusterGrid
            VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT,  // b2 LightIndex
            0, 0, 0, 0, 0,                                // b4-b8 samplers
        };
        VkDescriptorSetLayoutBindingFlagsCreateInfo bindingFlagsCI{
            VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO };
        bindingFlagsCI.bindingCount  = 8;
        bindingFlagsCI.pBindingFlags = bindingFlags;

        VkDescriptorSetLayoutCreateInfo lightLayoutInfo{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
        lightLayoutInfo.pNext        = &bindingFlagsCI;
        lightLayoutInfo.flags        = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT;
        lightLayoutInfo.bindingCount = 8;
        lightLayoutInfo.pBindings    = bindings;
        vkCreateDescriptorSetLayout(device, &lightLayoutInfo, nullptr, &m_LightSetLayout);

        // Descriptor sets themselves move to ViewResources (per-view x MAX_FRAMES_IN_FLIGHT slots).
        // AllocateViewResources allocates from vr.descPool and calls WriteLightSetView to populate b4-b8.
    }

    // ---- Internal: IBL precompute (irradiance + prefiltered + BRDF LUT + skybox VB/SPVs) ----
    void LightingSubsystem::LoadIBL(const fs::path& hdrPath, f32 sunThreshold)
    {
        LH_PROFILE_FUNCTION();
        IBLResult ibl = IBL::Precompute(hdrPath, sunThreshold);
        m_SkySun         = ibl.sun;
        ++m_SkyGeneration;
        m_IrradianceMap  = ibl.irradianceMap;
        m_PrefilteredMap = ibl.prefilteredMap;
        m_EnvironmentMap = ibl.environmentMap;
        m_BRDFLut        = ibl.brdfLut;
        m_GlassEnergyLut = ibl.glassEnergyLut;
        m_IBLSampler     = ibl.iblSampler;
        m_SkyboxVB       = ibl.skyboxVB;
        m_SkyboxVertSpv  = std::move(ibl.skyboxVertSpv);
        m_SkyboxFragSpv  = std::move(ibl.skyboxFragSpv);
        UploadEnvTable(ibl.envTable, ibl.envTableW, ibl.envTableH);
        // Per-view set rewrite is the orchestrator's job (RenderPipeline iterates m_ViewResources).
    }

    // Host-visible and read by address only; a re-bake defers the old table past every frame that can still read it.
    void LightingSubsystem::UploadEnvTable(const std::vector<EnvAliasEntry>& table, u32 w, u32 h)
    {
        ReleaseEnvTable();
        if (table.empty() || w == 0 || h == 0) return;
        VkBufferCreateInfo bi{ VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
        bi.size  = table.size() * sizeof(EnvAliasEntry);
        bi.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
        VulkanContext::Get().ApplyConcurrentSharing(bi);
        m_EnvTableAlloc = VulkanAllocator::AllocateBuffer(bi, VMA_MEMORY_USAGE_CPU_TO_GPU, m_EnvTableBuffer);
        if (!m_EnvTableBuffer) return;
        void* p = VulkanAllocator::Map(m_EnvTableAlloc);
        std::memcpy(p, table.data(), bi.size);
        VulkanAllocator::FlushSlice(m_EnvTableAlloc, 0, bi.size);
        VulkanAllocator::Unmap(m_EnvTableAlloc);
        VkBufferDeviceAddressInfo ai{ VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO };
        ai.buffer = m_EnvTableBuffer;
        m_EnvTableAddress = vkGetBufferDeviceAddress(VulkanContext::Get().GetDevice(), &ai);
        m_EnvTableW = w;
        m_EnvTableH = h;
    }

    void LightingSubsystem::ReleaseEnvTable()
    {
        if (m_EnvTableBuffer)
            VulkanContext::Get().PushDeletion([b = m_EnvTableBuffer, a = m_EnvTableAlloc]() { VulkanAllocator::FreeBuffer(b, a); });
        m_EnvTableBuffer = VK_NULL_HANDLE; m_EnvTableAlloc = nullptr;
        m_EnvTableAddress = 0; m_EnvTableW = m_EnvTableH = 0;
    }

    // ---- Internal: build the skybox pipeline ----
    void LightingSubsystem::BuildSkyboxPipeline(const std::vector<VkDescriptorSetLayout>& geoLayouts)
    {
        LH_PROFILE_FUNCTION();
        if (m_SkyboxVertSpv.empty() || m_SkyboxFragSpv.empty()) return;

        BufferLayout skyboxLayout = { { ShaderDataType::Float3, "a_Position" } };

        PipelineConfig skyboxConfig;
        skyboxConfig.colorFormats   = { VK_FORMAT_R16G16B16A16_SFLOAT };
        skyboxConfig.depthFormat    = VK_FORMAT_D32_SFLOAT;
        skyboxConfig.depthTest      = true;
        skyboxConfig.depthWrite     = false;
        skyboxConfig.depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL;
        skyboxConfig.blendEnabled   = false;
        // Y-flipped projection reverses winding; cull back = show inside faces.
        skyboxConfig.cullMode  = VK_CULL_MODE_BACK_BIT;
        skyboxConfig.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
        skyboxConfig.bindingDescriptions   = skyboxLayout.GetBindingDescriptions();
        skyboxConfig.attributeDescriptions = skyboxLayout.GetAttributeDescriptions();

        m_SkyboxPipeline = std::make_unique<VKPipeline>(skyboxConfig, m_SkyboxVertSpv, m_SkyboxFragSpv, geoLayouts);
    }

    // ---- Render-graph passes ----
    RG::ResourceHandle LightingSubsystem::AddSkyboxPass(
        RG::RenderGraph& rg, RG::ResourceHandle sceneColor, RG::ResourceHandle sceneDepth)
    {
        LH_PROFILE_FUNCTION();
        struct SkyboxPassData {
            RG::ResourceHandle colorTex;
            RG::ResourceHandle depthTex;
        };

        RG::ResourceHandle outputHandle;

        rg.AddPass<SkyboxPassData>("SkyboxPass",
            [&](SkyboxPassData& data, RG::RenderPassBuilder& builder)
            {
                data.colorTex = builder.Write(sceneColor,
                    VK_ATTACHMENT_LOAD_OP_LOAD, VK_ATTACHMENT_STORE_OP_STORE);
                data.depthTex = builder.WriteDepth(sceneDepth,
                    VK_ATTACHMENT_LOAD_OP_LOAD, VK_ATTACHMENT_STORE_OP_DONT_CARE);

                outputHandle = data.colorTex;
            },
            [this](SkyboxPassData& data, RG::RenderPassContext& ctx)
            {
                auto& sys = m_Pipeline->GetSystem();
                sys.GetFrameDebugger().BeginCapturePass(ctx.passIndex, "SkyboxPass", "SceneColor", false,
                    { "skybox", 0, VK_CULL_MODE_BACK_BIT, VK_POLYGON_MODE_FILL, false, true, false, false });

                if (!m_SkyboxPipeline || !m_SkyboxVB) { sys.GetFrameDebugger().EndCapturePass(); return; }

                VkCommandBuffer cmd = ctx.commandBuffer;
                m_SkyboxPipeline->Bind(cmd);

                const u32 slot = static_cast<u32>(Renderer::GetFrameData()->GetRenderFrameIndex()) % MAX_FRAMES_IN_FLIGHT;
                VkDescriptorSet bindlessSet = VulkanContext::Get().GetBindlessSet().GetSet();
                VkDescriptorSet sets[] = {
                    m_Pipeline->GetCurrentViewResources()->globalDescriptorSet[slot],
                    bindlessSet,
                    MaterialSystem::GetDescriptorSet(slot),
                    m_Pipeline->GetCurrentViewResources()->lightDescSet[slot],
                    BoneMatrixBuffer::GetDescriptorSet(slot)
                };
                vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                    m_SkyboxPipeline->GetLayout(), 0, 5, sets, 0, nullptr);

                RG::RenderGraph::ResourceNode* res = (RG::RenderGraph::ResourceNode*)ctx.GetResource(data.colorTex);
                VkViewport viewport{};
                viewport.width  = (float)res->desc.width;
                viewport.height = (float)res->desc.height;
                viewport.maxDepth = 1.0f;
                vkCmdSetViewport(cmd, 0, 1, &viewport);

                VkRect2D scissor{};
                scissor.extent = { res->desc.width, res->desc.height };
                vkCmdSetScissor(cmd, 0, 1, &scissor);

                VkBuffer vb = m_SkyboxVB->GetVulkanBuffer();
                VkDeviceSize offset = 0;
                vkCmdBindVertexBuffers(cmd, 0, 1, &vb, &offset);
                vkCmdDraw(cmd, 36, 1, 0, 0);

                ObjectPushConstants dummyPC{};
                sys.GetFrameDebugger().CaptureDrawCall("SkyboxPass", "SkyboxCube", "Skybox", 0, 0, dummyPC,
                    { "skybox", 0, VK_CULL_MODE_BACK_BIT, VK_POLYGON_MODE_FILL, false, true, false, false });
                sys.GetFrameDebugger().EndCapturePass();
            }
        );
        return outputHandle;
    }

    // Forward+ cluster build. Async-compute; per-view tagged-heap regions for AABB + grid.
    // Returns BufferHandles so downstream LightAssignPass / GeometryPass read the same VkBuffer
    // without re-importing (see arch/rendering-pipeline.md re-import hazard).
    LightingSubsystem::ClusterBuildOutputs LightingSubsystem::AddClusterBuildPass(RG::RenderGraph& rg)
    {
        LH_PROFILE_FUNCTION();
        ClusterBuildOutputs out{};
        if (!m_ClusterBuildPipeline) return out;

        auto* jobCtx = JobSystem::GetCurrentJobContext();
        if (!jobCtx) return out;
        const u32 frameAbs = static_cast<u32>(Renderer::GetFrameData()->GetRenderFrameIndex());
        const u32 slot     = frameAbs % MAX_FRAMES_IN_FLIGHT;
        jobCtx->GpuCache.CurrentTag = frameAbs;

        ViewResources* vr = m_Pipeline->GetCurrentViewResources();
        if (!vr || vr->clusterBuildDescSet[slot] == VK_NULL_HANDLE) return out;

        auto& heap = Memory::GPUTaggedPageAllocator::Get();
        // ClusterAABB std430: vec4 min + vec4 max = 32 B per cluster.
        const u64 aabbSize = static_cast<u64>(k_ClusterCount) * 32;
        const u64 gridSize = static_cast<u64>(k_ClusterCount) * sizeof(GPUCluster);
        Memory::GPUSubRegion aabbR = heap.Allocate(jobCtx->GpuCache, aabbSize, 16);
        Memory::GPUSubRegion gridR = heap.Allocate(jobCtx->GpuCache, gridSize, 16);
        if (!aabbR.buffer || !gridR.buffer) return out;

        VkDescriptorBufferInfo aabbBi{ aabbR.buffer, aabbR.offset, aabbR.size };
        VkDescriptorBufferInfo gridBi{ gridR.buffer, gridR.offset, gridR.size };
        VkWriteDescriptorSet writes[2] = {};
        writes[0] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
        writes[0].dstSet          = vr->clusterBuildDescSet[slot];
        writes[0].dstBinding      = 0;
        writes[0].descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        writes[0].descriptorCount = 1;
        writes[0].pBufferInfo     = &aabbBi;
        writes[1] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
        writes[1].dstSet          = vr->clusterBuildDescSet[slot];
        writes[1].dstBinding      = 1;
        writes[1].descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        writes[1].descriptorCount = 1;
        writes[1].pBufferInfo     = &gridBi;
        vkUpdateDescriptorSets(VulkanContext::Get().GetDevice(), 2, writes, 0, nullptr);

        RG::BufferDesc aabbDesc{ "ClusterAABB", aabbSize, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT };
        RG::BufferDesc gridDesc{ "ClusterGrid", gridSize, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT };
        out.aabb       = rg.ImportBuffer(aabbDesc, (void*)aabbR.buffer, RG::ResourceState::Undefined);
        out.grid       = rg.ImportBuffer(gridDesc, (void*)gridR.buffer, RG::ResourceState::Undefined);
        out.aabbRegion = aabbR;
        out.gridRegion = gridR;

        struct ClusterBuildData {
            RG::BufferHandle aabb;
            RG::BufferHandle grid;
        };

        // Capture per-frame values at graph-build time so the execute lambda body stays terse.
        auto* pipeline = m_ClusterBuildPipeline.get();
        FrameDebugger* debugger = &m_Pipeline->GetSystem().GetFrameDebugger();

        rg.AddComputePass<ClusterBuildData>("ClusterBuild", RG::QueueFamily::AsyncCompute,
            [&](ClusterBuildData& d, RG::RenderPassBuilder& builder)
            {
                d.aabb = builder.WriteBuffer(out.aabb);
                d.grid = builder.WriteBuffer(out.grid);
            },
            [this, pipeline, debugger](ClusterBuildData&, RG::RenderPassContext& ctx)
            {
                VkCommandBuffer cmd = ctx.commandBuffer;
                if (debugger)
                    debugger->BeginCapturePass(ctx.passIndex, "ClusterBuild", "", false,
                        { "cluster_build", 0, 0, VK_POLYGON_MODE_FILL, false, false, false, false });

                const u32 slotLocal = static_cast<u32>(Renderer::GetFrameData()->GetRenderFrameIndex())
                                      % MAX_FRAMES_IN_FLIGHT;
                ViewResources* vrLocal = m_Pipeline->GetCurrentViewResources();
                if (!vrLocal || vrLocal->clusterBuildDescSet[slotLocal] == VK_NULL_HANDLE)
                {
                    if (debugger) debugger->EndCapturePass();
                    return;
                }

                pipeline->Bind(cmd);
                vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                    pipeline->GetLayout(), 0, 1, &vrLocal->clusterBuildDescSet[slotLocal], 0, nullptr);

                const auto* view = m_Pipeline->GetCurrentView();
                Mat4 proj = view->camera.projection;
                proj[1][1] *= -1.0f;  // match the Y-flip GlobalSubsystem applies before upload
                Mat4 invProj = Math::Inverse(proj);

                struct ClusterBuildPC {
                    Mat4  invProjection;
                    Vec2  viewportSize;
                    Vec2  _pad;
                    float nearZ;
                    float farZ;
                    u32   tilesX;
                    u32   tilesY;
                } pc{};
                pc.invProjection = invProj;
                pc.viewportSize  = Vec2(static_cast<float>(vrLocal->width),
                                        static_cast<float>(vrLocal->height));
                pc.nearZ  = view->camera.nearZ;
                pc.farZ   = view->camera.farZ;
                pc.tilesX = k_ClusterTilesX;
                pc.tilesY = k_ClusterTilesY;
                vkCmdPushConstants(cmd, pipeline->GetLayout(),
                    VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(ClusterBuildPC), &pc);

                // 4x4x4 local; group dims = ceil(tile/slice counts / 4); bounds-clamp in shader.
                const u32 groupX = (k_ClusterTilesX  + 3) / 4;
                const u32 groupY = (k_ClusterTilesY  + 3) / 4;
                const u32 groupZ = (k_ClusterSlicesZ + 3) / 4;
                vkCmdDispatch(cmd, groupX, groupY, groupZ);

                if (debugger)
                {
                    debugger->CaptureComputeDispatch("ClusterBuild", "cluster_build", groupX, groupY, groupZ);
                    debugger->EndCapturePass();
                }
            });

        return out;
    }

    // Forward+ light-to-cluster assignment. Reads LightSSBO (cached from UploadLightingResources)
    // + Cluster AABB; atomicAdd packs per-cluster light indices into LightIndex and writes
    // (offset, count) to Cluster Grid. Returns the LightIndex handle + SubRegion so the caller
    // can bind b2 of Set 3 in UploadLightingResources.
    LightingSubsystem::LightAssignOutputs LightingSubsystem::AddLightAssignPass(RG::RenderGraph& rg,
                                                                                ClusterBuildOutputs cb)
    {
        LH_PROFILE_FUNCTION();
        LightAssignOutputs out{};
        if (!m_LightAssignPipeline || !m_LastLightSSBORegion.buffer) return out;

        auto* jobCtx = JobSystem::GetCurrentJobContext();
        if (!jobCtx) return out;
        const u32 frameAbs = static_cast<u32>(Renderer::GetFrameData()->GetRenderFrameIndex());
        const u32 slot     = frameAbs % MAX_FRAMES_IN_FLIGHT;
        jobCtx->GpuCache.CurrentTag = frameAbs;

        ViewResources* vr = m_Pipeline->GetCurrentViewResources();
        if (!vr || vr->lightAssignDescSet[slot] == VK_NULL_HANDLE) return out;

        auto& heap = Memory::GPUTaggedPageAllocator::Get();
        const u64 indexSize   = static_cast<u64>(k_ClusterCount) * k_MaxLightsPerCluster * sizeof(u32);
        Memory::GPUSubRegion indexR   = heap.Allocate(jobCtx->GpuCache, indexSize, 16);
        Memory::GPUSubRegion counterR = heap.Allocate(jobCtx->GpuCache, 16, 16);
        if (!indexR.buffer || !counterR.buffer) return out;
        // Counter zero-init host-side: tagged-heap pages are HOST_VISIBLE | MAPPED, so no barrier
        // needed before the compute pass on the async-compute queue (submit-time semaphore covers
        // the host->device dependency).
        std::memset(counterR.mappedPtr, 0, 16);
        heap.FlushRegion(counterR);

        // Reuse ClusterBuild's output buffers: same VkBuffers + offsets the producer wrote.
        VkDescriptorBufferInfo lightBi{ m_LastLightSSBORegion.buffer, m_LastLightSSBORegion.offset,
                                        m_LastLightSSBORegion.size };

        // invariant: bind via the producer's SubRegion offsets; BufferHandle only carries the
        // backing VkBuffer; offset+size live on the SubRegion. Tagged-heap bump allocations cannot
        // be re-derived, so the producer hands its regions through ClusterBuildOutputs.
        VkDescriptorBufferInfo aabbBi{ cb.aabbRegion.buffer, cb.aabbRegion.offset, cb.aabbRegion.size };
        VkDescriptorBufferInfo gridBi{ cb.gridRegion.buffer, cb.gridRegion.offset, cb.gridRegion.size };
        VkDescriptorBufferInfo indexBi{ indexR.buffer,   indexR.offset,   indexR.size };
        VkDescriptorBufferInfo counterBi{ counterR.buffer, counterR.offset, counterR.size };

        VkWriteDescriptorSet writes[5] = {};
        for (u32 i = 0; i < 5; ++i)
        {
            writes[i] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
            writes[i].dstSet          = vr->lightAssignDescSet[slot];
            writes[i].dstBinding      = i;
            writes[i].descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            writes[i].descriptorCount = 1;
        }
        writes[0].pBufferInfo = &lightBi;
        writes[1].pBufferInfo = &aabbBi;
        writes[2].pBufferInfo = &gridBi;
        writes[3].pBufferInfo = &indexBi;
        writes[4].pBufferInfo = &counterBi;
        vkUpdateDescriptorSets(VulkanContext::Get().GetDevice(), 5, writes, 0, nullptr);

        RG::BufferDesc indexDesc{ "LightIndex", indexSize, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT };
        out.index       = rg.ImportBuffer(indexDesc, (void*)indexR.buffer, RG::ResourceState::Undefined);
        out.indexRegion = indexR;

        struct LightAssignData {
            RG::BufferHandle aabb;
            RG::BufferHandle grid;
            RG::BufferHandle index;
        };

        auto* pipeline = m_LightAssignPipeline.get();
        FrameDebugger* debugger = &m_Pipeline->GetSystem().GetFrameDebugger();
        // Snapshot light counts at graph-build time; LightingSystem::GetLights() is final by now.
        u32 capturedLocalCount = 0;
        if (auto* lightingSys = SystemRegistry::GetSystem<LightingSystem>())
            capturedLocalCount = static_cast<u32>(lightingSys->GetLights().locals.size());

        rg.AddComputePass<LightAssignData>("LightAssign", RG::QueueFamily::AsyncCompute,
            [&](LightAssignData& d, RG::RenderPassBuilder& builder)
            {
                d.aabb  = builder.ReadBuffer(cb.aabb);
                d.grid  = builder.WriteBuffer(cb.grid);
                d.index = builder.WriteBuffer(out.index);
            },
            [this, pipeline, debugger, capturedLocalCount](LightAssignData&, RG::RenderPassContext& ctx)
            {
                VkCommandBuffer cmd = ctx.commandBuffer;
                if (debugger)
                    debugger->BeginCapturePass(ctx.passIndex, "LightAssign", "", false,
                        { "light_assign", 0, 0, VK_POLYGON_MODE_FILL, false, false, false, false });

                const u32 slotLocal = static_cast<u32>(Renderer::GetFrameData()->GetRenderFrameIndex())
                                      % MAX_FRAMES_IN_FLIGHT;
                ViewResources* vrLoc = m_Pipeline->GetCurrentViewResources();
                if (!vrLoc || vrLoc->lightAssignDescSet[slotLocal] == VK_NULL_HANDLE)
                {
                    if (debugger) debugger->EndCapturePass();
                    return;
                }

                pipeline->Bind(cmd);
                vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                    pipeline->GetLayout(), 0, 1, &vrLoc->lightAssignDescSet[slotLocal], 0, nullptr);

                const auto* view = m_Pipeline->GetCurrentView();
                struct LightAssignPC {
                    Mat4 view;
                    u32  localLightCount;
                    u32  _pad1;
                    u32  maxLightsPerCluster;
                    u32  _pad0;
                } pc{};
                pc.view                = view->camera.view;
                pc.localLightCount     = capturedLocalCount;
                pc.maxLightsPerCluster = k_MaxLightsPerCluster;
                vkCmdPushConstants(cmd, pipeline->GetLayout(),
                    VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(LightAssignPC), &pc);

                // 64-invocation workgroups; one workgroup per 64 clusters.
                const u32 groupX = (k_ClusterCount + 63) / 64;
                vkCmdDispatch(cmd, groupX, 1, 1);

                if (debugger)
                {
                    debugger->CaptureComputeDispatch("LightAssign", "light_assign", groupX, 1, 1);
                    debugger->EndCapturePass();
                }
            });

        return out;
    }

    // Per-view stable depth-sampler write for the ClusterViz set 0; called from
    // AllocateViewResources after FrameTargets exists.
    void LightingSubsystem::WriteClusterVizView(ViewResources& vr, FrameTargets& targets)
    {
        LH_PROFILE_FUNCTION();
        if (vr.clusterVizDescSet == VK_NULL_HANDLE || m_ClusterVizDepthSampler == VK_NULL_HANDLE) return;

        auto vkScnDepth = std::static_pointer_cast<VKTexture>(targets.GetSceneDepth());
        if (!vkScnDepth) return;

        VkDescriptorImageInfo depthInfo{};
        depthInfo.sampler     = m_ClusterVizDepthSampler;
        depthInfo.imageView   = vkScnDepth->GetImageView();
        depthInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

        VkWriteDescriptorSet write{ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
        write.dstSet          = vr.clusterVizDescSet;
        write.dstBinding      = 0;
        write.descriptorCount = 1;
        write.descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        write.pImageInfo      = &depthInfo;
        vkUpdateDescriptorSets(VulkanContext::Get().GetDevice(), 1, &write, 0, nullptr);
    }

    // Cluster density viz. Fullscreen triangle blended over LDR; samples SceneDepth to compute the
    // true per-fragment 3D cluster ID (Olsson slice from linearized depth + screen tile from UV),
    // then heat-maps the cluster's light count over the lit scene.
    RG::ResourceHandle LightingSubsystem::AddClusterVizPass(RG::RenderGraph& rg,
                                                            RG::ResourceHandle ldrInput,
                                                            RG::ResourceHandle sceneDepth)
    {
        LH_PROFILE_FUNCTION();
        if (!m_ClusterVizPipeline) return ldrInput;

        struct ClusterVizData {
            RG::ResourceHandle output;
            RG::ResourceHandle depth;
        };
        RG::ResourceHandle outputHandle;

        rg.AddPass<ClusterVizData>("ClusterVizPass",
            [&, ldrInput, sceneDepth](ClusterVizData& d, RG::RenderPassBuilder& builder)
            {
                VkClearValue clearVal{ { {0.f, 0.f, 0.f, 1.f} } };
                d.output = builder.Write(ldrInput, VK_ATTACHMENT_LOAD_OP_LOAD,
                                                   VK_ATTACHMENT_STORE_OP_STORE, clearVal);
                d.depth  = builder.Read(sceneDepth);
                outputHandle = d.output;
            },
            [this](ClusterVizData&, RG::RenderPassContext& ctx)
            {
                auto& sys = m_Pipeline->GetSystem();
                const auto* view = m_Pipeline->GetCurrentView();
                ViewResources* vr = m_Pipeline->GetCurrentViewResources();
                if (!vr || vr->clusterVizDescSet == VK_NULL_HANDLE) return;
                const u32 slot = static_cast<u32>(Renderer::GetFrameData()->GetRenderFrameIndex())
                                 % MAX_FRAMES_IN_FLIGHT;
                if (vr->lightDescSet[slot] == VK_NULL_HANDLE) return;

                sys.GetFrameDebugger().BeginCapturePass(ctx.passIndex, "ClusterVizPass", "LDROutput", false,
                    { "cluster_viz", 0, VK_CULL_MODE_NONE, VK_POLYGON_MODE_FILL, false, false, false, false });

                VkCommandBuffer cmd = ctx.commandBuffer;
                m_ClusterVizPipeline->Bind(cmd);
                VkDescriptorSet sets[2] = { vr->clusterVizDescSet, vr->lightDescSet[slot] };
                vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                    m_ClusterVizPipeline->GetLayout(), 0, 2, sets, 0, nullptr);

                struct ClusterVizPC {
                    Vec2  viewport;
                    float nearZ;
                    float farZ;
                } pc{};
                pc.viewport = Vec2(static_cast<float>(vr->outputWidth), static_cast<float>(vr->outputHeight));
                pc.nearZ    = view->camera.nearZ;
                pc.farZ     = view->camera.farZ;
                vkCmdPushConstants(cmd, m_ClusterVizPipeline->GetLayout(),
                                   VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(ClusterVizPC), &pc);

                const u32 w = view->targets->GetLDROutput()->GetWidth();
                const u32 h = view->targets->GetLDROutput()->GetHeight();
                VkViewport vp{}; vp.width = (float)w; vp.height = (float)h; vp.maxDepth = 1.0f;
                vkCmdSetViewport(cmd, 0, 1, &vp);
                VkRect2D sc{}; sc.extent = { w, h };
                vkCmdSetScissor(cmd, 0, 1, &sc);
                vkCmdDraw(cmd, 3, 1, 0, 0);

                ObjectPushConstants dummyPC{};
                sys.GetFrameDebugger().CaptureDrawCall("ClusterVizPass", "FullscreenTriangle", "ClusterViz",
                    0, 0, dummyPC,
                    { "cluster_viz", 0, VK_CULL_MODE_NONE, VK_POLYGON_MODE_FILL, false, false, false, false });
                sys.GetFrameDebugger().EndCapturePass();
            }
        );
        return outputHandle;
    }
}
