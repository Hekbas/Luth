#pragma once

#include "luth/core/types/LuthTypes.h"
#include <vulkan/vulkan.h>
#include <vector>
#include <string>

namespace Luth
{
    // RAII graphics pipeline wrapper. PipelineConfig is the build-time recipe (color / depth
    // formats, blend, depth state, vertex input layout); the constructor compiles the VkPipeline
    // and caches it through PipelineCache so material and render-mode combos can reuse the result.
    struct PipelineConfig
    {
        std::vector<VkFormat> colorFormats;
        VkFormat depthFormat = VK_FORMAT_UNDEFINED;
        
        bool depthTest = true;
        bool depthWrite = true;
        VkCompareOp depthCompareOp = VK_COMPARE_OP_LESS;

        bool blendEnabled = false;
        // Color blend factors (alpha factors stay ONE/ZERO). Defaults reproduce the engine's
        // standard alpha recipe; integer-format attachments force blendEnable off regardless.
        VkBlendFactor srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
        VkBlendFactor dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;

        // Vertex Input
        std::vector<VkVertexInputBindingDescription> bindingDescriptions;
        std::vector<VkVertexInputAttributeDescription> attributeDescriptions;

        std::vector<VkPushConstantRange> pushConstantRanges;

        VkCullModeFlags cullMode = VK_CULL_MODE_BACK_BIT;
        VkFrontFace frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
        bool dynamicFacing = false;   // cull mode + front face set per draw (SetDrawFacing); the two above are ignored
        
        VkPrimitiveTopology topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        VkPolygonMode polygonMode = VK_POLYGON_MODE_FILL;
    };

    class VKPipeline
    {
    public:
        VKPipeline(const PipelineConfig& config, 
                   const std::vector<u32>& vertCode, 
                   const std::vector<u32>& fragCode,
                   const std::vector<VkDescriptorSetLayout>& layouts);
        ~VKPipeline();

        void Bind(VkCommandBuffer cmd);
        VkPipelineLayout GetLayout() const { return m_PipelineLayout; }

    private:
        void CreatePipeline(const PipelineConfig& config, 
                            const std::vector<u32>& vertCode, 
                            const std::vector<u32>& fragCode,
                            const std::vector<VkDescriptorSetLayout>& layouts);
        VkShaderModule CreateShaderModule(const std::vector<u32>& code);

        VkPipeline m_Pipeline = VK_NULL_HANDLE;
        VkPipelineLayout m_PipelineLayout = VK_NULL_HANDLE;
        VkDevice m_Device = VK_NULL_HANDLE;
    };
}