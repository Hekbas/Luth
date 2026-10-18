#pragma once

#include "luth/core/types/LuthTypes.h"
#include "luth/memory/GPUTaggedPageAllocator.h"
#include "luth/renderer/lighting/LightTypes.h"
#include "luth/renderer/rendergraph/RenderGraph.h"
#include "luth/renderer/resources/Texture.h"
#include "luth/renderer/backend/vulkan/VulkanComputePipeline.h"
#include "luth/renderer/backend/vulkan/VulkanPipeline.h"

#include <memory>
#include <string>
#include <vector>

#include <vulkan/vulkan.h>

namespace Luth
{
    class FrameTargets;
    class RenderPipeline;
    struct ViewResources;
    struct GatheredFogVolumes;

    // Froxel volumetric fog over a fog-owned log grid (common/froxel.slang). Four passes:
    //   InjectScatter: per froxel at a jittered point, the medium (scene height medium + FogVolumes + noise) and its
    //                  ray-queried single scattering (sun, one RIS local light, one phase-sampled sky ray). Writes
    //                  (albedo * J, sigma_t) to volInScatter.
    //   Resolve:       temporal filter before integration: blends with the history reprojected through last frame's
    //                  view and grid (ping-pong HistA/B by ViewHistory parity).
    //   Integrate:     front-to-back march of the filtered history into (in-scatter, transmittance), written over
    //                  volInScatter.
    //   Composite:     fullscreen blend onto sceneColor; transparents read the same atlas per fragment.
    // The viz pass (Vol Density / Vol In-Scatter ShadeMode) reads sigma_t from the history and the integrated atlas.
    //
    // Atlases live on ViewResources (persistent VMA). Per-frame FogVolume SSBO routes through
    // GPUTaggedPageAllocator, mirroring LightingSubsystem::UploadLightSSBO.
    class VolumetricSubsystem
    {
    public:
        void Init(RenderPipeline& pipeline);
        void Shutdown();

        bool OnShaderReloaded(const std::string& name, const std::vector<u32>& spv);

        // Allocates a FogVolume SSBO region from GPUTaggedPageAllocator and copies the gathered
        // header + flexible array. Returns the region; caches m_LastFogVolumeRegion for the
        // injection pass binding. Returns an empty region when no JobContext (off the fiber path)
        // or when allocation fails.
        Memory::GPUSubRegion UploadFogVolumeSSBO(const GatheredFogVolumes& volumes);

        // Stable per-view writes for the inject pass: b0 (noise sampler), b1 (volInScatter storage), b6 (scene depth).
        void WriteInjectScatterView(ViewResources& vr, FrameTargets& targets);

        // Per-frame rewrite of the inject set's SSBOs (Light b2, ClusterGrid b3, LightIndex b4, FogVolume b5). False
        // when a region is missing: the caller skips the fog chain rather than read a stale binding.
        bool WriteInjectScatterPerFrame(const Memory::GPUSubRegion& lightSSBORegion,
                                        const Memory::GPUSubRegion& clusterGridRegion,
                                        const Memory::GPUSubRegion& lightIndexRegion,
                                        const Memory::GPUSubRegion& fogVolumeRegion);

        // Inject pass: writes volInScatter (raw per-frame sample). Async-compute; reads the TLAS and the scene depth.
        RG::ResourceHandle AddInjectScatterPass(RG::RenderGraph& rg, RG::ResourceHandle sceneDepth);

        // Stable per-view write for the integrate pass: b1 (volInScatter storage). b0 (filtered history) follows
        // parity per frame.
        void WriteIntegrateView(ViewResources& vr);
        void WriteIntegratePerFrame(ViewResources& vr, u32 frameAbs);

        // Integrate: reads the resolve's filtered history, writes the integrated atlas over volInScatter (scratch =
        // the inject pass's handle, so RG orders it after the resolve's read).
        RG::ResourceHandle AddIntegratePass(RG::RenderGraph& rg, RG::ResourceHandle filtered, RG::ResourceHandle scratch);

        // Stable per-view writes for the resolve pass: only b0 (volInScatter scratch sampler) is
        // stable. b1 (prev history sampler) + b2 (curr history storage write target) parity-rewrite
        // per frame to ping-pong over volInScatterHistA / volInScatterHistB.
        void WriteResolveView(ViewResources& vr);

        // Per-frame rewrite of resolve b1 + b2: parity picks (HistA, HistB) vs (HistB, HistA)
        // for (read prev, write curr).
        void WriteResolvePerFrame(ViewResources& vr, u32 frameAbs);

        // Temporal filter before integration: reads the raw inject output + the previous filtered history (reprojected
        // through last frame's view and fog grid), blends by temporalAlpha, writes the current history. Returns it.
        RG::ResourceHandle AddResolvePass(RG::RenderGraph& rg, RG::ResourceHandle scratchInScatter);

        // Per-view writes for the composite pass: b0 (sceneDepth), b2 (blue noise).
        void WriteCompositeView(ViewResources& vr, FrameTargets& targets);

