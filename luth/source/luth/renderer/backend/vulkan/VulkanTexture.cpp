#include "luthpch.h"
#include "luth/renderer/resources/TextureBudget.h"
#include "VulkanTexture.h"
#include "VulkanContext.h"
#include "VulkanAllocator.h"
#include "UploadContext.h"
#include "luth/core/diagnostics/Log.h"

#include <vma/vk_mem_alloc.h>

namespace Luth
{
    // ---- Format helpers ----

    static VkFormat ToVkFormat(TextureFormat fmt)
    {
        switch (fmt)
        {
            case TextureFormat::R8:              return VK_FORMAT_R8_UNORM;
            case TextureFormat::RGB8:            return VK_FORMAT_R8G8B8_UNORM;
            case TextureFormat::RGBA8:           return VK_FORMAT_R8G8B8A8_UNORM;
            case TextureFormat::RGBA16F:         return VK_FORMAT_R16G16B16A16_SFLOAT;
            case TextureFormat::RGBA32F:         return VK_FORMAT_R32G32B32A32_SFLOAT;
            case TextureFormat::RG16F:           return VK_FORMAT_R16G16_SFLOAT;
            case TextureFormat::R32_Float:       return VK_FORMAT_R32_SFLOAT;
            case TextureFormat::D32_Float:       return VK_FORMAT_D32_SFLOAT;
            case TextureFormat::D24_Unorm_S8_Uint: return VK_FORMAT_D24_UNORM_S8_UINT;
            case TextureFormat::R32_Uint:        return VK_FORMAT_R32_UINT;
            case TextureFormat::R16_Uint:        return VK_FORMAT_R16_UINT;
            case TextureFormat::R16F:            return VK_FORMAT_R16_SFLOAT;
            case TextureFormat::RGB10A2_Unorm:   return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
            case TextureFormat::BC1_Unorm:       return VK_FORMAT_BC1_RGB_UNORM_BLOCK;
            case TextureFormat::BC4_Unorm:       return VK_FORMAT_BC4_UNORM_BLOCK;
            case TextureFormat::BC5_Unorm:       return VK_FORMAT_BC5_UNORM_BLOCK;
            case TextureFormat::BC7_Unorm:       return VK_FORMAT_BC7_UNORM_BLOCK;
            case TextureFormat::RGBA8_Srgb:      return VK_FORMAT_R8G8B8A8_SRGB;
            case TextureFormat::BC1_Srgb:        return VK_FORMAT_BC1_RGB_SRGB_BLOCK;
            case TextureFormat::BC7_Srgb:        return VK_FORMAT_BC7_SRGB_BLOCK;
            default:                             return VK_FORMAT_R8G8B8A8_UNORM;
        }
    }

    static bool IsDepthFormat(TextureFormat fmt)
    {
        return fmt == TextureFormat::D32_Float || fmt == TextureFormat::D24_Unorm_S8_Uint;
    }

    static VkSamplerAddressMode ToVkWrapMode(TextureWrapMode mode)
    {
        switch (mode)
        {
            case TextureWrapMode::Repeat:         return VK_SAMPLER_ADDRESS_MODE_REPEAT;
            case TextureWrapMode::ClampToEdge:    return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            case TextureWrapMode::MirroredRepeat: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
            default:                              return VK_SAMPLER_ADDRESS_MODE_REPEAT;
        }
    }

    static VkFilter ToVkFilter(TextureFilterMode mode)
    {
        switch (mode)
        {
            case TextureFilterMode::Linear:
            case TextureFilterMode::LinearMipmapLinear:
                return VK_FILTER_LINEAR;
            case TextureFilterMode::Nearest:
            case TextureFilterMode::NearestMipmapNearest:
                return VK_FILTER_NEAREST;
            default:
                return VK_FILTER_LINEAR;
        }
    }

    // ---- Constructors ----

    VKTexture::VKTexture(u32 width, u32 height, TextureFormat format, const void* data)
        : m_Width(width), m_Height(height), m_Format(format)
    {
        // No settings: render targets / depth textures stay at mipLevels = 1
        CreateImage(data);
        CreateViewAndSampler();
    }

