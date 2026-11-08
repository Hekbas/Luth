#include "luthpch.h"
#include "luth/renderer/lighting/IBLPrecompute.h"
#include "luth/renderer/shader/ShaderLibrary.h"
#include "luth/renderer/backend/vulkan/VulkanTexture.h"
#include "luth/renderer/backend/vulkan/VulkanContext.h"
#include "luth/renderer/backend/vulkan/VulkanAllocator.h"
#include "luth/renderer/backend/vulkan/VulkanComputePipeline.h"
#include "luth/resources/FileSystem.h"
#include "luth/resources/Image.h"

#include <vma/vk_mem_alloc.h>

namespace Luth
{
    // ---- Internal helpers ----

    static void TransitionImage(VkCommandBuffer cmd, VkImage image, VkImageLayout oldLayout, VkImageLayout newLayout,
        VkAccessFlags srcAccess, VkAccessFlags dstAccess,
        VkPipelineStageFlags srcStage, VkPipelineStageFlags dstStage,
        u32 mipLevels, u32 layerCount, VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT)
    {
        VkImageMemoryBarrier barrier{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
        barrier.oldLayout = oldLayout;
        barrier.newLayout = newLayout;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = image;
        barrier.subresourceRange.aspectMask = aspect;
        barrier.subresourceRange.baseMipLevel = 0;
        barrier.subresourceRange.levelCount = mipLevels;
        barrier.subresourceRange.baseArrayLayer = 0;
        barrier.subresourceRange.layerCount = layerCount;
        barrier.srcAccessMask = srcAccess;
        barrier.dstAccessMask = dstAccess;
        vkCmdPipelineBarrier(cmd, srcStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &barrier);
    }

    // Local descriptor pool for the precompute compute passes (equirect->cubemap, irradiance,
    // 5 prefilter mips, BRDF LUT). One-shot pool destroyed at the end of Precompute; replaces
    // the global DescriptorAllocator for which IBL was the only consumer.
    static VkDescriptorPool CreateIBLDescriptorPool(VkDevice device, u32 maxSets)
    {
        VkDescriptorPoolSize sizes[] = {
            { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, maxSets * 2 },
            { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          maxSets * 2 },
        };
        VkDescriptorPoolCreateInfo poolInfo{ VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
        poolInfo.maxSets = maxSets;
        poolInfo.poolSizeCount = (u32)std::size(sizes);
        poolInfo.pPoolSizes = sizes;
        VkDescriptorPool pool = VK_NULL_HANDLE;
        vkCreateDescriptorPool(device, &poolInfo, nullptr, &pool);
        return pool;
    }

    static VkDescriptorSet AllocateIBLSet(VkDevice device, VkDescriptorPool pool, VkDescriptorSetLayout layout, const char* tag = "IBL")
    {
        VkDescriptorSetAllocateInfo allocInfo{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
        allocInfo.descriptorPool = pool;
        allocInfo.descriptorSetCount = 1;
        allocInfo.pSetLayouts = &layout;
        VkDescriptorSet set = VK_NULL_HANDLE;
        vkAllocateDescriptorSets(device, &allocInfo, &set);
        VulkanContext::SetDebugName(set, tag);
        return set;
    }


    // Fill one BSDF energy table: a compute shader with the storage image at Set 0 b0 and no other input. Every
    // shading path reads them (MakeSurfaceBRDF, SetGlass), so they are baked whether or not an environment loaded.
    static std::shared_ptr<VKTexture> BakeEnergyTable(VkDevice device, const std::shared_ptr<VKTexture>& lut,
                                                      const char* shader, u32 groupsX, u32 groupsY, u32 groupsZ)
    {
        LH_PROFILE_SCOPE("BsdfEnergyTable");
        VkDescriptorPool iblPool = CreateIBLDescriptorPool(device, 1);

        auto sh = ShaderLibrary::LoadEngine(shader);
        auto spv = sh ? sh->GetSpirV() : std::vector<u32>{};

        VkDescriptorSetLayoutBinding layoutBinding = { 0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr };

        VkDescriptorSetLayoutCreateInfo layoutCI{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
        layoutCI.bindingCount = 1;
        layoutCI.pBindings = &layoutBinding;
        VkDescriptorSetLayout descLayout;
        vkCreateDescriptorSetLayout(device, &layoutCI, nullptr, &descLayout);

        VkDescriptorSet descSet = AllocateIBLSet(device, iblPool, descLayout, "IBL.EnergyTable");

        auto vkLut = lut;

        VulkanContext::Get().ImmediateSubmit([&](VkCommandBuffer cmd) {
            TransitionImage(cmd, vkLut->GetImage(),
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                0, VK_ACCESS_SHADER_WRITE_BIT,
                VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 1, 1);
        });

        VkDescriptorImageInfo lutInfo{};
        lutInfo.imageView = vkLut->GetImageView();
        lutInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;

        VkWriteDescriptorSet write = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
        write.dstSet = descSet;
        write.dstBinding = 0;
        write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        write.descriptorCount = 1;
        write.pImageInfo = &lutInfo;
        vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);

        {
            VKComputePipeline lutPipeline(spv, { descLayout });
            VulkanContext::Get().ImmediateSubmit([&](VkCommandBuffer cmd) {
                lutPipeline.Bind(cmd);
                vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                    lutPipeline.GetLayout(), 0, 1, &descSet, 0, nullptr);
                vkCmdDispatch(cmd, groupsX, groupsY, groupsZ);
            });
        }

        VulkanContext::Get().ImmediateSubmit([&](VkCommandBuffer cmd) {
            TransitionImage(cmd, vkLut->GetImage(),
                VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 1, 1);
        });

        vkDestroyDescriptorSetLayout(device, descLayout, nullptr);
        vkDestroyDescriptorPool(device, iblPool, nullptr);
        return lut;
    }


    // ---- Environment importance table ----

    namespace
    {
        // Equirect rows run south (row 0, after the load flip) to north, as DirectionToEquirect samples them. Texel
        // weight = mean luminance x solid angle (dphi dy, y = sin latitude), floored so every lit direction keeps a
        // nonzero pdf; Vose's construction. see common/env_sampling.slang
        void BuildEnvTable(const f32* rgba, u32 w, u32 h, IBLResult& out)
        {
            const u32 W = std::min(w, 256u), H = std::min(h, 128u);
            const f64 pi = 3.14159265358979323846;
            std::vector<f64> weight(size_t(W) * H);
            f64 sum = 0.0, lumSum = 0.0;
            for (u32 r = 0; r < H; ++r)
            {
                const u32 y0 = r * h / H, y1 = std::max((r + 1) * h / H, y0 + 1);
                const f64 band = std::sin(pi * (f64(r + 1) / H - 0.5)) - std::sin(pi * (f64(r) / H - 0.5));
                for (u32 c = 0; c < W; ++c)
                {
                    const u32 x0 = c * w / W, x1 = std::max((c + 1) * w / W, x0 + 1);
                    f64 lum = 0.0;
                    for (u32 y = y0; y < y1; ++y)
                        for (u32 x = x0; x < x1; ++x)
                        {
                            const f32* p = rgba + (size_t(y) * w + x) * 4;
                            lum += 0.2126 * p[0] + 0.7152 * p[1] + 0.0722 * p[2];
                        }
                    lum /= f64((y1 - y0) * (x1 - x0));
                    weight[size_t(r) * W + c] = std::max(lum, 0.0) * band * (2.0 * pi / W);
                    lumSum += std::max(lum, 0.0);
                }
            }
            const f64 floorLum = 1.0e-3 * lumSum / (f64(W) * H) + 1.0e-12;
            for (u32 r = 0; r < H; ++r)
            {
                const f64 band = std::sin(pi * (f64(r + 1) / H - 0.5)) - std::sin(pi * (f64(r) / H - 0.5));
                for (u32 c = 0; c < W; ++c) { weight[size_t(r) * W + c] += floorLum * band * (2.0 * pi / W); sum += weight[size_t(r) * W + c]; }
            }

            const u32 n = W * H;
            out.envTable.assign(n, EnvAliasEntry{ 1.0f, 0u, 0.0f, 0u });
            std::vector<f64> scaled(n);
            std::vector<u32> small, large;
            for (u32 i = 0; i < n; ++i)
            {
                out.envTable[i].prob  = static_cast<f32>(weight[i] / sum);
                out.envTable[i].alias = i;
                scaled[i] = weight[i] / sum * n;
                (scaled[i] < 1.0 ? small : large).push_back(i);
            }
            while (!small.empty() && !large.empty())
            {
                const u32 s = small.back(); small.pop_back();
                const u32 l = large.back();
                out.envTable[s].threshold = static_cast<f32>(scaled[s]);
                out.envTable[s].alias     = l;
                scaled[l] -= 1.0 - scaled[s];
                if (scaled[l] < 1.0) { large.pop_back(); small.push_back(l); }
            }
            out.envTableW = W;
            out.envTableH = H;
        }
    }

    // ---- IBL::Precompute ----

    namespace IBL
    {
        IBLResult Precompute(const std::filesystem::path& hdrPath, f32 sunThreshold)
        {
            LH_PROFILE_FUNCTION();

            IBLResult result;
            VkDevice device = VulkanContext::Get().GetDevice();

            // ---- 1. Load HDR environment map ----
            // Empty path is the deliberate "no project loaded yet" signal from RenderPipeline::Init;
            // skip the load and the warn, fall straight through to the dummy-cubemap path so the
            // engine has valid (if empty) IBL state until Editor::OnProjectChanged calls ReloadSkybox.
            //
            // invariant: equirect->cubemap shader expects bottom-left V convention (north pole at
            // V=1 of source = bottom of the in-memory layout). Image::LoadHDR returns top-left,
            // so flip in-place to match the long-standing PBR sampling contract.
            Image::LoadResultF hdr;
            if (!hdrPath.empty())
            {
                hdr = Image::LoadHDR(hdrPath);
                if (hdr.valid)
                {
                    Image::FlipVerticalF32(hdr.pixels.data(), hdr.width, hdr.height, 4);
                    // Before any map is built: the sun leaves the radiance, irradiance and prefilter alike.
                    result.sun = SkyExtraction::Extract(hdr.pixels.data(), hdr.width, hdr.height, sunThreshold);
                    BuildEnvTable(hdr.pixels.data(), hdr.width, hdr.height, result);
                    if (result.sun.found)
                        LH_LOG(Renderer, info, "IBL: extracted sun dir ({:.3f}, {:.3f}, {:.3f}), illuminance ({:.4g}, "
                               "{:.4g}, {:.4g}) per unit sky intensity, radius {:.3f} deg, clamped above {:.4g}",
                               result.sun.direction.x, result.sun.direction.y, result.sun.direction.z,
                               result.sun.illuminance.x, result.sun.illuminance.y, result.sun.illuminance.z,
                               Math::Degrees(result.sun.angularRadius), result.sun.threshold);
                }
            }
            int hdrW = static_cast<int>(hdr.width);
            int hdrH = static_cast<int>(hdr.height);
            float* hdrData = hdr.valid ? hdr.pixels.data() : nullptr;
            if (!hdrData)
            {
                if (!hdrPath.empty())
                    LH_LOG(Renderer, warn, "IBL: No HDR environment found at '{}'. IBL disabled.", hdrPath.string());
                // Black stand-ins; ray misses still sample them on async compute.
                result.irradianceMap  = std::make_shared<VKTexture>(1, 1, TextureFormat::RGBA16F, 6,
                    VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT, 1, 0, /*crossQueue*/ true);
                result.prefilteredMap = std::make_shared<VKTexture>(1, 1, TextureFormat::RGBA16F, 6,
                    VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT, 1, 0, /*crossQueue*/ true);
                result.environmentMap = result.prefilteredMap;
            }
            else
            {
                LH_LOG(Renderer, info, "IBL: Loaded HDR environment {}x{} from '{}'", hdrW, hdrH, hdrPath.string());

                // Local pool sized for the 7 sets used below: equirect (1), irradiance (1),
                // prefilter mips (5). Destroyed at the end of this branch; all
                // consuming dispatches run synchronously via ImmediateSubmit, so GPU work is
                // complete by then.
                VkDescriptorPool iblPool = CreateIBLDescriptorPool(device, 7);

                // ---- 2. Upload HDR as 2D staging texture ----
                auto hdrStaging = std::make_shared<VKTexture>((u32)hdrW, (u32)hdrH, TextureFormat::RGBA32F,
                    1, 0, 1, VkImageUsageFlags(0));
                {
                    LH_PROFILE_SCOPE("UploadHDR");
                    VkDeviceSize imageSize = (VkDeviceSize)hdrW * hdrH * 4 * sizeof(float);
                    VkBuffer stagingBuffer;
                    VkBufferCreateInfo bufferInfo = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
                    bufferInfo.size = imageSize;
                    bufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
                    VmaAllocation stagingAlloc = VulkanAllocator::AllocateBuffer(bufferInfo, VMA_MEMORY_USAGE_CPU_ONLY, stagingBuffer);
                    void* mapped = VulkanAllocator::Map(stagingAlloc);
                    memcpy(mapped, hdrData, (size_t)imageSize);
                    VulkanAllocator::Unmap(stagingAlloc);

                    VulkanContext::Get().ImmediateSubmit([&](VkCommandBuffer cmd) {
                        TransitionImage(cmd, hdrStaging->GetImage(),
                            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                            0, VK_ACCESS_TRANSFER_WRITE_BIT,
                            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 1, 1);

                        VkBufferImageCopy region{};
                        region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
                        region.imageSubresource.layerCount = 1;
                        region.imageExtent = { (u32)hdrW, (u32)hdrH, 1 };
                        vkCmdCopyBufferToImage(cmd, stagingBuffer, hdrStaging->GetImage(),
                            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

                        TransitionImage(cmd, hdrStaging->GetImage(),
                            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 1, 1);
                    });
                    VulkanAllocator::FreeBuffer(stagingBuffer, stagingAlloc);
                }
                // hdr.pixels owns the data; std::vector destructor frees it.

                // ---- 3. Create environment cubemap (1024x1024) ----
                const u32 envSize = 1024;
                const u32 envMips = static_cast<u32>(std::floor(std::log2(envSize))) + 1;
                auto envCubemap = std::make_shared<VKTexture>(envSize, envSize, TextureFormat::RGBA16F, 6,
                    VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT, envMips, VK_IMAGE_USAGE_STORAGE_BIT);

                // ---- 4. Equirect -> Cubemap conversion ----
                {
                    LH_PROFILE_SCOPE("EquirectToCubemap");
                    auto sh = ShaderLibrary::LoadEngine("shaders/equirect_to_cubemap.slang");
                    auto spv = sh ? sh->GetSpirV() : std::vector<u32>{};

                    VkDescriptorSetLayoutBinding layoutBindings[2] = {};
                    layoutBindings[0] = { 0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr };
                    layoutBindings[1] = { 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr };

                    VkDescriptorSetLayoutCreateInfo layoutCI{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
                    layoutCI.bindingCount = 2;
                    layoutCI.pBindings = layoutBindings;
                    VkDescriptorSetLayout descLayout;
                    vkCreateDescriptorSetLayout(device, &layoutCI, nullptr, &descLayout);

                    VkDescriptorSet descSet = AllocateIBLSet(device, iblPool, descLayout, "IBL.Equirect2Cube");

                    VkSamplerCreateInfo sampCI{ VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
                    sampCI.magFilter = VK_FILTER_LINEAR;
                    sampCI.minFilter = VK_FILTER_LINEAR;
                    sampCI.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
                    sampCI.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
                    sampCI.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
                    VkSampler hdrSampler;
                    vkCreateSampler(device, &sampCI, nullptr, &hdrSampler);

                    VulkanContext::Get().ImmediateSubmit([&](VkCommandBuffer cmd) {
                        TransitionImage(cmd, envCubemap->GetImage(),
                            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                            0, VK_ACCESS_SHADER_WRITE_BIT,
                            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                            envMips, 6);
                    });

                    VkImageView envMip0View = envCubemap->CreateMipView(0, true);

                    VkDescriptorImageInfo hdrInfo{};
                    hdrInfo.sampler = hdrSampler;
                    hdrInfo.imageView = hdrStaging->GetImageView();
                    hdrInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

                    VkDescriptorImageInfo cubemapInfo{};
                    cubemapInfo.imageView = envMip0View;
                    cubemapInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;

                    VkWriteDescriptorSet writes[2] = {};
                    writes[0] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
                    writes[0].dstSet = descSet;
                    writes[0].dstBinding = 0;
                    writes[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                    writes[0].descriptorCount = 1;
                    writes[0].pImageInfo = &hdrInfo;

                    writes[1] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
                    writes[1].dstSet = descSet;
                    writes[1].dstBinding = 1;
                    writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
                    writes[1].descriptorCount = 1;
                    writes[1].pImageInfo = &cubemapInfo;

                    vkUpdateDescriptorSets(device, 2, writes, 0, nullptr);

                    {
                        VKComputePipeline equirectPipeline(spv, { descLayout });
                        VulkanContext::Get().ImmediateSubmit([&](VkCommandBuffer cmd) {
                            equirectPipeline.Bind(cmd);
                            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                                equirectPipeline.GetLayout(), 0, 1, &descSet, 0, nullptr);
                            vkCmdDispatch(cmd, (envSize + 15) / 16, (envSize + 15) / 16, 6);
                        });
                    }

                    VulkanContext::Get().ImmediateSubmit([&](VkCommandBuffer cmd) {
                        TransitionImage(cmd, envCubemap->GetImage(),
                            VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                            VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                            envMips, 6);
                    });

                    // Generate mipmaps for environment cubemap
                    VulkanContext::Get().ImmediateSubmit([&](VkCommandBuffer cmd) {
                        i32 mipW = envSize, mipH = envSize;
                        for (u32 i = 1; i < envMips; i++) {
                            VkImageMemoryBarrier barrier{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
                            barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
                            barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
                            barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                            barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
                            barrier.image = envCubemap->GetImage();
                            barrier.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, i - 1, 1, 0, 6 };
                            barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                            barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                0, 0, nullptr, 0, nullptr, 1, &barrier);

                            i32 nextW = mipW > 1 ? mipW / 2 : 1;
                            i32 nextH = mipH > 1 ? mipH / 2 : 1;

                            VkImageBlit blit{};
                            blit.srcOffsets[0] = { 0, 0, 0 };
                            blit.srcOffsets[1] = { mipW, mipH, 1 };
                            blit.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, i - 1, 0, 6 };
                            blit.dstOffsets[0] = { 0, 0, 0 };
                            blit.dstOffsets[1] = { nextW, nextH, 1 };
                            blit.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, i, 0, 6 };
                            vkCmdBlitImage(cmd, envCubemap->GetImage(), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                envCubemap->GetImage(), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                1, &blit, VK_FILTER_LINEAR);

                            barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
                            barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                            barrier.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
                            barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
                            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                                0, 0, nullptr, 0, nullptr, 1, &barrier);

                            mipW = nextW;
                            mipH = nextH;
                        }
                        // Last mip: DST -> SHADER_READ_ONLY
                        VkImageMemoryBarrier barrier{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
                        barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
                        barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                        barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                        barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
                        barrier.image = envCubemap->GetImage();
                        barrier.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, envMips - 1, 1, 0, 6 };
                        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                            0, 0, nullptr, 0, nullptr, 1, &barrier);
                    });

                    vkDestroyImageView(device, envMip0View, nullptr);
                    vkDestroySampler(device, hdrSampler, nullptr);
                    vkDestroyDescriptorSetLayout(device, descLayout, nullptr);
                }

                // ---- 5. Irradiance convolution (32x32 cubemap) ----
                {
                    LH_PROFILE_SCOPE("IrradianceConvolve");
                    const u32 irrSize = 32;
                    result.irradianceMap = std::make_shared<VKTexture>(irrSize, irrSize, TextureFormat::RGBA16F, 6,
                        VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT, 1, VK_IMAGE_USAGE_STORAGE_BIT);

                    auto sh = ShaderLibrary::LoadEngine("shaders/irradiance_convolve.slang");
                    auto spv = sh ? sh->GetSpirV() : std::vector<u32>{};

                    VkDescriptorSetLayoutBinding layoutBindings[2] = {};
                    layoutBindings[0] = { 0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr };
                    layoutBindings[1] = { 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr };

                    VkDescriptorSetLayoutCreateInfo layoutCI{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
                    layoutCI.bindingCount = 2;
                    layoutCI.pBindings = layoutBindings;
                    VkDescriptorSetLayout descLayout;
                    vkCreateDescriptorSetLayout(device, &layoutCI, nullptr, &descLayout);

                    VkDescriptorSet descSet = AllocateIBLSet(device, iblPool, descLayout, "IBL.Irradiance");

                    VkSamplerCreateInfo sampCI{ VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
                    sampCI.magFilter = VK_FILTER_LINEAR;
                    sampCI.minFilter = VK_FILTER_LINEAR;
                    sampCI.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
                    sampCI.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
                    sampCI.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
                    sampCI.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
                    sampCI.maxLod = (float)envMips;
                    VkSampler envSampler;
                    vkCreateSampler(device, &sampCI, nullptr, &envSampler);

                    VulkanContext::Get().ImmediateSubmit([&](VkCommandBuffer cmd) {
                        TransitionImage(cmd, std::static_pointer_cast<VKTexture>(result.irradianceMap)->GetImage(),
                            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                            0, VK_ACCESS_SHADER_WRITE_BIT,
                            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 1, 6);
                    });

                    VkDescriptorImageInfo envInfo{};
                    envInfo.sampler = envSampler;
                    envInfo.imageView = envCubemap->GetImageView();
                    envInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

                    auto vkIrr = std::static_pointer_cast<VKTexture>(result.irradianceMap);
                    VkImageView irrStorageView = vkIrr->CreateMipView(0, true);

                    VkDescriptorImageInfo irrInfo{};
                    irrInfo.imageView = irrStorageView;
                    irrInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;

                    VkWriteDescriptorSet writes[2] = {};
                    writes[0] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
                    writes[0].dstSet = descSet;
                    writes[0].dstBinding = 0;
                    writes[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                    writes[0].descriptorCount = 1;
                    writes[0].pImageInfo = &envInfo;
                    writes[1] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
                    writes[1].dstSet = descSet;
                    writes[1].dstBinding = 1;
                    writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
                    writes[1].descriptorCount = 1;
                    writes[1].pImageInfo = &irrInfo;
                    vkUpdateDescriptorSets(device, 2, writes, 0, nullptr);

                    {
                        VKComputePipeline irrPipeline(spv, { descLayout });
                        VulkanContext::Get().ImmediateSubmit([&](VkCommandBuffer cmd) {
                            irrPipeline.Bind(cmd);
                            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                                irrPipeline.GetLayout(), 0, 1, &descSet, 0, nullptr);
                            vkCmdDispatch(cmd, (irrSize + 7) / 8, (irrSize + 7) / 8, 6);
                        });
                    }

                    vkDestroyImageView(device, irrStorageView, nullptr);

                    VulkanContext::Get().ImmediateSubmit([&](VkCommandBuffer cmd) {
                        TransitionImage(cmd, std::static_pointer_cast<VKTexture>(result.irradianceMap)->GetImage(),
                            VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                            VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 1, 6);
                    });

                    vkDestroySampler(device, envSampler, nullptr);
                    vkDestroyDescriptorSetLayout(device, descLayout, nullptr);
                }

                // ---- 6. Pre-filtered environment map (128x128, 5 mip levels) ----
                {
                    LH_PROFILE_SCOPE("PrefilterEnv");
                    const u32 pfSize = 128;
                    const u32 pfMips = 5;
                    result.prefilteredMap = std::make_shared<VKTexture>(pfSize, pfSize, TextureFormat::RGBA16F, 6,
                        VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT, pfMips, VK_IMAGE_USAGE_STORAGE_BIT);

                    auto sh = ShaderLibrary::LoadEngine("shaders/prefilter_env.slang");
                    auto spv = sh ? sh->GetSpirV() : std::vector<u32>{};

                    VkDescriptorSetLayoutBinding layoutBindings[2] = {};
                    layoutBindings[0] = { 0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr };
                    layoutBindings[1] = { 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr };

                    VkDescriptorSetLayoutCreateInfo layoutCI{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
                    layoutCI.bindingCount = 2;
                    layoutCI.pBindings = layoutBindings;
                    VkDescriptorSetLayout descLayout;
                    vkCreateDescriptorSetLayout(device, &layoutCI, nullptr, &descLayout);

                    VkPushConstantRange pcRange{};
                    pcRange.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
                    pcRange.offset = 0;
                    pcRange.size = sizeof(float);

                    VKComputePipeline pfPipeline(spv, { descLayout }, { pcRange });

                    VkSamplerCreateInfo sampCI{ VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
                    sampCI.magFilter = VK_FILTER_LINEAR;
                    sampCI.minFilter = VK_FILTER_LINEAR;
                    sampCI.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
                    sampCI.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
                    sampCI.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
                    sampCI.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
                    sampCI.maxLod = (float)envMips;
                    VkSampler envSampler;
                    vkCreateSampler(device, &sampCI, nullptr, &envSampler);

                    auto vkPf = std::static_pointer_cast<VKTexture>(result.prefilteredMap);

                    VulkanContext::Get().ImmediateSubmit([&](VkCommandBuffer cmd) {
                        TransitionImage(cmd, vkPf->GetImage(),
                            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                            0, VK_ACCESS_SHADER_WRITE_BIT,
                            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                            pfMips, 6);
                    });

                    for (u32 mip = 0; mip < pfMips; mip++)
                    {
                        u32 mipSize = pfSize >> mip;
                        float roughness = (float)mip / (float)(pfMips - 1);

                        VkImageView mipView = vkPf->CreateMipView(mip, true);

                        char tag[32]; std::snprintf(tag, sizeof(tag), "IBL.Prefilter.Mip%u", mip);
                        VkDescriptorSet descSet = AllocateIBLSet(device, iblPool, descLayout, tag);

                        VkDescriptorImageInfo envInfo{};
                        envInfo.sampler = envSampler;
                        envInfo.imageView = envCubemap->GetImageView();
                        envInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

                        VkDescriptorImageInfo pfInfo{};
                        pfInfo.imageView = mipView;
                        pfInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;

                        VkWriteDescriptorSet writes[2] = {};
                        writes[0] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
                        writes[0].dstSet = descSet;
                        writes[0].dstBinding = 0;
                        writes[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                        writes[0].descriptorCount = 1;
                        writes[0].pImageInfo = &envInfo;
                        writes[1] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
                        writes[1].dstSet = descSet;
                        writes[1].dstBinding = 1;
                        writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
                        writes[1].descriptorCount = 1;
                        writes[1].pImageInfo = &pfInfo;
                        vkUpdateDescriptorSets(device, 2, writes, 0, nullptr);

                        VulkanContext::Get().ImmediateSubmit([&](VkCommandBuffer cmd) {
                            pfPipeline.Bind(cmd);
                            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                                pfPipeline.GetLayout(), 0, 1, &descSet, 0, nullptr);
                            vkCmdPushConstants(cmd, pfPipeline.GetLayout(),
                                VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(float), &roughness);
                            vkCmdDispatch(cmd, (mipSize + 15) / 16, (mipSize + 15) / 16, 6);
                        });

                        vkDestroyImageView(device, mipView, nullptr);
                    }

                    VulkanContext::Get().ImmediateSubmit([&](VkCommandBuffer cmd) {
                        TransitionImage(cmd, vkPf->GetImage(),
                            VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                            VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                            pfMips, 6);
                    });

                    vkDestroySampler(device, envSampler, nullptr);
                    vkDestroyDescriptorSetLayout(device, descLayout, nullptr);
                }

                result.environmentMap = envCubemap;
                vkDestroyDescriptorPool(device, iblPool, nullptr);
            }
            // Group counts follow the shaders' numthreads (16x16x1 and 8x8x8).
            result.brdfLut = BakeEnergyTable(device,
                std::make_shared<VKTexture>(512, 512, TextureFormat::RG16F, 1, 0, 1, VK_IMAGE_USAGE_STORAGE_BIT),
                "shaders/brdf_lut.slang", 32, 32, 1);
            result.glassEnergyLut = BakeEnergyTable(device,
                std::make_shared<VKTexture>(k_GlassEnergySize, k_GlassEnergySize, k_GlassEnergySize, TextureFormat::RG16F, VK_IMAGE_USAGE_STORAGE_BIT),
                "shaders/glass_energy_lut.slang", (k_GlassEnergySize + 7) / 8, (k_GlassEnergySize + 7) / 8, (k_GlassEnergySize + 7) / 8);

            // ---- 8. IBL sampler ----
            {
                VkSamplerCreateInfo sampCI{ VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
                sampCI.magFilter = VK_FILTER_LINEAR;
                sampCI.minFilter = VK_FILTER_LINEAR;
                sampCI.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
                sampCI.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
                sampCI.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
                sampCI.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
                sampCI.maxLod = 4.0f;
                vkCreateSampler(device, &sampCI, nullptr, &result.iblSampler);
            }

            // ---- 9. Skybox cube mesh + shader compilation ----
            {
                float cubeVertices[] = {
                    // +X
                     1, -1, -1,   1, -1,  1,   1,  1,  1,   1,  1,  1,   1,  1, -1,   1, -1, -1,
                    // -X
                    -1, -1,  1,  -1, -1, -1,  -1,  1, -1,  -1,  1, -1,  -1,  1,  1,  -1, -1,  1,
                    // +Y
                    -1,  1, -1,   1,  1, -1,   1,  1,  1,   1,  1,  1,  -1,  1,  1,  -1,  1, -1,
                    // -Y
                    -1, -1,  1,   1, -1,  1,   1, -1, -1,   1, -1, -1,  -1, -1, -1,  -1, -1,  1,
                    // +Z
                    -1, -1,  1,  -1,  1,  1,   1,  1,  1,   1,  1,  1,   1, -1,  1,  -1, -1,  1,
                    // -Z
                     1, -1, -1,   1,  1, -1,  -1,  1, -1,  -1,  1, -1,  -1, -1, -1,   1, -1, -1,
                };
                result.skyboxVB = std::make_shared<VKVertexBuffer>(cubeVertices, sizeof(cubeVertices));

                if (auto sh = ShaderLibrary::LoadEngine("shaders/skybox_vert.slang"))
                    result.skyboxVertSpv = sh->GetSpirV();
                if (auto sh = ShaderLibrary::LoadEngine("shaders/skybox.slang"))
                    result.skyboxFragSpv = sh->GetSpirV();
                if (result.skyboxVertSpv.empty() || result.skyboxFragSpv.empty())
                    LH_LOG(Renderer, error, "Failed to compile skybox shaders!");
            }

            LH_LOG(Renderer, info, "IBL: Precomputation complete (irradiance 32x32, prefiltered 128x128, BRDF LUT 512x512)");
            return result;
        }
    }
}