        // Per-frame rewrite of composite b1: the integrated atlas.
        void WriteCompositePerFrame(ViewResources& vr, FrameTargets& targets, u32 frameAbs);

        // Viz descriptor: b0 (sceneDepth) and b2 (integrated atlas) stable; b1 (filtered history, sigma_t) follows
        // parity in WriteVizPerFrame.
        void WriteVizView(ViewResources& vr, FrameTargets& targets);
        void WriteVizPerFrame(ViewResources& vr, u32 frameAbs);

        // Debug graphics pass: blits a heat-mapped density or raw in-scatter radiance over LDR.
        // ShadeMode::VolumetricDensity -> mode 0; VolumetricInScatter -> mode 1.
        RG::ResourceHandle AddVizPass(RG::RenderGraph& rg, RG::ResourceHandle ldrInput,
                                      RG::ResourceHandle density, RG::ResourceHandle inScatter,
                                      RG::ResourceHandle sceneDepth, u32 mode);

        // Graphics pass: blends fog-modulated radiance back into sceneColor via standard alpha blend.
        RG::ResourceHandle AddCompositePass(RG::RenderGraph& rg, RG::ResourceHandle sceneColor,
                                            RG::ResourceHandle sceneDepth,
                                            RG::ResourceHandle resolvedInScatter);

        VkSampler                   GetSampler()              const { return m_Sampler; }
        const Memory::GPUSubRegion& GetLastFogVolumeRegion()  const { return m_LastFogVolumeRegion; }
        VkDescriptorSetLayout       GetInjectScatterLayout()  const { return m_InjectScatterDescLayout; }
        VkDescriptorSetLayout       GetIntegrateLayout()      const { return m_IntegrateDescLayout; }
        VkDescriptorSetLayout       GetResolveLayout()        const { return m_ResolveDescLayout; }
        VkDescriptorSetLayout       GetCompositeLayout()      const { return m_CompositeDescLayout; }
        VkDescriptorSetLayout       GetVizLayout()            const { return m_VizDescLayout; }

    private:
        void BakeNoiseVolume(VkDevice device);
        RenderPipeline*      m_Pipeline = nullptr;
        VkSampler            m_Sampler  = VK_NULL_HANDLE;
        Memory::GPUSubRegion m_LastFogVolumeRegion{};

        // Inject. The pipeline carries the cutout 5-set layout [global, inject, EMPTY, Material, bindless]:
        // material_bindings_rt.slang hardcodes Set 3/4, but inject has no pass-local Set 2, so an empty layout fills
        // index 2 (never bound; the shader doesn't reference it).
        VkDescriptorSetLayout              m_InjectScatterDescLayout = VK_NULL_HANDLE;
        VkDescriptorSetLayout              m_EmptySet2Layout         = VK_NULL_HANDLE;
        std::unique_ptr<VKComputePipeline> m_InjectScatterPipeline;
        std::vector<u32>                   m_InjectScatterSpv;

        // Integrate.
        VkDescriptorSetLayout              m_IntegrateDescLayout = VK_NULL_HANDLE;
        std::unique_ptr<VKComputePipeline> m_IntegratePipeline;
        std::vector<u32>                   m_IntegrateSpv;

        // Resolve.
        VkDescriptorSetLayout              m_ResolveDescLayout = VK_NULL_HANDLE;
        std::unique_ptr<VKComputePipeline> m_ResolvePipeline;
        std::vector<u32>                   m_ResolveSpv;

        // Composite.
        VkDescriptorSetLayout              m_CompositeDescLayout = VK_NULL_HANDLE;
        std::unique_ptr<VKPipeline>        m_CompositePipeline;
        std::vector<u32>                   m_FullscreenVertSpv;
        std::vector<u32>                   m_CompositeFragSpv;

        // Debug viz.
        VkDescriptorSetLayout              m_VizDescLayout = VK_NULL_HANDLE;
        std::unique_ptr<VKPipeline>        m_VizPipeline;
        std::vector<u32>                   m_VizFragSpv;

        // 3D Worley-FBM noise (128^3 RGBA8). Single shared instance, baked once at Init; modulates
        // the inject's medium. Tile-friendly LINEAR+REPEAT sampler (m_Sampler is CLAMP_TO_EDGE).
        std::shared_ptr<Texture>           m_NoiseTexture;
        VkSampler                          m_NoiseSampler = VK_NULL_HANDLE;

        // 2D blue-noise dither (Roberts R2 quasi-random, 64^2 R8). Composite jitters sliceW +/-0.5
        // slices to break Wronski log-Z banding; TAA integrates the dither over ~6 frames into
        // smooth gradients. NEAREST+REPEAT sampler; bilinear destroys the spectral properties.
        std::shared_ptr<Texture>           m_BlueNoise2D;
        VkSampler                          m_BlueNoiseSampler = VK_NULL_HANDLE;
    };
}
