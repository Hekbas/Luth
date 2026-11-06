#include "luthpch.h"
#include "luth/renderer/RenderPipeline.h"
#include "luth/renderer/subsystems/GlobalSubsystem.h"
#include "luth/renderer/subsystems/GTAOSubsystem.h"
#include "luth/renderer/subsystems/PostProcessSubsystem.h"
#include "luth/renderer/subsystems/EditorOverlaysSubsystem.h"
#include "luth/renderer/subsystems/VolumetricSubsystem.h"
#include "luth/renderer/subsystems/RtSubsystem.h"
#include "luth/scene/systems/RenderingSystem.h"
#include "luth/renderer/backend/vulkan/VulkanContext.h"
#include "luth/renderer/backend/vulkan/VulkanTexture.h"
#include "luth/renderer/backend/vulkan/VulkanBuffer.h"
#include "luth/renderer/resources/Texture.h"
#include "luth/renderer/settings/GTAOSettings.h"
#include "luth/renderer/settings/PostProcessSettings.h"
#include "luth/renderer/settings/VolumetricSettings.h"
#include "luth/renderer/settings/HarnessRenderSettings.h"
#include "luth/renderer/Renderer.h"
#include "luth/memory/GPUTaggedPageAllocator.h"
#include "luth/core/diagnostics/Log.h"

namespace Luth
{
    // Per-view pool: cycled sets allocate MAX_FRAMES_IN_FLIGHT instances each. Capacity bumped on
    // every subsystem addition; silent vkAllocateDescriptorSets failure on overflow returns
    // VK_NULL_HANDLE handles and skips the draw with no log. Bump generously; pool memory is cheap.
    static constexpr u32 k_ViewPoolMaxSets              = 207;  // + DiSpecular SVGF x7 + GI upscale + DI upscale x2 + refl upscale + bloom pyramid sets + GTAO temporal x2
    static constexpr u32 k_ViewPoolUniformBufferCount   = 48;
    static constexpr u32 k_ViewPoolStorageImageCount    = 254;  // + DiSpecular SVGF + restir Set 2 b8 + GI upscale b3 + DI upscale x2 + refl upscale b3 + bloom pyramid mips + GTAO temporal b3-b5 x2
    static constexpr u32 k_ViewPoolStorageBufferCount   = 129;  // + Transparency b2 OIT nodes x3 + Set 0 clamp stats x3
    static constexpr u32 k_ViewPoolCombinedSamplerCount = 338;  // + TAA b4 reactive x3 + b5 highlight x3 + GTAO temporal b0-b2 x2 + Set 0 b9 LTC table x3 + restir Set 2 b9 slim F0 x3 + Set 0 b7 environment cube x3 + DiSpecular SVGF + restir Set 2 b7 + GI upscale b0-b2 + DI upscale x2 b0-b2 + refl upscale b0-b2 + SVGF reproject b10 / atrous b5 x4 channels + Transparency b3 refraction backdrop x3 + TAA reactive x3
    static constexpr u32 k_ViewPoolAccelStructCount     = 8;   // Set 0 binding 6 (TLAS) cycled per frame

    namespace {
        // Build the per-view Set 0 write context from RP-side state.
        // invariant: GTAO textures must already exist (RecreateViewTextures runs before).
        GlobalViewWriteContext MakeGlobalCtx(const RenderPipeline& rp, const ViewResources& vr)
        {
            const auto& lighting = rp.GetLighting();
            GlobalViewWriteContext ctx{};
            ctx.haveIBL          = lighting.IsIBLReady();
            ctx.iblSampler       = lighting.GetIBLSampler();
            ctx.gtaoSampler      = rp.GetGTAO().GetSampler();
            if (lighting.GetLtcTable())
            {
                auto ltc = std::static_pointer_cast<VKTexture>(lighting.GetLtcTable());
                ctx.ltcView = ltc->GetImageView(); ctx.ltcSampler = ltc->GetSampler();
            }
            if (ctx.haveIBL)
            {
                ctx.irradianceView  = std::static_pointer_cast<VKTexture>(lighting.GetIrradianceMap())->GetImageView();
                ctx.prefilteredView = std::static_pointer_cast<VKTexture>(lighting.GetPrefilteredMap())->GetImageView();
                ctx.environmentView = std::static_pointer_cast<VKTexture>(lighting.GetEnvironmentMap())->GetImageView();
                ctx.brdfView        = std::static_pointer_cast<VKTexture>(lighting.GetBRDFLut())->GetImageView();
            }
            ctx.gtaoFinalView = vr.gtaoFinal
                ? std::static_pointer_cast<VKTexture>(vr.gtaoFinal)->GetImageView()
                : VK_NULL_HANDLE;
            return ctx;
        }
    }

    ViewResources& RenderPipeline::EnsureViewResources(FrameTargets& targets)
    {
        auto [it, inserted] = m_ViewResources.try_emplace(&targets);
        ViewResources& vr = it->second;

        if (!targets.GetSceneColor())
            return vr;

        const u32 newW = targets.GetSceneColor()->GetWidth();
        const u32 newH = targets.GetSceneColor()->GetHeight();

        if (inserted)
        {
            // Mint a fresh identity token. Survives resize, dies with ReleaseViewResources; replay's
            // HasViewResources(t,id) check detects FrameTargets-pointer reuse after a panel close.
            static std::atomic<u64> s_NextId{ 1 };
            vr.id = s_NextId.fetch_add(1, std::memory_order_relaxed);
            AllocateViewResources(vr, targets);
        }
        else if (vr.width != newW || vr.height != newH ||
                 vr.outputWidth != targets.GetOutputWidth() || vr.outputHeight != targets.GetOutputHeight() ||
                 vr.volQualityCached != static_cast<u32>(m_System.GetVolumetricSettings().quality) ||
                 vr.oitLayersCached != m_System.GetTransparencySettings().avgLayersBudget ||
                 vr.giHalfCached != (m_System.GetRestirGiSettings().halfResolution ? 1u : 0u) ||
                 vr.diHalfCached != (m_System.GetRestirSettings().halfResolution ? 1u : 0u) ||
                 vr.reflHalfCached != (m_System.GetReflectionsSettings().halfResolution ? 1u : 0u))
        {
            const u32 halfW = std::max(newW / 2, 1u);
            const u32 halfH = std::max(newH / 2, 1u);
            vr.outputWidth  = targets.GetOutputWidth();
            vr.outputHeight = targets.GetOutputHeight();
            RecreateViewTextures(vr, newW, newH, halfW, halfH);
            vr.history.Request(HistoryReset::Realloc);   // fresh images behind every history
            m_PostProcess.WriteView(vr, targets);
            m_PostProcess.WriteBloomView(vr);
            m_PostProcess.WriteTaaResolveView(vr, targets);
            m_GTAO.WriteView(vr, targets);
            m_EditorOverlays.WriteOutlineView(vr, targets);
            m_EditorOverlays.WriteGridView(vr, targets);
            // sceneDepth + atlases are per-view + recreated on resize/quality change, so re-bind
            // the inject/integrate/composite/viz descriptors that reference them.
            m_Volumetric.WriteInjectScatterView(vr, targets);
            m_Volumetric.WriteIntegrateView(vr);
            m_Volumetric.WriteResolveView(vr);
            m_Volumetric.WriteCompositeView(vr, targets);
            m_Volumetric.WriteVizView(vr, targets);
            m_Transparency.WriteOitView(vr);        // re-bind Set 6 b1/b2 + resolve set to the new heads image + pool
            m_Rt.WriteShadowPassView(vr, targets);  // re-bind binding 2 (mask storage) to the new viewport-sized image
            m_Restir.WriteView(vr, targets);        // re-bind Set 2 depth/normal + reservoir + new DI image
            m_RestirGi.WriteView(vr, targets);      // re-bind GI Set 2 depth/normal + reservoir + new GI image
            m_RestirGi.WriteReservoirVizView(vr, targets);  // re-bind GI reservoir-viz depth + spatial reservoir
            m_RestirGi.WriteUpscaleView(vr, targets);       // re-bind GI upscale half-input + full output
            m_Restir.WriteUpscaleView(vr, targets);         // re-bind DI diffuse + specular upscale sets
            m_PathTrace.WriteView(vr);              // re-bind PT accumulator + display image (recreated on resize)
            m_Reflections.WriteView(vr, targets);   // re-bind reflection output + slim G-buffer samplers
            m_Reflections.WriteUpscaleView(vr, targets);    // re-bind refl upscale half-input + full output
            m_Denoise->WriteView(vr, targets);      // re-bind DI SVGF inputs + output to the new images
            m_DenoiseGi->WriteView(vr, targets);    // re-bind GI SVGF inputs + output to the new images
            m_DenoiseRefl->WriteView(vr, targets);  // re-bind specular SVGF inputs + output to the new images
            m_DenoiseDiSpec->WriteView(vr, targets);// re-bind ReSTIR-DI specular SVGF
            m_Lighting.WriteLightSetView(vr);         // re-bind Set 3 b4 sun mask + b5 denoised DI + b6 denoised GI
            // Set 0 bindings 1-4 reference the (re)created IBL + GTAO textures.
            m_Global.WriteView(vr, MakeGlobalCtx(*this, vr));
        }

        vr.width  = newW;
        vr.height = newH;
        return vr;
    }

