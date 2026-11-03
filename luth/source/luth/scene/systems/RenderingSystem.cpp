#include "luthpch.h"
#include "luth/scene/systems/RenderingSystem.h"
#include "luth/scene/systems/LightingSystem.h"
#include "luth/scene/systems/SystemRegistry.h"
#include "luth/core/RenderSnapshot.h"
#include "luth/renderer/RenderPipeline.h"
#include "luth/renderer/Renderer.h"
#include "luth/renderer/backend/vulkan/VulkanBackend.h"
#include "luth/resources/FileSystem.h"
#include "luth/scene/Scene.h"
#include "luth/scene/components/Transform.h"
#include "luth/core/diagnostics/Profiler.h"

namespace Luth
{
    // ---- Construction / Destruction ----

    RenderingSystem::RenderingSystem(u32 viewportWidth, u32 viewportHeight)
    {
        m_FrameAllocator = std::make_unique<Memory::LinearAllocator>(1 * Memory::MB);
        m_Pipeline       = std::make_unique<RenderPipeline>(*this);
        m_Pipeline->Initialize(viewportWidth, viewportHeight);
    }

    RenderingSystem::~RenderingSystem()
    {
        m_Pipeline->Shutdown();
    }

    void RenderingSystem::ReloadSkybox(const fs::path& hdrPath, f32 sunThreshold)
    {
        m_Pipeline->ReloadSkybox(hdrPath, sunThreshold);
    }

    std::shared_ptr<Texture> RenderingSystem::GetNamedTexture(const std::string& name) const
    {
        return m_Pipeline->GetNamedTexture(name);
    }

    void RenderingSystem::ReplayPassUpToDraw(u32 passIdx, u32 localDrawIdx)
    {
        m_Pipeline->ReplayPassUpToDraw(passIdx, localDrawIdx);
    }

    void RenderingSystem::BlitArchivedDepthToPreview(u32 archiveIdx, int layer, float nearZ, float farZ)
    {
        m_Pipeline->BlitArchivedDepthToPreview(archiveIdx, layer, nearZ, farZ);
    }

    const RG::RenderGraphSnapshot& RenderingSystem::GetGraphSnapshot() const
    {
        return m_Pipeline->GetGraphSnapshot();
    }

    void RenderingSystem::ExitCapture()
    {
        // Free GPU-owned archives BEFORE clearing the metadata vectors.
        m_FrameDebugger.DestroyArchives();
        m_FrameDebugger.state = DebuggerState::Inactive;
        m_FrameDebugger.capturedFrame.Clear();
        // Drop the per-draw replay cache key so the next capture starts clean; the preview texture
        // itself is reused across captures.
        m_Pipeline->ResetPreviewCacheKeys();
    }

    VkImageView RenderingSystem::GetPerDrawPreviewView()   const { return m_Pipeline->GetPerDrawPreviewView(); }
    u64         RenderingSystem::GetPerDrawPreviewKey()    const { return m_Pipeline->GetPerDrawPreviewKey(); }
    u32         RenderingSystem::GetPerDrawPreviewWidth()  const { return m_Pipeline->GetPerDrawPreviewWidth(); }
    u32         RenderingSystem::GetPerDrawPreviewHeight() const { return m_Pipeline->GetPerDrawPreviewHeight(); }
    VkImageView RenderingSystem::GetDepthPreviewView()     const { return m_Pipeline->GetDepthPreviewView(); }
    u32         RenderingSystem::GetDepthPreviewWidth()    const { return m_Pipeline->GetDepthPreviewWidth(); }
    u32         RenderingSystem::GetDepthPreviewHeight()   const { return m_Pipeline->GetDepthPreviewHeight(); }

    void RenderingSystem::BlitArchivedSlimToPreview(u32 archiveIdx, u32 mode, float scale)
    {
        m_Pipeline->BlitArchivedSlimToPreview(archiveIdx, mode, scale);
    }
    VkImageView RenderingSystem::GetSlimPreviewView()      const { return m_Pipeline->GetSlimPreviewView(); }
    u32         RenderingSystem::GetSlimPreviewWidth()     const { return m_Pipeline->GetSlimPreviewWidth(); }
    u32         RenderingSystem::GetSlimPreviewHeight()    const { return m_Pipeline->GetSlimPreviewHeight(); }

