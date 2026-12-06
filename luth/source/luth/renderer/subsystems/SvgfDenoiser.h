#pragma once

#include "luth/renderer/subsystems/IDenoiser.h"
#include "luth/renderer/backend/vulkan/VulkanComputePipeline.h"

#include <initializer_list>
#include <memory>
#include <string>
#include <vector>

namespace Luth
{
    struct SvgfSettings;

    // Custom SVGF (Schied 2017), one independent filter chain per signal: reproject -> moments -> a-trous, or a raw
    // copy when the signal's SvgfSettings::enabled is off (the A/B), so the consumer binding never changes. The indirect
    // specular signal reprojects the reflection's virtual image from its hit distance (svgf_spec_reproject); direct
    // specular sits on the surface and follows the motion vectors like the diffuse signals. see arch/rendering-pipeline.md
    class SvgfDenoiser : public IDenoiser
    {
    public:
        explicit SvgfDenoiser(std::initializer_list<DenoiseSignalId> signals) : m_Signals(signals) {}

        void Init(RenderPipeline& pipeline) override;
        void Shutdown() override;
        bool OnShaderReloaded(const std::string& name, const std::vector<u32>& spv) override;
        void AllocateViewSets(ViewResources& vr) override;
        void WriteView(ViewResources& vr, FrameTargets& targets) override;
        bool UsesPackedGuides() const override { return false; }
        DenoiseOutputs AddPasses(RG::RenderGraph& rg, const DenoiseInputs& in) override;

    private:
        // Builds (or rebuilds) the pipeline a shader file belongs to; false for a file that is not ours.
        bool BuildPipeline(const std::string& name, const std::vector<u32>& spv);
        void AllocateSignalSets(DenoiseSignalId id, ViewResources& vr);
        void WriteSignalView(DenoiseSignalId id, ViewResources& vr, FrameTargets& targets);

        RG::ResourceHandle AddSignal(RG::RenderGraph& rg, const DenoiseGuides& guides, const DenoiseSignal& signal);
        RG::ResourceHandle AddDenoiseChain(RG::RenderGraph& rg, const DenoiseGuides& guides, const DenoiseSignal& signal);
        RG::ResourceHandle AddPassthroughPass(RG::RenderGraph& rg, const DenoiseSignal& signal);

        const SvgfSettings& Settings(DenoiseSignalId id) const;

        // The reprojection a signal uses: [0] surface motion, [1] virtual image (indirect specular).
        static size_t ReprojectVariant(DenoiseSignalId id) { return id == DenoiseSignalId::IndirectSpecular ? 1 : 0; }

        std::vector<DenoiseSignalId> m_Signals;
        RenderPipeline*              m_Pipeline = nullptr;

        std::unique_ptr<VKComputePipeline> m_PassthroughPipeline;
        std::unique_ptr<VKComputePipeline> m_ReprojectPipeline[2];
        std::unique_ptr<VKComputePipeline> m_MomentsPipeline;
        std::unique_ptr<VKComputePipeline> m_AtrousPipeline;

        VkSampler             m_Sampler         = VK_NULL_HANDLE;
        VkSampler             m_NearestSampler  = VK_NULL_HANDLE;  // reproject b10 matID (R16_UINT)
        VkDescriptorSetLayout m_PassLayout      = VK_NULL_HANDLE;  // passthrough set: b0 noisy in, b1 out
        VkDescriptorSetLayout m_ReprojectLayout = VK_NULL_HANDLE;  // reproject set: b0-b3 in, b4-b9 history, b10 matID, b11 confidence
        VkDescriptorSetLayout m_MomentsLayout   = VK_NULL_HANDLE;  // moments set: b0-b1 hist, b2-b3 samplers, b4 out
        VkDescriptorSetLayout m_AtrousLayout    = VK_NULL_HANDLE;  // a-trous set: b0 in, b1-b2 samplers, b3 out, b4 denoised, b5 rough
    };
}
