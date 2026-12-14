#include "luthpch.h"
#include "luth/renderer/resources/TextureBudget.h"
#include "luth/renderer/RenderPipeline.h"
#include "luth/renderer/subsystems/SvgfDenoiser.h"
#include "luth/renderer/debug/FrameDebuggerContext.h"
#include "luth/scene/systems/RenderingSystem.h"
#include "luth/scene/systems/SystemRegistry.h"
#include "luth/scene/systems/LightingSystem.h"
#include "luth/renderer/Renderer.h"
#include "luth/renderer/material/MaterialSystem.h"
#include "luth/renderer/resources/BoneMatrixBuffer.h"
#include "luth/renderer/backend/vulkan/VulkanBackend.h"
#include "luth/renderer/backend/vulkan/VulkanContext.h"
#include "luth/renderer/backend/vulkan/VulkanTexture.h"
#include "luth/renderer/backend/vulkan/VulkanBuffer.h"
#include "luth/renderer/backend/vulkan/VulkanAllocator.h"
#include "luth/renderer/backend/vulkan/VulkanShader.h"
#include "luth/renderer/backend/vulkan/DynamicRendering.h"
#include "luth/renderer/material/Material.h"
#include "luth/renderer/resources/Model.h"
#include "luth/renderer/resources/Buffer.h"
#include "luth/renderer/lighting/IBLPrecompute.h"
#include "luth/renderer/draw/DrawCommand.h"
#include "luth/renderer/shader/ShaderLibrary.h"
#include "luth/resources/AssetManager.h"
#include "luth/resources/AssetDatabase.h"
#include "luth/resources/FileSystem.h"
#include "luth/core/FrameData.h"
#include "luth/core/types/LuthMath.h"
#include "luth/core/time/Time.h"
#include "luth/core/diagnostics/Profiler.h"
#include "luth/scene/Components.h"
#include "luth/scene/Scene.h"
#include "luth/core/RenderSnapshot.h"
#include "luth/renderer/settings/HarnessRenderSettings.h"

#include <vma/vk_mem_alloc.h>
#include <backends/imgui_impl_vulkan.h>
#include <imgui.h>
#include <string>
#include <vector>

namespace Luth
{
    using namespace Component;

    RenderPipeline::RenderPipeline(RenderingSystem& system)
        : m_System(system)
        , m_Debugger(std::make_unique<FrameDebuggerContext>(*this))
        , m_DenoiseDirect(std::make_unique<SvgfDenoiser>(std::initializer_list{ DenoiseSignalId::DirectDiffuse, DenoiseSignalId::DirectSpecular }))
        , m_DenoiseIndirect(std::make_unique<SvgfDenoiser>(std::initializer_list{ DenoiseSignalId::IndirectDiffuse, DenoiseSignalId::IndirectSpecular }))
    {
    }

    RenderPipeline::~RenderPipeline() = default;

    bool RenderPipeline::NeedsDenoiseGuides() const
    {
        return m_DenoiseDirect->UsesPackedGuides() || m_DenoiseIndirect->UsesPackedGuides()
            || HarnessRenderSettings::Get().denoiseGuides;
    }

    // ---- Lifecycle: Initialize / Shutdown ----

    void RenderPipeline::Initialize(u32 viewportWidth, u32 viewportHeight)
    {
        LH_PROFILE_FUNCTION();
        if (Renderer::GetBackend()->GetAPI() != RenderBackend::API::Vulkan) return;

        m_System.GetSceneTargets().Allocate(viewportWidth, viewportHeight);

        m_Global.Init(*this);

        BoneMatrixBuffer::Init();
        m_EditorOverlays.Init(*this);
        m_DebugDraw.Init(*this);
        m_PostProcess.Init(*this);

        // Lighting owns Set 3 + shadow map + IBL + skybox VB/SPVs. Engine ships no HDR; an empty path triggers
        // IBL::Precompute's silent dummy-cubemap fallback. Editor::OnProjectChanged invokes ReloadSkybox once
        // the project paths are live.
        m_Lighting.Init(*this, FileSystem::HasProject()
            ? FileSystem::ResolveAsset("textures/environment.hdr")
            : fs::path{});

        // Geometry owns Set 5 + cull + PBR + DepthPrepass.
        // Init creates layouts + descriptors + cull pipeline; pipelines that need geoLayouts build below.
        m_Geometry.Init(*this);
        // Transparency's Set 6 layout must exist before its BuildPipelines below appends it to geoLayouts
        // (same Init-before-BuildPipelines invariant as Geometry's Set 5).
        m_Transparency.Init(*this);

        // Shadow / skybox / PBR / DepthPrepass pipelines all need the shared 6-layout vector.
        std::vector<VkDescriptorSetLayout> geoLayouts = {
            m_Global.GetSetLayout(),
            VulkanContext::Get().GetBindlessSet().GetLayout(),
            MaterialSystem::GetDescriptorSetLayout(),
            m_Lighting.GetSetLayout(),
            BoneMatrixBuffer::GetDescriptorSetLayout(),
            m_Geometry.GetSet5Layout()
        };
        m_Lighting.BuildPipelines(geoLayouts);
        m_Geometry.BuildPipelines(geoLayouts);
        m_Transparency.BuildPipelines(geoLayouts);
        m_EditorOverlays.BuildPipelines(geoLayouts);
        m_DebugDraw.BuildPipelines();

        m_GTAO.Init(*this);
        m_Volumetric.Init(*this);
        m_Rt.Init(*this);
        m_Restir.Init(*this);
        m_RestirGi.Init(*this);
        m_RadianceCache.Init(*this);
        m_AutoExposure.Init(*this);
        m_SlangParity.Init(*this);
        m_PathTrace.Init(*this);
        m_Reflections.Init(*this);
        m_DenoiseGuides.Init(*this);
        m_DenoiseDirect->Init(*this);
        m_DenoiseIndirect->Init(*this);
        m_Skinning.Init(*this);

        // Shader hot-reload callback: pulls fresh SPIR-V into the cached blob and rebuilds pipelines that use it.
        // Fires after ShaderLibrary::Reload has already recompiled and re-reflected the single-stage shader.
        // Library keys are the shader filename (e.g. "pbr_vert.slang", "gtao_main.slang").
        ShaderLibrary::SetReloadCallback([this](const std::string& name) {
            // No vkDeviceWaitIdle: old pipelines are deferred-destroyed via VulkanContext::PushDeletion, which
            // drains MAX_FRAMES_IN_FLIGHT frames later in AcquireImage; by then the GPU has retired any command
            // buffer that bound them. Keeps shader save under steady frame pacing.
            auto vk = std::static_pointer_cast<VulkanShader>(ShaderLibrary::Get(name));
            if (!vk || !vk->IsValid())
            {
                LH_LOG(Renderer, error, "Shader reload: '{}' invalid - keeping existing pipelines", name);
                return;
            }
            const auto& spv = vk->GetSpirV();

            std::vector<VkDescriptorSetLayout> geoLayouts = {
                m_Global.GetSetLayout(),
                VulkanContext::Get().GetBindlessSet().GetLayout(),
                MaterialSystem::GetDescriptorSetLayout(),
                m_Lighting.GetSetLayout(),
                BoneMatrixBuffer::GetDescriptorSetLayout(),
                m_Geometry.GetSet5Layout()
            };
            // Subsystems handle their own shaders + pipeline rebuilds. Order matters: fullscreen.slang must
            // reach both PostProcess and EditorOverlays (PostProcess returns false for it; EditorOverlays
            // returns true). Debug shaders + IBL precompute remain RP residual.
            // Transparency runs OUTSIDE the || chain (overlays precedent): it must also see
            // pbr_vert.slang / pbr_skinned.slang (handled = true by Geometry) to invalidate its variants.
            const bool transparencyHandled = m_Transparency.OnShaderReloaded(name, spv);
            // SlangParity gate runs OUTSIDE the || chain: it re-scans restir_gi_initial.slang, which RestirGi
            // consumes first (short-circuiting the chain), and it rebuilds no pipeline of its own.
            m_SlangParity.OnShaderReloaded(name, spv);
            // The two denoisers build the same shader files, so neither may hide a reload from the other.
            const bool directHandled   = m_DenoiseDirect->OnShaderReloaded(name, spv);
            const bool indirectHandled = m_DenoiseIndirect->OnShaderReloaded(name, spv);
            const bool handled = directHandled || indirectHandled
                              || m_Lighting.OnShaderReloaded(name, spv, geoLayouts)
                              || m_Geometry.OnShaderReloaded(name, spv, geoLayouts)
                              || m_GTAO.OnShaderReloaded(name, spv)
                              || m_Volumetric.OnShaderReloaded(name, spv)
                              || m_Skinning.OnShaderReloaded(name, spv)
                              || m_Rt.OnShaderReloaded(name, spv)
                              || m_Restir.OnShaderReloaded(name, spv)
                              || m_RestirGi.OnShaderReloaded(name, spv)
                              || m_RadianceCache.OnShaderReloaded(name, spv)
                              || m_AutoExposure.OnShaderReloaded(name, spv)
                              || m_PathTrace.OnShaderReloaded(name, spv)
                              || m_Reflections.OnShaderReloaded(name, spv)
                              || m_DenoiseGuides.OnShaderReloaded(name, spv);
            // PostProcess returns false for fullscreen.slang so EditorOverlays still gets to rebuild its outline/grid pipelines below.
            const bool ppHandled       = m_PostProcess.OnShaderReloaded(name, spv);
            const bool overlaysHandled = m_EditorOverlays.OnShaderReloaded(name, spv, geoLayouts);
            const bool debugHandled    = m_DebugDraw.OnShaderReloaded(name, spv);
            if (handled || ppHandled || overlaysHandled || debugHandled || transparencyHandled)
            {
                if      (name == "debugBlit.slang")  m_System.GetFrameDebugger().blitFragSpv  = spv;
                else if (name == "debugDepth.slang") m_System.GetFrameDebugger().depthFragSpv = spv;
                LH_LOG(Renderer, info, "Pipelines rebuilt after shader reload: {}", name);
                return;
            }

            // Debug-shader-only path (no pipeline rebuild on RP side; FrameDebuggerContext rebuilds lazily).
            if      (name == "debugBlit.slang")  m_System.GetFrameDebugger().blitFragSpv  = spv;
            else if (name == "debugDepth.slang") m_System.GetFrameDebugger().depthFragSpv = spv;
            // IBL precompute shaders refresh in the library; ReloadSkybox() must run to re-bake.
        });

        // Shader hot-reload watcher (engine-shaders dir; project dirs added via RenderingSystem::OnProjectLoaded).
        // Queues background-thread detections for main-thread Poll at the top of Execute.
        m_ShaderWatcher.Start(FileSystem::EngineAssetsPath("shaders"));

        m_GPUTimers.Init(256);   // headroom over the current ~70-pass RT graph; see ReadResults overflow warn
        RegisterNamedTextures();
    }