    void RenderPipeline::ReleaseViewResources(FrameTargets& targets)
    {
        auto it = m_ViewResources.find(&targets);
        if (it == m_ViewResources.end()) return;
        DestroyViewResources(it->second);
        if (m_CurrentViewResources == &it->second) m_CurrentViewResources = nullptr;
        m_ViewResources.erase(it);
    }

    void RenderPipeline::PrepareExtents(FrameTargets& targets, ViewTier tier)
    {
        if (!targets.IsAllocated()) return;
        // The path tracer and the accumulation reference are scored at the output extent; a reduced view never upscales.
        const bool native = tier != ViewTier::Full || m_System.GetRenderMode() == RenderMode::PathTrace
                         || HarnessRenderSettings::Get().jitterPhases > 0;
        const f32 scale = native ? 1.0f : m_System.GetUpscalerSettings().Scale();
        if (targets.GetTier() == tier && targets.GetInternalScale() == scale) return;

        Renderer::WaitForSubmittedFrames();
        ReleaseViewResources(targets);
        targets.SetTier(tier);
        targets.SetInternalScale(scale);
        LH_LOG(Renderer, info, "View extents: output {}x{}, internal {}x{}, tier {}", targets.GetOutputWidth(), targets.GetOutputHeight(),
               targets.GetSceneColor()->GetWidth(), targets.GetSceneColor()->GetHeight(),
               tier == ViewTier::Full ? "Full" : "Reduced (no ReSTIR, reflection, denoiser, AO history or path tracer images)");
        if (&targets == &m_System.GetSceneTargets())
        {
            EnsureViewResources(targets);
            RegisterNamedTextures();
        }
    }

    bool RenderPipeline::ViewPathTraced() const
    {
        return ViewFull() && m_System.GetRenderMode() == RenderMode::PathTrace;
    }

    bool RenderPipeline::ViewJitteredKernel() const
    {
        const ViewResources* vr = m_CurrentViewResources;
        return m_System.GetUpscalerSettings().kernel == UpscalerKernel::Jittered || (vr && vr->width < vr->outputWidth);
    }

    bool RenderPipeline::HasViewResources(FrameTargets* targets, u64 expectedId) const
    {
        if (!targets) return false;
        auto it = m_ViewResources.find(targets);
        return it != m_ViewResources.end() && it->second.id == expectedId;
    }

    ViewResources* RenderPipeline::GetViewResources(FrameTargets* targets)
    {
        if (!targets) return nullptr;
        auto it = m_ViewResources.find(targets);
        return it == m_ViewResources.end() ? nullptr : &it->second;
    }

    const ViewResources* RenderPipeline::GetViewResources(FrameTargets* targets) const
    {
        if (!targets) return nullptr;
        auto it = m_ViewResources.find(targets);
        return it == m_ViewResources.end() ? nullptr : &it->second;
    }

