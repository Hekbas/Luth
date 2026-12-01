#pragma once

#include "luth/renderer/resources/Texture.h"
#include "VulkanAllocator.h"
#include "VulkanDescriptors.h" // for BindlessDescriptorSet::INVALID_BINDLESS_SLOT

namespace Luth
{
    // Concrete Vulkan-backed Texture. Owns the VkImage / VkImageView / VkSampler trio plus the
    // VMA allocation and the bindless descriptor slot the texture is registered into. Three
    // constructors cover the common shapes: (data, default sampler), (data, custom sampler
    // settings), and (storage / cubemap, no upload; filled by compute or blit later).
    class VKTexture : public Texture
    {
    public:
        void SetBudgetBytes(u64 bytes) { m_BudgetBytes = bytes; }   // TextureBudget reservation to release
        VKTexture(u32 width, u32 height, TextureFormat format, const void* data);
        VKTexture(u32 width, u32 height, TextureFormat format, const void* data, const TextureSettings& settings);
        // Pre-baked compressed (BCn) constructor: data = full concatenated mip chain (sizeBytes), mipLevels stored.
        VKTexture(u32 width, u32 height, TextureFormat format, const void* data, u64 sizeBytes,
                  u32 mipLevels, const TextureSettings& settings);
        // Cubemap / storage / render target constructor (no data upload; filled via compute, blit or attachment).
        // crossQueue: a color target that async compute reads. Storage and depth images are always shared.
        VKTexture(u32 width, u32 height, TextureFormat format, u32 arrayLayers, VkImageCreateFlags createFlags,
                  u32 mipLevels, VkImageUsageFlags extraUsage = 0, bool crossQueue = false);
        // 3D storage image (no data upload; filled via compute). Sampler is null; the consumer
        // subsystem provides its own (volumetrics wants linear-clamp, not bindless anisotropic).
        VKTexture(u32 width, u32 height, u32 depth, TextureFormat format, VkImageUsageFlags extraUsage = 0);
        virtual ~VKTexture();

        virtual void Bind(u32 slot = 0) const override;

        virtual u32 GetWidth() const override { return m_Width; }
        virtual u32 GetHeight() const override { return m_Height; }
        virtual u32 GetDepth() const override { return m_Depth; }
        virtual u32 GetRendererID() const override { return 0; } // Not used in Vulkan
        virtual const fs::path& GetPath() const override { return m_Path; }

        virtual TextureFormat GetFormat() const override { return m_Format; }
        virtual std::string GetFormatString() const override;

        virtual TextureWrapMode GetWrapMode() const override { return m_WrapMode; }
        virtual TextureWrapMode GetWrapModeV() const override { return m_WrapModeV; }
        virtual void SetWrapMode(TextureWrapMode mode) override;

        virtual std::pair<TextureFilterMode, TextureFilterMode> GetFilterMode() const override { return { m_MinFilter, m_MagFilter }; }
        virtual void SetFilterMode(TextureFilterMode min, TextureFilterMode mag) override;

        virtual int GetMipLevels() const override { return m_MipLevels; }
        virtual void GenerateMipmaps() override {}

        virtual void SetDebugName(const char* name) override;

        VkImage GetImage() const { return m_Image; }
        VkImageView GetImageView() const { return m_ImageView; }
        // View for UI display, which writes texels straight to the UNORM swapchain: an *_Srgb texture must
        // reach it still encoded, so it gets a UNORM alias of the same image. Equals GetImageView otherwise.
        VkImageView GetDisplayView() const { return m_DisplayView ? m_DisplayView : m_ImageView; }
        VkSampler GetSampler() const { return m_Sampler; }
        u64 GetUploadFence() const { return m_LastUploadFence; }   // 0 = nothing uploaded through UploadContext
        u32 GetArrayLayers() const { return m_ArrayLayers; }

        // Create a view for a single mip level (all array layers). Caller must destroy the returned view.
        // forStorage: use VK_IMAGE_VIEW_TYPE_2D_ARRAY instead of CUBE for compute storage image bindings.
        VkImageView CreateMipView(u32 mipLevel, bool forStorage = false) const;

        // Create a 2D view for a single array layer (all mips). Caller must destroy the returned view.
        VkImageView CreateLayerView(u32 layer) const;

        // Bindless Support
        virtual u32 GetBindlessIndex() const override { return m_BindlessIndex; }

    private:
        void CreateImage(const void* data);
        void CreateViewAndSampler();
        void RegisterBindless();
        void UnregisterBindless();

        fs::path m_Path;
        u32 m_Width, m_Height;
        u32 m_Depth = 1;   // > 1 selects VK_IMAGE_TYPE_3D + VK_IMAGE_VIEW_TYPE_3D paths
        TextureFormat m_Format;
        TextureWrapMode m_WrapMode = TextureWrapMode::Repeat;
        TextureWrapMode m_WrapModeV = TextureWrapMode::Repeat;   // differs from U only for a per-axis source sampler
        TextureFilterMode m_MinFilter = TextureFilterMode::Linear, m_MagFilter = TextureFilterMode::Linear;

        u32 m_MipLevels = 1;
        u32 m_ArrayLayers = 1;
        u64 m_UploadBytes = 0; // compressed payload size for the pre-baked upload path (0 = derive w*h*4)
        u64 m_BudgetBytes = 0; // bytes reserved in TextureBudget (asset textures); released with the texture
        VkImageCreateFlags m_CreateFlags = 0;
        VkImageUsageFlags m_ExtraUsage = 0;
        bool m_CrossQueue = false;

        VkImage m_Image = VK_NULL_HANDLE;
        VmaAllocation m_Allocation = nullptr;
        VkImageView m_ImageView = VK_NULL_HANDLE;
        VkImageView m_DisplayView = VK_NULL_HANDLE;   // UNORM alias of an *_Srgb image (MUTABLE_FORMAT)
        VkSampler m_Sampler = VK_NULL_HANDLE;
        u32 m_BindlessIndex = BindlessDescriptorSet::INVALID_BINDLESS_SLOT;

        // Set when CreateImage routed pixel data through UploadContext (color non-depth path);
        // CreateViewAndSampler then defers bindless registration via the pending-bind pump.
        u64 m_LastUploadFence = 0;
        bool m_DidAsyncUpload = false;
    };
}