    // ---- Project lifecycle ----

    void RenderingSystem::OnProjectLoaded()
    {
        if (!FileSystem::HasProject()) return;
        m_Pipeline->GetShaderWatcher().AddProjectDir(FileSystem::AssetsPath("shaders"));
    }

    void RenderingSystem::OnProjectUnloaded()
    {
        m_Pipeline->GetShaderWatcher().RemoveProjectDir();
    }

    // ---- Per-frame dispatcher ----

    void RenderingSystem::Update(Scene* scene)
    {
        LH_PROFILE_FUNCTION();
        (void)scene; // Render path reads the snapshot, not the registry.

        m_FrameAllocator->Reset();

        // Drain pending shader reloads once per frame (FileWatcher detections from its bg thread).
        // Formerly lived inside RenderPipeline::Execute and ran twice per frame when both Scene + Game
        // viewports were open.
        m_Pipeline->GetShaderWatcher().Poll();

        // ---- Frame Debugger: Frozen state ----
        // Strict snapshot model with auto-recapture on camera move.
        //
        // While Frozen, the live render graph is NOT rebuilt or re-executed. The LDR output target
        // retains the LAST CAPTURED image (no other code writes it in this state), so the editor's
        // ScenePanel (which samples it through ImGui) keeps showing the GPU-true captured frame.
        //
        // Each Frozen tick recomputes the camera viewProj cheaply (no GPU upload) and bit-compares
        // against captureViewProj. A mismatch means the camera moved: flip the state machine back to
        // CaptureRequested and fall through to the normal capture flow below; FrameDebugger::BeginCapture
        // tears down the prior archives.
        if (m_FrameDebugger.state == DebuggerState::Frozen)
        {
            if (Renderer::GetBackend()->GetAPI() != RenderBackend::API::Vulkan) return;

            // Auto-recapture-on-camera-move is only meaningful for Scene captures: the comparison camera
            // (m_CameraParams = editor) matches the source. For Game captures the captureViewProj came
            // from the game camera, so this comparison would always report "moved" and loop the state
            // machine every frame. Game captures stay Frozen until the user explicitly disables.
            bool cameraMoved = false;
            if (m_FrameDebugger.capturedSource == CaptureSource::Scene)
            {
                // Mirror the Vulkan Y-flip from UpdateGlobalUniforms so the comparison matches the GPU's
                // view at capture time.
                Mat4 currentProj = m_CameraParams.projection;
                currentProj[1][1] *= -1.0f;
                Mat4 currentViewProj = currentProj * m_CameraParams.view;

                // Camera motion only: sky and exposure live on the scene.
                cameraMoved = std::memcmp(&currentViewProj, &m_FrameDebugger.capturedFrame.captureViewProj,
                                          sizeof(Mat4)) != 0;

                // Throttle to ~10 Hz at 60 fps. Per-recapture GPU work (~10 vkCmdCopyImage + barriers)
                // saturates mid-tier GPUs at frame rate; 6x less keeps the editor smooth without visibly
                // stale overlays.
                static constexpr u64 k_AutoRecaptureMinIntervalFrames = 6;
                if (cameraMoved)
                {
                    const u64 currentFrame = Renderer::GetFrameData()->GetFrameIndex();
                    if (currentFrame - m_FrameDebugger.lastRecaptureFrameIndex
                        < k_AutoRecaptureMinIntervalFrames)
                        cameraMoved = false;
                }
            }

            if (!cameraMoved)
            {
                // Static or throttled: minimal graph, just blit ImGui to the swapchain. Drop queued
                // views; letting the queue grow unbounded spikes the frame when the debugger exits.
                m_QueuedViews.clear();
                m_Pipeline->ExecuteMinimal();
                return;
            }

            // Camera moved: re-trigger capture and fall through.
            m_FrameDebugger.state = DebuggerState::CaptureRequested;
            m_FrameDebugger.lastRecaptureFrameIndex = Renderer::GetFrameData()->GetFrameIndex();
        }

        if (Renderer::GetBackend()->GetAPI() != RenderBackend::API::Vulkan)
            return;

        // Snapshot is captured at end of game stage; render stage only reads.
        const RenderSnapshot& snapshot = Renderer::GetFrameData()->RenderFrame().Snapshot;
        m_ActiveSnapshot = &snapshot;

        // Before anything records: one full-feature view per frame, and each view's internal extent.
        const bool queuedFull = !m_QueuedViews.empty() && (m_ViewsPlaying || !m_SceneViewVisible);
        for (size_t i = 0; i < m_QueuedViews.size(); ++i)
            if (m_QueuedViews[i].targets)
                m_Pipeline->PrepareExtents(*m_QueuedViews[i].targets, (queuedFull && i == 0) ? ViewTier::Full : ViewTier::Reduced);
        m_Pipeline->PrepareExtents(m_SceneTargets, queuedFull ? ViewTier::Reduced : ViewTier::Full);
        m_ViewsPlaying = m_SceneViewVisible = false;

        // Frame scope before any view records: scene change, scene-global allocations.
        m_Pipeline->BeginFrame(snapshot);

        // Build GPU object buffer (after materials are registered)
        // Every view of this frame (scene + queued) votes for LOD: an instance takes the finest any view needs, so
        // one LOD serves raster in all views and the scene-global TLAS.
        std::array<GPUScene::LodCamera, MAX_VIEWS_PER_FRAME> lodCams{};
        u32 lodCamCount = 0;
        auto addLodCamera = [&](const CameraParams& cp, FrameTargets* t) {
            if (!t || !t->IsAllocated() || lodCamCount >= lodCams.size()) return;
            const f32 halfH = 0.5f * static_cast<f32>(t->GetOutputHeight());   // output pixels: upscaling must not coarsen LODs
            const f32 p11 = std::abs(cp.projection[1][1]);
            GPUScene::LodCamera& c = lodCams[lodCamCount++];
            c.position = cp.position;
            if (cp.projection[3][3] == 1.0f) c.orthoPixelsPerUnit = p11 * halfH;   // orthographic: no w divide
            else                             c.pixelsPerRadian    = p11 * halfH;
        };
        addLodCamera(m_CameraParams, &m_SceneTargets);
        for (const RenderView& v : m_QueuedViews) addLodCamera(v.camera, v.targets);
        m_Pipeline->BuildGPUObjectBuffer(snapshot, std::span(lodCams.data(), lodCamCount));

        // Partition snapshot mesh rows into opaque/cutout/transparent buckets. Must follow
        // BuildGPUObjectBuffer so gpuObjectIndex/entityIndex reference the freshly populated indirect buffer.
        m_DrawListBuilder.Build(snapshot, m_Pipeline->GetEntityToSSBOIndex(), m_Pipeline->GetGeometry().GetGPUScene(), m_DrawList);
        // Cull items + draw buckets from the (upload-gated) draw list: the GPU-driven passes draw only these.
        m_Pipeline->GetGeometry().BuildCullBatches(m_DrawList);

        // Light gathering is view-independent; the LightSSBO upload + Set 3 writes happen per view in BuildGraph
        // (cluster grid + light index differ per view).
        if (auto* lighting = SystemRegistry::GetSystem<LightingSystem>())
            lighting->UpdateFor(snapshot, m_EmissiveLightSettings, m_RestirSettings.enabled);

        // Primary view: always rendered, emits the per-frame ImGui pass.
        RenderView sceneView;
        sceneView.targets              = &m_SceneTargets;
        sceneView.camera               = m_CameraParams;
        sceneView.camera.historyReset  = m_PendingCut;
        m_PendingCut                   = false;
        sceneView.viewIndex            = 0;
        sceneView.drawGrid             = m_GridVisible;
        sceneView.drawSelectionOutline = true;
        sceneView.drawDebugShapes      = true;
        sceneView.emitImGuiPass        = true;
        // Capture-source gate: only the scene view installs the archive sink when the user has chosen
        // Scene as the source. Game capture lives on GamePanel's queued view.
        sceneView.captureRequested     = (m_FrameDebugger.state == DebuggerState::CaptureRequested
                                          && m_FrameDebugger.requestedSource == CaptureSource::Scene);

        // Per-view 3-submit topology: each view gets its own gA / compute / gB primary cmd buffers, submitted with
        // timeline-semaphore waits at boundaries. Queued views record first (their LDRs are sampled by the scene
        // view's ImGui pass), then the scene view closes with the ImGui pass + present barrier. Cross-view ordering
        // for shared resources (m_ShadowMap, IBL maps) is enforced by view K+1's gA submit waiting on view K's gB
        // signal at EARLY_FRAGMENT_TESTS_BIT.
        const u64 frameIndex  = Renderer::GetFrameData()->GetFrameIndex();
        const u32 totalViews  = (u32)m_QueuedViews.size() + 1;  // queued + scene view
        LH_CORE_ASSERT(totalViews <= MAX_VIEWS_PER_FRAME, "view count exceeds MAX_VIEWS_PER_FRAME");
        u32 viewSlot = 0;

        for (const RenderView& v : m_QueuedViews)
        {
            QueueRecorders r = Renderer::BeginPrimaryCmd(frameIndex, viewSlot);
            const bool hasCompute = RecordView(v, r);
            Renderer::EndPrimaryCmdAndSubmit(r, frameIndex, viewSlot, hasCompute, /*isLastView=*/false);
            ++viewSlot;
        }
        m_QueuedViews.clear();

        QueueRecorders r = Renderer::BeginPrimaryCmd(frameIndex, viewSlot);
        const bool hasCompute = RecordView(sceneView, r);
        Renderer::EndPrimaryCmdAndSubmit(r, frameIndex, viewSlot, hasCompute, /*isLastView=*/true);
    }

