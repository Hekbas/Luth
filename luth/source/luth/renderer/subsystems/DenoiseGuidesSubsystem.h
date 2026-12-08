#pragma once

#include "luth/core/types/LuthTypes.h"
#include "luth/renderer/subsystems/IDenoiser.h"
#include "luth/renderer/backend/vulkan/VulkanComputePipeline.h"

#include <memory>
#include <string>
#include <vector>

namespace Luth
{
    // Fills the packed half of DenoiseGuides (view Z, normal + roughness) from the slim G-buffer. Runs, and takes memory,
    // only while a denoiser reads it or harness.denoiseGuides asks for it. see arch/rendering-pipeline.md
    class DenoiseGuidesSubsystem
    {
    public:
        void Init(RenderPipeline& pipeline);
        void Shutdown();
        bool OnShaderReloaded(const std::string& name, const std::vector<u32>& spv);

        VkDescriptorSetLayout GetSetLayout() const { return m_SetLayout; }
        void WriteView(ViewResources& vr, FrameTargets& targets);

        // Sets guides.viewZ and guides.normalRoughness; leaves them invalid when the pass cannot run.
        void AddPass(RG::RenderGraph& rg, DenoiseGuides& guides);

    private:
        void BuildPipeline(const std::vector<u32>& spv);

        RenderPipeline*                    m_Pipeline  = nullptr;
        std::unique_ptr<VKComputePipeline> m_PackPipeline;
        VkDescriptorSetLayout              m_SetLayout = VK_NULL_HANDLE;   // b0 depth, b1 normal, b2 roughness, b3-b4 out
        VkSampler                          m_Sampler   = VK_NULL_HANDLE;
    };
}
