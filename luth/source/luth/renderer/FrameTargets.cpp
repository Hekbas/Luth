#include "luthpch.h"
#include "luth/renderer/FrameTargets.h"
#include "luth/renderer/resources/Texture.h"
#include "luth/renderer/backend/vulkan/VulkanTexture.h"

namespace Luth
{
    void FrameTargets::Allocate(u32 width, u32 height)
    {
        m_SceneColor     = Texture::Create(width, height, TextureFormat::RGBA16F);
        m_SceneDepth     = Texture::Create(width, height, TextureFormat::D32_Float);
        m_LDROutput      = Texture::Create(width, height, TextureFormat::RGBA8);
        m_EntityIDBuffer = Texture::Create(width, height, TextureFormat::R32_Uint);
        m_SelectionMask  = Texture::Create(width, height, TextureFormat::RGBA8);
        m_SelectionDepth = Texture::Create(width, height, TextureFormat::D32_Float);
        // Slim G-buffer: written by SlimGBufferPass; feeds TAA and the async-compute RT + denoise passes.
        auto makeSlim = [&](TextureFormat format)
        {
            return std::make_shared<VKTexture>(width, height, format, 1u, 0u, 1u, 0u, /*crossQueue*/ true);
        };
        m_SlimNormal     = makeSlim(TextureFormat::RG16F);
        m_SlimRoughness  = makeSlim(TextureFormat::R8);
        m_SlimMotion     = makeSlim(TextureFormat::RG16F);
        m_SlimMaterialID = makeSlim(TextureFormat::R16_Uint);
        m_SlimSpecularF0 = makeSlim(TextureFormat::RGBA8_Srgb);

        // Named so a validation layout/format complaint identifies the target instead of a bare handle.
        m_SceneColor->SetDebugName("SceneColor");
        m_SceneDepth->SetDebugName("SceneDepth");
        m_LDROutput->SetDebugName("LDROutput");
        m_EntityIDBuffer->SetDebugName("EntityIDBuffer");
        m_SelectionMask->SetDebugName("SelectionMask");
        m_SelectionDepth->SetDebugName("SelectionDepth");
        m_SlimNormal->SetDebugName("SlimNormal");
        m_SlimRoughness->SetDebugName("SlimRoughness");
        m_SlimMotion->SetDebugName("SlimMotion");
        m_SlimMaterialID->SetDebugName("SlimMaterialID");
        m_SlimSpecularF0->SetDebugName("SlimSpecularF0");
    }

    void FrameTargets::Resize(u32 width, u32 height)
    {
        // Guard against unsigned underflow from negative float->u32 casts at startup,
        // and mirror the existing clamp (skip when targets aren't initialised yet).
        if (!m_SceneColor || width == 0 || height == 0 || width > 16384 || height > 16384)
            return;
        // No-op when size is unchanged: Allocate replaces every texture's shared_ptr
        // unconditionally, which would silently invalidate the size-keyed ViewResources cache.
        if (m_SceneColor->GetWidth() == width && m_SceneColor->GetHeight() == height)
            return;
        Allocate(width, height);
    }
}