    // ---- Per-view record ----

    bool RenderingSystem::RecordView(const RenderView& view, QueueRecorders recorders)
    {
        LH_PROFILE_FUNCTION();

        if (!view.targets || Renderer::GetBackend()->GetAPI() != RenderBackend::API::Vulkan)
            return false;

        auto* lighting = SystemRegistry::GetSystem<LightingSystem>();

        // Must precede the per-view UBO writes below; they read m_CurrentViewResources, which PrepareForTargets sets.
        m_Pipeline->PrepareForTargets(*view.targets);
        // The view's history reset for this render; every consumer below (UBO prev matrices, passes) reads it.
        m_Pipeline->BeginViewHistory(view, Renderer::GetFrameData()->RenderFrame().Snapshot);

        // The TLAS handle and geometry table must exist before Set 0 binding 6 and the RT push constants
        // capture them, or the view traces last frame's TLAS.
        m_Pipeline->PrepareFrameTlas(view, lighting->GetShadowParams());

        // Light UBO (Set 3) is hoisted to Update: view-independent, and a single global Set 3 would
        // race across views otherwise.
        m_Pipeline->UpdateGlobalUniforms(view.camera, lighting->GetShadowParams());
        m_Pipeline->UpdatePostProcessUBO();
        m_Pipeline->UpdateGTAOUBO();

        const bool hasCompute = m_Pipeline->Execute(view, recorders);
        m_Pipeline->EndViewHistory();
        return hasCompute;
    }

    // ---- Resize ----

    void RenderingSystem::Resize(u32 width, u32 height)
    {
        LH_PROFILE_FUNCTION();

        // Guard against unsigned underflow from negative float->u32 casts at startup
        if (m_SceneTargets.IsAllocated() && width > 0 && height > 0 && width <= 16384 && height <= 16384)
        {
            // Drain GPU + drop ViewResources before swapping textures; see GamePanel::SetOnResize for
            // the same hazard description.
            Renderer::WaitForGPU();
            m_Pipeline->ReleaseViewResources(m_SceneTargets);

            m_SceneTargets.Resize(width, height);
            m_Pipeline->OnResize(width, height);
        }
    }
}