    VKTexture::VKTexture(u32 width, u32 height, TextureFormat format, const void* data, const TextureSettings& settings)
        : m_Width(width), m_Height(height), m_Format(format),
          m_WrapMode(settings.WrapMode),
          m_WrapModeV(settings.SeparateWrapV ? settings.WrapModeV : settings.WrapMode),
          m_MinFilter(settings.MinFilter), m_MagFilter(settings.MagFilter)
    {
        if (settings.GenerateMipmaps && data && !IsDepthFormat(format))
            m_MipLevels = static_cast<u32>(std::floor(std::log2(std::max(m_Width, m_Height)))) + 1;

        CreateImage(data);
        CreateViewAndSampler();
    }

    VKTexture::VKTexture(u32 width, u32 height, TextureFormat format, const void* data, u64 sizeBytes,
                         u32 mipLevels, const TextureSettings& settings)
        : m_Width(width), m_Height(height), m_Format(format),
          m_WrapMode(settings.WrapMode),
          m_WrapModeV(settings.SeparateWrapV ? settings.WrapModeV : settings.WrapMode),
          m_MinFilter(settings.MinFilter), m_MagFilter(settings.MagFilter),
          m_MipLevels(mipLevels), m_UploadBytes(sizeBytes)
    {
        CreateImage(data);
        CreateViewAndSampler();
    }

    VKTexture::VKTexture(u32 width, u32 height, TextureFormat format, u32 arrayLayers,
                         VkImageCreateFlags createFlags, u32 mipLevels, VkImageUsageFlags extraUsage, bool crossQueue)
        : m_Width(width), m_Height(height), m_Format(format),
          m_ArrayLayers(arrayLayers), m_CreateFlags(createFlags), m_MipLevels(mipLevels), m_ExtraUsage(extraUsage),
          m_CrossQueue(crossQueue)
    {
        CreateImage(nullptr);
        CreateViewAndSampler();
    }

    VKTexture::VKTexture(u32 width, u32 height, u32 depth, TextureFormat format, VkImageUsageFlags extraUsage)
        : m_Width(width), m_Height(height), m_Depth(depth), m_Format(format), m_ExtraUsage(extraUsage)
    {
        CreateImage(nullptr);
        CreateViewAndSampler();
    }

    VKTexture::~VKTexture()
    {
        TextureBudget::Release(m_BudgetBytes);
        // Must precede image/view/sampler teardown so the pump cannot deref freed handles.
        UploadContext::Get().CancelPendingBind(m_ImageView);
        VulkanContext::Get().CancelImageInit(m_Image);

        // The slot is released with the view, once no in-flight frame can sample it: an immediate release let
        // the next bind reissue it (newest first) under frames still reading the old texture. Sentinel-safe.
        VulkanContext::Get().PushDeletion([slot = m_BindlessIndex, img = m_Image, view = m_ImageView,
                                           disp = m_DisplayView, samp = m_Sampler, alloc = m_Allocation]() {
            VulkanContext::Get().GetBindlessSet().UnbindTexture(slot);
            VkDevice device = VulkanContext::Get().GetDevice();
            if (samp) vkDestroySampler(device, samp, nullptr);
            if (disp) vkDestroyImageView(device, disp, nullptr);
            vkDestroyImageView(device, view, nullptr);
            VulkanAllocator::FreeImage(img, alloc);
        });
    }

    void VKTexture::Bind(u32 slot) const
    {
        // No-op for bindless
    }

    void VKTexture::SetDebugName(const char* name)
    {
        if (!name) return;
        VulkanContext::SetDebugName(m_Image, name);
        VulkanContext::SetDebugName(m_ImageView, name);
    }

    // ---- CreateImage ----