    bool RenderPipeline::NeedsTlas(const RenderView& view, const DirectionalLightShadowParams& shadowParams) const
    {
        // Forward and transparent shadow rays trace even with RT off; a static scene hash-skips the rebuild.
        (void)view; (void)shadowParams;
        return true;
    }

    void RenderPipeline::PrepareFrameTlas(const RenderView& view, const DirectionalLightShadowParams& shadowParams)
    {
        if (!NeedsTlas(view, shadowParams)) return;
        const bool markEmitters = m_System.GetEmissiveLightSettings().enabled && m_System.GetRestirSettings().enabled;
        const u64 frameAbs = Renderer::GetFrameData()->GetRenderFrameIndex();
        // The TLAS hash-skip reads this frame's deform plan.
        m_Skinning.PlanDeform(m_System.GetActiveSnapshot(), m_System.GetWindSettings(), frameAbs);
        m_Rt.PrepareTlas(m_System.GetActiveSnapshot(), frameAbs, markEmitters, m_Skinning.DeformChanging());
    }

    GPUTimerPool& RenderPipeline::ViewTimers()
    {
        if (!m_CurrentViewResources) return m_GPUTimers;
        auto& t = m_CurrentViewResources->gpuTimers;
        if (!t) { t = std::make_shared<GPUTimerPool>(); t->Init(256); }
        return *t;
    }

    void RenderPipeline::Shutdown()
    {
        LH_PROFILE_FUNCTION();
        auto& s = m_System;

        m_ShaderWatcher.Stop();
        ShaderLibrary::SetReloadCallback(nullptr);
        m_GPUTimers.Shutdown();

        BoneMatrixBuffer::Shutdown();

        VkDevice device = VulkanContext::Get().GetDevice();

        // Release per-view state before the shared layouts it references.
        for (auto& [targets, vr] : m_ViewResources)
            DestroyViewResources(vr);
        m_ViewResources.clear();
        m_SceneResources.Shutdown();

        m_Debugger->Shutdown();
        m_System.GetFrameDebugger().Shutdown(device);

        // Subsystems own their layouts/pools/samplers/pipelines.
        m_Transparency.Shutdown();
        m_Skinning.Shutdown();
        m_DenoiseIndirect->Shutdown();
        m_DenoiseDirect->Shutdown();
        m_DenoiseGuides.Shutdown();
        m_Reflections.Shutdown();
        m_PathTrace.Shutdown();
        m_SlangParity.Shutdown();
        m_RestirGi.Shutdown();
        m_AutoExposure.Shutdown();
        m_RadianceCache.Shutdown();
        m_Restir.Shutdown();
        m_Rt.Shutdown();
        m_DebugDraw.Shutdown();
        m_EditorOverlays.Shutdown();
        m_PostProcess.Shutdown();
        m_Volumetric.Shutdown();
        m_GTAO.Shutdown();
        m_Geometry.Shutdown();
        m_Lighting.Shutdown();
        m_Global.Shutdown();
    }

    void RenderPipeline::OnResize(u32 width, u32 height)
    {
        // Scene-panel resize. FrameTargets is already resized by RenderingSystem::Resize;
        // EnsureViewResources picks up the size change and rebuilds textures + descriptors.
        EnsureViewResources(m_System.GetSceneTargets());
        RegisterNamedTextures();
    }

    void RenderPipeline::PrepareForTargets(FrameTargets& targets)
    {
        m_CurrentViewResources = &EnsureViewResources(targets);
    }

    void RenderPipeline::ExecuteMinimal()
    {
        LH_PROFILE_FUNCTION();
        auto& s = m_System;
        RG::RenderGraph rg(m_System.GetFrameAllocator());
        AddImGuiPass(rg, RG::ResourceHandle{}); // invalid -> ImGuiPass skips the optional Read
        rg.Compile();
        Renderer::ExecuteGraph(rg, Renderer::GetFrameData()->GetFrameIndex(), nullptr);
    }

