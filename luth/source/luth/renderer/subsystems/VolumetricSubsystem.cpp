#include "luthpch.h"
#include "luth/renderer/subsystems/VolumetricSubsystem.h"
#include "luth/renderer/RenderPipeline.h"
#include "luth/renderer/Renderer.h"
#include "luth/renderer/FrameTargets.h"
#include "luth/renderer/backend/vulkan/VulkanContext.h"
#include "luth/renderer/backend/vulkan/VulkanTexture.h"
#include "luth/renderer/draw/DrawCommand.h"
#include "luth/renderer/lighting/FogVolumeGatherer.h"
#include "luth/renderer/material/MaterialSystem.h"
#include "luth/renderer/shader/ShaderLibrary.h"
#include "luth/scene/systems/LightingSystem.h"
#include "luth/scene/systems/RenderingSystem.h"
#include "luth/scene/systems/SystemRegistry.h"
#include "luth/core/FrameData.h"
#include "luth/core/diagnostics/Log.h"
#include "luth/jobs/JobSystem.h"

#include <cstring>

namespace Luth
{
    namespace
    {
        struct InjectPC
        {
            Mat4 invView;             // 64 B: push once per dispatch; avoids per-voxel inverse(ubo.view).
            u32  volDimX, volDimY, volDimZ, _pad;  // 16 B: atlas dims, runtime-set per quality.
            u64  geomTableBDA;        // 8 B: cutout alpha-test fetch for the visibility rays.
        };
        static_assert(sizeof(InjectPC) == 88, "InjectPC: invView(64) + dims(16) + geomTableBDA(8)");

        struct IntegratePC
        {
            Vec4 grid;                // fog grid (ubo.fogGrid): near, far, log(far / near), slices
            Vec4 tanHalf;             // xy = tan of the half-FOV per axis (0 orthographic)
            u32  volDimX, volDimY, volDimZ, _pad;
        };

        struct ResolvePC
        {
            Mat4 invView;             // 64 B: current frame's view-space -> world reconstruction.
            u32  volDimX, volDimY, volDimZ;
            u32  historyValid;        // 0: the view reset this render (ViewHistory); take the fresh voxel
        };
    }