    void VKTexture::CreateImage(const void* data)
    {
        LH_PROFILE_FUNCTION();

        const bool isDepth = IsDepthFormat(m_Format);
        const bool isCompressed = GetTextureFormatInfo(m_Format).compressed;
        VkFormat vkFmt = ToVkFormat(m_Format);

        // Check blit support for mipmap generation (uncompressed only; BCn mips are pre-baked at import).
        if (m_MipLevels > 1 && !isCompressed)
        {
            VkFormatProperties formatProps;
            vkGetPhysicalDeviceFormatProperties(VulkanContext::Get().GetPhysicalDevice(), vkFmt, &formatProps);
            bool canBlit = (formatProps.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT)
                        && (formatProps.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT);
            if (!canBlit)
            {
                LH_LOG(Renderer, warn, "VKTexture: Format does not support blit, falling back to mipLevels=1");
                m_MipLevels = 1;
            }
        }

        const bool isVolume = (m_Depth > 1);

        VkImageCreateInfo imageInfo{};
        imageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        imageInfo.extent.width = m_Width;
        imageInfo.extent.height = m_Height;
        imageInfo.mipLevels = m_MipLevels;
        if (isVolume)
        {
            imageInfo.imageType = VK_IMAGE_TYPE_3D;
            imageInfo.extent.depth = m_Depth;
            imageInfo.arrayLayers = 1;        // 3D images use depth, not layers
        }
        else
        {
            imageInfo.imageType = VK_IMAGE_TYPE_2D;
            imageInfo.extent.depth = 1;
            imageInfo.arrayLayers = m_ArrayLayers;
        }
        imageInfo.format = vkFmt;
        imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
        imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
        imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        imageInfo.flags = m_CreateFlags;
        // UNORM display alias, see GetDisplayView. Listing the only two view formats keeps the driver free to
        // use its compressed layouts, which a bare MUTABLE_FORMAT can disable.
        const VkFormat viewFormats[2] = { vkFmt, ToVkFormat(ToUnormFormat(m_Format)) };
        VkImageFormatListCreateInfo formatList{ VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO };
        if (IsSrgbFormat(m_Format))
        {
            imageInfo.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
            formatList.viewFormatCount = 2;
            formatList.pViewFormats    = viewFormats;
            imageInfo.pNext            = &formatList;
        }

        if (isDepth)
        {
            // TRANSFER_SRC so the frame debugger can vkCmdCopyImage depth attachments into capture archives,
            // TRANSFER_DST for the clear at creation.
            imageInfo.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT
                            | VK_IMAGE_USAGE_SAMPLED_BIT
                            | VK_IMAGE_USAGE_TRANSFER_DST_BIT
                            | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        }
        else if (isVolume)
        {
            // 3D atlases never render-target; only compute writes + shader reads.
            // Caller-supplied extraUsage carries STORAGE_BIT.
            imageInfo.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT
                            | VK_IMAGE_USAGE_TRANSFER_SRC_BIT
                            | VK_IMAGE_USAGE_SAMPLED_BIT;
        }
        else if (isCompressed)
        {
            // BCn is never blitted (mips pre-baked) nor render-targeted -- COLOR_ATTACHMENT is invalid
            // for compressed formats and would fail image creation.
            imageInfo.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT
                            | VK_IMAGE_USAGE_SAMPLED_BIT;
        }
        else
        {
            imageInfo.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT
                            | VK_IMAGE_USAGE_TRANSFER_SRC_BIT
                            | VK_IMAGE_USAGE_SAMPLED_BIT
                            | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        }
        imageInfo.usage |= m_ExtraUsage;

        // Cross-queue CONCURRENT opt-in by usage:
        //   * STORAGE_BIT: typical compute outputs (GTAO chain, future cluster textures) read on graphics-B.
        //   * DEPTH_STENCIL_ATTACHMENT_BIT + SAMPLED_BIT: depth textures sampled by compute (SceneDepth ->
        //     GTAODepthPrefilter). Depth has no DCC so CONCURRENT is overhead-free.
        //   * crossQueue: color targets the async passes read (slim G-buffer).
        //   * Uploaded textures: written on the transfer or graphics queue, sampled by raster and by RT shading.
        // Other color RTs (SceneColor, LDR output) stay EXCLUSIVE to preserve AMD DCC; only graphics reads them.
        const bool isStorage  = (imageInfo.usage & VK_IMAGE_USAGE_STORAGE_BIT) != 0;
        const bool isSampledDepth = (imageInfo.usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT) != 0
                                 && (imageInfo.usage & VK_IMAGE_USAGE_SAMPLED_BIT) != 0;
        if (isStorage || isSampledDepth || isCompressed || data || m_CrossQueue)
            VulkanContext::Get().ApplyConcurrentSharing(imageInfo);

        m_Allocation = VulkanAllocator::AllocateImage(imageInfo, VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, m_Image);

        // Upload pixel data (color textures only; depth textures are never CPU-uploaded directly)
        if (data && !isDepth && (isCompressed || m_UploadBytes > 0))
        {
            // Pre-baked levels (BCn, or any format given with its byte size): one transfer submit copying every
            // stored mip with block-aligned regions, no 4-byte-texel assumption.
            std::vector<VkBufferImageCopy> regions;
            regions.reserve(m_MipLevels);
            u64 offset = 0;
            for (u32 mip = 0; mip < m_MipLevels; ++mip)
            {
                u32 mw = std::max(1u, m_Width  >> mip);
                u32 mh = std::max(1u, m_Height >> mip);
                VkBufferImageCopy r{};
                r.bufferOffset = offset; // payload-relative; UploadImageLevels rebases onto staging
                r.imageSubresource.aspectMask     = VK_IMAGE_ASPECT_COLOR_BIT;
                r.imageSubresource.mipLevel       = mip;
                r.imageSubresource.baseArrayLayer = 0;
                r.imageSubresource.layerCount     = 1;
                r.imageExtent = { mw, mh, 1 };
                regions.push_back(r);
                offset += TextureLevelBytes(m_Format, mw, mh);
            }
            m_LastUploadFence = UploadContext::Get().UploadImageLevels(data, m_UploadBytes, m_Image, regions);
            m_DidAsyncUpload = true;
        }
        else if (data && !isDepth)
        {
            u32 bytesPerPixel = 4; // RGBA8, R8, etc.; stb always gives RGBA
            VkDeviceSize imageSize = (VkDeviceSize)m_Width * m_Height * bytesPerPixel;

            m_LastUploadFence = UploadContext::Get().UploadImageMipped(
                data, imageSize, m_Image,
                m_Width, m_Height, m_MipLevels, m_ArrayLayers);
            m_DidAsyncUpload = true;
            // Upload runs async; CreateViewAndSampler defers bindless registration on the fence.
        }
        else
        {
            // No data (render target): clear, then leave in the read-only layout the RG imports assume. Entering it
            // straight from UNDEFINED would offer undefined texels to the first reader. Color 0, depth 1 (far).
            VkImageAspectFlags aspect = isDepth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
            VkImageLayout newLayout = isDepth
                ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
                : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            VkAccessFlags dstAccess = VK_ACCESS_SHADER_READ_BIT;
            if (isDepth) dstAccess |= VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT;

            VulkanContext::Get().DeferImageInit(m_Image, [image = m_Image, isDepth, aspect, newLayout, dstAccess,
                                                          mips = m_MipLevels, layers = m_ArrayLayers](VkCommandBuffer cmd) {
                VkImageMemoryBarrier barrier{};
                barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
                barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
                barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
                barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                barrier.image = image;
                barrier.subresourceRange.aspectMask = aspect;
                barrier.subresourceRange.baseMipLevel = 0;
                barrier.subresourceRange.levelCount = mips;
                barrier.subresourceRange.baseArrayLayer = 0;
                barrier.subresourceRange.layerCount = layers;
                barrier.srcAccessMask = 0;
                barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                    0, 0, nullptr, 0, nullptr, 1, &barrier);

                if (isDepth)
                {
                    const VkClearDepthStencilValue farDepth{ 1.0f, 0 };
                    vkCmdClearDepthStencilImage(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &farDepth, 1,
                        &barrier.subresourceRange);
                }
                else
                {
                    const VkClearColorValue zero{};
                    vkCmdClearColorImage(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1,
                        &barrier.subresourceRange);
                }

                barrier.oldLayout     = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
                barrier.newLayout     = newLayout;
                barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                barrier.dstAccessMask = dstAccess;
                // Every stage: the first use is a later command of the same primary, in a stage unknown here.
                vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                    0, 0, nullptr, 0, nullptr, 1, &barrier);
            });
        }
    }

    // ---- CreateViewAndSampler ----

    void VKTexture::CreateViewAndSampler()
    {
        LH_PROFILE_FUNCTION();

        const bool isDepth = IsDepthFormat(m_Format);
        const bool isCubemap = (m_ArrayLayers == 6) && (m_CreateFlags & VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT);
        const bool isVolume = (m_Depth > 1);
        VkFormat vkFmt = ToVkFormat(m_Format);

        VkImageViewCreateInfo viewInfo{};
        viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        viewInfo.image = m_Image;
        if (isCubemap)
            viewInfo.viewType = VK_IMAGE_VIEW_TYPE_CUBE;
        else if (isVolume)
            viewInfo.viewType = VK_IMAGE_VIEW_TYPE_3D;
        else if (m_ArrayLayers > 1 && isDepth)
            viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
        else
            viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
        viewInfo.format = vkFmt;
        viewInfo.subresourceRange.aspectMask = isDepth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
        viewInfo.subresourceRange.baseMipLevel = 0;
        viewInfo.subresourceRange.levelCount = m_MipLevels;
        viewInfo.subresourceRange.baseArrayLayer = 0;
        viewInfo.subresourceRange.layerCount = m_ArrayLayers;

        vkCreateImageView(VulkanContext::Get().GetDevice(), &viewInfo, nullptr, &m_ImageView);

        if (IsSrgbFormat(m_Format))
        {
            VkImageViewCreateInfo dispInfo = viewInfo;
            dispInfo.format = ToVkFormat(ToUnormFormat(m_Format));
            vkCreateImageView(VulkanContext::Get().GetDevice(), &dispInfo, nullptr, &m_DisplayView);
        }

        // Depth textures don't get a generic sampler registered in bindless.
        // Their sampling (e.g. shadow PCF) is set up externally with a dedicated VkSampler.
        // m_BindlessIndex stays at INVALID_BINDLESS_SLOT (default).
        if (isDepth)
        {
            m_Sampler = VK_NULL_HANDLE;
            return;
        }

        // Cubemap textures are bound to dedicated descriptor bindings, not bindless.
        if (isCubemap)
        {
            m_Sampler = VK_NULL_HANDLE;
            return;
        }

        // 3D atlases (volumetric in-scatter / density / history) carry no internal sampler;
        // the owning subsystem supplies a linear-clamp sampler at descriptor-write time.
        if (isVolume)
        {
            m_Sampler = VK_NULL_HANDLE;
            return;
        }

        // Integer textures (e.g. R32_Uint entity ID buffer, R16_Uint slim G-buffer material ID)
        // need nearest filtering and are not registered in bindless (sampled via dedicated descriptor).
        if (m_Format == TextureFormat::R32_Uint || m_Format == TextureFormat::R16_Uint)
        {
            VkSamplerCreateInfo intSamplerInfo{};
            intSamplerInfo.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
            intSamplerInfo.magFilter = VK_FILTER_NEAREST;
            intSamplerInfo.minFilter = VK_FILTER_NEAREST;
            intSamplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            intSamplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            intSamplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            intSamplerInfo.anisotropyEnable = VK_FALSE;
            intSamplerInfo.unnormalizedCoordinates = VK_FALSE;
            intSamplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
            vkCreateSampler(VulkanContext::Get().GetDevice(), &intSamplerInfo, nullptr, &m_Sampler);
            return;
        }

        VkSamplerAddressMode vkWrap = ToVkWrapMode(m_WrapMode);

        VkSamplerCreateInfo samplerInfo{};
        samplerInfo.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        samplerInfo.magFilter = ToVkFilter(m_MagFilter);
        samplerInfo.minFilter = ToVkFilter(m_MinFilter);
        samplerInfo.addressModeU = vkWrap;
        samplerInfo.addressModeV = ToVkWrapMode(m_WrapModeV);
        samplerInfo.addressModeW = vkWrap;
        samplerInfo.anisotropyEnable = VK_TRUE;
        samplerInfo.maxAnisotropy = VulkanContext::Get().GetPhysicalDeviceProperties().limits.maxSamplerAnisotropy;
        samplerInfo.borderColor = VK_BORDER_COLOR_INT_OPAQUE_BLACK;
        samplerInfo.unnormalizedCoordinates = VK_FALSE;
        samplerInfo.compareEnable = VK_FALSE;
        samplerInfo.compareOp = VK_COMPARE_OP_ALWAYS;
        samplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
        samplerInfo.minLod = 0.0f;
        samplerInfo.maxLod = static_cast<float>(m_MipLevels);

        vkCreateSampler(VulkanContext::Get().GetDevice(), &samplerInfo, nullptr, &m_Sampler);

        // Async uploads defer bindless registration on the fence; sync paths (e.g. color RTs
        // created with data==nullptr) have nothing to wait on, so register immediately.
        if (m_DidAsyncUpload)
            UploadContext::Get().PushPendingBind(&m_BindlessIndex, m_ImageView, m_Sampler, m_LastUploadFence);
        else
            m_BindlessIndex = VulkanContext::Get().GetBindlessSet().BindTexture(m_ImageView, m_Sampler);
    }

    VkImageView VKTexture::CreateLayerView(u32 layer) const
    {
        LH_PROFILE_FUNCTION();

        const bool isDepth = IsDepthFormat(m_Format);
        VkFormat vkFmt = ToVkFormat(m_Format);

        VkImageViewCreateInfo viewInfo{};
        viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        viewInfo.image = m_Image;
        viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
        viewInfo.format = vkFmt;
        viewInfo.subresourceRange.aspectMask = isDepth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
        viewInfo.subresourceRange.baseMipLevel = 0;
        viewInfo.subresourceRange.levelCount = m_MipLevels;
        viewInfo.subresourceRange.baseArrayLayer = layer;
        viewInfo.subresourceRange.layerCount = 1;

        VkImageView view = VK_NULL_HANDLE;
        vkCreateImageView(VulkanContext::Get().GetDevice(), &viewInfo, nullptr, &view);
        return view;
    }

    VkImageView VKTexture::CreateMipView(u32 mipLevel, bool forStorage) const
    {
        LH_PROFILE_FUNCTION();

        VkFormat vkFmt = ToVkFormat(m_Format);
        bool isCubemap = (m_ArrayLayers == 6) && (m_CreateFlags & VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT);

        VkImageViewCreateInfo viewInfo{};
        viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        viewInfo.image = m_Image;
        // Compute shaders use image2DArray (Dim=2D, Arrayed=1) -> need VK_IMAGE_VIEW_TYPE_2D_ARRAY
        if (isCubemap && forStorage)
            viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
        else if (isCubemap)
            viewInfo.viewType = VK_IMAGE_VIEW_TYPE_CUBE;
        else
            viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
        viewInfo.format = vkFmt;
        viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        viewInfo.subresourceRange.baseMipLevel = mipLevel;
        viewInfo.subresourceRange.levelCount = 1;
        viewInfo.subresourceRange.baseArrayLayer = 0;
        viewInfo.subresourceRange.layerCount = m_ArrayLayers;

        VkImageView view = VK_NULL_HANDLE;
        vkCreateImageView(VulkanContext::Get().GetDevice(), &viewInfo, nullptr, &view);
        return view;
    }

    std::string VKTexture::GetFormatString() const
    {
        switch (m_Format)
        {
            case TextureFormat::RGBA8:   return "RGBA8";
            case TextureFormat::RGBA16F: return "RGBA16F";
            case TextureFormat::RGBA32F: return "RGBA32F";
            case TextureFormat::RG16F:   return "RG16F";
            case TextureFormat::R32_Float: return "R32_Float";
            case TextureFormat::D32_Float: return "D32_Float";
            case TextureFormat::R32_Uint:  return "R32_Uint";
            case TextureFormat::R16_Uint:  return "R16_Uint";
            case TextureFormat::R16F:      return "R16F";
            case TextureFormat::RGB10A2_Unorm: return "RGB10A2";
            case TextureFormat::BC1_Unorm: return "BC1";
            case TextureFormat::BC4_Unorm: return "BC4";
            case TextureFormat::BC5_Unorm: return "BC5";
            case TextureFormat::BC7_Unorm: return "BC7";
            case TextureFormat::RGBA8_Srgb: return "RGBA8 sRGB";
            case TextureFormat::BC1_Srgb:   return "BC1 sRGB";
            case TextureFormat::BC7_Srgb:   return "BC7 sRGB";
            default: return "Unknown";
        }
    }

    void VKTexture::SetWrapMode(TextureWrapMode mode) {}
    void VKTexture::SetFilterMode(TextureFilterMode min, TextureFilterMode mag) {}
}
