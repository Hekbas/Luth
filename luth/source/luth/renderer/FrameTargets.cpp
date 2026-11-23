#include "luthpch.h"
#include "luth/renderer/FrameTargets.h"
#include "luth/renderer/resources/Texture.h"
#include "luth/renderer/backend/vulkan/VulkanTexture.h"

namespace Luth
{
    void FrameTargets::Allocate(u32 width, u32 height)
    {
        m_OutputW = width;
        m_OutputH = height;
        m_LDROutput      = Texture::Create(width, height, TextureFormat::RGBA8);
        m_SelectionMask  = Texture::Create(width, height, TextureFormat::RGBA8);
        m_SelectionDepth = Texture::Create(width, height, TextureFormat::D32_Float);
        m_LDROutput->SetDebugName("LDROutput");
        m_SelectionMask->SetDebugName("SelectionMask");
        m_SelectionDepth->SetDebugName("SelectionDepth");
        AllocateInternal();
    }

    void FrameTargets::AllocateInternal()
    {
        const u32 width  = std::max(static_cast<u32>(std::lround(m_OutputW * m_InternalScale)), 1u);
        const u32 height = std::max(static_cast<u32>(std::lround(m_OutputH * m_InternalScale)), 1u);
        m_SceneColor     = Texture::Create(width, height, TextureFormat::RGBA16F);
        m_SceneDepth     = Texture::Create(width, height, TextureFormat::D32_Float);
        m_EntityIDBuffer = Texture::Create(width, height, TextureFormat::R32_Uint);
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
        m_EntityIDBuffer->SetDebugName("EntityIDBuffer");
        m_SlimNormal->SetDebugName("SlimNormal");
        m_SlimRoughness->SetDebugName("SlimRoughness");
        m_SlimMotion->SetDebugName("SlimMotion");
        m_SlimMaterialID->SetDebugName("SlimMaterialID");
        m_SlimSpecularF0->SetDebugName("SlimSpecularF0");
    }

    void FrameTargets::SetInternalScale(f32 scale)
    {
        if (scale == m_InternalScale) return;
        m_InternalScale = scale;
        if (IsAllocated()) AllocateInternal();
    }

    void FrameTargets::Resize(u32 width, u32 height)
    {
        // Guard against unsigned underflow from negative float->u32 casts at startup,
        // and mirror the existing clamp (skip when targets aren't initialised yet).
        if (!m_SceneColor || width == 0 || height == 0 || width > 16384 || height > 16384)
            return;
        // No-op when size is unchanged: Allocate replaces every texture's shared_ptr
        // unconditionally, which would silently invalidate the size-keyed ViewResources cache.
        if (m_OutputW == width && m_OutputH == height)
            return;
        Allocate(width, height);
    }
}
