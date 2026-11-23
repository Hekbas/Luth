#pragma once

#include "luth/core/types/LuthTypes.h"

#include <memory>

namespace Luth
{
    class Texture;

    // Full = every feature; Reduced = raster, IBL, cluster lights, sun shadows, fog and native TAA, with no ReSTIR,
    // reflections, denoisers, AO history, path tracer or upscaling (and none of their images).
    enum class ViewTier : u8 { Full, Reduced };

    // Persistent render targets shared across passes. LDR and Selection are at the output extent, the rest at the
    // internal extent (output x scale). see arch/rendering-pipeline.md "Extents"
    // Owns SceneColor / SceneDepth / EntityID / LDR / Selection {mask,depth} and the 4 slim
    // G-buffer attachments (normal / roughness / motion vectors / material ID).
    // Allocate() runs once after the backend exists; Resize() recreates them when the viewport changes.
    class FrameTargets
    {
    public:
        FrameTargets() = default;

        void Allocate(u32 width, u32 height);
        void Resize(u32 width, u32 height);   // output extent; keeps the internal scale

        // Recreates only the internal-extent images. The caller drains the GPU and drops the ViewResources first.
        void SetInternalScale(f32 scale);
        f32  GetInternalScale() const { return m_InternalScale; }
        u32  GetOutputWidth()   const { return m_OutputW; }
        u32  GetOutputHeight()  const { return m_OutputH; }

        // The tier the view's resources are allocated for; ViewResources are keyed by these targets.
        void     SetTier(ViewTier tier) { m_Tier = tier; }
        ViewTier GetTier() const        { return m_Tier; }

        const std::shared_ptr<Texture>& GetSceneColor()       const { return m_SceneColor; }
        const std::shared_ptr<Texture>& GetSceneDepth()       const { return m_SceneDepth; }
        const std::shared_ptr<Texture>& GetEntityIDBuffer()   const { return m_EntityIDBuffer; }
        const std::shared_ptr<Texture>& GetLDROutput()        const { return m_LDROutput; }
        const std::shared_ptr<Texture>& GetSelectionMask()    const { return m_SelectionMask; }
        const std::shared_ptr<Texture>& GetSelectionDepth()   const { return m_SelectionDepth; }
        const std::shared_ptr<Texture>& GetSlimNormal()       const { return m_SlimNormal; }
        const std::shared_ptr<Texture>& GetSlimRoughness()    const { return m_SlimRoughness; }
        const std::shared_ptr<Texture>& GetSlimMotion()       const { return m_SlimMotion; }
        const std::shared_ptr<Texture>& GetSlimMaterialID()   const { return m_SlimMaterialID; }
        const std::shared_ptr<Texture>& GetSlimSpecularF0()   const { return m_SlimSpecularF0; }

        bool IsAllocated() const { return m_SceneColor != nullptr; }

    private:
        void AllocateInternal();

        u32      m_OutputW = 0, m_OutputH = 0;
        f32      m_InternalScale = 1.0f;
        ViewTier m_Tier = ViewTier::Full;
        std::shared_ptr<Texture> m_SceneColor;
        std::shared_ptr<Texture> m_SceneDepth;
        std::shared_ptr<Texture> m_EntityIDBuffer;
        std::shared_ptr<Texture> m_LDROutput;
        std::shared_ptr<Texture> m_SelectionMask;
        std::shared_ptr<Texture> m_SelectionDepth;
        // Slim G-buffer. Written by SlimGBufferPass between DepthPrepass and GTAO.
        std::shared_ptr<Texture> m_SlimNormal;     // RG16F: octahedral world-space normal
        std::shared_ptr<Texture> m_SlimRoughness;  // R8: perceptual roughness
        std::shared_ptr<Texture> m_SlimMotion;     // RG16F: NDC motion delta (currNDC - prevNDC)
        std::shared_ptr<Texture> m_SlimMaterialID; // R16U: bindless material slot
        std::shared_ptr<Texture> m_SlimSpecularF0; // RGBA8 sRGB: specular F0 (rgb) for the DI resolve
    };
}