    bool RenderPipeline::Execute(const RenderView& view, QueueRecorders recorders)
    {
        LH_PROFILE_FUNCTION();
        VkCommandBuffer primaryCmd = recorders.gA;
        auto& s = m_System;
        m_CurrentView          = &view;
        // RecordView already resolved (and, if needed, reallocated) this view's resources before BeginViewHistory;
        // re-ensuring here could realloc after the reset was resolved and hand fresh images out as valid history.
        if (!view.targets) m_CurrentViewResources = nullptr;
        else if (GetViewResources(view.targets) != m_CurrentViewResources) m_CurrentViewResources = &EnsureViewResources(*view.targets);

        // Images this view's resources created while its primaries were already open.
        VulkanContext::Get().RecordImageInits(primaryCmd);
        if (m_CurrentViewResources && m_CurrentViewResources->needsBootstrapClear)
            RecordBootstrapClear(*m_CurrentViewResources, primaryCmd);

        RG::RenderGraph rg(m_System.GetFrameAllocator());

        // Import this frame's tagged-heap regions for RG barrier tracking.
        // Buffers can change identity each frame (heap allocator may reuse pages or grow backings).
        const auto& objectRegion   = m_Geometry.GetObjectRegion();
        const auto& indirectRegion = m_Geometry.GetIndirectRegion();
        RG::BufferDesc objDesc { "ObjectSSBO",     objectRegion.size,   VK_BUFFER_USAGE_STORAGE_BUFFER_BIT };
        RG::BufferDesc indDesc { "IndirectBuffer", indirectRegion.size, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT };
        RG::BufferHandle hObjectBuf   = rg.ImportBuffer(objDesc, (void*)objectRegion.buffer,   RG::ResourceState::Undefined);
        RG::BufferHandle hIndirectBuf = rg.ImportBuffer(indDesc, (void*)indirectRegion.buffer, RG::ResourceState::Undefined);

        // Deform: per-frame compute skinning into each mesh's deformed buffer, as the FIRST graphics
        // pass so raster geometry (gA) reads the current-frame deformation. Decoupled from needTlas:
        // raster always needs it, even when no RT consumer builds a TLAS this frame.
        m_Skinning.AddDeformPass(rg);

        // PathTrace replaces the entire real-time pipeline: its megakernel output feeds the post chain via
        // hdrForPost below. These passes can't be dead-pass-culled in PT (GeometryPass is alive via its
        // attachments; every RT/denoise/volumetric pass is alive via its external-resource writes; see
        // CullDeadPasses), so PT must skip REGISTERING them. Only Deform + the lighting-set populate + TLAS +
        // PathTrace + the post chain run in PT. ClusterBuild/LightAssign stay (cheap, keep lightDescSet valid).
        // The TLAS-ready term makes ptEnabled imply ptActive below: a cold boot with PT pre-enabled renders
        // one real-time frame (which builds the TLAS) before PT takes over; never a black frame / invalid
        // geoOutput for the !ptActive overlays.
        const bool ptEnabled = ViewPathTraced() && m_CurrentViewResources
                            && m_Rt.GetTlas() != VK_NULL_HANDLE;

        // Real-time geometry inputs, hoisted so the post chain + overlays can reference them; produced only
        // on the real-time path (PT traces its own primary rays, so it needs none of these).
        RG::ResourceHandle prepassDepth{};
        SlimGBufferOutput  slimGB{};
        CullHandles        cull{};
        if (!ptEnabled)
        {
            // Frustum cull: one dispatch per view. Each view owns a disjoint range within the indirect region.
            {
                const u32 baseRegion = view.viewIndex * k_IndirectRegionsPerView;
                Frustum camFrustum = CreateFrustumFromCamera(m_Global.GetCachedViewProj());
                m_Geometry.AddCullPass(rg, hObjectBuf, hIndirectBuf, camFrustum.planes, baseRegion * GeometrySubsystem::GetIndirectStride(), "FrustumCull.Cam");

            }

            // GPU-driven two-pass occlusion: early cull -> early prepass -> HZB -> late cull -> late prepass; the slim
            // and forward passes draw the main list. Without an active cull the prepass draws the per-object list.
            cull = m_Geometry.AddCullEarlyPass(rg, hObjectBuf);
            if (cull.active)
            {
                prepassDepth = m_Geometry.AddDepthPrepass(rg, hIndirectBuf, &cull, 1);
                prepassDepth = m_Geometry.AddHzbPass(rg, prepassDepth, cull);
                m_Geometry.AddCullLatePass(rg, hObjectBuf, cull);
                prepassDepth = m_Geometry.AddDepthPrepass(rg, hIndirectBuf, &cull, 2, prepassDepth);
            }
            else
                prepassDepth = m_Geometry.AddDepthPrepass(rg, hIndirectBuf);

            // Slim G-buffer: opaque normal/roughness/motion/matID. Reads prepass depth with EQUAL test;
            // feeds TAA + downstream RT denoise + RT reflections.
            slimGB = m_Geometry.AddSlimGBufferPass(rg, hIndirectBuf, prepassDepth, &cull);
        }

        // Forward+ cluster AABB builder + light-to-cluster assignment. Both async-compute; the assign pass
        // consumes the build pass's AABB + grid handles directly (no re-import; see arch hazard 1).
        // UploadLightSSBO must run BEFORE AddLightAssignPass so the assign pass can bind the same VkBuffer to
        // its b0 read; WriteSet3PerView lands afterwards once all three per-view tagged-heap regions are known.
        Memory::GPUSubRegion lightSSBORegion{};
        if (auto* lighting = SystemRegistry::GetSystem<LightingSystem>())
            lightSSBORegion = m_Lighting.UploadLightSSBO(lighting->GetLights());
        LightingSubsystem::ClusterBuildOutputs clusters = m_Lighting.AddClusterBuildPass(rg);
        LightingSubsystem::LightAssignOutputs  assign   = m_Lighting.AddLightAssignPass(rg, clusters);
        m_Lighting.WriteSet3PerView(lightSSBORegion, clusters.gridRegion, assign.indexRegion);

        // RT acceleration structures: per-frame skinning + skinned BLAS refit + TLAS build, on AsyncCompute.
        // Built BEFORE the volumetric chain so the fog inject's visibility rayQuery reads a BUILT TLAS;
        // passes execute in registration order on the shared compute primary; the inline AS barrier gives memory visibility,
        // not execution ordering. Multi-view guard inside RtSubsystem short-circuits the second view (TLAS is scene-global).
        const bool runRtShadows = m_Global.GetShadowParams().castShadows;
        // The fog chain runs only when this view renders fog and there is a medium to render: the scene's (with
        // fog on for the view, ubo.fogMedium.w) or any FogVolume.
        const GatheredFogVolumes* fogVolumes = nullptr;
        if (auto* lighting = SystemRegistry::GetSystem<LightingSystem>()) fogVolumes = &lighting->GetFogVolumes();
        const SceneEnvironment::Fog& sceneFog = m_System.GetActiveSnapshot().environment.fog;
        bool volumetricEnabled = view.camera.enableVolumetricFog
                              && ((sceneFog.enabled && sceneFog.extinction > 0.0f)
                                  || (fogVolumes && !fogVolumes->volumes.empty()));
        if (NeedsTlas(view, m_Global.GetShadowParams()))
            m_Rt.AddTlasBuildPass(rg);
        AddSceneProbePass(rg);
        // Before every ray-traced consumer of this graph: GI, reflections (same queue, ordered by the resolve's
        // trailing barrier) and the transparent pass (graphics-B, ordered by the queue semaphores).
        if (!ptEnabled && m_CurrentViewResources)   // the full view drives the scene-global update, whichever panel it is
            m_RadianceCache.AddPasses(rg, m_CurrentViewResources->width, m_CurrentViewResources->height,
                                      ViewFull(), view.camera.position, m_CurrentViewResources->exposure.preExposure);

        // Volumetric chain: inject (raw per-froxel sample) -> resolve (temporal filter) -> integrate (written over
        // the inject atlas). Composite, transparents and viz read the integrated atlas.
        RG::ResourceHandle volFilteredHandle{};    // this frame's filtered history (viz density reads sigma_t)
        RG::ResourceHandle volResolvedHandle{};    // integrated (in-scatter, transmittance)
        if (volumetricEnabled && m_CurrentViewResources && !ptEnabled)
        {
            const u32 frameAbs = static_cast<u32>(Renderer::GetFrameData()->GetRenderFrameIndex());
            Memory::GPUSubRegion fogVolumeRegion{};
            if (fogVolumes) fogVolumeRegion = m_Volumetric.UploadFogVolumeSSBO(*fogVolumes);
            volumetricEnabled = m_Volumetric.WriteInjectScatterPerFrame(lightSSBORegion, clusters.gridRegion,
                                                                        assign.indexRegion, fogVolumeRegion);
            if (volumetricEnabled)
            {
                m_Volumetric.WriteResolvePerFrame(*m_CurrentViewResources, frameAbs);
                m_Volumetric.WriteIntegratePerFrame(*m_CurrentViewResources, frameAbs);
                m_Volumetric.WriteCompositePerFrame(*m_CurrentViewResources, *view.targets, frameAbs);
                m_Volumetric.WriteVizPerFrame(*m_CurrentViewResources, frameAbs);
                const RG::ResourceHandle raw = m_Volumetric.AddInjectScatterPass(rg, prepassDepth);
                volFilteredHandle = m_Volumetric.AddResolvePass(rg, raw);
                volResolvedHandle = m_Volumetric.AddIntegratePass(rg, volFilteredHandle, raw);
            }
        }

        // Path-traced reference mode: a megakernel that bypasses the entire raster + ReSTIR chain. When active,
        // its HDR output (ptColor) feeds the post chain in place of the raster sceneColor; every raster/RT-GI
        // pass below produces handles nothing consumes, so the RG dead-pass culls them. AsyncCompute, after the
        // TLAS build (which the needTlas gate above keeps alive).
        const bool usePathTrace = ptEnabled;
        RG::ResourceHandle ptColorHandle{};
        if (usePathTrace)
            ptColorHandle = m_PathTrace.AddPasses(rg);
        const bool ptActive = usePathTrace && ptColorHandle.IsValid();
        // What the post chain reads unless the TAA resolve below replaces it (harness post-TAA captures).
        if (m_CurrentViewResources)
            m_CurrentViewResources->postInput = ptActive ? m_CurrentViewResources->ptColor : view.targets->GetSceneColor();

        // RT sun-shadow trace: per-view (each view's depth/camera/mask differ), so this runs on every view's RG.
        // Writes per-view R8 mask, consumed by GeometryPass via Read(handle). AsyncCompute pass overlaps with the
        // GTAO chain below. Gated on RT mode + CastShadows; CSM mode (or CastShadows=false) returns invalid handle
        // and GeometryPass skips the Read. Threads prepassDepth + slimGB.normal so RG transitions them from
        // DSA/COLOR_ATTACHMENT to SHADER_READ_ONLY_OPTIMAL ahead of the raygen sample (descriptor declared that layout).
        RG::ResourceHandle rtShadowMaskHandle{};
        if (runRtShadows && !ptEnabled)
            rtShadowMaskHandle = m_Rt.AddRtSunShadowsPass(rg, prepassDepth, slimGB.normal);

        // ReSTIR DI: shadowed direct lighting for point lights via per-pixel reservoir RIS + one
        // visibility ray, then a demodulated-irradiance shade. AsyncCompute; reads prepass depth +
        // slim normal, traces the same TLAS the sun-shadow pass uses. Returns an invalid handle when
        // disabled or before the TLAS exists; GeometryPass then skips the Read and pbr.frag's point
        // loop runs instead (the restirParams.x flag gates the consumption).
        RtRestirSubsystem::Outputs restirOut = ptEnabled
            ? RtRestirSubsystem::Outputs{}
            : m_Restir.AddPasses(rg, prepassDepth, slimGB.normal, slimGB.motion, slimGB.roughness, slimGB.specularF0);

        DenoiseGuides guides{ prepassDepth, slimGB.normal, slimGB.roughness, slimGB.motion, slimGB.materialID, {}, {} };
        if (!ptEnabled && ViewFull() && NeedsDenoiseGuides()) m_DenoiseGuides.AddPass(rg, guides);

        // Denoise direct lighting; GeometryPass reads the results at Set 3 b5 (diffuse) and b8 (specular). Invalid in
        // (ReSTIR off / pre-TLAS) -> invalid out, and pbr.frag falls back to its own cluster light loop. With the
        // specular toggle off restirParams.z is zero, so its chain would run for nothing: leave the signal out.
        const std::array<DenoiseSignal, 2> directSignals{{
            { DenoiseSignalId::DirectDiffuse,  restirOut.di,   restirOut.confidence },
            { DenoiseSignalId::DirectSpecular, restirOut.spec, restirOut.confidence } }};
        const size_t directCount = m_System.GetRestirSettings().specular ? 2 : 1;
        const DenoiseOutputs direct = m_DenoiseDirect->AddPasses(rg, { guides, std::span(directSignals).first(directCount) });
        RG::ResourceHandle denoisedDIHandle     = direct[DenoiseSignalId::DirectDiffuse];
        RG::ResourceHandle denoisedDiSpecHandle = direct[DenoiseSignalId::DirectSpecular];
        // Half-res DI: the denoised handles are the half svgfDiHalf / svgfDiSpecHalf; bilaterally upscale
        // each into the full svgfDenoised / svgfDiSpecDenoised that GeometryPass / pbr Set 3 b5/b8 consume.
        if (m_System.GetRestirSettings().halfResolution)
        {
            if (denoisedDIHandle.IsValid())
                denoisedDIHandle = m_Restir.AddUpscalePass(rg, denoisedDIHandle, prepassDepth, slimGB.normal, false);
            if (denoisedDiSpecHandle.IsValid())
                denoisedDiSpecHandle = m_Restir.AddUpscalePass(rg, denoisedDiSpecHandle, prepassDepth, slimGB.normal, true);
        }

        // ReSTIR GI: 1-bounce indirect diffuse via per-pixel reservoir resampling. Returns the demodulated
        // GI image; restirParams.y gates the remodulation in pbr.frag. Invalid when disabled / no TLAS.
        const RtRestirGiSubsystem::Outputs giOut = ptEnabled
            ? RtRestirGiSubsystem::Outputs{}
            : m_RestirGi.AddPasses(rg, prepassDepth, slimGB.normal, slimGB.motion);

        // RT specular reflections: one GGX-VNDF ray/pixel from the slim G-buffer. AsyncCompute, after the TLAS
        // build (needTlas gate includes Reflections).
        const RG::ResourceHandle reflHandle = ptEnabled
            ? RG::ResourceHandle{}
            : m_Reflections.AddPasses(rg, prepassDepth, slimGB.normal, slimGB.roughness);

        // Denoise indirect lighting; GeometryPass reads the results at Set 3 b6 (GI) and b7 (reflections). A traced
        // reflection has no reservoir, hence no confidence.
        const std::array<DenoiseSignal, 2> indirectSignals{{
            { DenoiseSignalId::IndirectDiffuse,  giOut.gi,   giOut.confidence },
            { DenoiseSignalId::IndirectSpecular, reflHandle, {} } }};
        const DenoiseOutputs indirect = m_DenoiseIndirect->AddPasses(rg, { guides, indirectSignals });
        RG::ResourceHandle denoisedGiHandle   = indirect[DenoiseSignalId::IndirectDiffuse];
        RG::ResourceHandle denoisedReflHandle = indirect[DenoiseSignalId::IndirectSpecular];
        // Half-res GI: the denoised handle is the half-res svgfGiHalf; bilaterally upscale it into the
        // full-res svgfGiDenoised that GeometryPass / pbr Set 3 b6 consume. Full-res mode is a no-op.
        if (denoisedGiHandle.IsValid() && m_System.GetRestirGiSettings().halfResolution)
            denoisedGiHandle = m_RestirGi.AddUpscalePass(rg, denoisedGiHandle, prepassDepth, slimGB.normal);
        // Half-res reflections: the denoised handle is the half svgfSpecHalf; bilaterally upscale it into
        // the full-res svgfSpecDenoised that pbr.frag Set 3 b7 consumes. Full-res mode is a no-op.
        if (denoisedReflHandle.IsValid() && m_System.GetReflectionsSettings().halfResolution)
            denoisedReflHandle = m_Reflections.AddUpscalePass(rg, denoisedReflHandle, prepassDepth, slimGB.normal);

        // GTAO chain: skipped in PT (pbr.frag doesn't run) and when disabled. When skipped, gtaoFinal keeps
        // its VKTexture-ctor SHADER_READ_ONLY layout, so pbr's Set 0 b4 sampler binding stays valid; the
        // gtao.enabled UBO flag zeroes the modulation, so the stale content is ignored. ~0.3-1 ms at 1080p.
        RG::ResourceHandle gtaoFinalAO{};
        if (!ptEnabled && m_System.GetPostProcessSettings().gtao.enabled)
        {
            RG::ResourceHandle gtaoLinearDepth = m_GTAO.AddPrefilterPass(rg, prepassDepth);
            RG::ResourceHandle gtaoRawAO       = m_GTAO.AddMainPass(rg, gtaoLinearDepth);
            RG::ResourceHandle gtaoSpatialAO   = m_GTAO.AddDenoisePass(rg, gtaoRawAO, gtaoLinearDepth);
            gtaoFinalAO                        = ViewFull()
                                               ? m_GTAO.AddTemporalPass(rg, gtaoSpatialAO, gtaoLinearDepth, slimGB.motion)
                                               : gtaoSpatialAO;   // vr.gtaoFinal aliases the spatial image
        }

        // Real-time lit chain (geometry -> skybox -> fog composite -> transparent -> TAA). Skipped in PT; the
        // megakernel output drives the post chain via hdrForPost below. geoOutput/maskOutput/taaColor hoisted
        // for the overlays + post chain; default-invalid in PT (the overlays that read them are !ptActive too).
        GeometryOutput      geoOutput{};
        SelectionMaskOutput maskOutput{};
        RG::ResourceHandle  taaColor{};
        if (!ptEnabled)
        {
            geoOutput  = m_Geometry.AddGeometryPass(rg, hIndirectBuf, prepassDepth, gtaoFinalAO, rtShadowMaskHandle, denoisedDIHandle, denoisedGiHandle, denoisedReflHandle, denoisedDiSpecHandle, &cull);
            maskOutput = view.drawSelectionOutline
                         ? m_EditorOverlays.AddSelectionMaskPass(rg)
                         : SelectionMaskOutput{};
            RG::ResourceHandle skyboxColor = m_Lighting.AddSkyboxPass(rg, geoOutput.color, geoOutput.depth);
            // Volumetric composite: blends fog into sceneColor (alpha-blend) BEFORE bloom so bright
            // in-scattered fog can bloom + the grid overlays unfogged lines. Off -> uses skyboxColor unchanged.
            RG::ResourceHandle fogColor = (volumetricEnabled && m_CurrentViewResources)
                                          ? m_Volumetric.AddCompositePass(rg, skyboxColor, prepassDepth, volResolvedHandle)
                                          : skyboxColor;
            // Snapshot the pre-transparent scene (opaque + fog) into the per-view refraction backdrop so glass
            // can sample the refracted background. RG orders the copy after the composite (reads fogColor as
            // TransferSrc) and before the transparent pass's Set 6 b3 sample (declared Read there). Skipped
            // when the transparent bucket is empty (matches AddPasses' own early-out).
            RG::ResourceHandle backdropHandle{};
            if (m_CurrentViewResources && m_CurrentViewResources->refractionBackdrop &&
                !m_System.GetDrawList().transparent.empty())
            {
                auto vkBackdrop = std::static_pointer_cast<VKTexture>(m_CurrentViewResources->refractionBackdrop);
                RG::TextureDesc bdDesc;
                bdDesc.name   = "RefractionBackdrop";
                bdDesc.width  = vkBackdrop->GetWidth();
                bdDesc.height = vkBackdrop->GetHeight();
                bdDesc.format = RG::TextureFormat::RGBA16_Float;
                RG::ResourceHandle bdImport = rg.ImportResource(bdDesc, (void*)vkBackdrop->GetImage(),
                    (void*)vkBackdrop->GetImageView(), RG::ResourceState::ShaderResource);
                struct BackdropCopyData { RG::ResourceHandle src, dst; };
                rg.AddComputePass<BackdropCopyData>("RefractionBackdropCopy",
                    [&](BackdropCopyData& data, RG::RenderPassBuilder& builder)
                    {
                        data.src = builder.ReadTransfer(fogColor);
                        data.dst = builder.WriteTransfer(bdImport);
                        backdropHandle = data.dst;
                    },
                    [](BackdropCopyData& data, RG::RenderPassContext& ctx)
                    {
                        auto* src = (RG::RenderGraph::ResourceNode*)ctx.GetResource(data.src);
                        auto* dst = (RG::RenderGraph::ResourceNode*)ctx.GetResource(data.dst);
                        VkImageCopy region{};
                        region.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
                        region.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
                        region.extent = { src->desc.width, src->desc.height, 1 };
                        vkCmdCopyImage(ctx.commandBuffer,
                            src->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                            dst->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
                    });
            }
            // Transparent tier: after the fog composite so glass blends over the fogged background (its own
            // fog is per-fragment at the glass depth, sampled from the integrated atlas in pbr_transparent_shading.slang).
            RG::ResourceHandle transparentColor = fogColor;
            RG::ResourceHandle reactiveMask{};   // valid only when transparents drew
            if (m_CurrentViewResources)
            {
                const u32 frameAbsT = static_cast<u32>(Renderer::GetFrameData()->GetRenderFrameIndex());
                m_Transparency.WritePerFrame(*m_CurrentViewResources, frameAbsT);
                transparentColor = m_Transparency.AddPasses(rg, fogColor, geoOutput.entityID, geoOutput.depth,
                    volumetricEnabled ? volResolvedHandle : RG::ResourceHandle{}, backdropHandle, hIndirectBuf, reactiveMask);
            }
            transparentColor = m_PostProcess.AddNonFiniteInjectPass(rg, transparentColor);
            // TAA Resolve: Karis14 YCoCg-clip, HDR-domain, after the fog composite + before bloom/grid.
            // WriteTaaResolvePerFrame rebinds the parity-picked history-prev; the resolve writes history-curr.
            const PostProcessSettings& pps = m_System.GetPostProcessSettings();
            const bool taaEnabled = pps.taaEnabled && m_CurrentViewResources;
            if (taaEnabled)
                m_PostProcess.WriteTaaResolvePerFrame(*m_CurrentViewResources,
                    static_cast<u32>(Renderer::GetFrameData()->GetRenderFrameIndex()));
            taaColor = taaEnabled
                       ? m_PostProcess.AddTaaResolvePass(rg, transparentColor, slimGB.motion, prepassDepth, reactiveMask)
                       : transparentColor;
        }
        // Bloom/composite source rebind runs in BOTH paths: PT -> the ptColor display image; else the TAA
        // chain output (taaHistoryCurr) when TAA is on, else SceneColor. Without it the bindings statically reference SceneColor.
        if (m_CurrentViewResources)
            m_PostProcess.UpdateBloomCompositeInput(*m_CurrentViewResources, *view.targets,
                static_cast<u32>(Renderer::GetFrameData()->GetRenderFrameIndex()));
        // HDR source for the post chain: the PT megakernel output replaces the raster sceneColor when PT
        // is active (the raster chain above is then dead-pass-culled). Grid is editor-overlay-only -> off in PT.
        RG::ResourceHandle hdrForPost  = ptActive ? ptColorHandle : taaColor;
        // Resolve the active shade mode once (PT forces Lit). Hoisted here so the bloom gate and the slim-viz dispatch below share it.
        const ShadeMode shadeMode = (ptActive || (!ViewFull() && m_System.GetShadeMode() == ShadeMode::RestirGiReservoir)) ? ShadeMode::Lit : m_System.GetShadeMode();
        // Meters the finished radiance; debug views hold the eye instead of exposing for what they show.
        const RG::BufferHandle exposureState = m_AutoExposure.AddPasses(rg, hdrForPost, shadeMode == ShadeMode::Lit);
        // Bloom is skipped at strength 0 (composite adds bloom x strength; AddCompositePass guards an
        // invalid handle) and for every non-Lit mode: bloom is a radiance effect that smears over data
        // views and clutters radiance debug. Reads PRE-grid color so grid lines don't bloom.
        RG::ResourceHandle bloomResult = (m_System.GetPostProcessSettings().bloomIntensity > 0.0f
                                          && shadeMode == ShadeMode::Lit)
                                         ? m_PostProcess.AddBloomPasses(rg, hdrForPost)
                                         : RG::ResourceHandle{};
        RG::ResourceHandle ldrOutput = m_PostProcess.AddCompositePass(rg, hdrForPost, bloomResult, exposureState);
        // Grid composites over the display output, never into hdrForPost: with TAA on that image IS the
        // history, and lines drawn into it would be reprojected into the next frame.
        if (view.drawGrid && !ptActive)
            ldrOutput = m_EditorOverlays.AddGridPass(rg, ldrOutput, geoOutput.depth);

        // Slim G-buffer ShadeMode toggles overwrite LDROutput with a decoded attachment. Mode index = enum offset
        // from ShadeMode::SlimNormal (0..3). Motion scale hardcoded: the frame-debugger panel exposes a slider for
        // per-capture tuning; live viz uses a sensible default matching the existing thumbnail UX. PT mode forces
        // Lit (the debug-viz blits read the culled G-buffer / cluster / reservoir state, meaningless over the PT
        // image). shadeMode was resolved above (hoisted for the bloom gate).
        if (shadeMode >= ShadeMode::SlimNormal && shadeMode <= ShadeMode::SlimMaterialID)
        {
            const u32 slimMode = static_cast<u32>(shadeMode) - static_cast<u32>(ShadeMode::SlimNormal);
            ldrOutput = m_PostProcess.AddSlimVizPass(rg, ldrOutput, slimGB, slimMode, /*motionScale*/20.0f);
        }
        else if (shadeMode == ShadeMode::ClustersDensity)
        {
            ldrOutput = m_Lighting.AddClusterVizPass(rg, ldrOutput, prepassDepth);
        }
        else if ((shadeMode == ShadeMode::VolumetricDensity ||
                  shadeMode == ShadeMode::VolumetricInScatter) &&
                 volumetricEnabled && m_CurrentViewResources)
        {
            const u32 vizMode = (shadeMode == ShadeMode::VolumetricDensity) ? 0u : 1u;
            ldrOutput = m_Volumetric.AddVizPass(rg, ldrOutput, volFilteredHandle, volResolvedHandle, prepassDepth, vizMode);
        }
        else if (shadeMode == ShadeMode::RestirGiReservoir && m_RestirGi.IsEnabled() && m_CurrentViewResources)
        {
            ldrOutput = m_RestirGi.AddReservoirVizPass(rg, ldrOutput, prepassDepth);
        }

        // Selection outline + debug shapes need the raster G-buffer (entityID mask + scene depth), which
        // PT culls, so both are off in PT mode (the reference is an offline-accumulation view, not interactive).
        RG::ResourceHandle finalOutput = (view.drawSelectionOutline && !ptActive)
                                         ? m_EditorOverlays.AddOutlinePass(rg, ldrOutput, maskOutput, geoOutput.depth)
                                         : ldrOutput;
        if (view.drawDebugShapes && !ptActive)
            finalOutput = m_DebugDraw.AddDebugDrawPass(rg, finalOutput);
        if (view.emitImGuiPass)
            AddImGuiPass(rg, finalOutput);

        rg.Compile();
        m_SceneDepthLayout = prepassDepth.IsValid()
            ? RG::RenderGraph::GetLayout(rg.GetResources()[prepassDepth.index - 1].currentState) : VK_IMAGE_LAYOUT_UNDEFINED;
        m_ImportedLayouts.clear();
        for (const auto& res : rg.GetResources())
            if (res.external) m_ImportedLayouts.emplace_back(res.image, RG::RenderGraph::GetLayout(res.currentState));

        // Capture render graph snapshot for Frame Debugger panel
        m_GraphSnapshot = CaptureSnapshot(rg);

        // Read GPU timing + pipeline stats from completed frames and fill snapshot. ReadStats must run
        // BEFORE ReadResults; they share the frame counter that ReadResults advances.
        std::vector<float> gpuTimes;
        std::vector<RG::GpuPipelineStats> gpuStats;
        u32 nonCulledCount = 0;
        for (auto& p : m_GraphSnapshot.passes)
            if (!p.culled) nonCulledCount++;

        GPUTimerPool& timers = ViewTimers();
        timers.ReadStats(nonCulledCount, gpuStats);
        timers.ReadResults(nonCulledCount, gpuTimes);
        float totalMs = 0.0f;
        RG::GpuPipelineStats total{};
        u32 timerIdx = 0;
        for (auto& p : m_GraphSnapshot.passes)
        {
            if (p.culled) continue;
            if (timerIdx < (u32)gpuTimes.size())
            {
                p.gpuTimeMs = gpuTimes[timerIdx];
                if (gpuTimes[timerIdx] > 0.0f) totalMs += gpuTimes[timerIdx];
            }
            if (timerIdx < (u32)gpuStats.size() && gpuStats[timerIdx].valid)
            {
                p.stats = gpuStats[timerIdx];
                total.inputVertices   += p.stats.inputVertices;
                total.inputPrimitives += p.stats.inputPrimitives;
                total.vsInvocations   += p.stats.vsInvocations;
                total.clipInvocations += p.stats.clipInvocations;
                total.clipPrimitives  += p.stats.clipPrimitives;
                total.fsInvocations   += p.stats.fsInvocations;
                total.valid = true;
            }
            timerIdx++;
        }
        m_GraphSnapshot.totalGpuTimeMs = totalMs;
        m_GraphSnapshot.gpuSpanMs      = timers.LastSpanMs();
        m_GraphSnapshot.totalStats = total;

        // Wire the archive sink for this capture. The sink copies each tracked RT after the pass that writes it.
        // Gate on the per-view captureRequested flag (set by the view's owner: RenderingSystem for the scene view,
        // GamePanel for the game view) so the chosen capture source's RG installs the sink, not the editor's by default.
        if (view.captureRequested && m_System.GetFrameDebugger().state == DebuggerState::CaptureRequested)
        {
            // Create the debug sampler for ImGui archive previews. Idempotent; returns immediately once blitPipeline is already set.
            m_Debugger->InitDebugBlitResources();

            // Invalidate per-draw and depth preview caches. Cache keys are (passIdx, drawIdx) / (archiveIdx,
            // layer+1), which can collide across captures even though the underlying scene state has changed
            // (camera moved -> recapture -> same indices, new content). Without this reset, re-clicking the
            // same draw after recapture would hit stale cached previews.
            m_Debugger->ResetPreviewCacheKeys();

            m_System.GetFrameDebugger().BeginCapture(VulkanContext::Get().GetDevice(),
                                            VulkanContext::Get().GetAllocator());
            m_System.GetFrameDebugger().RegisterTrackedRT("SceneColor");
            m_System.GetFrameDebugger().RegisterTrackedRT("SceneDepth");
            m_System.GetFrameDebugger().RegisterTrackedRT("LDROutput");
            m_System.GetFrameDebugger().RegisterTrackedRT("EntityID");
            m_System.GetFrameDebugger().RegisterTrackedRT("BloomAFinal");
            m_System.GetFrameDebugger().RegisterTrackedRT("GTAOLinearDepth");
            m_System.GetFrameDebugger().RegisterTrackedRT("GTAORawAO");
            m_System.GetFrameDebugger().RegisterTrackedRT("GTAOFinal");
            // Slim G-buffer attachments. Archive sink copies all 4 after the pass.
            m_System.GetFrameDebugger().RegisterTrackedRT("SlimNormal");
            m_System.GetFrameDebugger().RegisterTrackedRT("SlimRoughness");
            m_System.GetFrameDebugger().RegisterTrackedRT("SlimMotion");
            m_System.GetFrameDebugger().RegisterTrackedRT("SlimMaterialID");
            rg.SetArchiveSink(&m_System.GetFrameDebugger());
        }

        // Only the capturing view needs serial Phase-1 dispatch: its lambdas push into shared FrameDebugger
        // metadata vectors. Non-capturing views' pushes are suppressed below, so they record in parallel
        // exactly as in non-capture frames.
        if (view.captureRequested && m_System.GetFrameDebugger().state == DebuggerState::CaptureRequested)
            rg.SetSerialize(true);

        // Mask state to Inactive around non-capturing views' RG execute so their lambdas' BeginCapturePass /
        // CaptureXX early-return: no pushes, no race, no need for SetSerialize.
        const DebuggerState savedDbgState = m_System.GetFrameDebugger().state;
        const bool suppressDebuggerMetadata = !view.captureRequested
                                              && savedDbgState == DebuggerState::CaptureRequested;
        if (suppressDebuggerMetadata)
            m_System.GetFrameDebugger().state = DebuggerState::Inactive;

        const bool hasComputeWork = Renderer::RecordGraph(recorders, rg, &ViewTimers());

        if (suppressDebuggerMetadata)
            m_System.GetFrameDebugger().state = savedDbgState;

        // Non-primary views: transition LDR -> SHADER_READ so the scene view's ImGui pass can sample it (scene
        // view's RG already does this via ImGuiPass's builder.Read(sceneColor)).
        // Recorded into recorders.gB because the LDR is written by PBR / post-process in the gB segment; gA runs
        // first on the GPU timeline, so recording the transition there would precede the write and the next-frame
        // PBR would see the image in SHADER_READ_ONLY_OPTIMAL instead of the expected COLOR_ATTACHMENT_OPTIMAL.
        if (!view.emitImGuiPass && view.targets && view.targets->GetLDROutput())
        {
            auto vkLdr = std::static_pointer_cast<VKTexture>(view.targets->GetLDROutput());
            VkImageMemoryBarrier barrier{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
            barrier.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            barrier.oldLayout     = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            barrier.newLayout     = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.image = vkLdr->GetImage();
            barrier.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };

            vkCmdPipelineBarrier(recorders.gB,
                VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                0, 0, nullptr, 0, nullptr, 1, &barrier);
        }

        // Finalize capture (only the source view; matches the sink gate above).
        if (view.captureRequested && m_System.GetFrameDebugger().state == DebuggerState::CaptureRequested)
        {
            // Per-draw replay re-derives inputs from CapturedDrawCall + frozen indirect/object SSBOs.

            m_System.GetFrameDebugger().capturedFrame.resources      = m_GraphSnapshot.resources;
            m_System.GetFrameDebugger().capturedFrame.totalGpuTimeMs = m_GraphSnapshot.totalGpuTimeMs;

            // Copy per-pass GPU times into captured passes
            {
                u32 capturedIdx = 0;
                for (auto& ps : m_GraphSnapshot.passes)
                {
                    if (ps.culled) continue;
                    if (capturedIdx < m_System.GetFrameDebugger().capturedFrame.passes.size())
                        m_System.GetFrameDebugger().capturedFrame.passes[capturedIdx].gpuTimeMs = ps.gpuTimeMs;
                    capturedIdx++;
                }
            }

            // Snapshot capture-time camera viewProj for the Frozen-state auto-recapture comparison (see top of Update).
            m_System.GetFrameDebugger().FinalizeCapture(m_Global.GetCachedViewProj());

            auto& cf = m_System.GetFrameDebugger().capturedFrame;

            // Snapshot captured-view metadata + Set 0 binding sources for replay.
            // invariant: replay reads these instead of m_CurrentViewResources / live IBL
            // textures, since the live state reflects whichever view ran last and IBL
            // can change mid-Freeze.
            cf.capturedView.targets         = view.targets;
            cf.capturedView.viewResourcesId = m_CurrentViewResources ? m_CurrentViewResources->id : 0;
            cf.capturedView.viewIndex       = view.viewIndex;
            if (view.targets && view.targets->GetLDROutput())
            {
                cf.capturedView.width  = view.targets->GetLDROutput()->GetWidth();
                cf.capturedView.height = view.targets->GetLDROutput()->GetHeight();
            }
            m_Global.GetLastUboBytes(cf.capturedGlobalUboBytes);
            cf.capturedIrradiance     = m_Lighting.GetIrradianceMap();
            cf.capturedPrefiltered    = m_Lighting.GetPrefilteredMap();
            cf.capturedBRDF           = m_Lighting.GetBRDFLut();
            cf.capturedGTAOFinal      = m_CurrentViewResources ? m_CurrentViewResources->gtaoFinal : nullptr;
            // Resolve descendants once at capture; replay reads this without touching m_CurrentView (stack-allocated, dangles in Frozen).
            {
                std::unordered_set<entt::entity> resolved;
                m_EditorOverlays.CollectSelectedHandles(view.camera.selectedEntities, resolved);
                cf.capturedSelectionHandles.assign(resolved.begin(), resolved.end());
            }

            cf.valid = true;
            // Snapshot which source produced this capture so viewport overlays survive the user toggling requestedSource between captures.
            m_System.GetFrameDebugger().capturedSource = m_System.GetFrameDebugger().requestedSource;
            m_System.GetFrameDebugger().state          = DebuggerState::Frozen;
        }

        return hasComputeWork;
    }

    RG::RenderGraphSnapshot RenderPipeline::CaptureSnapshot(const RG::RenderGraph& rg)
    {
        LH_PROFILE_FUNCTION();
        auto& s = m_System;

        RG::RenderGraphSnapshot snapshot;

        // The resource table and the per-pass read/write lists below are the expensive half of this
        // function and only the Frame Debugger reads them; see SetSnapshotDetail.
        const bool detail = SnapshotDetail();

        // Snapshot resources
        auto& resources = const_cast<RG::RenderGraph&>(rg).GetResources();
        if (detail)
        {
            snapshot.resources.reserve(resources.size());
            for (auto& res : resources)
            {
                RG::ResourceSnapshot rs;
                rs.name        = res.desc.name;
                rs.width       = res.desc.width;
                rs.height      = res.desc.height;
                rs.format      = res.desc.format;
                rs.isExternal  = res.external;
                rs.isTransient = res.isTransient;
                snapshot.resources.push_back(std::move(rs));
            }
        }

        // Snapshot passes
        auto& passes = rg.GetPasses();
        snapshot.passes.reserve(passes.size());
        for (auto& pass : passes)
        {
            RG::PassSnapshot ps;
            ps.name                = pass.name;
            ps.culled              = pass.culled;
            ps.numColorAttachments = (u32)pass.colorAttachments.size();
            ps.hasDepth            = pass.hasDepth;

            if (detail)
            {
                for (auto& r : pass.reads)
                {
                    RG::PassSnapshotResource sr;
                    sr.index = r.index;
                    sr.name  = (r.index > 0 && r.index <= resources.size()) ? resources[r.index - 1].desc.name : "?";
                    ps.reads.push_back(std::move(sr));
                }

                for (auto& w : pass.writes)
                {
                    RG::PassSnapshotResource sw;
                    sw.index = w.index;
                    sw.name  = (w.index > 0 && w.index <= resources.size()) ? resources[w.index - 1].desc.name : "?";
                    ps.writes.push_back(std::move(sw));
                }
            }

            // Compute primaryOutputIndex from first color write, or depth if depth-only pass
            if (!pass.colorAttachments.empty())
            {
                u32 idx = pass.colorAttachments[0].handle.index;
                if (idx > 0 && idx <= resources.size())
                    ps.primaryOutputIndex = (int)(idx - 1);
            }
            else if (pass.hasDepth)
            {
                u32 idx = pass.depthAttachment.handle.index;
                if (idx > 0 && idx <= resources.size())
                    ps.primaryOutputIndex = (int)(idx - 1);
            }

            snapshot.passes.push_back(std::move(ps));
        }

        // Barrier inspector: fill from the solved graph when capture is on (off by default).
        if (RG::RenderGraph::BarrierCapture())
            rg.CaptureBarrierRecords(snapshot);

        // Compute geometry stats from the current DrawList (built before pass dispatch)
        u32 totalDraws = (u32)(m_System.GetDrawList().opaque.size() + m_System.GetDrawList().cutout.size() + m_System.GetDrawList().transparent.size());
        u32 totalIndices = 0;
        auto sumIndices = [&](const std::vector<DrawCommand>& draws) {
            for (auto& dc : draws)
            {
                if (!dc.model) continue;
                auto mesh = dc.model->GetMesh(dc.meshIndex);
                if (mesh && mesh->GetIndexBuffer())
                    totalIndices += mesh->GetIndexBuffer()->GetCount();
            }
        };
        sumIndices(m_System.GetDrawList().opaque);
        sumIndices(m_System.GetDrawList().cutout);
        sumIndices(m_System.GetDrawList().transparent);

        // Enrich per-pass pipeline state (known at RenderingSystem level, not RenderGraph)
        for (auto& ps : snapshot.passes)
        {
            if (ps.culled) continue;

            if (ps.name == "GeometryPass")
            {
                ps.depthTest = true; ps.depthWrite = true;
                ps.blendEnabled = false;
                ps.cullMode = VK_CULL_MODE_BACK_BIT;
                ps.shaderName = "pbr";
                ps.drawCalls = totalDraws;
                ps.indices = totalIndices;
            }
            else if (ps.name == "SkyboxPass")
            {
                ps.depthTest = true; ps.depthWrite = false;
                ps.blendEnabled = false;
                ps.cullMode = VK_CULL_MODE_BACK_BIT;
                ps.shaderName = "skybox";
                ps.drawCalls = 1; ps.indices = 0;
            }
            else if (ps.name == "PostProcess")
            {
                ps.depthTest = false; ps.depthWrite = false;
                ps.blendEnabled = false;
                ps.cullMode = VK_CULL_MODE_NONE;
                ps.shaderName = "postprocess";
                ps.drawCalls = 1; ps.indices = 0;
            }
            else if (ps.name == "ImGuiPass")
            {
                ps.depthTest = false; ps.depthWrite = false;
                ps.blendEnabled = true;
                ps.cullMode = VK_CULL_MODE_NONE;
                ps.shaderName = "imgui";
                ps.drawCalls = 0; ps.indices = 0; // ImGui manages its own draws
            }
        }

        return snapshot;
    }
    VkImageLayout RenderPipeline::GetImportedLayout(VkImage image) const
    {
        for (const auto& [img, layout] : m_ImportedLayouts)
            if (img == image) return layout;
        return VK_IMAGE_LAYOUT_UNDEFINED;
    }

    void RenderPipeline::RegisterNamedTextures()
    {
        m_NamedTextures.clear();
        if (m_System.GetSceneTargets().GetSceneColor())    m_NamedTextures["SceneColor"]   = m_System.GetSceneTargets().GetSceneColor();
        if (m_System.GetSceneTargets().GetSceneDepth())    m_NamedTextures["SceneDepth"]   = m_System.GetSceneTargets().GetSceneDepth();
        if (m_System.GetSceneTargets().GetLDROutput())     m_NamedTextures["LDROutput"]    = m_System.GetSceneTargets().GetLDROutput();
        if (m_System.GetSceneTargets().GetEntityIDBuffer())m_NamedTextures["EntityID"]     = m_System.GetSceneTargets().GetEntityIDBuffer();
        // Scene-view bloom textures; Frame Debugger is scene-view-only.
        if (auto it = m_ViewResources.find(&m_System.GetSceneTargets()); it != m_ViewResources.end()) {
            for (u32 i = 0; i < ViewResources::kBloomMipCount; ++i)
                if (it->second.bloomMip[i]) m_NamedTextures["BloomMip" + std::to_string(i)] = it->second.bloomMip[i];
            if (it->second.volInScatter)        m_NamedTextures["VolInScatter"]         = it->second.volInScatter;
            if (it->second.volInScatterHistA)   m_NamedTextures["VolInScatterHistA"]   = it->second.volInScatterHistA;
            if (it->second.volInScatterHistB)   m_NamedTextures["VolInScatterHistB"]   = it->second.volInScatterHistB;
            if (it->second.reflRadiance)        m_NamedTextures["Reflections"]         = it->second.reflRadiance;
            if (it->second.restirDI)             m_NamedTextures["RestirDI"]             = it->second.restirDI;
            if (it->second.restirGiDI)           m_NamedTextures["RestirGiDI"]           = it->second.restirGiDI;
            if (it->second.restirConfidence)     m_NamedTextures["RestirConfidence"]     = it->second.restirConfidence;
            if (it->second.restirGiConfidence)   m_NamedTextures["RestirGiConfidence"]   = it->second.restirGiConfidence;
            if (it->second.guideViewZ)           m_NamedTextures["GuideViewZ"]           = it->second.guideViewZ;
            if (it->second.guideNormalRoughness) m_NamedTextures["GuideNormalRoughness"] = it->second.guideNormalRoughness;
            if (it->second.taaHighlight[0])      m_NamedTextures["TaaHighlightA"]        = it->second.taaHighlight[0];
            if (it->second.taaHighlight[1])      m_NamedTextures["TaaHighlightB"]        = it->second.taaHighlight[1];
            // Reflection SVGF moments (mu1, mu2, historyLength): the harness reads .z to prove history accumulates.
            if (it->second.svgfSpecMoments[0])  m_NamedTextures["SvgfSpecMoments0"]    = it->second.svgfSpecMoments[0];
            if (it->second.svgfSpecMoments[1])  m_NamedTextures["SvgfSpecMoments1"]    = it->second.svgfSpecMoments[1];
        }
        if (m_Lighting.GetIrradianceMap())  m_NamedTextures["IrradianceMap"]  = m_Lighting.GetIrradianceMap();
        if (m_Lighting.GetPrefilteredMap()) m_NamedTextures["PrefilteredMap"] = m_Lighting.GetPrefilteredMap();
        if (m_Lighting.GetBRDFLut())        m_NamedTextures["BRDF_LUT"]       = m_Lighting.GetBRDFLut();
        // Slim G-buffer attachments. Empty until SlimGBufferPass writes them.
        if (m_System.GetSceneTargets().GetSlimNormal())     m_NamedTextures["SlimNormal"]     = m_System.GetSceneTargets().GetSlimNormal();
        if (m_System.GetSceneTargets().GetSlimRoughness())  m_NamedTextures["SlimRoughness"]  = m_System.GetSceneTargets().GetSlimRoughness();
        if (m_System.GetSceneTargets().GetSlimMotion())     m_NamedTextures["SlimMotion"]     = m_System.GetSceneTargets().GetSlimMotion();
        if (m_System.GetSceneTargets().GetSlimMaterialID()) m_NamedTextures["SlimMaterialID"] = m_System.GetSceneTargets().GetSlimMaterialID();
    }

    std::shared_ptr<Texture> RenderPipeline::GetNamedTexture(const std::string& name) const
    {
        auto it = m_NamedTextures.find(name);
        return (it != m_NamedTextures.end()) ? it->second : nullptr;
    }

    // ---- Frame debugger: forwarders into FrameDebuggerContext ----

    VkImageView RenderPipeline::GetPerDrawPreviewView()  const { return m_Debugger->GetPerDrawPreviewView(); }
    u64         RenderPipeline::GetPerDrawPreviewKey()   const { return m_Debugger->GetPerDrawPreviewKey(); }
    u32         RenderPipeline::GetPerDrawPreviewWidth() const { return m_Debugger->GetPerDrawPreviewWidth(); }
    u32         RenderPipeline::GetPerDrawPreviewHeight()const { return m_Debugger->GetPerDrawPreviewHeight(); }
    VkImageView RenderPipeline::GetDepthPreviewView()    const { return m_Debugger->GetDepthPreviewView(); }
    u32         RenderPipeline::GetDepthPreviewWidth()   const { return m_Debugger->GetDepthPreviewWidth(); }
    u32         RenderPipeline::GetDepthPreviewHeight()  const { return m_Debugger->GetDepthPreviewHeight(); }
    void        RenderPipeline::ResetPreviewCacheKeys() { m_Debugger->ResetPreviewCacheKeys(); }

    void RenderPipeline::ReplayPassUpToDraw(u32 passIdx, u32 localDrawIdx)
    {
        m_Debugger->ReplayPassUpToDraw(passIdx, localDrawIdx);
    }

    void RenderPipeline::BlitArchivedDepthToPreview(u32 archiveIdx, int layer, float nearZ, float farZ)
    {
        m_Debugger->BlitArchivedDepthToPreview(archiveIdx, layer, nearZ, farZ);
    }

    void RenderPipeline::BlitArchivedSlimToPreview(u32 archiveIdx, u32 mode, float scale)
    {
        m_Debugger->BlitArchivedSlimToPreview(archiveIdx, mode, scale);
    }

    VkImageView RenderPipeline::GetSlimPreviewView()   const { return m_Debugger->GetSlimPreviewView(); }
    u32         RenderPipeline::GetSlimPreviewWidth()  const { return m_Debugger->GetSlimPreviewWidth(); }
    u32         RenderPipeline::GetSlimPreviewHeight() const { return m_Debugger->GetSlimPreviewHeight(); }

    // ---- Public-API forwarders into subsystems (preserve caller compat) ----

    void RenderPipeline::UpdateGlobalUniforms(const CameraParams& camera, const DirectionalLightShadowParams& shadowParams)
    {
        m_Global.UpdateUBO(camera, shadowParams);
    }

    void RenderPipeline::BuildGPUObjectBuffer(const RenderSnapshot& snapshot, std::span<const GPUScene::LodCamera> lodCameras)
    {
        m_Geometry.BuildGPUObjectBuffer(snapshot, lodCameras);
    }

    u32 RenderPipeline::EnsureMaterialRegistered(std::shared_ptr<Material> material)
    {
        return m_Geometry.EnsureMaterialRegistered(material);
    }

    void RenderPipeline::UpdatePostProcessUBO() { m_PostProcess.UpdateUBO(); }
    void RenderPipeline::UpdateGTAOUBO()        { m_GTAO.UpdateUBO(); }

    void RenderPipeline::ReloadSkybox(const fs::path& hdrPath, f32 sunThreshold)
    {
        std::vector<VkDescriptorSetLayout> geoLayouts = {
            m_Global.GetSetLayout(),
            VulkanContext::Get().GetBindlessSet().GetLayout(),
            MaterialSystem::GetDescriptorSetLayout(),
            m_Lighting.GetSetLayout(),
            BoneMatrixBuffer::GetDescriptorSetLayout(),
            m_Geometry.GetSet5Layout()
        };
        m_Lighting.ReloadSkybox(hdrPath, geoLayouts, sunThreshold);

        // Rewrite Set 0 IBL bindings on every cached view (new textures behind the old views).
        GlobalViewWriteContext ctx{};
        ctx.haveIBL          = m_Lighting.IsIBLReady();
        ctx.iblSampler       = m_Lighting.GetIBLSampler();
        ctx.gtaoSampler      = m_GTAO.GetSampler();
        if (m_Lighting.GetLtcTable())
        {
            auto ltc = std::static_pointer_cast<VKTexture>(m_Lighting.GetLtcTable());
            ctx.ltcView = ltc->GetImageView(); ctx.ltcSampler = ltc->GetSampler();
        }
        if (ctx.haveIBL)
        {
            ctx.irradianceView  = std::static_pointer_cast<VKTexture>(m_Lighting.GetIrradianceMap())->GetImageView();
            ctx.prefilteredView = std::static_pointer_cast<VKTexture>(m_Lighting.GetPrefilteredMap())->GetImageView();
            ctx.environmentView = std::static_pointer_cast<VKTexture>(m_Lighting.GetEnvironmentMap())->GetImageView();
            ctx.brdfView        = std::static_pointer_cast<VKTexture>(m_Lighting.GetBRDFLut())->GetImageView();
            ctx.glassEnergyView = std::static_pointer_cast<VKTexture>(m_Lighting.GetGlassEnergyLut())->GetImageView();
        }
        for (auto& [targets, vr] : m_ViewResources)
        {
            ctx.gtaoFinalView = vr.gtaoFinal
                ? std::static_pointer_cast<VKTexture>(vr.gtaoFinal)->GetImageView()
                : VK_NULL_HANDLE;
            m_Global.WriteView(vr, ctx);
        }
    }
    // ---- Persistence: frame scope, scene-global resources, per-view history ----

    void RenderPipeline::BeginFrame(const RenderSnapshot& snapshot)
    {
        // VRAM ledger: refresh VMA's budget figures, follow budget edits, and say once when usage passes the budget.
        VulkanAllocator::SetFrameIndex(static_cast<u32>(Renderer::GetFrameData()->GetRenderFrameIndex()));
        TextureBudget::Configure(m_System.GetMemorySettings());
        {
            const u64 usage  = VulkanAllocator::GetDeviceLocalBudget().usage;
            const u64 budget = TextureBudget::GetStats().vramBudgetBytes;
            if (budget > 0 && usage > budget && !m_VramOverBudgetLogged)
            {
                m_VramOverBudgetLogged = true;
                LH_LOG(Renderer, error, "VRAM usage {} MiB is over the {} MiB budget", usage >> 20, budget >> 20);
            }
        }
        m_SceneResources.BeginFrame(Renderer::GetFrameData()->GetRenderFrameIndex(), snapshot.sceneEpoch);
        if (HarnessRenderSettings::Get().sceneProbe)
            m_ProbeBuffer = m_SceneResources.Ensure("HarnessProbe", k_SceneProbeWords * sizeof(u32));
        m_RadianceCache.BeginFrame(m_SceneResources, m_System.GetRadianceCacheSettings(), snapshot);
        m_SceneResources.EndFrameSetup();
    }

    // Discrete settings that change what a history means (resolution domain, which signal a buffer holds, what
    // the view shows). Continuous tuning (alphas, clamps, intensities) is absent on purpose: dragging a slider
    // must not reset every history each frame.
    u64 RenderPipeline::HistorySettingsSignature(const RenderView& view) const
    {
        const RenderingSystem& s = m_System;
        u64 h = 1469598103934665603ull;
        auto mix = [&h](u64 v) { h = (h ^ v) * 1099511628211ull; };
        mix(static_cast<u64>(s.GetRenderMode()));
        mix(static_cast<u64>(s.GetShadeMode()));
        mix(s.GetPostProcessSettings().taaEnabled);
        mix(static_cast<u64>(s.GetUpscalerSettings().kernel));   // the history alpha means something else
        mix(s.GetRestirSettings().enabled);   mix(s.GetRestirSettings().halfResolution);   mix(s.GetRestirSettings().specular);
        mix(s.GetRestirGiSettings().enabled); mix(s.GetRestirGiSettings().halfResolution);
        mix(s.GetRadianceCacheSettings().enabled);
        mix(s.GetReflectionsSettings().enabled); mix(s.GetReflectionsSettings().halfResolution);
        mix(s.GetSvgfSettings().enabled);     mix(s.GetSvgfGiSettings().enabled);
        mix(s.GetSvgfSpecSettings().enabled); mix(s.GetSvgfDiSpecSettings().enabled);
        mix(static_cast<u64>(s.GetVolumetricSettings().quality));
        mix(view.camera.enableVolumetricFog);
        return h;
    }

    void RenderPipeline::BeginViewHistory(const RenderView& view, const RenderSnapshot& snapshot)
    {
        ViewResources* vr = m_CurrentViewResources;
        if (!vr) return;
        const HarnessRenderSettings& iso = HarnessRenderSettings::Get();
        vr->history.Begin(snapshot.sceneEpoch, snapshot.historyResetEpoch, HistorySettingsSignature(view),
                          view.camera.historyReset, { iso.historyReset, iso.historyIgnore }, view.camera.sourceId,
                          view.camera.sourceEpoch);
        if (vr->history.ResetThisRender())
            LH_LOG(Renderer, trace, "ViewHistory: view {} reset (reasons 0x{:X}, generation {})",
                   vr->id, vr->history.Reasons(), vr->history.Generation());
    }

    void RenderPipeline::EndViewHistory()
    {
        if (!m_CurrentViewResources) return;
        const u32 broken = m_CurrentViewResources->history.End() & ~m_HistoryContractLogged;
        if (!broken) return;
        m_HistoryContractLogged |= broken;
        LH_LOG(Renderer, error, "ViewHistory: channel mask 0x{:X} wrote history without asking Valid()", broken);
    }

    // Harness-only scene-global tenant (harness.sceneProbe): once per render frame the first view stamps the frame
    // number into a ring of words. The harness reads it back to check what a scene-global buffer must do: keep its
    // contents across views, cuts and resizes, take exactly one update per frame, and read zero after a scene change.
    void RenderPipeline::AddSceneProbePass(RG::RenderGraph& rg)
    {
        if (m_ProbeBuffer == k_InvalidSceneBuffer || !HarnessRenderSettings::Get().sceneProbe) return;
        const RG::BufferHandle h = m_SceneResources.Import(rg, m_ProbeBuffer);
        if (!m_SceneResources.ClaimFrameUpdate(m_ProbeBuffer)) return;

        const auto& b     = m_SceneResources.Get(m_ProbeBuffer);
        const u64   frame = Renderer::GetFrameData()->GetRenderFrameIndex();
        const u32   value = static_cast<u32>(frame + 1);
        const VkBuffer vb = b.region.buffer;
        const u64 offset  = b.region.offset + (frame % k_SceneProbeWords) * sizeof(u32);
        struct ProbeData { RG::BufferHandle buf; };
        rg.AddComputePass<ProbeData>("SceneProbe", RG::QueueFamily::AsyncCompute,
            [&](ProbeData& data, RG::RenderPassBuilder& builder) { data.buf = builder.WriteBufferTransfer(h); },
            [vb, offset, value](ProbeData&, RG::RenderPassContext& ctx) { vkCmdUpdateBuffer(ctx.commandBuffer, vb, offset, sizeof(u32), &value); });
    }
}
