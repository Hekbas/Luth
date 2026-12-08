#include "luthpch.h"
#include "luth/renderer/subsystems/DenoiseGuidesSubsystem.h"
#include "luth/renderer/RenderPipeline.h"
#include "luth/renderer/Renderer.h"
#include "luth/renderer/FrameTargets.h"
#include "luth/renderer/shader/ShaderLibrary.h"
#include "luth/renderer/backend/vulkan/VulkanContext.h"
#include "luth/renderer/backend/vulkan/VulkanTexture.h"
#include "luth/core/FrameData.h"

namespace Luth
{
    namespace {
        constexpr const char* k_Shader = "denoise_guides.slang";
        constexpr u32 k_Inputs = 3, k_Bindings = 5;

        VkDescriptorType BindingType(u32 binding)
        {
            return binding < k_Inputs ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        }
    }

    void DenoiseGuidesSubsystem::Init(RenderPipeline& pipeline)
    {
        LH_PROFILE_FUNCTION();
        m_Pipeline = &pipeline;
        VkDevice device = VulkanContext::Get().GetDevice();

        VkSamplerCreateInfo sampCI{ VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
        sampCI.addressModeU = sampCI.addressModeV = sampCI.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        vkCreateSampler(device, &sampCI, nullptr, &m_Sampler);

        VkDescriptorSetLayoutBinding b[k_Bindings]{};
        for (u32 i = 0; i < k_Bindings; ++i)
            b[i] = { i, BindingType(i), 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr };
        VkDescriptorSetLayoutCreateInfo ci{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
        ci.bindingCount = k_Bindings; ci.pBindings = b;
        vkCreateDescriptorSetLayout(device, &ci, nullptr, &m_SetLayout);

        auto sh = ShaderLibrary::LoadEngine(std::string("shaders/") + k_Shader);
        if (sh && !sh->GetSpirV().empty()) BuildPipeline(sh->GetSpirV());
        else LH_LOG(Renderer, error, "DenoiseGuidesSubsystem: failed to load {} SPIR-V", k_Shader);
    }

    void DenoiseGuidesSubsystem::BuildPipeline(const std::vector<u32>& spv)
    {
        // An in-flight frame may still bind the old pipeline.
        if (m_PackPipeline) VulkanContext::Get().PushDeletion([p = m_PackPipeline.release()]() { delete p; });
        m_PackPipeline = std::make_unique<VKComputePipeline>(spv,
            std::vector<VkDescriptorSetLayout>{ m_Pipeline->GetGlobal().GetSetLayout(), m_SetLayout },
            std::vector<VkPushConstantRange>{});
    }

    void DenoiseGuidesSubsystem::Shutdown()
    {
        LH_PROFILE_FUNCTION();
        VkDevice device = VulkanContext::Get().GetDevice();
        m_PackPipeline.reset();
        if (m_Sampler)   vkDestroySampler(device, m_Sampler, nullptr);
        if (m_SetLayout) vkDestroyDescriptorSetLayout(device, m_SetLayout, nullptr);
        m_Sampler   = VK_NULL_HANDLE;
        m_SetLayout = VK_NULL_HANDLE;
        m_Pipeline  = nullptr;
    }

    bool DenoiseGuidesSubsystem::OnShaderReloaded(const std::string& name, const std::vector<u32>& spv)
    {
        LH_PROFILE_FUNCTION();
        if (!m_Pipeline || name != k_Shader) return false;
        BuildPipeline(spv);
        return true;
    }

    void DenoiseGuidesSubsystem::WriteView(ViewResources& vr, FrameTargets& targets)
    {
        LH_PROFILE_FUNCTION();
        if (vr.denoiseGuidesDescSet == VK_NULL_HANDLE) return;
        const std::shared_ptr<Texture> tex[k_Bindings] = {
            targets.GetSceneDepth(), targets.GetSlimNormal(), targets.GetSlimRoughness(),
            vr.guideViewZ, vr.guideNormalRoughness };

        VkDescriptorImageInfo info[k_Bindings]{};
        VkWriteDescriptorSet  w[k_Bindings]{};
        for (u32 i = 0; i < k_Bindings; ++i)
        {
            if (!tex[i]) return;
            const bool input = i < k_Inputs;
            info[i] = { input ? m_Sampler : VK_NULL_HANDLE, std::static_pointer_cast<VKTexture>(tex[i])->GetImageView(),
                        input ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL };
            w[i] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
            w[i].dstSet = vr.denoiseGuidesDescSet; w[i].dstBinding = i; w[i].descriptorCount = 1;
            w[i].descriptorType = BindingType(i);  w[i].pImageInfo = &info[i];
        }
        vkUpdateDescriptorSets(VulkanContext::Get().GetDevice(), k_Bindings, w, 0, nullptr);
    }

    void DenoiseGuidesSubsystem::AddPass(RG::RenderGraph& rg, DenoiseGuides& guides)
    {
        LH_PROFILE_FUNCTION();
        ViewResources* vr = m_Pipeline ? m_Pipeline->GetCurrentViewResources() : nullptr;
        if (!vr || !m_PackPipeline || vr->denoiseGuidesDescSet == VK_NULL_HANDLE || !guides.depth.IsValid()
            || !guides.normal.IsValid() || !guides.roughness.IsValid()) return;

        struct GuidesData { RG::ResourceHandle depth, normal, roughness, viewZ, normalRoughness; };
        rg.AddComputePass<GuidesData>("DenoiseGuides", RG::QueueFamily::AsyncCompute,
            [&](GuidesData& data, RG::RenderPassBuilder& builder)
            {
                data.depth     = builder.ReadStorageImage(guides.depth);
                data.normal    = builder.ReadStorageImage(guides.normal);
                data.roughness = builder.ReadStorageImage(guides.roughness);

                auto import = [&](const std::shared_ptr<Texture>& t, const char* name, RG::TextureFormat fmt) {
                    auto vk = std::static_pointer_cast<VKTexture>(t);
                    RG::TextureDesc desc;
                    desc.name   = name;
                    desc.width  = vk->GetWidth();
                    desc.height = vk->GetHeight();
                    desc.format = fmt;
                    return builder.WriteStorageImage(rg.ImportResource(desc, (void*)vk->GetImage(),
                        (void*)vk->GetImageView(), RG::ResourceState::Undefined));
                };
                data.viewZ             = import(vr->guideViewZ, "GuideViewZ", RG::TextureFormat::R32_Float);
                data.normalRoughness   = import(vr->guideNormalRoughness, "GuideNormalRoughness", RG::TextureFormat::RGB10A2_Unorm);
                guides.viewZ           = data.viewZ;
                guides.normalRoughness = data.normalRoughness;
            },
            [this](GuidesData&, RG::RenderPassContext& ctx)
            {
                VkCommandBuffer cmd = ctx.commandBuffer;
                ViewResources*  v   = m_Pipeline->GetCurrentViewResources();
                if (!v || v->denoiseGuidesDescSet == VK_NULL_HANDLE) return;
                const u32 slot = static_cast<u32>(Renderer::GetFrameData()->GetRenderFrameIndex()) % MAX_FRAMES_IN_FLIGHT;

                m_PackPipeline->Bind(cmd);
                VkDescriptorSet sets[2] = { v->globalDescriptorSet[slot], v->denoiseGuidesDescSet };
                vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_PackPipeline->GetLayout(), 0, 2, sets, 0, nullptr);
                vkCmdDispatch(cmd, (v->width + 7) / 8, (v->height + 7) / 8, 1);
            });
    }
}
