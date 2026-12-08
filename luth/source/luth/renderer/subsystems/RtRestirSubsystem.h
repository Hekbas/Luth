#pragma once

#include "luth/core/types/LuthTypes.h"
#include "luth/memory/ReservedTagRange.h"
#include "luth/renderer/rendergraph/RenderGraph.h"
#include "luth/renderer/backend/vulkan/VulkanComputePipeline.h"

#include <memory>
#include <string>
#include <vector>

namespace Luth
{
    class FrameTargets;
    class RenderPipeline;
    struct ViewResources;

    // ReSTIR DI (Bitterli 2020): spatiotemporal reservoir resampling for the point lights.
    // Owns 4 compute pipelines (initial RIS+visibility, temporal reuse, spatial reuse + final
    // visibility, demodulated shade) + the pass-local descriptor layout. Single scratch reservoir +
    // spatial/history buffer + DI image are per-view (allocated in ViewResources); temporal history
    // is the previous frame's SPATIAL output. rayQuery-in-compute (initial + spatial) reads the TLAS
    // via Set 0 binding 6. see arch/rendering-pipeline.md
    class RtRestirSubsystem
    {
    public:
        void Init(RenderPipeline& pipeline);
        void Shutdown();

        bool OnShaderReloaded(const std::string& name, const std::vector<u32>& spv);

        // Stable per-view Set 2 writes: b0 depth, b1 slimNormal, b2 scratch reservoir, b3 DI image,
        // b4 history (= the spatial buffer), b5 motion, b6 spatial output (same buffer as b4).
        void WriteView(ViewResources& vr, FrameTargets& targets);

        // Initial RIS + visibility, temporal reuse, spatial reuse, then demodulated shade. Returns the
        // demodulated diffuse (di) + specular (spec) DI image handles consumed by GeometryPass +
        // the SVGF denoisers. No-op handles when disabled / no TLAS. slimMotion feeds temporal
        // reprojection; slimRoughness feeds the combined diffuse+spec RIS target + the specular shade.
        // confidence: one image, both signals come from the same reservoir.
        struct Outputs { RG::ResourceHandle di, spec, confidence; };
        Outputs AddPasses(RG::RenderGraph& rg, RG::ResourceHandle sceneDepth, RG::ResourceHandle slimNormal,
                          RG::ResourceHandle slimMotion, RG::ResourceHandle slimRoughness,
                          RG::ResourceHandle slimSpecularF0);   // the shade pass's Fresnel reflectance

        // Half-res DI bilateral upscale (shared bilateral_upscale.slang). Reads the half-res denoised DI
        // (svgfDiHalf / svgfDiSpecHalf) + full-res depth/normal, writes the full svgfDenoised /
        // svgfDiSpecDenoised. specular picks the channel. Only wired when RestirSettings::halfResolution.
        VkDescriptorSetLayout GetUpscaleLayout() const { return m_UpscaleSetLayout; }
        void WriteUpscaleView(ViewResources& vr, FrameTargets& targets);
        RG::ResourceHandle AddUpscalePass(RG::RenderGraph& rg, RG::ResourceHandle half,
                                          RG::ResourceHandle sceneDepth, RG::ResourceHandle slimNormal, bool specular);

        VkSampler             GetSampler()   const { return m_Sampler; }
        VkDescriptorSetLayout GetSetLayout() const { return m_SetLayout; }

        // Per-view persistent reservoir buffer tag: Garlic large-tagged, freed only on resize.
        // Reserved high range, disjoint from the per-frame FreeTag(N-2) sweep.
        u32  NextReservoirTag() { return m_Tags.Mint(); }
        void ReleaseReservoirTag(u32 t) { m_Tags.Release(t); }

        // Backed by RestirSettings::enabled on the RenderingSystem (the editor toggles the setting).
        // GlobalSubsystem reads IsEnabled() to gate restirParams.x; keep it pointing at the setting
        // so the consumption flag tracks the same source AddPasses tests. Out-of-line: needs the
        // RenderingSystem definition, which can't be pulled into this header (RenderPipeline cycle).
        bool IsEnabled() const;
        void SetEnabled(bool e);

    private:
        RenderPipeline* m_Pipeline = nullptr;

        std::unique_ptr<VKComputePipeline> m_InitialPipeline;
        std::unique_ptr<VKComputePipeline> m_TemporalPipeline;
        std::unique_ptr<VKComputePipeline> m_SpatialPipeline;
        std::unique_ptr<VKComputePipeline> m_ShadePipeline;
        std::unique_ptr<VKComputePipeline> m_UpscalePipeline;   // half-res DI bilateral upscale to full

        VkSampler             m_Sampler          = VK_NULL_HANDLE;
        VkDescriptorSetLayout m_SetLayout        = VK_NULL_HANDLE;   // Set 2 (pass-local)
        VkDescriptorSetLayout m_UpscaleSetLayout = VK_NULL_HANDLE;   // Set 1 for the upscale pass

        std::vector<u32> m_InitialSpv;
        std::vector<u32> m_TemporalSpv;
        std::vector<u32> m_SpatialSpv;
        std::vector<u32> m_ShadeSpv;
        std::vector<u32> m_UpscaleSpv;

        Memory::ReservedTagRange m_Tags{ 0xFFFF0000u, 0x8000u };   // persistent reservoir allocations
    };
}