    // 3D Worley-FBM noise for the inject pass (b0). Runs first in Init so no later early return can leave the binding
    // unwritten while the density pipeline exists.
    void VolumetricSubsystem::BakeNoiseVolume(VkDevice device)
    {
        constexpr u32 k_NoiseDim = 128;
        m_NoiseTexture = std::make_shared<VKTexture>(
            k_NoiseDim, k_NoiseDim, k_NoiseDim, TextureFormat::RGBA8, VK_IMAGE_USAGE_STORAGE_BIT);

        // Tileable noise needs REPEAT; m_Sampler is CLAMP_TO_EDGE, so the subsystem owns a dedicated one.
        VkSamplerCreateInfo nsCI{ VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
        nsCI.magFilter    = VK_FILTER_LINEAR;
        nsCI.minFilter    = VK_FILTER_LINEAR;
        nsCI.addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT;
        nsCI.addressModeV = VK_SAMPLER_ADDRESS_MODE_REPEAT;
        nsCI.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
        nsCI.mipmapMode   = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        vkCreateSampler(device, &nsCI, nullptr, &m_NoiseSampler);

        // Bake pipeline + descriptor: ephemeral, destroyed at end of this block.
        std::vector<u32> bakeSpv;
        if (auto sh = ShaderLibrary::LoadEngine("shaders/volumetric_noise_bake.slang"))
            bakeSpv = sh->GetSpirV();
        if (bakeSpv.empty())
        {
            // Keep the binding a valid, defined image: the inject pass binds it unconditionally.
            LH_LOG(Renderer, error, "VolumetricSubsystem: failed to load volumetric_noise_bake.slang!");
            VkImage img = std::static_pointer_cast<VKTexture>(m_NoiseTexture)->GetImage();
            VulkanContext::Get().ImmediateSubmit([&](VkCommandBuffer cmd)
            {
                VkImageMemoryBarrier b{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
                b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED; b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
                b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                b.image = img; b.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
                b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                     0, 0, nullptr, 0, nullptr, 1, &b);
                const VkClearColorValue white{ { 1.0f, 1.0f, 1.0f, 1.0f } };
                vkCmdClearColorImage(cmd, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &white, 1, &b.subresourceRange);
                b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL; b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
                vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                     0, 0, nullptr, 0, nullptr, 1, &b);
            });
            return;
        }

        VkDescriptorSetLayoutBinding binding{};
        binding.binding         = 0;
        binding.descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        binding.descriptorCount = 1;
        binding.stageFlags      = VK_SHADER_STAGE_COMPUTE_BIT;

        VkDescriptorSetLayoutCreateInfo bakeLayoutCI{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
        bakeLayoutCI.bindingCount = 1;
        bakeLayoutCI.pBindings    = &binding;
        VkDescriptorSetLayout bakeLayout = VK_NULL_HANDLE;
        vkCreateDescriptorSetLayout(device, &bakeLayoutCI, nullptr, &bakeLayout);

        VkDescriptorPoolSize bakePoolSize{ VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1 };
        VkDescriptorPoolCreateInfo bakePoolCI{ VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
        bakePoolCI.maxSets       = 1;
        bakePoolCI.poolSizeCount = 1;
        bakePoolCI.pPoolSizes    = &bakePoolSize;
        VkDescriptorPool bakePool = VK_NULL_HANDLE;
        vkCreateDescriptorPool(device, &bakePoolCI, nullptr, &bakePool);

        VkDescriptorSet bakeSet = VK_NULL_HANDLE;
        VkDescriptorSetAllocateInfo bakeAI{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
        bakeAI.descriptorPool     = bakePool;
        bakeAI.descriptorSetCount = 1;
        bakeAI.pSetLayouts        = &bakeLayout;
        vkAllocateDescriptorSets(device, &bakeAI, &bakeSet);

        VkPushConstantRange bakePC{ VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(u32) };
        auto bakePipeline = std::make_unique<VKComputePipeline>(
            bakeSpv,
            std::vector<VkDescriptorSetLayout>{ bakeLayout },
            std::vector<VkPushConstantRange>{ bakePC });

        auto vkNoise = std::static_pointer_cast<VKTexture>(m_NoiseTexture);
        VkDescriptorImageInfo noiseStoreInfo{};
        noiseStoreInfo.imageView   = vkNoise->GetImageView();
        noiseStoreInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        VkWriteDescriptorSet bakeWrite{ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
        bakeWrite.dstSet          = bakeSet;
        bakeWrite.dstBinding      = 0;
        bakeWrite.descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        bakeWrite.descriptorCount = 1;
        bakeWrite.pImageInfo      = &noiseStoreInfo;
        vkUpdateDescriptorSets(device, 1, &bakeWrite, 0, nullptr);

        VkImage noiseImg = vkNoise->GetImage();
        VulkanContext::Get().ImmediateSubmit([&](VkCommandBuffer cmd)
        {
            VkImageMemoryBarrier toGen{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
            toGen.oldLayout           = VK_IMAGE_LAYOUT_UNDEFINED;
            toGen.newLayout           = VK_IMAGE_LAYOUT_GENERAL;
            toGen.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            toGen.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            toGen.image               = noiseImg;
            toGen.subresourceRange    = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
            toGen.srcAccessMask       = 0;
            toGen.dstAccessMask       = VK_ACCESS_SHADER_WRITE_BIT;
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                 0, 0, nullptr, 0, nullptr, 1, &toGen);

            bakePipeline->Bind(cmd);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                bakePipeline->GetLayout(), 0, 1, &bakeSet, 0, nullptr);
            u32 dim = k_NoiseDim;
            vkCmdPushConstants(cmd, bakePipeline->GetLayout(),
                VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(u32), &dim);
            const u32 groups = (k_NoiseDim + 3) / 4;
            vkCmdDispatch(cmd, groups, groups, groups);

            VkImageMemoryBarrier toShader = toGen;
            toShader.oldLayout     = VK_IMAGE_LAYOUT_GENERAL;
            toShader.newLayout     = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            toShader.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            toShader.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                 0, 0, nullptr, 0, nullptr, 1, &toShader);
        });

        bakePipeline.reset();
        vkDestroyDescriptorPool(device, bakePool, nullptr);
        vkDestroyDescriptorSetLayout(device, bakeLayout, nullptr);
    }

    void VolumetricSubsystem::Init(RenderPipeline& pipeline)
    {
        LH_PROFILE_FUNCTION();
        m_Pipeline = &pipeline;
        VkDevice device = VulkanContext::Get().GetDevice();

        // Linear-clamp sampler shared by the volumetric pipelines. 3D VKTexture ctor returns a
        // null sampler so each consumer subsystem owns the sampler that matches its sampling
        // needs; Wronski wants linear-clamp on the 3D atlas, distinct from the anisotropic
        // mip-aware sampler the bindless 2D path emits.
        VkSamplerCreateInfo sampCI{ VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
        sampCI.magFilter    = VK_FILTER_LINEAR;
        sampCI.minFilter    = VK_FILTER_LINEAR;
        sampCI.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        sampCI.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        sampCI.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        sampCI.mipmapMode   = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        vkCreateSampler(device, &sampCI, nullptr, &m_Sampler);

        BakeNoiseVolume(device);

        // Inject layout (Set 1): b0 3D noise sampler, b1 volInScatter storage (write), b2-b4 SSBOs (Light,
        // ClusterGrid, LightIndex), b5 FogVolume SSBO, b6 scene depth. b0/b1/b6 stable per-view; b2-b5 per-frame.
        {
            VkDescriptorSetLayoutBinding bindings[7]{};
            for (u32 i = 0; i < 7; ++i)
            {
                bindings[i].binding         = i;
                bindings[i].descriptorCount = 1;
                bindings[i].stageFlags      = VK_SHADER_STAGE_COMPUTE_BIT;
                bindings[i].descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            }
            bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; // volNoise3D
            bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;          // volInScatter (write)
            bindings[6].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; // scene depth

            VkDescriptorBindingFlags bindingFlags[7] = {
                0, 0,
                VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT,
                VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT,
                VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT,
                VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT,
                0,
            };
            VkDescriptorSetLayoutBindingFlagsCreateInfo bindingFlagsCI{
                VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO };
            bindingFlagsCI.bindingCount  = 7;
            bindingFlagsCI.pBindingFlags = bindingFlags;

            VkDescriptorSetLayoutCreateInfo layoutCI{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
            layoutCI.pNext        = &bindingFlagsCI;
            layoutCI.flags        = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT;
            layoutCI.bindingCount = 7;
            layoutCI.pBindings    = bindings;
            vkCreateDescriptorSetLayout(device, &layoutCI, nullptr, &m_InjectScatterDescLayout);

            // Empty Set 2 placeholder: material_bindings_rt.slang pins Material to Set 3 + bindless to Set 4, but the
            // inject pipeline has no pass-local Set 2. A 0-binding layout fills the gap; it's never bound.
            VkDescriptorSetLayoutCreateInfo emptyCI{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
            vkCreateDescriptorSetLayout(device, &emptyCI, nullptr, &m_EmptySet2Layout);

            VkPushConstantRange pcRange{ VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(InjectPC) };

            if (auto sh = ShaderLibrary::LoadEngine("shaders/volumetric_inject_scatter.slang"))
                m_InjectScatterSpv = sh->GetSpirV();
            if (m_InjectScatterSpv.empty())
            {
                LH_LOG(Renderer, error, "VolumetricSubsystem: failed to load volumetric_inject_scatter.slang!");
                return;
            }
            // Cutout 5-set layout: Set 3 Material + Set 4 bindless feed material_bindings_rt.slang's RT alpha-test.
            m_InjectScatterPipeline = std::make_unique<VKComputePipeline>(
                m_InjectScatterSpv,
                std::vector<VkDescriptorSetLayout>{
                    pipeline.GetGlobal().GetSetLayout(),
                    m_InjectScatterDescLayout,
                    m_EmptySet2Layout,
                    MaterialSystem::GetDescriptorSetLayout(),
                    VulkanContext::Get().GetBindlessSet().GetLayout(),
                },
                std::vector<VkPushConstantRange>{ pcRange });
        }

        // Integrate layout: b0 filtered (albedo * J, sigma_t) sampler, parity-rewritten per frame to this frame's
        // history; b1 volInScatter storage (write), stable.
        {
            VkDescriptorSetLayoutBinding bindings[2]{};
            for (u32 i = 0; i < 2; ++i)
            {
                bindings[i].binding         = i;
                bindings[i].descriptorCount = 1;
                bindings[i].stageFlags      = VK_SHADER_STAGE_COMPUTE_BIT;
            }
            bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;  // filtered history (sampled)
            bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;           // volInScatter (write)

            VkDescriptorBindingFlags bindingFlags[2] = { VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT, 0 };
            VkDescriptorSetLayoutBindingFlagsCreateInfo bindingFlagsCI{
                VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO };
            bindingFlagsCI.bindingCount  = 2;
            bindingFlagsCI.pBindingFlags = bindingFlags;

            VkDescriptorSetLayoutCreateInfo layoutCI{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
            layoutCI.pNext        = &bindingFlagsCI;
            layoutCI.flags        = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT;
            layoutCI.bindingCount = 2;
            layoutCI.pBindings    = bindings;
            vkCreateDescriptorSetLayout(device, &layoutCI, nullptr, &m_IntegrateDescLayout);

            VkPushConstantRange pcRange{ VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(IntegratePC) };

            if (auto sh = ShaderLibrary::LoadEngine("shaders/volumetric_integrate.slang"))
                m_IntegrateSpv = sh->GetSpirV();
            if (m_IntegrateSpv.empty())
            {
                LH_LOG(Renderer, error, "VolumetricSubsystem: failed to load volumetric_integrate.slang!");
                return;
            }
            m_IntegratePipeline = std::make_unique<VKComputePipeline>(
                m_IntegrateSpv,
                std::vector<VkDescriptorSetLayout>{ m_IntegrateDescLayout },
                std::vector<VkPushConstantRange>{ pcRange });
        }

        // Resolve layout: b0 this frame's raw inject sample, b1 previous filtered history (reprojected), b2 current
        // history (write). b1/b2 parity-rewrite per frame to ping-pong HistA/B. Push constant: invView + dims.
        {
            VkDescriptorSetLayoutBinding bindings[3]{};
            for (u32 i = 0; i < 3; ++i)
            {
                bindings[i].binding         = i;
                bindings[i].descriptorCount = 1;
                bindings[i].stageFlags      = VK_SHADER_STAGE_COMPUTE_BIT;
            }
            bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; // volInScatter scratch
            bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; // prev resolved
            bindings[2].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;          // curr resolved (write)

            VkDescriptorBindingFlags bindingFlags[3] = {
                0,
                VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT,
                VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT,
            };
            VkDescriptorSetLayoutBindingFlagsCreateInfo bindingFlagsCI{
                VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO };
            bindingFlagsCI.bindingCount  = 3;
            bindingFlagsCI.pBindingFlags = bindingFlags;

            VkDescriptorSetLayoutCreateInfo layoutCI{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
            layoutCI.pNext        = &bindingFlagsCI;
            layoutCI.flags        = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT;
            layoutCI.bindingCount = 3;
            layoutCI.pBindings    = bindings;
            vkCreateDescriptorSetLayout(device, &layoutCI, nullptr, &m_ResolveDescLayout);

            VkPushConstantRange pcRange{ VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(ResolvePC) };

            if (auto sh = ShaderLibrary::LoadEngine("shaders/volumetric_resolve.slang"))
                m_ResolveSpv = sh->GetSpirV();
            if (m_ResolveSpv.empty())
            {
                LH_LOG(Renderer, error, "VolumetricSubsystem: failed to load volumetric_resolve.slang!");
                return;
            }
            // Set 0 = GlobalUniforms (prevViewProjection, fog grids, temporal alpha).
            m_ResolvePipeline = std::make_unique<VKComputePipeline>(
                m_ResolveSpv,
                std::vector<VkDescriptorSetLayout>{
                    pipeline.GetGlobal().GetSetLayout(),
                    m_ResolveDescLayout,
                },
                std::vector<VkPushConstantRange>{ pcRange });
        }

        // Composite layout (Set 1): b0 sceneDepth, b1 integrated volInScatter (sampler3D), b2 blueNoise. All
        // FRAGMENT and stable per view; the set stays cycled per MAX_FRAMES_IN_FLIGHT like the other fog sets.
        {
            VkDescriptorSetLayoutBinding bindings[3]{};
            for (u32 i = 0; i < 3; ++i)
            {
                bindings[i].binding         = i;
                bindings[i].descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                bindings[i].descriptorCount = 1;
                bindings[i].stageFlags      = VK_SHADER_STAGE_FRAGMENT_BIT;
            }
            VkDescriptorBindingFlags bindingFlags[3] = { 0, VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT, 0 };
            VkDescriptorSetLayoutBindingFlagsCreateInfo bindingFlagsCI{
                VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO };
            bindingFlagsCI.bindingCount  = 3;
            bindingFlagsCI.pBindingFlags = bindingFlags;

            VkDescriptorSetLayoutCreateInfo layoutCI{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
            layoutCI.pNext        = &bindingFlagsCI;
            layoutCI.flags        = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT;
            layoutCI.bindingCount = 3;
            layoutCI.pBindings    = bindings;
            vkCreateDescriptorSetLayout(device, &layoutCI, nullptr, &m_CompositeDescLayout);

            if (auto sh = ShaderLibrary::LoadEngine("shaders/fullscreen.slang"))
                m_FullscreenVertSpv = sh->GetSpirV();
            if (auto sh = ShaderLibrary::LoadEngine("shaders/volumetric_composite.slang"))
                m_CompositeFragSpv = sh->GetSpirV();
            if (m_FullscreenVertSpv.empty() || m_CompositeFragSpv.empty())
            {
                LH_LOG(Renderer, error, "VolumetricSubsystem: failed to load composite shaders!");
                return;
            }

            PipelineConfig cfg{};
            cfg.colorFormats       = { VK_FORMAT_R16G16B16A16_SFLOAT };  // matches SceneColor
            cfg.depthFormat        = VK_FORMAT_UNDEFINED;
            cfg.depthTest          = false;
            cfg.depthWrite         = false;
            cfg.blendEnabled       = true;                               // standard alpha; shader emits (fogColor, fogOpacity)
            cfg.cullMode           = VK_CULL_MODE_NONE;
            std::vector<VkDescriptorSetLayout> setLayouts = {
                pipeline.GetGlobal().GetSetLayout(),
                m_CompositeDescLayout,
            };
            m_CompositePipeline = std::make_unique<VKPipeline>(
                cfg, m_FullscreenVertSpv, m_CompositeFragSpv, setLayouts);
        }

        // Viz layout (Set 1): b0 sceneDepth, b1 filtered history (sigma_t in .a), b2 integrated volInScatter. All
        // FRAGMENT. b1 parity-rewrites per frame to follow the resolve's ping-pong target. Cycled set.
        {
            VkDescriptorSetLayoutBinding bindings[3]{};
            for (u32 i = 0; i < 3; ++i)
            {
                bindings[i].binding         = i;
                bindings[i].descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                bindings[i].descriptorCount = 1;
                bindings[i].stageFlags      = VK_SHADER_STAGE_FRAGMENT_BIT;
            }
            VkDescriptorBindingFlags bindingFlags[3] = { 0, VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT, 0 };
            VkDescriptorSetLayoutBindingFlagsCreateInfo bindingFlagsCI{
                VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO };
            bindingFlagsCI.bindingCount  = 3;
            bindingFlagsCI.pBindingFlags = bindingFlags;

            VkDescriptorSetLayoutCreateInfo layoutCI{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
            layoutCI.pNext        = &bindingFlagsCI;
            layoutCI.flags        = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT;
            layoutCI.bindingCount = 3;
            layoutCI.pBindings    = bindings;
            vkCreateDescriptorSetLayout(device, &layoutCI, nullptr, &m_VizDescLayout);

            if (auto sh = ShaderLibrary::LoadEngine("shaders/volumetric_viz.slang"))
                m_VizFragSpv = sh->GetSpirV();
            if (!m_VizFragSpv.empty() && !m_FullscreenVertSpv.empty())
            {
                VkPushConstantRange pc{ VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                                        sizeof(u32) + sizeof(f32) + sizeof(f32) };
                PipelineConfig cfg{};
                cfg.colorFormats       = { VK_FORMAT_R8G8B8A8_UNORM };  // matches LDR
                cfg.depthFormat        = VK_FORMAT_UNDEFINED;
                cfg.depthTest          = false;
                cfg.depthWrite         = false;
                cfg.blendEnabled       = true;
                cfg.cullMode           = VK_CULL_MODE_NONE;
                cfg.pushConstantRanges = { pc };
                std::vector<VkDescriptorSetLayout> vizLayouts = {
                    pipeline.GetGlobal().GetSetLayout(),
                    m_VizDescLayout,
                };
                m_VizPipeline = std::make_unique<VKPipeline>(
                    cfg, m_FullscreenVertSpv, m_VizFragSpv, vizLayouts);
            }
        }

        // 2D blue-noise dither bake (Roberts R2 quasi-random). Rationale in the header next to
        // m_BlueNoise2D; the volumetric composite consumes it via NEAREST+REPEAT sampler.
        {
            constexpr u32 k_BlueNoiseDim = 64;
            m_BlueNoise2D = std::make_shared<VKTexture>(
                k_BlueNoiseDim, k_BlueNoiseDim, TextureFormat::R8,
                /*arrayLayers*/ 1, /*createFlags*/ 0u, /*mipLevels*/ 1,
                VK_IMAGE_USAGE_STORAGE_BIT);

            VkSamplerCreateInfo bsCI{ VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
            bsCI.magFilter    = VK_FILTER_NEAREST;
            bsCI.minFilter    = VK_FILTER_NEAREST;
            bsCI.addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT;
            bsCI.addressModeV = VK_SAMPLER_ADDRESS_MODE_REPEAT;
            bsCI.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
            bsCI.mipmapMode   = VK_SAMPLER_MIPMAP_MODE_NEAREST;
            vkCreateSampler(device, &bsCI, nullptr, &m_BlueNoiseSampler);

            std::vector<u32> bakeSpv;
            if (auto sh = ShaderLibrary::LoadEngine("shaders/blue_noise_bake.slang"))
                bakeSpv = sh->GetSpirV();
            if (bakeSpv.empty())
            {
                LH_LOG(Renderer, error, "VolumetricSubsystem: failed to load blue_noise_bake.slang!");
                return;
            }

            VkDescriptorSetLayoutBinding binding{};
            binding.binding         = 0;
            binding.descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            binding.descriptorCount = 1;
            binding.stageFlags      = VK_SHADER_STAGE_COMPUTE_BIT;
            VkDescriptorSetLayoutCreateInfo bakeLayoutCI{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
            bakeLayoutCI.bindingCount = 1;
            bakeLayoutCI.pBindings    = &binding;
            VkDescriptorSetLayout bakeLayout = VK_NULL_HANDLE;
            vkCreateDescriptorSetLayout(device, &bakeLayoutCI, nullptr, &bakeLayout);

            VkDescriptorPoolSize bakePoolSize{ VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1 };
            VkDescriptorPoolCreateInfo bakePoolCI{ VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
            bakePoolCI.maxSets       = 1;
            bakePoolCI.poolSizeCount = 1;
            bakePoolCI.pPoolSizes    = &bakePoolSize;
            VkDescriptorPool bakePool = VK_NULL_HANDLE;
            vkCreateDescriptorPool(device, &bakePoolCI, nullptr, &bakePool);

            VkDescriptorSet bakeSet = VK_NULL_HANDLE;
            VkDescriptorSetAllocateInfo bakeAI{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
            bakeAI.descriptorPool     = bakePool;
            bakeAI.descriptorSetCount = 1;
            bakeAI.pSetLayouts        = &bakeLayout;
            vkAllocateDescriptorSets(device, &bakeAI, &bakeSet);

            VkPushConstantRange bakePC{ VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(u32) };
            auto bakePipeline = std::make_unique<VKComputePipeline>(
                bakeSpv,
                std::vector<VkDescriptorSetLayout>{ bakeLayout },
                std::vector<VkPushConstantRange>{ bakePC });

            auto vkBlue = std::static_pointer_cast<VKTexture>(m_BlueNoise2D);
            VkDescriptorImageInfo blueStoreInfo{};
            blueStoreInfo.imageView   = vkBlue->GetImageView();
            blueStoreInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
            VkWriteDescriptorSet bakeWrite{ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
            bakeWrite.dstSet          = bakeSet;
            bakeWrite.dstBinding      = 0;
            bakeWrite.descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            bakeWrite.descriptorCount = 1;
            bakeWrite.pImageInfo      = &blueStoreInfo;
            vkUpdateDescriptorSets(device, 1, &bakeWrite, 0, nullptr);

            VkImage blueImg = vkBlue->GetImage();
            VulkanContext::Get().ImmediateSubmit([&](VkCommandBuffer cmd)
            {
                VkImageMemoryBarrier toGen{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
                toGen.oldLayout           = VK_IMAGE_LAYOUT_UNDEFINED;
                toGen.newLayout           = VK_IMAGE_LAYOUT_GENERAL;
                toGen.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                toGen.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                toGen.image               = blueImg;
                toGen.subresourceRange    = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
                toGen.srcAccessMask       = 0;
                toGen.dstAccessMask       = VK_ACCESS_SHADER_WRITE_BIT;
                vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                     0, 0, nullptr, 0, nullptr, 1, &toGen);

                bakePipeline->Bind(cmd);
                vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                    bakePipeline->GetLayout(), 0, 1, &bakeSet, 0, nullptr);
                u32 dim = k_BlueNoiseDim;
                vkCmdPushConstants(cmd, bakePipeline->GetLayout(),
                    VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(u32), &dim);
                const u32 groups = (k_BlueNoiseDim + 7) / 8;
                vkCmdDispatch(cmd, groups, groups, 1);

                VkImageMemoryBarrier toShader = toGen;
                toShader.oldLayout     = VK_IMAGE_LAYOUT_GENERAL;
                toShader.newLayout     = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                toShader.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
                toShader.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
                vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                     VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                                     0, 0, nullptr, 0, nullptr, 1, &toShader);
            });

            bakePipeline.reset();
            vkDestroyDescriptorPool(device, bakePool, nullptr);
            vkDestroyDescriptorSetLayout(device, bakeLayout, nullptr);
        }
    }

    void VolumetricSubsystem::Shutdown()
    {
        LH_PROFILE_FUNCTION();
        VkDevice device = VulkanContext::Get().GetDevice();
        m_InjectScatterPipeline.reset();
        m_IntegratePipeline.reset();
        m_ResolvePipeline.reset();
        m_CompositePipeline.reset();
        m_VizPipeline.reset();
        if (m_InjectScatterDescLayout) vkDestroyDescriptorSetLayout(device, m_InjectScatterDescLayout, nullptr);
        if (m_EmptySet2Layout)         vkDestroyDescriptorSetLayout(device, m_EmptySet2Layout, nullptr);
        if (m_IntegrateDescLayout)     vkDestroyDescriptorSetLayout(device, m_IntegrateDescLayout, nullptr);
        if (m_ResolveDescLayout)       vkDestroyDescriptorSetLayout(device, m_ResolveDescLayout, nullptr);
        if (m_CompositeDescLayout)     vkDestroyDescriptorSetLayout(device, m_CompositeDescLayout, nullptr);
        if (m_VizDescLayout)           vkDestroyDescriptorSetLayout(device, m_VizDescLayout, nullptr);
        if (m_Sampler)                 vkDestroySampler(device, m_Sampler, nullptr);
        if (m_NoiseSampler)            vkDestroySampler(device, m_NoiseSampler, nullptr);
        if (m_BlueNoiseSampler)        vkDestroySampler(device, m_BlueNoiseSampler, nullptr);
        m_NoiseTexture.reset();
        m_BlueNoise2D.reset();
        m_InjectScatterDescLayout = VK_NULL_HANDLE;
        m_EmptySet2Layout         = VK_NULL_HANDLE;
        m_IntegrateDescLayout     = VK_NULL_HANDLE;
        m_ResolveDescLayout       = VK_NULL_HANDLE;
        m_CompositeDescLayout     = VK_NULL_HANDLE;
        m_VizDescLayout           = VK_NULL_HANDLE;
        m_Sampler                 = VK_NULL_HANDLE;
        m_NoiseSampler            = VK_NULL_HANDLE;
        m_BlueNoiseSampler        = VK_NULL_HANDLE;
    }

    bool VolumetricSubsystem::OnShaderReloaded(const std::string& name, const std::vector<u32>& spv)
    {
        LH_PROFILE_FUNCTION();
        auto deferComp = [](std::unique_ptr<VKComputePipeline>& p) {
            if (auto* raw = p.release(); raw)
                VulkanContext::Get().PushDeletion([raw]() { delete raw; });
        };

        if (name == "volumetric_inject_scatter.slang" && m_InjectScatterDescLayout)
        {
            m_InjectScatterSpv = spv;
            deferComp(m_InjectScatterPipeline);
            VkPushConstantRange pc{ VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(InjectPC) };
            m_InjectScatterPipeline = std::make_unique<VKComputePipeline>(m_InjectScatterSpv,
                std::vector<VkDescriptorSetLayout>{
                    m_Pipeline->GetGlobal().GetSetLayout(),
                    m_InjectScatterDescLayout,
                    m_EmptySet2Layout,
                    MaterialSystem::GetDescriptorSetLayout(),
                    VulkanContext::Get().GetBindlessSet().GetLayout(),
                },
                std::vector<VkPushConstantRange>{ pc });
            return true;
        }
        if (name == "volumetric_integrate.slang" && m_IntegrateDescLayout)
        {
            m_IntegrateSpv = spv;
            deferComp(m_IntegratePipeline);
            VkPushConstantRange pc{ VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(IntegratePC) };
            m_IntegratePipeline = std::make_unique<VKComputePipeline>(m_IntegrateSpv,
                std::vector<VkDescriptorSetLayout>{ m_IntegrateDescLayout },
                std::vector<VkPushConstantRange>{ pc });
            return true;
        }
        if (name == "volumetric_resolve.slang" && m_ResolveDescLayout)
        {
            m_ResolveSpv = spv;
            deferComp(m_ResolvePipeline);
            VkPushConstantRange pc{ VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(ResolvePC) };
            m_ResolvePipeline = std::make_unique<VKComputePipeline>(m_ResolveSpv,
                std::vector<VkDescriptorSetLayout>{
                    m_Pipeline->GetGlobal().GetSetLayout(),
                    m_ResolveDescLayout,
                },
                std::vector<VkPushConstantRange>{ pc });
            return true;
        }
        if ((name == "volumetric_composite.slang" || name == "fullscreen.slang")
            && m_CompositeDescLayout)
        {
            if (name == "volumetric_composite.slang") m_CompositeFragSpv = spv;
            else                                     m_FullscreenVertSpv = spv;
            if (auto* raw = m_CompositePipeline.release(); raw)
                VulkanContext::Get().PushDeletion([raw]() { delete raw; });
            PipelineConfig cfg{};
            cfg.colorFormats       = { VK_FORMAT_R16G16B16A16_SFLOAT };
            cfg.depthFormat        = VK_FORMAT_UNDEFINED;
            cfg.depthTest          = false;
            cfg.depthWrite         = false;
            cfg.blendEnabled       = true;
            cfg.cullMode           = VK_CULL_MODE_NONE;
            std::vector<VkDescriptorSetLayout> setLayouts = {
                m_Pipeline->GetGlobal().GetSetLayout(),
                m_CompositeDescLayout,
            };
            m_CompositePipeline = std::make_unique<VKPipeline>(
                cfg, m_FullscreenVertSpv, m_CompositeFragSpv, setLayouts);
            return true;
        }
        if (name == "volumetric_viz.slang" && m_VizDescLayout)
        {
            m_VizFragSpv = spv;
            if (auto* raw = m_VizPipeline.release(); raw)
                VulkanContext::Get().PushDeletion([raw]() { delete raw; });
            VkPushConstantRange pc{ VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                                    sizeof(u32) + sizeof(f32) + sizeof(f32) };
            PipelineConfig cfg{};
            cfg.colorFormats       = { VK_FORMAT_R8G8B8A8_UNORM };
            cfg.depthFormat        = VK_FORMAT_UNDEFINED;
            cfg.depthTest          = false;
            cfg.depthWrite         = false;
            cfg.blendEnabled       = true;
            cfg.cullMode           = VK_CULL_MODE_NONE;
            cfg.pushConstantRanges = { pc };
            std::vector<VkDescriptorSetLayout> vizLayouts = {
                m_Pipeline->GetGlobal().GetSetLayout(),
                m_VizDescLayout,
            };
            m_VizPipeline = std::make_unique<VKPipeline>(
                cfg, m_FullscreenVertSpv, m_VizFragSpv, vizLayouts);
            return true;
        }
        return false;
    }

    Memory::GPUSubRegion VolumetricSubsystem::UploadFogVolumeSSBO(const GatheredFogVolumes& volumes)
    {
        LH_PROFILE_FUNCTION();
        Memory::GPUSubRegion region{};
        auto* jobCtx = JobSystem::GetCurrentJobContext();
        if (!jobCtx) return region;
        const u32 frameAbs = static_cast<u32>(Renderer::GetFrameData()->GetRenderFrameIndex());
        jobCtx->GpuCache.CurrentTag = frameAbs;

        auto& heap = Memory::GPUTaggedPageAllocator::Get();
        const u64 ssboSize = sizeof(FogVolumeSSBOHeader) + volumes.volumes.size() * sizeof(FogVolumeData);
        region = heap.Allocate(jobCtx->GpuCache, ssboSize, 16);
        if (!region.buffer) return {};

        auto* header = static_cast<FogVolumeSSBOHeader*>(region.mappedPtr);
        header->count = static_cast<u32>(volumes.volumes.size());
        header->_pad[0] = header->_pad[1] = header->_pad[2] = 0;
        if (!volumes.volumes.empty())
        {
            auto* dst = reinterpret_cast<FogVolumeData*>(
                static_cast<u8*>(region.mappedPtr) + sizeof(FogVolumeSSBOHeader));
            std::memcpy(dst, volumes.volumes.data(), volumes.volumes.size() * sizeof(FogVolumeData));
        }
        heap.FlushRegion(region);
        m_LastFogVolumeRegion = region;
        return region;
    }

    void VolumetricSubsystem::WriteInjectScatterView(ViewResources& vr, FrameTargets& targets)
    {
        LH_PROFILE_FUNCTION();
        // Stable across frames: b0 (3D noise sampler), b1 (volInScatter storage write), b6 (scene depth). SSBOs b2-b5
        // rewrite per frame in WriteInjectScatterPerFrame.
        if (m_InjectScatterDescLayout == VK_NULL_HANDLE) return;
        if (!vr.volInScatter) return;

        VkDevice device = VulkanContext::Get().GetDevice();
        auto vkScat = std::static_pointer_cast<VKTexture>(vr.volInScatter);

        VkDescriptorImageInfo noiseInfo{};
        if (m_NoiseTexture && m_NoiseSampler)
        {
            noiseInfo.imageView   = std::static_pointer_cast<VKTexture>(m_NoiseTexture)->GetImageView();
            noiseInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            noiseInfo.sampler     = m_NoiseSampler;
        }
        VkDescriptorImageInfo scatInfo{};
        scatInfo.imageView   = vkScat->GetImageView();
        scatInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        VkDescriptorImageInfo depthInfo{};
        if (auto depthTex = targets.GetSceneDepth())
        {
            depthInfo.imageView   = std::static_pointer_cast<VKTexture>(depthTex)->GetImageView();
            depthInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            depthInfo.sampler     = m_Sampler;
        }

        VkWriteDescriptorSet writes[3 * MAX_FRAMES_IN_FLIGHT]{};
        u32 w = 0;
        for (u32 i = 0; i < MAX_FRAMES_IN_FLIGHT; ++i)
        {
            VkDescriptorSet set = vr.volInjectScatterDescSet[i];
            if (set != VK_NULL_HANDLE && depthInfo.sampler)
            {
                writes[w] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
                writes[w].dstSet          = set;
                writes[w].dstBinding      = 6;
                writes[w].descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                writes[w].descriptorCount = 1;
                writes[w].pImageInfo      = &depthInfo;
                ++w;
            }
            if (set == VK_NULL_HANDLE) continue;
            if (noiseInfo.sampler)
            {
                writes[w] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
                writes[w].dstSet          = set;
                writes[w].dstBinding      = 0;
                writes[w].descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                writes[w].descriptorCount = 1;
                writes[w].pImageInfo      = &noiseInfo;
                ++w;
            }
            writes[w] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
            writes[w].dstSet          = set;
            writes[w].dstBinding      = 1;
            writes[w].descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            writes[w].descriptorCount = 1;
            writes[w].pImageInfo      = &scatInfo;
            ++w;
        }
        vkUpdateDescriptorSets(device, w, writes, 0, nullptr);
    }

    bool VolumetricSubsystem::WriteInjectScatterPerFrame(const Memory::GPUSubRegion& lightSSBORegion,
                                                         const Memory::GPUSubRegion& clusterGridRegion,
                                                         const Memory::GPUSubRegion& lightIndexRegion,
                                                         const Memory::GPUSubRegion& fogVolumeRegion)
    {
        LH_PROFILE_FUNCTION();
        const u32 frameAbs = static_cast<u32>(Renderer::GetFrameData()->GetRenderFrameIndex());
        const u32 slot     = frameAbs % MAX_FRAMES_IN_FLIGHT;

        ViewResources* vr = m_Pipeline->GetCurrentViewResources();
        if (!vr || vr->volInjectScatterDescSet[slot] == VK_NULL_HANDLE) return false;
        // A missing region would leave a binding pointing at an earlier frame's tagged-heap page: skip the chain.
        if (!lightSSBORegion.buffer || !clusterGridRegion.buffer || !lightIndexRegion.buffer || !fogVolumeRegion.buffer)
            return false;

        VkDescriptorBufferInfo lightBi{ lightSSBORegion.buffer,   lightSSBORegion.offset,   lightSSBORegion.size   };
        VkDescriptorBufferInfo gridBi { clusterGridRegion.buffer, clusterGridRegion.offset, clusterGridRegion.size };
        VkDescriptorBufferInfo indexBi{ lightIndexRegion.buffer,  lightIndexRegion.offset,  lightIndexRegion.size  };
        VkDescriptorBufferInfo fogBi  { fogVolumeRegion.buffer,   fogVolumeRegion.offset,   fogVolumeRegion.size   };

        VkWriteDescriptorSet writes[4]{};
        const VkDescriptorBufferInfo* infos[4] = { &lightBi, &gridBi, &indexBi, &fogBi };
        for (u32 i = 0; i < 4; ++i)
        {
            writes[i] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
            writes[i].dstSet          = vr->volInjectScatterDescSet[slot];
            writes[i].dstBinding      = 2 + i;
            writes[i].descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            writes[i].descriptorCount = 1;
            writes[i].pBufferInfo     = infos[i];
        }
        vkUpdateDescriptorSets(VulkanContext::Get().GetDevice(), 4, writes, 0, nullptr);
        return true;
    }

    void VolumetricSubsystem::WriteIntegrateView(ViewResources& vr)
    {
        LH_PROFILE_FUNCTION();
        // b1 (volInScatter storage write) is stable; b0 (filtered history) follows parity in WriteIntegratePerFrame.
        if (m_IntegrateDescLayout == VK_NULL_HANDLE) return;
        if (!vr.volInScatter) return;

        VkDevice device = VulkanContext::Get().GetDevice();
        auto vkScat = std::static_pointer_cast<VKTexture>(vr.volInScatter);
        VkDescriptorImageInfo scatInfo{};
        scatInfo.imageView   = vkScat->GetImageView();
        scatInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;

        VkWriteDescriptorSet writes[MAX_FRAMES_IN_FLIGHT]{};
        u32 w = 0;
        for (u32 i = 0; i < MAX_FRAMES_IN_FLIGHT; ++i)
        {
            VkDescriptorSet set = vr.volIntegrateDescSet[i];
            if (set == VK_NULL_HANDLE) continue;
            writes[w] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
            writes[w].dstSet          = set;
            writes[w].dstBinding      = 1;
            writes[w].descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            writes[w].descriptorCount = 1;
            writes[w].pImageInfo      = &scatInfo;
            ++w;
        }
        vkUpdateDescriptorSets(device, w, writes, 0, nullptr);
    }

    // The resolve's output this frame: parity 0 writes HistB, parity 1 writes HistA.
    static std::shared_ptr<Texture> CurrentFogHistory(const ViewResources& vr)
    {
        return (vr.history.Parity() != 0u) ? vr.volInScatterHistA : vr.volInScatterHistB;
    }

    void VolumetricSubsystem::WriteIntegratePerFrame(ViewResources& vr, u32 frameAbs)
    {
        LH_PROFILE_FUNCTION();
        if (m_IntegrateDescLayout == VK_NULL_HANDLE) return;
        if (!vr.volInScatterHistA || !vr.volInScatterHistB) return;
        const u32 slot = frameAbs % MAX_FRAMES_IN_FLIGHT;
        if (vr.volIntegrateDescSet[slot] == VK_NULL_HANDLE) return;

        VkDescriptorImageInfo info{};
        info.imageView   = std::static_pointer_cast<VKTexture>(CurrentFogHistory(vr))->GetImageView();
        info.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        info.sampler     = m_Sampler;
        VkWriteDescriptorSet write{ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
        write.dstSet          = vr.volIntegrateDescSet[slot];
        write.dstBinding      = 0;
        write.descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        write.descriptorCount = 1;
        write.pImageInfo      = &info;
        vkUpdateDescriptorSets(VulkanContext::Get().GetDevice(), 1, &write, 0, nullptr);
    }

    void VolumetricSubsystem::WriteResolveView(ViewResources& vr)
    {
        LH_PROFILE_FUNCTION();
        // Only b0 (scratch sampler) is stable. b1 (prev resolved sampler) + b2 (curr resolved
        // storage) parity-rewrite per frame to ping-pong HistA / HistB.
        if (m_ResolveDescLayout == VK_NULL_HANDLE) return;
        if (!vr.volInScatter) return;

        VkDevice device = VulkanContext::Get().GetDevice();
        auto vkScratch = std::static_pointer_cast<VKTexture>(vr.volInScatter);

        VkDescriptorImageInfo scratchInfo{};
        scratchInfo.imageView   = vkScratch->GetImageView();
        scratchInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        scratchInfo.sampler     = m_Sampler;

        VkWriteDescriptorSet writes[MAX_FRAMES_IN_FLIGHT]{};
        u32 w = 0;
        for (u32 i = 0; i < MAX_FRAMES_IN_FLIGHT; ++i)
        {
            VkDescriptorSet set = vr.volResolveDescSet[i];
            if (set == VK_NULL_HANDLE) continue;
            writes[w] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
            writes[w].dstSet          = set;
            writes[w].dstBinding      = 0;
            writes[w].descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            writes[w].descriptorCount = 1;
            writes[w].pImageInfo      = &scratchInfo;
            ++w;
        }
        vkUpdateDescriptorSets(device, w, writes, 0, nullptr);
    }

    void VolumetricSubsystem::WriteResolvePerFrame(ViewResources& vr, u32 frameAbs)
    {
        LH_PROFILE_FUNCTION();
        if (m_ResolveDescLayout == VK_NULL_HANDLE) return;
        if (!vr.volInScatterHistA || !vr.volInScatterHistB) return;

        const u32 slot    = frameAbs % MAX_FRAMES_IN_FLIGHT;
        const bool parity = vr.history.Parity() != 0u;
        if (vr.volResolveDescSet[slot] == VK_NULL_HANDLE) return;

        // parity=0: read HistA as prev, write HistB as curr. parity=1: swap.
        auto vkPrev = std::static_pointer_cast<VKTexture>(
            parity ? vr.volInScatterHistB : vr.volInScatterHistA);
        auto vkCurr = std::static_pointer_cast<VKTexture>(
            parity ? vr.volInScatterHistA : vr.volInScatterHistB);

        VkDescriptorImageInfo prevInfo{};
        prevInfo.imageView   = vkPrev->GetImageView();
        prevInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        prevInfo.sampler     = m_Sampler;

        VkDescriptorImageInfo currInfo{};
        currInfo.imageView   = vkCurr->GetImageView();
        currInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;

        VkWriteDescriptorSet writes[2]{};
        writes[0] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
        writes[0].dstSet          = vr.volResolveDescSet[slot];
        writes[0].dstBinding      = 1;
        writes[0].descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        writes[0].descriptorCount = 1;
        writes[0].pImageInfo      = &prevInfo;
        writes[1] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
        writes[1].dstSet          = vr.volResolveDescSet[slot];
        writes[1].dstBinding      = 2;
        writes[1].descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        writes[1].descriptorCount = 1;
        writes[1].pImageInfo      = &currInfo;
        vkUpdateDescriptorSets(VulkanContext::Get().GetDevice(), 2, writes, 0, nullptr);
    }

    void VolumetricSubsystem::WriteCompositeView(ViewResources& vr, FrameTargets& targets)
    {
        LH_PROFILE_FUNCTION();
        // b0 (sceneDepth) + b2 (blueNoise) are stable per-view. b1 (in-scatter sampler) rewrites
        // each frame in WriteCompositePerFrame (the integrated atlas).
        if (m_CompositeDescLayout == VK_NULL_HANDLE) return;

        auto sceneDepthTex = targets.GetSceneDepth();
        if (!sceneDepthTex) return;

        VkDevice device = VulkanContext::Get().GetDevice();
        auto vkDepth = std::static_pointer_cast<VKTexture>(sceneDepthTex);

        VkDescriptorImageInfo depthInfo{};
        depthInfo.imageView   = vkDepth->GetImageView();
        depthInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        depthInfo.sampler     = m_Sampler;

        VkDescriptorImageInfo blueInfo{};
        const bool haveBlue = (m_BlueNoise2D && m_BlueNoiseSampler);
        if (haveBlue)
        {
            blueInfo.imageView   = std::static_pointer_cast<VKTexture>(m_BlueNoise2D)->GetImageView();
            blueInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            blueInfo.sampler     = m_BlueNoiseSampler;
        }

        VkWriteDescriptorSet writes[2 * MAX_FRAMES_IN_FLIGHT]{};
        u32 w = 0;
        for (u32 i = 0; i < MAX_FRAMES_IN_FLIGHT; ++i)
        {
            VkDescriptorSet set = vr.volCompositeDescSet[i];
            if (set == VK_NULL_HANDLE) continue;
            writes[w] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
            writes[w].dstSet          = set;
            writes[w].dstBinding      = 0;
            writes[w].descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            writes[w].descriptorCount = 1;
            writes[w].pImageInfo      = &depthInfo;
            ++w;
            if (haveBlue)
            {
                writes[w] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
                writes[w].dstSet          = set;
                writes[w].dstBinding      = 2;
                writes[w].descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                writes[w].descriptorCount = 1;
                writes[w].pImageInfo      = &blueInfo;
                ++w;
            }
        }
        vkUpdateDescriptorSets(device, w, writes, 0, nullptr);
    }

    void VolumetricSubsystem::WriteCompositePerFrame(ViewResources& vr, FrameTargets& /*targets*/, u32 frameAbs)
    {
        LH_PROFILE_FUNCTION();
        if (m_CompositeDescLayout == VK_NULL_HANDLE) return;
        if (!vr.volInScatter) return;

        const u32 slot = frameAbs % MAX_FRAMES_IN_FLIGHT;
        if (vr.volCompositeDescSet[slot] == VK_NULL_HANDLE) return;

        // The integrated atlas (integrate's output this frame).
        auto vkScat = std::static_pointer_cast<VKTexture>(vr.volInScatter);

        VkDescriptorImageInfo scatInfo{};
        scatInfo.imageView   = vkScat->GetImageView();
        scatInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        scatInfo.sampler     = m_Sampler;

        VkWriteDescriptorSet write{ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
        write.dstSet          = vr.volCompositeDescSet[slot];
        write.dstBinding      = 1;
        write.descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        write.descriptorCount = 1;
        write.pImageInfo      = &scatInfo;
        vkUpdateDescriptorSets(VulkanContext::Get().GetDevice(), 1, &write, 0, nullptr);
    }

    RG::ResourceHandle VolumetricSubsystem::AddCompositePass(RG::RenderGraph& rg,
                                                              RG::ResourceHandle sceneColor,
                                                              RG::ResourceHandle sceneDepth,
                                                              RG::ResourceHandle resolvedInScatter)
    {
        LH_PROFILE_FUNCTION();
        if (!m_CompositePipeline) return sceneColor;

        struct CompositeData {
            RG::ResourceHandle color;
            RG::ResourceHandle depth;
            RG::ResourceHandle inScatter;
        };
        RG::ResourceHandle outputHandle;

        rg.AddPass<CompositeData>("VolumetricComposite",
            [&, sceneColor, sceneDepth, resolvedInScatter](CompositeData& data, RG::RenderPassBuilder& builder)
            {
                data.color = builder.Write(sceneColor,
                    VK_ATTACHMENT_LOAD_OP_LOAD, VK_ATTACHMENT_STORE_OP_STORE);
                data.depth = builder.Read(sceneDepth);
                // Sampler-binding 1 of the composite descriptor; declaring the read makes RG emit
                // the GENERAL -> SHADER_READ_ONLY transition after resolve's storage write.
                if (resolvedInScatter.IsValid())
                    data.inScatter = builder.Read(resolvedInScatter);
                outputHandle = data.color;
            },
            [this](CompositeData& /*data*/, RG::RenderPassContext& ctx)
            {
                auto& sys = m_Pipeline->GetSystem();
                const auto* view = m_Pipeline->GetCurrentView();
                ViewResources* vr = m_Pipeline->GetCurrentViewResources();

                sys.GetFrameDebugger().BeginCapturePass(ctx.passIndex, "VolumetricComposite",
                    "SceneColor", false,
                    { "volumetric_composite", 0, VK_CULL_MODE_NONE, VK_POLYGON_MODE_FILL, false, false, false, false });

                const u32 slot = static_cast<u32>(Renderer::GetFrameData()->GetRenderFrameIndex()) % MAX_FRAMES_IN_FLIGHT;
                if (!m_CompositePipeline || vr->volCompositeDescSet[slot] == VK_NULL_HANDLE)
                {
                    sys.GetFrameDebugger().EndCapturePass();
                    return;
                }

                VkCommandBuffer cmd = ctx.commandBuffer;
                m_CompositePipeline->Bind(cmd);

                VkDescriptorSet sets[2] = {
                    vr->globalDescriptorSet[slot],
                    vr->volCompositeDescSet[slot],
                };
                vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                    m_CompositePipeline->GetLayout(), 0, 2, sets, 0, nullptr);

                u32 w = view->targets->GetSceneColor()->GetWidth();
                u32 h = view->targets->GetSceneColor()->GetHeight();
                VkViewport vp{}; vp.width = (float)w; vp.height = (float)h; vp.maxDepth = 1.0f;
                vkCmdSetViewport(cmd, 0, 1, &vp);
                VkRect2D sc{}; sc.extent = { w, h };
                vkCmdSetScissor(cmd, 0, 1, &sc);
                vkCmdDraw(cmd, 3, 1, 0, 0);

                ObjectPushConstants dummyPC{};
                sys.GetFrameDebugger().CaptureDrawCall("VolumetricComposite", "FullscreenTriangle",
                    "VolumetricComposite", 0, 0, dummyPC,
                    { "volumetric_composite", 0, VK_CULL_MODE_NONE, VK_POLYGON_MODE_FILL, false, false, false, false });
                sys.GetFrameDebugger().EndCapturePass();
            });
        return outputHandle;
    }

    RG::ResourceHandle VolumetricSubsystem::AddIntegratePass(RG::RenderGraph& rg, RG::ResourceHandle filtered,
                                                             RG::ResourceHandle scratch)
    {
        LH_PROFILE_FUNCTION();
        struct IntegrateData
        {
            RG::ResourceHandle filtered;
            RG::ResourceHandle inScatter;
        };
        RG::ResourceHandle outputHandle;
        // The grid the UBO carries this frame (ubo.fogGrid), captured now rather than re-read when the pass records.
        ViewResources* gvr = m_Pipeline->GetCurrentViewResources();
        const Vec4 grid = Volumetric::FogGrid(m_Pipeline->GetSystem().GetVolumetricSettings(),
                                              m_Pipeline->GetCurrentView()->camera.farZ, gvr ? gvr->volDimZ : 0u);

        rg.AddComputePass<IntegrateData>("VolumetricIntegrate", RG::QueueFamily::AsyncCompute,
            [&, filtered, scratch](IntegrateData& data, RG::RenderPassBuilder& builder)
            {
                // Reuse the resolve's and inject's ResourceNodes (no fresh ImportResource: the RG re-import hazard).
                // volInScatter held the raw inject output the resolve just read; integrate overwrites it in place.
                data.filtered  = builder.ReadStorageImage(filtered);
                data.inScatter = builder.WriteStorageImage(scratch);
                outputHandle   = data.inScatter;
            },
            [this, grid](IntegrateData& /*data*/, RG::RenderPassContext& ctx)
            {
                VkCommandBuffer cmd = ctx.commandBuffer;
                auto& sys = m_Pipeline->GetSystem();
                ViewResources* vr = m_Pipeline->GetCurrentViewResources();

                sys.GetFrameDebugger().BeginCapturePass(ctx.passIndex, "VolumetricIntegrate",
                    "VolInScatter", false,
                    { "volumetric_integrate", 0, 0, VK_POLYGON_MODE_FILL, false, false, false, false });

                const u32 frameAbs = static_cast<u32>(Renderer::GetFrameData()->GetRenderFrameIndex());
                const u32 slot     = frameAbs % MAX_FRAMES_IN_FLIGHT;

                if (!m_IntegratePipeline || vr->volIntegrateDescSet[slot] == VK_NULL_HANDLE)
                {
                    sys.GetFrameDebugger().EndCapturePass();
                    return;
                }

                m_IntegratePipeline->Bind(cmd);
                vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                    m_IntegratePipeline->GetLayout(), 0, 1, &vr->volIntegrateDescSet[slot], 0, nullptr);

                IntegratePC pc{};
                const CameraParams& cam = m_Pipeline->GetCurrentView()->camera;
                // tan(half-FOV) per axis; an orthographic camera (w row 0,0,0,1) has parallel rays.
                const bool ortho = cam.projection[3][3] == 1.0f;
                pc.grid    = grid;
                pc.tanHalf = Vec4(ortho ? 0.0f : 1.0f / Math::Max(cam.projection[0][0], 1e-6f),
                                  ortho ? 0.0f : 1.0f / Math::Max(cam.projection[1][1], 1e-6f), 0.0f, 0.0f);
                pc.volDimX = vr->volDimX; pc.volDimY = vr->volDimY; pc.volDimZ = vr->volDimZ;
                vkCmdPushConstants(cmd, m_IntegratePipeline->GetLayout(),
                    VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(IntegratePC), &pc);

                // 2D dispatch over (x, y); each thread walks the full Z column.
                const u32 groupX = (vr->volDimX + 7) / 8;
                const u32 groupY = (vr->volDimY + 7) / 8;
                vkCmdDispatch(cmd, groupX, groupY, 1);

                sys.GetFrameDebugger().CaptureComputeDispatch("VolumetricIntegrate",
                    "volumetric_integrate", groupX, groupY, 1);
                sys.GetFrameDebugger().EndCapturePass();
            });
        return outputHandle;
    }

    RG::ResourceHandle VolumetricSubsystem::AddResolvePass(RG::RenderGraph& rg,
                                                           RG::ResourceHandle scratchInScatter)
    {
        LH_PROFILE_FUNCTION();
        struct ResolveData
        {
            RG::ResourceHandle scratch;   // this frame's raw inject sample
            RG::ResourceHandle resolved;  // writes blended-with-prev result
        };
        RG::ResourceHandle outputHandle;
        ViewResources* hvr = m_Pipeline->GetCurrentViewResources();
        const u32 historyValid = hvr && hvr->history.Valid(HistoryChannel::Fog) ? 1u : 0u;
        if (hvr) hvr->history.Written(HistoryChannel::Fog);

        rg.AddComputePass<ResolveData>("VolumetricResolve", RG::QueueFamily::AsyncCompute,
            [&, this, scratchInScatter](ResolveData& data, RG::RenderPassBuilder& builder)
            {
                ViewResources* vr = m_Pipeline->GetCurrentViewResources();
                const u32 frameAbs = static_cast<u32>(Renderer::GetFrameData()->GetRenderFrameIndex());
                const bool parity  = vr->history.Parity() != 0u;

                // Scratch comes from the inject: same ResourceNode, so no re-import hazard.
                data.scratch = builder.ReadStorageImage(scratchInScatter);

                // History ping-pong: two distinct VkImages, two distinct nodes per frame. Prev
                // history sampled at reprojected coord; curr history written at current voxel.
                // Separate physical atlases keep the read + write hazard-free.
                auto vkCurr = std::static_pointer_cast<VKTexture>(
                    parity ? vr->volInScatterHistA : vr->volInScatterHistB);

                RG::TextureDesc desc;
                desc.name   = parity ? "VolInScatterHistA[curr]" : "VolInScatterHistB[curr]";
                desc.width  = vr->volDimX;
                desc.height = vr->volDimY;
                desc.format = RG::TextureFormat::RGBA16_Float;
                data.resolved = rg.ImportResource(desc,
                    (void*)vkCurr->GetImage(), (void*)vkCurr->GetImageView(),
                    RG::ResourceState::Undefined);
                data.resolved = builder.WriteStorageImage(data.resolved);
                outputHandle = data.resolved;
            },
            [this, historyValid](ResolveData& /*data*/, RG::RenderPassContext& ctx)
            {
                VkCommandBuffer cmd = ctx.commandBuffer;
                auto& sys = m_Pipeline->GetSystem();
                ViewResources* vr = m_Pipeline->GetCurrentViewResources();

                sys.GetFrameDebugger().BeginCapturePass(ctx.passIndex, "VolumetricResolve",
                    "VolInScatterHistA", false,
                    { "volumetric_resolve", 0, 0, VK_POLYGON_MODE_FILL, false, false, false, false });

                const u32 frameAbs = static_cast<u32>(Renderer::GetFrameData()->GetRenderFrameIndex());
                const u32 slot     = frameAbs % MAX_FRAMES_IN_FLIGHT;

                if (!m_ResolvePipeline || vr->volResolveDescSet[slot] == VK_NULL_HANDLE)
                {
                    sys.GetFrameDebugger().EndCapturePass();
                    return;
                }

                m_ResolvePipeline->Bind(cmd);
                VkDescriptorSet sets[2] = {
                    vr->globalDescriptorSet[slot],
                    vr->volResolveDescSet[slot],
                };
                vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                    m_ResolvePipeline->GetLayout(), 0, 2, sets, 0, nullptr);

                ResolvePC pc{};
                pc.invView = Math::Inverse(m_Pipeline->GetCurrentView()->camera.view);
                pc.volDimX = vr->volDimX; pc.volDimY = vr->volDimY; pc.volDimZ = vr->volDimZ;
                pc.historyValid = historyValid;
                vkCmdPushConstants(cmd, m_ResolvePipeline->GetLayout(),
                    VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(ResolvePC), &pc);

                const u32 groupX = (vr->volDimX + 7) / 8;
                const u32 groupY = (vr->volDimY + 7) / 8;
                const u32 groupZ = (vr->volDimZ + 3) / 4;
                vkCmdDispatch(cmd, groupX, groupY, groupZ);

                sys.GetFrameDebugger().CaptureComputeDispatch("VolumetricResolve",
                    "volumetric_resolve", groupX, groupY, groupZ);
                sys.GetFrameDebugger().EndCapturePass();
            });
        return outputHandle;
    }

    RG::ResourceHandle VolumetricSubsystem::AddInjectScatterPass(RG::RenderGraph& rg, RG::ResourceHandle sceneDepth)
    {
        LH_PROFILE_FUNCTION();
        struct ScatterData
        {
            RG::ResourceHandle inScatter;
            RG::ResourceHandle depth;
        };
        RG::ResourceHandle outputHandle;

        rg.AddComputePass<ScatterData>("VolumetricInjectScatter", RG::QueueFamily::AsyncCompute,
            [&, this, sceneDepth](ScatterData& data, RG::RenderPassBuilder& builder)
            {
                ViewResources* vr = m_Pipeline->GetCurrentViewResources();
                // ReadStorageImage = compute-stage read; the sampler descriptor sees SHADER_READ_ONLY (as rt_sun_shadows).
                if (sceneDepth.IsValid()) data.depth = builder.ReadStorageImage(sceneDepth);
                RG::TextureDesc descS;
                descS.name   = "VolInScatter";
                descS.width  = vr->volDimX;
                descS.height = vr->volDimY;
                descS.format = RG::TextureFormat::RGBA16_Float;
                auto vkScat    = std::static_pointer_cast<VKTexture>(vr->volInScatter);
                data.inScatter = rg.ImportResource(descS,
                    (void*)vkScat->GetImage(), (void*)vkScat->GetImageView(),
                    RG::ResourceState::Undefined);
                data.inScatter = builder.WriteStorageImage(data.inScatter);
                outputHandle = data.inScatter;
            },
            [this](ScatterData& /*data*/, RG::RenderPassContext& ctx)
            {
                VkCommandBuffer cmd = ctx.commandBuffer;
                auto& sys = m_Pipeline->GetSystem();
                ViewResources* vr = m_Pipeline->GetCurrentViewResources();

                sys.GetFrameDebugger().BeginCapturePass(ctx.passIndex, "VolumetricInjectScatter",
                    "VolInScatter", false,
                    { "volumetric_inject_scatter", 0, 0, VK_POLYGON_MODE_FILL, false, false, false, false });

                const u32 frameAbs = static_cast<u32>(Renderer::GetFrameData()->GetRenderFrameIndex());
                const u32 slot     = frameAbs % MAX_FRAMES_IN_FLIGHT;

                if (!m_InjectScatterPipeline || vr->volInjectScatterDescSet[slot] == VK_NULL_HANDLE)
                {
                    sys.GetFrameDebugger().EndCapturePass();
                    return;
                }

                // Fog visibility reads the TLAS via rayQuery -> order the per-frame TLAS build (same AsyncCompute
                // primary, registered earlier) before this dispatch. dstStage = COMPUTE_SHADER (NOT RAY_TRACING:
                // rayQuery runs in compute; a RAY_TRACING dst here is a TDR trap).
                {
                    VkMemoryBarrier2 asBarrier{ VK_STRUCTURE_TYPE_MEMORY_BARRIER_2 };
                    asBarrier.srcStageMask  = VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR;
                    asBarrier.srcAccessMask = VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
                    asBarrier.dstStageMask  = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
                    asBarrier.dstAccessMask = VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR;
                    VkDependencyInfo asDep{ VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
                    asDep.memoryBarrierCount = 1;
                    asDep.pMemoryBarriers    = &asBarrier;
                    vkCmdPipelineBarrier2(cmd, &asDep);
                }

                m_InjectScatterPipeline->Bind(cmd);
                // Sets 0-1 (global, scatter state) then Sets 3-4 (Material, bindless): two binds straddle
                // the empty Set 2 (Set 3/4 feed the cutout alpha test of every visibility ray).
                VkDescriptorSet sets01[2] = {
                    vr->globalDescriptorSet[slot],
                    vr->volInjectScatterDescSet[slot],
                };
                vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                    m_InjectScatterPipeline->GetLayout(), 0, 2, sets01, 0, nullptr);
                VkDescriptorSet sets34[2] = {
                    MaterialSystem::GetDescriptorSet(slot),
                    VulkanContext::Get().GetBindlessSet().GetSet(),
                };
                vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                    m_InjectScatterPipeline->GetLayout(), 3, 2, sets34, 0, nullptr);

                InjectPC pc{};
                pc.invView      = Math::Inverse(m_Pipeline->GetCurrentView()->camera.view);
                pc.volDimX = vr->volDimX; pc.volDimY = vr->volDimY; pc.volDimZ = vr->volDimZ;
                pc.geomTableBDA = m_Pipeline->GetRt().GetGeometryTableBDA();
                vkCmdPushConstants(cmd, m_InjectScatterPipeline->GetLayout(),
                    VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(InjectPC), &pc);

                const u32 groupX = (vr->volDimX + 7) / 8;
                const u32 groupY = (vr->volDimY + 7) / 8;
                const u32 groupZ = (vr->volDimZ + 3) / 4;
                vkCmdDispatch(cmd, groupX, groupY, groupZ);

                sys.GetFrameDebugger().CaptureComputeDispatch("VolumetricInjectScatter",
                    "volumetric_inject_scatter", groupX, groupY, groupZ);
                sys.GetFrameDebugger().EndCapturePass();
            });
        return outputHandle;
    }

    void VolumetricSubsystem::WriteVizView(ViewResources& vr, FrameTargets& targets)
    {
        LH_PROFILE_FUNCTION();
        // Stable: b0 (sceneDepth sampler), b2 (integrated volInScatter). b1 (filtered history) follows ping-pong
        // parity, rewritten in WriteVizPerFrame.
        if (m_VizDescLayout == VK_NULL_HANDLE) return;
        auto sceneDepthTex = targets.GetSceneDepth();
        if (!sceneDepthTex || !vr.volInScatter) return;

        VkDevice device = VulkanContext::Get().GetDevice();
        auto vkDepth = std::static_pointer_cast<VKTexture>(sceneDepthTex);
        auto vkDens  = std::static_pointer_cast<VKTexture>(vr.volInScatter);

        VkDescriptorImageInfo depthInfo{};
        depthInfo.imageView   = vkDepth->GetImageView();
        depthInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        depthInfo.sampler     = m_Sampler;
        VkDescriptorImageInfo densInfo{};
        densInfo.imageView   = vkDens->GetImageView();
        densInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        densInfo.sampler     = m_Sampler;

        VkWriteDescriptorSet writes[2 * MAX_FRAMES_IN_FLIGHT]{};
        u32 w = 0;
        for (u32 i = 0; i < MAX_FRAMES_IN_FLIGHT; ++i)
        {
            VkDescriptorSet set = vr.volVizDescSet[i];
            if (set == VK_NULL_HANDLE) continue;
            writes[w] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
            writes[w].dstSet          = set;
            writes[w].dstBinding      = 0;
            writes[w].descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            writes[w].descriptorCount = 1;
            writes[w].pImageInfo      = &depthInfo;
            ++w;
            writes[w] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
            writes[w].dstSet          = set;
            writes[w].dstBinding      = 2;
            writes[w].descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            writes[w].descriptorCount = 1;
            writes[w].pImageInfo      = &densInfo;
            ++w;
        }
        vkUpdateDescriptorSets(device, w, writes, 0, nullptr);
    }

    void VolumetricSubsystem::WriteVizPerFrame(ViewResources& vr, u32 frameAbs)
    {
        LH_PROFILE_FUNCTION();
        if (m_VizDescLayout == VK_NULL_HANDLE) return;
        if (!vr.volInScatterHistA || !vr.volInScatterHistB) return;

        const u32 slot = frameAbs % MAX_FRAMES_IN_FLIGHT;
        if (vr.volVizDescSet[slot] == VK_NULL_HANDLE) return;

        // The resolve's output this frame (sigma_t in .a).
        auto vkScat = std::static_pointer_cast<VKTexture>(CurrentFogHistory(vr));

        VkDescriptorImageInfo scatInfo{};
        scatInfo.imageView   = vkScat->GetImageView();
        scatInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        scatInfo.sampler     = m_Sampler;

        VkWriteDescriptorSet write{ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
        write.dstSet          = vr.volVizDescSet[slot];
        write.dstBinding      = 1;
        write.descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        write.descriptorCount = 1;
        write.pImageInfo      = &scatInfo;
        vkUpdateDescriptorSets(VulkanContext::Get().GetDevice(), 1, &write, 0, nullptr);
    }

    RG::ResourceHandle VolumetricSubsystem::AddVizPass(RG::RenderGraph& rg,
                                                       RG::ResourceHandle ldrInput,
                                                       RG::ResourceHandle density,
                                                       RG::ResourceHandle inScatter,
                                                       RG::ResourceHandle sceneDepth,
                                                       u32 mode)
    {
        LH_PROFILE_FUNCTION();
        if (!m_VizPipeline) return ldrInput;

        struct VizData {
            RG::ResourceHandle output;
            RG::ResourceHandle depth;
            RG::ResourceHandle density;
            RG::ResourceHandle inScatter;
        };
        RG::ResourceHandle outputHandle;

        rg.AddPass<VizData>("VolumetricVizPass",
            [&, ldrInput, sceneDepth, density, inScatter](VizData& d, RG::RenderPassBuilder& builder)
            {
                VkClearValue clearVal{ { { 0.f, 0.f, 0.f, 1.f } } };
                d.output = builder.Write(ldrInput, VK_ATTACHMENT_LOAD_OP_LOAD,
                                                   VK_ATTACHMENT_STORE_OP_STORE, clearVal);
                d.depth  = builder.Read(sceneDepth);
                // Both atlases sampled via descriptors; RG MUST know so it emits the
                // GENERAL -> SHADER_READ_ONLY transitions (see arch/rendering-pipeline.md re-import hazard).
                if (density.IsValid())   d.density   = builder.Read(density);
                if (inScatter.IsValid()) d.inScatter = builder.Read(inScatter);
                outputHandle = d.output;
            },
            [this, mode](VizData&, RG::RenderPassContext& ctx)
            {
                auto& sys = m_Pipeline->GetSystem();
                const auto* view = m_Pipeline->GetCurrentView();
                ViewResources* vr = m_Pipeline->GetCurrentViewResources();

                sys.GetFrameDebugger().BeginCapturePass(ctx.passIndex, "VolumetricVizPass",
                    "LDROutput", false,
                    { "volumetric_viz", 0, VK_CULL_MODE_NONE, VK_POLYGON_MODE_FILL, false, false, false, false });

                const u32 slot = static_cast<u32>(Renderer::GetFrameData()->GetRenderFrameIndex()) % MAX_FRAMES_IN_FLIGHT;
                if (!vr || vr->volVizDescSet[slot] == VK_NULL_HANDLE ||
                    vr->globalDescriptorSet[slot] == VK_NULL_HANDLE)
                {
                    sys.GetFrameDebugger().EndCapturePass();
                    return;
                }

                VkCommandBuffer cmd = ctx.commandBuffer;
                m_VizPipeline->Bind(cmd);
                VkDescriptorSet sets[2] = {
                    vr->globalDescriptorSet[slot],
                    vr->volVizDescSet[slot],
                };
                vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                    m_VizPipeline->GetLayout(), 0, 2, sets, 0, nullptr);

                const auto& vs = sys.GetVolumetricSettings();
                struct VizPC { u32 mode; f32 scale; f32 overlayAlpha; } pc{};
                pc.mode         = mode;
                pc.scale        = (mode == 0u) ? vs.vizScaleDensity : vs.vizScaleInScatter;
                pc.overlayAlpha = vs.vizOpacity;
                vkCmdPushConstants(cmd, m_VizPipeline->GetLayout(),
                                   VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(VizPC), &pc);

                u32 w = view->targets->GetLDROutput()->GetWidth();
                u32 h = view->targets->GetLDROutput()->GetHeight();
                VkViewport vp{}; vp.width = (f32)w; vp.height = (f32)h; vp.maxDepth = 1.0f;
                vkCmdSetViewport(cmd, 0, 1, &vp);
                VkRect2D sc{}; sc.extent = { w, h };
                vkCmdSetScissor(cmd, 0, 1, &sc);
                vkCmdDraw(cmd, 3, 1, 0, 0);

                ObjectPushConstants dummyPC{};
                sys.GetFrameDebugger().CaptureDrawCall("VolumetricVizPass", "FullscreenTriangle",
                    "VolumetricViz", 0, 0, dummyPC,
                    { "volumetric_viz", 0, VK_CULL_MODE_NONE, VK_POLYGON_MODE_FILL, false, false, false, false });
                sys.GetFrameDebugger().EndCapturePass();
            });
        return outputHandle;
    }
}