    void RenderPipeline::AllocateViewResources(ViewResources& vr, FrameTargets& targets)
    {
        VkDevice device = VulkanContext::Get().GetDevice();

        VkDescriptorPoolSize poolSizes[5] = {};
        poolSizes[0].type            = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        poolSizes[0].descriptorCount = k_ViewPoolUniformBufferCount;
        poolSizes[1].type            = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        poolSizes[1].descriptorCount = k_ViewPoolStorageImageCount;
        poolSizes[2].type            = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        poolSizes[2].descriptorCount = k_ViewPoolCombinedSamplerCount;
        poolSizes[3].type            = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        poolSizes[3].descriptorCount = k_ViewPoolStorageBufferCount;
        poolSizes[4].type            = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
        poolSizes[4].descriptorCount = k_ViewPoolAccelStructCount;

        VkDescriptorPoolCreateInfo poolInfo{ VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
        poolInfo.flags         = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT;
        poolInfo.maxSets       = k_ViewPoolMaxSets;
        poolInfo.poolSizeCount = 5;
        poolInfo.pPoolSizes    = poolSizes;
        vkCreateDescriptorPool(device, &poolInfo, nullptr, &vr.descPool);

        // Set 0 UBO bindings (0 + 5) and Grid set binding 0 are written per render-stage
        // by UpdateGlobalUniforms / UpdateGTAOUBO; nothing to allocate up front.

        const u32 fullW = targets.GetSceneColor()->GetWidth();
        const u32 fullH = targets.GetSceneColor()->GetHeight();
        const u32 halfW = std::max(fullW / 2, 1u);
        const u32 halfH = std::max(fullH / 2, 1u);
        vr.tier         = targets.GetTier();
        vr.outputWidth  = targets.GetOutputWidth();
        vr.outputHeight = targets.GetOutputHeight();
        RecreateViewTextures(vr, fullW, fullH, halfW, halfH);

        auto allocSingle = [&](VkDescriptorSetLayout layout, VkDescriptorSet& outSet, const char* tag) {
            if (layout == VK_NULL_HANDLE) return;
            VkDescriptorSetAllocateInfo ai{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
            ai.descriptorPool     = vr.descPool;
            ai.descriptorSetCount = 1;
            ai.pSetLayouts        = &layout;
            vkAllocateDescriptorSets(device, &ai, &outSet);
            VulkanContext::SetDebugName(outSet, tag);
        };
        auto allocCycled = [&](VkDescriptorSetLayout layout,
                               std::array<VkDescriptorSet, MAX_FRAMES_IN_FLIGHT>& outArr,
                               const char* tagPrefix) {
            if (layout == VK_NULL_HANDLE) return;
            VkDescriptorSetLayout layouts[MAX_FRAMES_IN_FLIGHT];
            for (u32 i = 0; i < MAX_FRAMES_IN_FLIGHT; ++i) layouts[i] = layout;
            VkDescriptorSetAllocateInfo ai{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
            ai.descriptorPool     = vr.descPool;
            ai.descriptorSetCount = MAX_FRAMES_IN_FLIGHT;
            ai.pSetLayouts        = layouts;
            VkResult result = vkAllocateDescriptorSets(device, &ai, outArr.data());
            if (result != VK_SUCCESS)
            {
                LH_LOG(Renderer, error, "ViewResources: allocCycled '{}' failed (VkResult {}); bump pool sizes", tagPrefix, (int)result);
                for (u32 i = 0; i < MAX_FRAMES_IN_FLIGHT; ++i) outArr[i] = VK_NULL_HANDLE;
                return;
            }
            for (u32 i = 0; i < MAX_FRAMES_IN_FLIGHT; ++i)
            {
                char name[64]; std::snprintf(name, sizeof(name), "%s.Slot%u", tagPrefix, i);
                VulkanContext::SetDebugName(outArr[i], name);
            }
        };

        const VkDescriptorSetLayout ppLayout    = m_PostProcess.GetDescSetLayout();
        const VkDescriptorSetLayout bloomLayout = m_PostProcess.GetBloomComputeLayout();
        allocCycled(m_Global.GetSetLayout(),             vr.globalDescriptorSet,   "View.Global");
        allocCycled(bloomLayout,                         vr.bloomPrefilterDescSet, "View.BloomPrefilter");
        for (u32 i = 0; i < ViewResources::kBloomMipCount - 1; ++i)
        {
            char tag[32];
            std::snprintf(tag, sizeof(tag), "View.BloomDown%u", i);
            allocSingle(bloomLayout, vr.bloomDownDescSet[i], tag);
            std::snprintf(tag, sizeof(tag), "View.BloomUp%u", i);
            allocSingle(bloomLayout, vr.bloomUpDescSet[i], tag);
        }
        allocCycled(ppLayout,                            vr.compositeDescSet,      "View.Composite");
        allocSingle(m_GTAO.GetPrefilterLayout(),         vr.gtaoPrefilterDescSet, "View.GTAOPrefilter");
        allocCycled(m_GTAO.GetMainLayout(),              vr.gtaoMainDescSet,      "View.GTAOMain");
        allocSingle(m_GTAO.GetDenoiseLayout(),           vr.gtaoDenoiseDescSet,   "View.GTAODenoise");
        allocSingle(m_GTAO.GetTemporalLayout(),          vr.gtaoTemporalDescSet[0], "View.GTAOTemporal0");
        allocSingle(m_GTAO.GetTemporalLayout(),          vr.gtaoTemporalDescSet[1], "View.GTAOTemporal1");
        allocSingle(m_EditorOverlays.GetOutlineLayout(), vr.outlineDescSet,       "View.Outline");
        allocCycled(m_EditorOverlays.GetGridLayout(),    vr.gridDescSet,          "View.Grid");
        allocSingle(m_PostProcess.GetSlimVizDescSetLayout(), vr.slimVizDescSet,   "View.SlimViz");
        allocCycled(m_Lighting.GetSetLayout(),           vr.lightDescSet,         "View.Light");
        allocCycled(m_Lighting.GetClusterBuildLayout(),  vr.clusterBuildDescSet,  "View.ClusterBuild");
        allocCycled(m_Lighting.GetLightAssignLayout(),   vr.lightAssignDescSet,   "View.LightAssign");
        allocSingle(m_Lighting.GetClusterVizLayout(),    vr.clusterVizDescSet,    "View.ClusterViz");
        allocCycled(m_Volumetric.GetInjectScatterLayout(), vr.volInjectScatterDescSet, "View.VolInjectScatter");
        allocCycled(m_Volumetric.GetIntegrateLayout(),     vr.volIntegrateDescSet,     "View.VolIntegrate");
        allocCycled(m_Volumetric.GetResolveLayout(),     vr.volResolveDescSet,    "View.VolResolve");
        allocCycled(m_Volumetric.GetCompositeLayout(),   vr.volCompositeDescSet,  "View.VolComposite");
        allocCycled(m_Volumetric.GetVizLayout(),         vr.volVizDescSet,        "View.VolViz");
        allocCycled(m_Transparency.GetSetLayout(),       vr.transparentDescSet,   "View.Transparent");
        allocCycled(m_PostProcess.GetTaaResolveDescSetLayout(), vr.taaResolveDescSet, "View.TaaResolve");
        allocSingle(m_Transparency.GetResolveSetLayout(), vr.oitResolveDescSet,   "View.OitResolve");
        allocCycled(m_Rt.GetShadowPassLayout(),          vr.rtShadowPassDescSet,  "View.RtShadowPass");
        allocCycled(m_Restir.GetSetLayout(),             vr.restirDescSet,        "View.Restir");
        allocCycled(m_RestirGi.GetSetLayout(),           vr.restirGiDescSet,      "View.RestirGi");
        allocSingle(m_RestirGi.GetReservoirVizLayout(),  vr.giReservoirVizDescSet,"View.GiReservoirViz");
        allocSingle(m_RestirGi.GetUpscaleLayout(),       vr.giUpscaleDescSet,     "View.GiUpscale");
        allocSingle(m_Restir.GetUpscaleLayout(),         vr.diUpscaleDescSet,     "View.DiUpscale");
        allocSingle(m_Restir.GetUpscaleLayout(),         vr.diSpecUpscaleDescSet, "View.DiSpecUpscale");
        allocSingle(m_PathTrace.GetSetLayout(),          vr.ptDescSet,            "View.PathTrace");
        allocSingle(m_Reflections.GetSetLayout(),        vr.reflDescSet,          "View.Reflections");
        allocSingle(m_Reflections.GetUpscaleLayout(),    vr.reflUpscaleDescSet,   "View.ReflUpscale");
        m_Denoise->AllocateViewSets(vr);
        m_DenoiseGi->AllocateViewSets(vr);
        m_DenoiseRefl->AllocateViewSets(vr);
        m_DenoiseDiSpec->AllocateViewSets(vr);

        m_PostProcess.WriteView(vr, targets);
        m_PostProcess.WriteBloomView(vr);
        m_PostProcess.WriteTaaResolveView(vr, targets);
        m_GTAO.WriteView(vr, targets);
        m_EditorOverlays.WriteOutlineView(vr, targets);
        m_EditorOverlays.WriteGridView(vr, targets);
        m_Lighting.WriteLightSetView(vr);
        m_Lighting.WriteClusterVizView(vr, targets);
        m_Volumetric.WriteInjectScatterView(vr, targets);
        m_Volumetric.WriteIntegrateView(vr);
        m_Volumetric.WriteResolveView(vr);
        m_Volumetric.WriteCompositeView(vr, targets);
        m_Volumetric.WriteVizView(vr, targets);
        m_Transparency.WriteOitView(vr);
        m_Rt.WriteShadowPassView(vr, targets);
        m_Restir.WriteView(vr, targets);
        m_RestirGi.WriteView(vr, targets);
        m_RestirGi.WriteReservoirVizView(vr, targets);
        m_RestirGi.WriteUpscaleView(vr, targets);
        m_Restir.WriteUpscaleView(vr, targets);
        m_PathTrace.WriteView(vr);
        m_Reflections.WriteView(vr, targets);
        m_Reflections.WriteUpscaleView(vr, targets);    // bind refl upscale half-input + full output
        m_Denoise->WriteView(vr, targets);
        m_DenoiseGi->WriteView(vr, targets);
        m_DenoiseRefl->WriteView(vr, targets);
        m_DenoiseDiSpec->WriteView(vr, targets);
        // Global writes last; reads vr.gtaoFinal view that GTAO writes set up.
        m_Global.WriteView(vr, MakeGlobalCtx(*this, vr));
    }

    // full / half = the internal extent; vr.output* = the upscaler's output.
    void RenderPipeline::RecreateViewTextures(ViewResources& vr, u32 fullW, u32 fullH, u32 halfW, u32 halfH)
    {
        // A reduced view never runs the ray-traced lighting chain: 1x1 images keep its descriptors writable.
        const bool full = vr.tier == ViewTier::Full;
        const u32  rtW = full ? fullW : 1u, rtH = full ? fullH : 1u, rtHalfW = full ? halfW : 1u, rtHalfH = full ? halfH : 1u;

        // Half-res GI (RestirGiSettings::halfResolution): GI reservoirs + restirGiDI + svgfGi* history
        // allocate at half extent; svgfGiDenoised stays full (the bilateral-upscale output). giHalfCached
        // lets EnsureViewResources detect a runtime toggle and realloc (mirrors volQualityCached).
        const bool giHalf = m_System.GetRestirGiSettings().halfResolution;
        const u32  giW    = giHalf ? rtHalfW : rtW;
        const u32  giH    = giHalf ? rtHalfH : rtH;
        vr.giHalfCached   = giHalf ? 1u : 0u;

        // Half-res DI (RestirSettings::halfResolution): both DI channels (diffuse + specular) trace +
        // denoise at half; svgfDenoised + svgfDiSpecDenoised stay full (the bilateral-upscale outputs).
        const bool diHalf = m_System.GetRestirSettings().halfResolution;
        const u32  diW    = diHalf ? rtHalfW : rtW;
        const u32  diH    = diHalf ? rtHalfH : rtH;
        vr.diHalfCached   = diHalf ? 1u : 0u;

        // Half-res reflections (ReflectionsSettings::halfResolution): reflRadiance trace output + svgfSpec*
        // history allocate at half; svgfSpecDenoised stays full (the bilateral-upscale output).
        const bool reflHalf = m_System.GetReflectionsSettings().halfResolution;
        const u32  reflW    = reflHalf ? rtHalfW : rtW;
        const u32  reflH    = reflHalf ? rtHalfH : rtH;
        vr.reflHalfCached   = reflHalf ? 1u : 0u;

        // Bloom pyramid mips: RGBA16F STORAGE+SAMPLED, mip[0] at half-res then halving each level.
        // STORAGE for the compute prefilter/down/up imageStore + SAMPLED (ctor) for the next stage's
        // filtered taps. The ctor leaves them SHADER_READ_ONLY, so the bloomIntensity==0 skip (passes
        // not registered) keeps the composite's stale bloom binding valid; no bootstrap clear needed
        // (every mip is fully written before read each frame; no cross-frame dependency).
        for (u32 i = 0; i < ViewResources::kBloomMipCount; ++i)
        {
            const u32 mipW = std::max((vr.outputWidth  / 2) >> i, 1u);
            const u32 mipH = std::max((vr.outputHeight / 2) >> i, 1u);
            vr.bloomMip[i] = std::make_shared<VKTexture>(
                mipW, mipH, TextureFormat::RGBA16F,
                /*arrayLayers*/ 1, /*createFlags*/ 0u, /*mipLevels*/ 1,
                VK_IMAGE_USAGE_STORAGE_BIT);
        }

        // TAA / TAAU history: output-sized RGBA16F HDR, a = accumulated sample count (Jittered kernel). Persistent across
        // frames; ping-pong via frameAbs parity. SAMPLED for the resolve's history read; COLOR
        // attachment for the resolve's write. Frame 0 settles via off-screen UV rejection in
        // the resolve shader (motion vectors land outside [0,1] when prevViewProj is identity).
        vr.taaHistoryA = Texture::Create(vr.outputWidth, vr.outputHeight, TextureFormat::RGBA16F);
        vr.taaHistoryB = Texture::Create(vr.outputWidth, vr.outputHeight, TextureFormat::RGBA16F);
        for (auto& h : vr.taaHighlight) h = Texture::Create(vr.outputWidth, vr.outputHeight, TextureFormat::RG16F);
        vr.reactiveMask = Texture::Create(fullW, fullH, TextureFormat::R8);

        // Screen-space refraction backdrop: pre-transparent scene-color copy target. Same RGBA16F color
        // format as SceneColor (vkCmdCopyImage is layout-compatible); the default usage carries TRANSFER_DST
        // for the copy + SAMPLED for the transparent fragment read. WritePerFrame rebinds it (Set 6 b3).
        vr.refractionBackdrop = Texture::Create(fullW, fullH, TextureFormat::RGBA16F);

        // RT sun-shadow mask: viewport-sized RGBA8 storage (rgb = coloured transmittance through glass). Written by
        // rt_sun_shadows on AsyncCompute, sampled by the forward pass (Set 3 binding 4).
        vr.sunShadowMask = std::make_shared<VKTexture>(
            fullW, fullH, TextureFormat::RGBA8,
            /*arrayLayers*/ 1, /*createFlags*/ 0u, /*mipLevels*/ 1,
            VK_IMAGE_USAGE_STORAGE_BIT);

        // ReSTIR DI demodulated-irradiance image: DI working res (half when halfResolution). STORAGE for
        // the shade pass's imageStore + SAMPLED (ctor) for the denoiser input.
        vr.restirDI = std::make_shared<VKTexture>(
            diW, diH, TextureFormat::RGBA16F,
            /*arrayLayers*/ 1, /*createFlags*/ 0u, /*mipLevels*/ 1,
            VK_IMAGE_USAGE_STORAGE_BIT);

        // ReSTIR-DI demodulated SPECULAR image: same DI working res; shade's b8 imageStore + SAMPLED (ctor)
        // for the DiSpecular denoiser. Written each frame, so no bootstrap clear.
        vr.restirDISpec = std::make_shared<VKTexture>(
            diW, diH, TextureFormat::RGBA16F,
            /*arrayLayers*/ 1, /*createFlags*/ 0u, /*mipLevels*/ 1,
            VK_IMAGE_USAGE_STORAGE_BIT);

        // ReSTIR GI demodulated indirect-diffuse image: GI working res (half when halfResolution).
        // STORAGE for the GI shade pass's imageStore + SAMPLED (ctor) for the denoiser input.
        vr.restirGiDI = std::make_shared<VKTexture>(
            giW, giH, TextureFormat::RGBA16F,
            /*arrayLayers*/ 1, /*createFlags*/ 0u, /*mipLevels*/ 1,
            VK_IMAGE_USAGE_STORAGE_BIT);

        // Path-traced reference mode. ptAccum = viewport-sized RGBA32F STORAGE: the in-place fp32
        // progressive running mean, kept GENERAL, only ever touched by the PT megakernel (read-before-write
        // cross-frame, so bootstrap-cleared below). ptColor = RGBA16F STORAGE+SAMPLED display copy the post
        // chain samples; fully written each frame, so no clear (svgfDenoised pattern).
        vr.ptAccum = std::make_shared<VKTexture>(   // path tracing forces internal == output
            rtW, rtH, TextureFormat::RGBA32F,
            /*arrayLayers*/ 1, /*createFlags*/ 0u, /*mipLevels*/ 1,
            VK_IMAGE_USAGE_STORAGE_BIT);
        vr.ptColor = std::make_shared<VKTexture>(
            rtW, rtH, TextureFormat::RGBA16F,
            /*arrayLayers*/ 1, /*createFlags*/ 0u, /*mipLevels*/ 1,
            VK_IMAGE_USAGE_STORAGE_BIT);

        // RT specular reflections: reflection working res (half when halfResolution). STORAGE for the
        // trace's imageStore + SAMPLED (ctor) for pbr.frag's Set 3 b7 read. rgb = demodulated specular
        // radiance, a = hitDist. Fully written each frame (reflection or env fallback), so no bootstrap clear.
        vr.reflRadiance = std::make_shared<VKTexture>(
            reflW, reflH, TextureFormat::RGBA16F,
            /*arrayLayers*/ 1, /*createFlags*/ 0u, /*mipLevels*/ 1,
            VK_IMAGE_USAGE_STORAGE_BIT);

        // SVGF denoiser output: same shape as restirDI. The denoiser reads restirDI and writes the denoised
        // result here; pbr.frag Set 3 b5 samples this. Written before read each frame, so no bootstrap clear.
        vr.svgfDenoised = std::make_shared<VKTexture>(
            rtW, rtH, TextureFormat::RGBA16F,
            /*arrayLayers*/ 1, /*createFlags*/ 0u, /*mipLevels*/ 1,
            VK_IMAGE_USAGE_STORAGE_BIT);

        // SVGF temporal history (ping-pong): RGBA16F storage, kept GENERAL. colorHist = color+variance,
        // moments = (mu1,mu2,histLen), geom = (linearZ, octN.xy). Read-before-write on frame 0, so
        // bootstrap-cleared with the volumetric history below.
        for (u32 i = 0; i < 2; ++i)
        {
            vr.svgfColorHist[i] = std::make_shared<VKTexture>(diW, diH, TextureFormat::RGBA16F, 1, 0u, 1, VK_IMAGE_USAGE_STORAGE_BIT);
            vr.svgfMoments[i]   = std::make_shared<VKTexture>(diW, diH, TextureFormat::RGBA16F, 1, 0u, 1, VK_IMAGE_USAGE_STORAGE_BIT);
            vr.svgfGeom[i]      = std::make_shared<VKTexture>(diW, diH, TextureFormat::RGBA16F, 1, 0u, 1, VK_IMAGE_USAGE_STORAGE_BIT);
        }

        // A-trous ping-pong: same shape as the SVGF history. svgfAtrous[0] is the moments output (a-trous
        // level-0 input); the wavelet levels ping-pong [0]/[1]. Bootstrap-cleared to GENERAL below.
        vr.svgfAtrous[0] = std::make_shared<VKTexture>(diW, diH, TextureFormat::RGBA16F, 1, 0u, 1, VK_IMAGE_USAGE_STORAGE_BIT);
        vr.svgfAtrous[1] = std::make_shared<VKTexture>(diW, diH, TextureFormat::RGBA16F, 1, 0u, 1, VK_IMAGE_USAGE_STORAGE_BIT);
        // Half-res DI diffuse a-trous final (upscale input); svgfDenoised stays full. Written each frame.
        vr.svgfDiHalf = std::make_shared<VKTexture>(diW, diH, TextureFormat::RGBA16F, 1, 0u, 1, VK_IMAGE_USAGE_STORAGE_BIT);

        // GI SVGF: flat parallel set to the DI history above. History + a-trous run at the GI working res
        // (half when halfResolution); svgfGiDenoised stays FULL (the bilateral-upscale output). svgfGiHalf
        // is the half a-trous final the upscale reads; written each frame, so no clear.
        vr.svgfGiDenoised = std::make_shared<VKTexture>(rtW, rtH, TextureFormat::RGBA16F, 1, 0u, 1, VK_IMAGE_USAGE_STORAGE_BIT);
        vr.svgfGiHalf     = std::make_shared<VKTexture>(giW, giH, TextureFormat::RGBA16F, 1, 0u, 1, VK_IMAGE_USAGE_STORAGE_BIT);
        for (u32 i = 0; i < 2; ++i)
        {
            vr.svgfGiColorHist[i] = std::make_shared<VKTexture>(giW, giH, TextureFormat::RGBA16F, 1, 0u, 1, VK_IMAGE_USAGE_STORAGE_BIT);
            vr.svgfGiMoments[i]   = std::make_shared<VKTexture>(giW, giH, TextureFormat::RGBA16F, 1, 0u, 1, VK_IMAGE_USAGE_STORAGE_BIT);
            vr.svgfGiGeom[i]      = std::make_shared<VKTexture>(giW, giH, TextureFormat::RGBA16F, 1, 0u, 1, VK_IMAGE_USAGE_STORAGE_BIT);
        }
        vr.svgfGiAtrous[0] = std::make_shared<VKTexture>(giW, giH, TextureFormat::RGBA16F, 1, 0u, 1, VK_IMAGE_USAGE_STORAGE_BIT);
        vr.svgfGiAtrous[1] = std::make_shared<VKTexture>(giW, giH, TextureFormat::RGBA16F, 1, 0u, 1, VK_IMAGE_USAGE_STORAGE_BIT);

        // Specular (RT-reflection) SVGF history: flat parallel to the GI SVGF. History + a-trous run
        // at the reflection working res (half when halfResolution); svgfSpecDenoised stays FULL (the
        // bilateral-upscale output). svgfSpecGeom carries hitDist in its .a (vs GI's unused .a) for
        // reflected-depth disocclusion. svgfSpecHalf is the half a-trous final the upscale reads; written
        // each frame, so no clear. Cross-frame history below is bootstrap-cleared (at reflW/reflH).
        vr.svgfSpecDenoised = std::make_shared<VKTexture>(rtW, rtH, TextureFormat::RGBA16F, 1, 0u, 1, VK_IMAGE_USAGE_STORAGE_BIT);
        vr.svgfSpecHalf     = std::make_shared<VKTexture>(reflW, reflH, TextureFormat::RGBA16F, 1, 0u, 1, VK_IMAGE_USAGE_STORAGE_BIT);
        for (u32 i = 0; i < 2; ++i)
        {
            vr.svgfSpecColorHist[i] = std::make_shared<VKTexture>(reflW, reflH, TextureFormat::RGBA16F, 1, 0u, 1, VK_IMAGE_USAGE_STORAGE_BIT);
            vr.svgfSpecMoments[i]   = std::make_shared<VKTexture>(reflW, reflH, TextureFormat::RGBA16F, 1, 0u, 1, VK_IMAGE_USAGE_STORAGE_BIT);
            vr.svgfSpecGeom[i]      = std::make_shared<VKTexture>(reflW, reflH, TextureFormat::RGBA16F, 1, 0u, 1, VK_IMAGE_USAGE_STORAGE_BIT);
        }
        vr.svgfSpecAtrous[0] = std::make_shared<VKTexture>(reflW, reflH, TextureFormat::RGBA16F, 1, 0u, 1, VK_IMAGE_USAGE_STORAGE_BIT);
        vr.svgfSpecAtrous[1] = std::make_shared<VKTexture>(reflW, reflH, TextureFormat::RGBA16F, 1, 0u, 1, VK_IMAGE_USAGE_STORAGE_BIT);

        // ReSTIR-DI specular SVGF history: flat parallel to the reflection-spec SVGF above.
        // Bootstrap-cleared below (cross-frame temporal read).
        vr.svgfDiSpecDenoised = std::make_shared<VKTexture>(rtW, rtH, TextureFormat::RGBA16F, 1, 0u, 1, VK_IMAGE_USAGE_STORAGE_BIT);
        for (u32 i = 0; i < 2; ++i)
        {
            vr.svgfDiSpecColorHist[i] = std::make_shared<VKTexture>(diW, diH, TextureFormat::RGBA16F, 1, 0u, 1, VK_IMAGE_USAGE_STORAGE_BIT);
            vr.svgfDiSpecMoments[i]   = std::make_shared<VKTexture>(diW, diH, TextureFormat::RGBA16F, 1, 0u, 1, VK_IMAGE_USAGE_STORAGE_BIT);
            vr.svgfDiSpecGeom[i]      = std::make_shared<VKTexture>(diW, diH, TextureFormat::RGBA16F, 1, 0u, 1, VK_IMAGE_USAGE_STORAGE_BIT);
        }
        vr.svgfDiSpecAtrous[0] = std::make_shared<VKTexture>(diW, diH, TextureFormat::RGBA16F, 1, 0u, 1, VK_IMAGE_USAGE_STORAGE_BIT);
        vr.svgfDiSpecAtrous[1] = std::make_shared<VKTexture>(diW, diH, TextureFormat::RGBA16F, 1, 0u, 1, VK_IMAGE_USAGE_STORAGE_BIT);
        // Half-res DI specular a-trous final (upscale input); svgfDiSpecDenoised stays full.
        vr.svgfDiSpecHalf = std::make_shared<VKTexture>(diW, diH, TextureFormat::RGBA16F, 1, 0u, 1, VK_IMAGE_USAGE_STORAGE_BIT);

        // ReSTIR scratch reservoir: a SINGLE Garlic device-local large-tagged buffer (initial ->
        // temporal in-place, same-frame lifetime), reused across frames. Destroyed via
        // FreeTagAndDestroy on resize (deferred N+2; resize-sized, so recycling would orphan the old
        // size). The tags stay in the reserved high range so the per-frame FreeTag(N-2) sweep never
        // touches them. Re-allocate here, sized w*h.
        if (vr.restirReservoirTag != 0)
        {
            Memory::GPUTaggedPageAllocator::Get().FreeTagAndDestroy(vr.restirReservoirTag); m_Restir.ReleaseReservoirTag(vr.restirReservoirTag);
            vr.restirReservoir = {};
        }
        vr.restirReservoirTag = m_Restir.NextReservoirTag();
        vr.restirReservoir = Memory::GPUTaggedPageAllocator::Get().AllocateLargeTaggedDeviceLocal(
            vr.restirReservoirTag, static_cast<u64>(diW) * static_cast<u64>(diH) * 36u, 16);   // 36 B DI Reservoir

        // Clamped-energy stats: tiny, but view-lifetime like the reservoirs, so the same reserved-tag path.
        if (vr.clampStatsTag == 0)
        {
            vr.clampStatsTag = m_Restir.NextReservoirTag();
            vr.clampStats = Memory::GPUTaggedPageAllocator::Get().AllocateLargeTagged(
                vr.clampStatsTag, ViewResources::kClampStatsSlotBytes * MAX_FRAMES_IN_FLIGHT, ViewResources::kClampStatsSlotBytes);
            if (vr.clampStats.mappedPtr) std::memset(vr.clampStats.mappedPtr, 0, ViewResources::kClampStatsSlotBytes * MAX_FRAMES_IN_FLIGHT);
        }

        // ReSTIR spatial-reuse output AND temporal history (post-spatial topology): temporal reads it
        // as prev (b4), spatial overwrites it (b6), shade consumes it, then it persists as next
        // frame's history. One reserved tag, freed on resize/destroy.
        if (vr.restirSpatialTag != 0)
        {
            Memory::GPUTaggedPageAllocator::Get().FreeTagAndDestroy(vr.restirSpatialTag); m_Restir.ReleaseReservoirTag(vr.restirSpatialTag);
            vr.restirSpatial = {};
        }
        vr.restirSpatialTag = m_Restir.NextReservoirTag();
        vr.restirSpatial = Memory::GPUTaggedPageAllocator::Get().AllocateLargeTaggedDeviceLocal(
            vr.restirSpatialTag, static_cast<u64>(diW) * static_cast<u64>(diH) * 36u, 16);   // 36 B DI Reservoir

        // ReSTIR GI scratch reservoir: same lifecycle as the DI one but 64 B/pixel (a GIReservoir is
        // a world-space path vertex). Tags from the GI subsystem's disjoint 0xFFFF8000 range.
        if (vr.restirGiReservoirTag != 0)
        {
            Memory::GPUTaggedPageAllocator::Get().FreeTagAndDestroy(vr.restirGiReservoirTag); m_RestirGi.ReleaseReservoirTag(vr.restirGiReservoirTag);
            vr.restirGiReservoir = {};
        }
        vr.restirGiReservoirTag = m_RestirGi.NextReservoirTag();
        vr.restirGiReservoir = Memory::GPUTaggedPageAllocator::Get().AllocateLargeTaggedDeviceLocal(
            vr.restirGiReservoirTag, static_cast<u64>(giW) * static_cast<u64>(giH) * 64u, 16);

        // ReSTIR GI spatial-output / temporal-history buffer, 64 B/pixel (same topology as DI's).
        if (vr.restirGiSpatialTag != 0)
        {
            Memory::GPUTaggedPageAllocator::Get().FreeTagAndDestroy(vr.restirGiSpatialTag); m_RestirGi.ReleaseReservoirTag(vr.restirGiSpatialTag);
            vr.restirGiSpatial = {};
        }
        vr.restirGiSpatialTag = m_RestirGi.NextReservoirTag();
        vr.restirGiSpatial = Memory::GPUTaggedPageAllocator::Get().AllocateLargeTaggedDeviceLocal(
            vr.restirGiSpatialTag, static_cast<u64>(giW) * static_cast<u64>(giH) * 64u, 16);

        // PPLL OIT heads: R32_Uint storage, cleared by OITClear each frame (no bootstrap clear;
        // the per-frame Undefined import + transfer clear defines layout and content together).
        vr.oitHeads = std::make_shared<VKTexture>(
            fullW, fullH, TextureFormat::R32_Uint,
            /*arrayLayers*/ 1, /*createFlags*/ 0u, /*mipLevels*/ 1,
            VK_IMAGE_USAGE_STORAGE_BIT);

        // PPLL OIT node pool: `{count, pad[3], OITNode[W*H*budget]}`, 16 B/node, Garlic device-local
        // with a reserved tag (reservoir lifecycle: freed only here on realloc, or on view release).
        if (vr.oitNodesTag != 0)
        {
            Memory::GPUTaggedPageAllocator::Get().FreeTagAndDestroy(vr.oitNodesTag); m_Transparency.ReleaseNodePoolTag(vr.oitNodesTag);
            vr.oitNodes = {};
        }
        const u32 oitBudget = m_System.GetTransparencySettings().avgLayersBudget;
        vr.oitLayersCached  = oitBudget;
        vr.oitNodesTag      = m_Transparency.NextNodePoolTag();
        vr.oitNodes = Memory::GPUTaggedPageAllocator::Get().AllocateLargeTaggedDeviceLocal(
            vr.oitNodesTag, 16ull + static_cast<u64>(fullW) * static_cast<u64>(fullH) * oitBudget * 16ull, 16);

        auto makeStorage = [&](TextureFormat fmt) {
            return std::make_shared<VKTexture>(
                halfW, halfH, fmt,
                /*arrayLayers*/ 1, /*createFlags*/ 0u, /*mipLevels*/ 1,
                VK_IMAGE_USAGE_STORAGE_BIT);
        };
        vr.gtaoLinearDepth = makeStorage(TextureFormat::R32_Float);
        vr.gtaoRawAO       = makeStorage(TextureFormat::R8);
        vr.gtaoSpatial     = makeStorage(TextureFormat::R8);
        // Without the temporal pass the spatial result is the final AO: one image, both names.
        vr.gtaoFinal       = full ? makeStorage(TextureFormat::R8) : vr.gtaoSpatial;
        for (auto& h : vr.gtaoHistory)
            h = std::make_shared<VKTexture>(rtHalfW, rtHalfH, TextureFormat::RGBA16F, 1, 0u, 1, VK_IMAGE_USAGE_STORAGE_BIT);

        // Volumetric fog atlas dims from current quality preset (Low / Medium / High). View-aligned
        // but dimensions are independent of viewport pixels; they don't scale with halfW/halfH.
        // Cached on vr so EnsureViewResources can detect runtime quality changes.
        const auto quality = m_System.GetVolumetricSettings().quality;
        const auto dims    = Volumetric::GetAtlasDims(quality);
        vr.volDimX = dims.x; vr.volDimY = dims.y; vr.volDimZ = dims.z;
        vr.volQualityCached = static_cast<u32>(quality);
        auto makeVolume = [&dims](TextureFormat fmt) {
            return std::make_shared<VKTexture>(dims.x, dims.y, dims.z, fmt, VK_IMAGE_USAGE_STORAGE_BIT);
        };
        vr.volInScatter        = makeVolume(TextureFormat::RGBA16F);
        vr.volInScatterHistA   = makeVolume(TextureFormat::RGBA16F);
        vr.volInScatterHistB   = makeVolume(TextureFormat::RGBA16F);

        // Name every per-view target so a validation layout/format complaint identifies it instead of
        // printing a bare VkImage handle (RG transients are already named by RenderResourceCache).
        {
            auto name = [](const std::shared_ptr<Texture>& t, const char* n) { if (t) t->SetDebugName(n); };
            auto namePair = [&](std::shared_ptr<Texture>* a, const char* n) {
                char buf[64];
                for (u32 i = 0; i < 2; ++i) { std::snprintf(buf, sizeof(buf), "%s%u", n, i); name(a[i], buf); }
            };
            for (u32 i = 0; i < ViewResources::kBloomMipCount; ++i)
            {
                char buf[32]; std::snprintf(buf, sizeof(buf), "BloomMip%u", i);
                name(vr.bloomMip[i], buf);
            }
            name(vr.taaHistoryA, "TaaHistoryA");
            name(vr.taaHistoryB, "TaaHistoryB");
            name(vr.taaHighlight[0], "TaaHighlightA");
            name(vr.taaHighlight[1], "TaaHighlightB");
            name(vr.refractionBackdrop, "RefractionBackdrop");
            name(vr.reactiveMask, "ReactiveMask");
            name(vr.sunShadowMask, "SunShadowMask");
            name(vr.restirDI, "RestirDI");
            name(vr.restirDISpec, "RestirDISpec");
            name(vr.restirGiDI, "RestirGiDI");
            name(vr.ptAccum, "PtAccum");
            name(vr.ptColor, "PtColor");
            name(vr.reflRadiance, "ReflRadiance");
            name(vr.oitHeads, "OitHeads");
            name(vr.gtaoLinearDepth, "GtaoLinearDepth");
            name(vr.gtaoRawAO, "GtaoRawAO");
            name(vr.gtaoSpatial, "GtaoSpatial");
            name(vr.gtaoFinal, "GtaoFinal");
            name(vr.gtaoHistory[0], "GtaoHistoryA");
            name(vr.gtaoHistory[1], "GtaoHistoryB");
            name(vr.volInScatter, "VolInScatter");
            name(vr.volInScatterHistA, "VolInScatterHistA");
            name(vr.volInScatterHistB, "VolInScatterHistB");
            name(vr.svgfDenoised, "SvgfDenoised");
            name(vr.svgfDiHalf, "SvgfDiHalf");
            name(vr.svgfGiDenoised, "SvgfGiDenoised");
            name(vr.svgfGiHalf, "SvgfGiHalf");
            name(vr.svgfSpecDenoised, "SvgfSpecDenoised");
            name(vr.svgfSpecHalf, "SvgfSpecHalf");
            name(vr.svgfDiSpecDenoised, "SvgfDiSpecDenoised");
            name(vr.svgfDiSpecHalf, "SvgfDiSpecHalf");
            namePair(vr.svgfColorHist, "SvgfColorHist");
            namePair(vr.svgfMoments, "SvgfMoments");
            namePair(vr.svgfGeom, "SvgfGeom");
            namePair(vr.svgfAtrous, "SvgfAtrous");
            namePair(vr.svgfGiColorHist, "SvgfGiColorHist");
            namePair(vr.svgfGiMoments, "SvgfGiMoments");
            namePair(vr.svgfGiGeom, "SvgfGiGeom");
            namePair(vr.svgfGiAtrous, "SvgfGiAtrous");
            namePair(vr.svgfSpecColorHist, "SvgfSpecColorHist");
            namePair(vr.svgfSpecMoments, "SvgfSpecMoments");
            namePair(vr.svgfSpecGeom, "SvgfSpecGeom");
            namePair(vr.svgfSpecAtrous, "SvgfSpecAtrous");
            namePair(vr.svgfDiSpecColorHist, "SvgfDiSpecColorHist");
            namePair(vr.svgfDiSpecMoments, "SvgfDiSpecMoments");
            namePair(vr.svgfDiSpecGeom, "SvgfDiSpecGeom");
            namePair(vr.svgfDiSpecAtrous, "SvgfDiSpecAtrous");
        }

        // Bootstrap clear: frame 0 reads these histories with imageLoad, which needs GENERAL, and oitHeads starts at
        // 0xFFFFFFFF. VKTexture's creation clear leaves zeros in a read-only layout. One submit per view build.
        VkImage clearTargets[38] = {
            std::static_pointer_cast<VKTexture>(vr.volInScatter)->GetImage(),
            std::static_pointer_cast<VKTexture>(vr.volInScatterHistA)->GetImage(),
            std::static_pointer_cast<VKTexture>(vr.volInScatterHistB)->GetImage(),
            std::static_pointer_cast<VKTexture>(vr.svgfColorHist[0])->GetImage(),
            std::static_pointer_cast<VKTexture>(vr.svgfColorHist[1])->GetImage(),
            std::static_pointer_cast<VKTexture>(vr.svgfMoments[0])->GetImage(),
            std::static_pointer_cast<VKTexture>(vr.svgfMoments[1])->GetImage(),
            std::static_pointer_cast<VKTexture>(vr.svgfGeom[0])->GetImage(),
            std::static_pointer_cast<VKTexture>(vr.svgfGeom[1])->GetImage(),
            std::static_pointer_cast<VKTexture>(vr.svgfAtrous[0])->GetImage(),
            std::static_pointer_cast<VKTexture>(vr.svgfAtrous[1])->GetImage(),
            // GI SVGF history: bootstrap-cleared so frame 0's prev imageLoad is well-defined.
            std::static_pointer_cast<VKTexture>(vr.svgfGiColorHist[0])->GetImage(),
            std::static_pointer_cast<VKTexture>(vr.svgfGiColorHist[1])->GetImage(),
            std::static_pointer_cast<VKTexture>(vr.svgfGiMoments[0])->GetImage(),
            std::static_pointer_cast<VKTexture>(vr.svgfGiMoments[1])->GetImage(),
            std::static_pointer_cast<VKTexture>(vr.svgfGiGeom[0])->GetImage(),
            std::static_pointer_cast<VKTexture>(vr.svgfGiGeom[1])->GetImage(),
            std::static_pointer_cast<VKTexture>(vr.svgfGiAtrous[0])->GetImage(),
            std::static_pointer_cast<VKTexture>(vr.svgfGiAtrous[1])->GetImage(),
            // PathTrace fp32 accumulator: read-before-write cross-frame, so zero it to GENERAL on resize.
            std::static_pointer_cast<VKTexture>(vr.ptAccum)->GetImage(),
            // Specular SVGF history: frame 0's prev imageLoad must be well-defined.
            std::static_pointer_cast<VKTexture>(vr.svgfSpecColorHist[0])->GetImage(),
            std::static_pointer_cast<VKTexture>(vr.svgfSpecColorHist[1])->GetImage(),
            std::static_pointer_cast<VKTexture>(vr.svgfSpecMoments[0])->GetImage(),
            std::static_pointer_cast<VKTexture>(vr.svgfSpecMoments[1])->GetImage(),
            std::static_pointer_cast<VKTexture>(vr.svgfSpecGeom[0])->GetImage(),
            std::static_pointer_cast<VKTexture>(vr.svgfSpecGeom[1])->GetImage(),
            std::static_pointer_cast<VKTexture>(vr.svgfSpecAtrous[0])->GetImage(),
            std::static_pointer_cast<VKTexture>(vr.svgfSpecAtrous[1])->GetImage(),
            // ReSTIR-DI specular SVGF history: frame 0's prev imageLoad must be well-defined.
            std::static_pointer_cast<VKTexture>(vr.svgfDiSpecColorHist[0])->GetImage(),
            std::static_pointer_cast<VKTexture>(vr.svgfDiSpecColorHist[1])->GetImage(),
            std::static_pointer_cast<VKTexture>(vr.svgfDiSpecMoments[0])->GetImage(),
            std::static_pointer_cast<VKTexture>(vr.svgfDiSpecMoments[1])->GetImage(),
            std::static_pointer_cast<VKTexture>(vr.svgfDiSpecGeom[0])->GetImage(),
            std::static_pointer_cast<VKTexture>(vr.svgfDiSpecGeom[1])->GetImage(),
            std::static_pointer_cast<VKTexture>(vr.svgfDiSpecAtrous[0])->GetImage(),
            std::static_pointer_cast<VKTexture>(vr.svgfDiSpecAtrous[1])->GetImage(),
            // GTAO temporal history: the prev parity is bound as a storage image (GENERAL) from frame 0.
            std::static_pointer_cast<VKTexture>(vr.gtaoHistory[0])->GetImage(),
            std::static_pointer_cast<VKTexture>(vr.gtaoHistory[1])->GetImage(),
        };
        constexpr u32 kClearCount = 38;
        VulkanContext::Get().ImmediateSubmit([&](VkCommandBuffer cmd) {
            VkImageMemoryBarrier toDst[kClearCount]{};
            for (u32 i = 0; i < kClearCount; ++i)
            {
                toDst[i].sType               = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
                toDst[i].oldLayout           = VK_IMAGE_LAYOUT_UNDEFINED;
                toDst[i].newLayout           = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
                toDst[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                toDst[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                toDst[i].image               = clearTargets[i];
                toDst[i].subresourceRange    = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
                toDst[i].srcAccessMask       = 0;
                toDst[i].dstAccessMask       = VK_ACCESS_TRANSFER_WRITE_BIT;
            }
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 0, 0, nullptr, 0, nullptr, kClearCount, toDst);

            VkClearColorValue zero{ { 0.0f, 0.0f, 0.0f, 0.0f } };
            VkImageSubresourceRange range{ VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
            for (u32 i = 0; i < kClearCount; ++i)
                vkCmdClearColorImage(cmd, clearTargets[i], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &range);

            // OIT heads: uint image, separate clear value (OIT_EMPTY = 0xFFFFFFFF). Bootstrapping to
            // GENERAL here makes the per-frame import's claimed initial state (FragmentStorageRead)
            // true on frame 0; the cross-frame WAR ordering relies on that claimed src stage.
            VkImage headsImg = std::static_pointer_cast<VKTexture>(vr.oitHeads)->GetImage();
            VkImageMemoryBarrier headsToDst{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
            headsToDst.oldLayout           = VK_IMAGE_LAYOUT_UNDEFINED;
            headsToDst.newLayout           = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            headsToDst.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            headsToDst.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            headsToDst.image               = headsImg;
            headsToDst.subresourceRange    = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
            headsToDst.srcAccessMask       = 0;
            headsToDst.dstAccessMask       = VK_ACCESS_TRANSFER_WRITE_BIT;
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 0, 0, nullptr, 0, nullptr, 1, &headsToDst);
            VkClearColorValue headsClear{};
            headsClear.uint32[0] = 0xFFFFFFFFu;
            vkCmdClearColorImage(cmd, headsImg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &headsClear, 1, &range);

            VkImageMemoryBarrier toGen[kClearCount + 1]{};
            for (u32 i = 0; i < kClearCount + 1; ++i)
            {
                toGen[i].sType               = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
                toGen[i].oldLayout           = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
                toGen[i].newLayout           = VK_IMAGE_LAYOUT_GENERAL;
                toGen[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                toGen[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                toGen[i].image               = (i < kClearCount) ? clearTargets[i] : headsImg;
                toGen[i].subresourceRange    = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
                toGen[i].srcAccessMask       = VK_ACCESS_TRANSFER_WRITE_BIT;
                toGen[i].dstAccessMask       = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
            }
            // Reservoirs persist across frames and the temporal passes read last frame's on frame 0. Recycled
            // device memory is not zero, so a stale reservoir could pass validation with a light index past
            // the current light buffer; M = 0 everywhere makes the first history read an empty one.
            const Memory::GPUSubRegion reservoirs[] = { vr.restirReservoir, vr.restirSpatial,
                                                        vr.restirGiReservoir, vr.restirGiSpatial };
            for (const auto& r : reservoirs)
                if (r.buffer != VK_NULL_HANDLE && r.size > 0)
                    vkCmdFillBuffer(cmd, r.buffer, r.offset, r.size, 0u);   // sizes are W*H*{32,64} B
            VkMemoryBarrier fillDone{ VK_STRUCTURE_TYPE_MEMORY_BARRIER };
            fillDone.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            fillDone.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;

            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                                 0, 1, &fillDone, 0, nullptr, kClearCount + 1, toGen);
        });
    }

    void RenderPipeline::DestroyViewResources(ViewResources& vr)
    {
        m_Geometry.ReleaseCullView(vr);
        // Pool destruction frees every descriptor set allocated from it.
        for (auto& mip : vr.bloomMip) mip.reset();
        vr.gtaoLinearDepth.reset();
        vr.gtaoRawAO.reset();
        vr.gtaoSpatial.reset();
        vr.gtaoFinal.reset();
        for (auto& h : vr.gtaoHistory) h.reset();
        vr.volInScatter.reset();
        vr.volInScatterHistA.reset();
        vr.volInScatterHistB.reset();
        vr.taaHistoryA.reset();
        vr.refractionBackdrop.reset();
        vr.taaHistoryB.reset();
        for (auto& h : vr.taaHighlight) h.reset();
        vr.reactiveMask.reset();
        vr.sunShadowMask.reset();
        vr.restirDI.reset();
        vr.restirDISpec.reset();
        vr.restirGiDI.reset();
        vr.svgfDenoised.reset();
        for (u32 i = 0; i < 2; ++i)
        {
            vr.svgfColorHist[i].reset();
            vr.svgfMoments[i].reset();
            vr.svgfGeom[i].reset();
        }
        vr.svgfAtrous[0].reset();
        vr.svgfAtrous[1].reset();
        vr.svgfGiDenoised.reset();
        vr.svgfGiHalf.reset();
        vr.svgfDiHalf.reset();
        vr.svgfDiSpecHalf.reset();
        for (u32 i = 0; i < 2; ++i)
        {
            vr.svgfGiColorHist[i].reset();
            vr.svgfGiMoments[i].reset();
            vr.svgfGiGeom[i].reset();
        }
        vr.svgfGiAtrous[0].reset();
        vr.svgfGiAtrous[1].reset();
        vr.ptAccum.reset();
        vr.ptColor.reset();
        vr.reflRadiance.reset();
        vr.svgfSpecDenoised.reset();
        vr.svgfSpecHalf.reset();
        for (u32 i = 0; i < 2; ++i)
        {
            vr.svgfSpecColorHist[i].reset();
            vr.svgfSpecMoments[i].reset();
            vr.svgfSpecGeom[i].reset();
        }
        vr.svgfSpecAtrous[0].reset();
        vr.svgfSpecAtrous[1].reset();
        vr.svgfDiSpecDenoised.reset();
        for (u32 i = 0; i < 2; ++i)
        {
            vr.svgfDiSpecColorHist[i].reset();
            vr.svgfDiSpecMoments[i].reset();
            vr.svgfDiSpecGeom[i].reset();
        }
        vr.svgfDiSpecAtrous[0].reset();
        vr.svgfDiSpecAtrous[1].reset();
        vr.oitHeads.reset();

        // OIT node-pool reserved tag: same deferred-destroy path as the reservoir tags below.
        if (vr.oitNodesTag != 0)
        {
            Memory::GPUTaggedPageAllocator::Get().FreeTagAndDestroy(vr.oitNodesTag); m_Transparency.ReleaseNodePoolTag(vr.oitNodesTag);
            vr.oitNodesTag = 0;
            vr.oitNodes = {};
        }

        if (vr.clampStatsTag != 0)
        {
            Memory::GPUTaggedPageAllocator::Get().FreeTagAndDestroy(vr.clampStatsTag); m_Restir.ReleaseReservoirTag(vr.clampStatsTag);
            vr.clampStatsTag = 0;
            vr.clampStats = {};
        }

        // Release the reservoir reserved-range tags. The buffers are destroyed (deferred N+2), not
        // recycled (they're resize-sized); the high tags keep them out of the per-frame FreeTag(N-2) sweep.
        if (vr.restirReservoirTag != 0)
        {
            Memory::GPUTaggedPageAllocator::Get().FreeTagAndDestroy(vr.restirReservoirTag); m_Restir.ReleaseReservoirTag(vr.restirReservoirTag);
            vr.restirReservoirTag = 0;
            vr.restirReservoir = {};
        }
        if (vr.restirSpatialTag != 0)
        {
            Memory::GPUTaggedPageAllocator::Get().FreeTagAndDestroy(vr.restirSpatialTag); m_Restir.ReleaseReservoirTag(vr.restirSpatialTag);
            vr.restirSpatialTag = 0;
            vr.restirSpatial = {};
        }

        // ReSTIR GI reserved-range tags: same deferred-destroy path as the DI tags above.
        if (vr.restirGiReservoirTag != 0)
        {
            Memory::GPUTaggedPageAllocator::Get().FreeTagAndDestroy(vr.restirGiReservoirTag); m_RestirGi.ReleaseReservoirTag(vr.restirGiReservoirTag);
            vr.restirGiReservoirTag = 0;
            vr.restirGiReservoir = {};
        }
        if (vr.restirGiSpatialTag != 0)
        {
            Memory::GPUTaggedPageAllocator::Get().FreeTagAndDestroy(vr.restirGiSpatialTag); m_RestirGi.ReleaseReservoirTag(vr.restirGiSpatialTag);
            vr.restirGiSpatialTag = 0;
            vr.restirGiSpatial = {};
        }

        if (vr.gpuTimers)
            VulkanContext::Get().PushDeletion([timers = vr.gpuTimers]() { timers->Shutdown(); });

        if (vr.descPool != VK_NULL_HANDLE)
        {
            VulkanContext::Get().PushDeletion([pool = vr.descPool]() {
                vkDestroyDescriptorPool(VulkanContext::Get().GetDevice(), pool, nullptr);
            });
            vr.descPool = VK_NULL_HANDLE;
        }
        vr = {};
    }
}
