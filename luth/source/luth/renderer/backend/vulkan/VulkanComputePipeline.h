#pragma once

#include "luth/core/types/LuthTypes.h"
#include <vulkan/vulkan.h>
#include <cstring>
#include <vector>

namespace Luth
{
    // RAII compute-pipeline wrapper. Owns the VkPipeline and its layout, built from SPIR-V plus
    // descriptor-set layouts and push-constant ranges. Used by GTAO, gpu_cull, IBL prefilter,
    // and every other subsystem that dispatches compute work.
    class VKComputePipeline
    {
    public:
        VKComputePipeline(const std::vector<u32>& computeSpv,
                          const std::vector<VkDescriptorSetLayout>& layouts,
                          const std::vector<VkPushConstantRange>& pushConstantRanges = {});
        ~VKComputePipeline();

        void Bind(VkCommandBuffer cmd) const;
        VkPipelineLayout GetLayout() const { return m_PipelineLayout; }

    private:
        VkPipeline       m_Pipeline       = VK_NULL_HANDLE;
        VkPipelineLayout m_PipelineLayout = VK_NULL_HANDLE;
        VkDevice         m_Device         = VK_NULL_HANDLE;
    };

    // Pushes pc into a pipeline whose layout reserves a fixed RangeBytes range (headroom for growth). The whole
    // range is pushed, zero-padded: a partial push leaves the tail "never set" (validation) and undefined.
    template <u32 RangeBytes, typename T>
    inline void PushFixedRange(VkCommandBuffer cmd, VkPipelineLayout layout, VkShaderStageFlags stages, const T& pc)
    {
        static_assert(sizeof(T) <= RangeBytes, "push-constant struct outgrew its fixed range");
        alignas(16) u8 block[RangeBytes] = {};
        std::memcpy(block, &pc, sizeof(T));
        vkCmdPushConstants(cmd, layout, stages, 0, RangeBytes, block);
    }
}
