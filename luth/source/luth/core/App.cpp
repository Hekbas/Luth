#include "luthpch.h"
#include "luth/core/App.h"
#include "luth/renderer/settings/HarnessRenderSettings.h"

#include "luth/platform/Window.h"
#include "luth/platform/Input.h"
#include "luth/events/Event.h"
#include "luth/events/AppEvent.h"
#include "luth/core/ProjectFile.h"
#include "luth/core/RenderSnapshot.h"
#include "luth/core/Version.h"
#include "luth/core/EditorHooks.h"
#include "luth/core/DebugDraw.h"
#include "luth/core/diagnostics/CrashHandler.h"
#include "luth/resources/FileSystem.h"
#include "luth/renderer/settings/RenderSettingsIO.h"
#include "luth/resources/Image.h"
#include "luth/scene/systems/SystemRegistry.h"
#include "luth/resources/AssetManager.h"
#include "luth/resources/AssetDatabase.h"
#include "luth/scene/Scene.h"
#include "luth/scene/AssetLinks.h"
#include "luth/scene/ModelReload.h"
#include "luth/renderer/resources/Model.h"
#include "luth/scene/systems/TransformSystem.h"
#include "luth/scene/systems/PlayerControllerSystem.h"
#include "luth/scene/systems/PhysicsSystem.h"
#include "luth/scene/systems/SimulationOrder.h"
#include "luth/scene/systems/CameraSystem.h"
#include "luth/scene/systems/RenderingSystem.h"
#include "luth/scene/systems/DebugGizmos.h"
#include "luth/scene/systems/PickingSystem.h"
#include "luth/jobs/JobSystem.h"
#include "luth/jobs/MainThreadPump.h"
#include "luth/core/diagnostics/Profiler.h"
#include "luth/renderer/Renderer.h"
#include "luth/renderer/RenderPipeline.h"
#include "luth/renderer/shader/ShaderLibrary.h"
#include "luth/renderer/backend/vulkan/PipelineCache.h"
#include "luth/renderer/backend/vulkan/VulkanSwapchain.h"
#include "luth/renderer/backend/vulkan/VulkanContext.h"
#include "luth/renderer/subsystems/GeometrySubsystem.h"

#include "luth/jobs/IOThread.h"

#include <thread>
#include "luth/memory/MemoryTracker.h"
#include "luth/memory/TaggedPageAllocator.h"
#include "luth/memory/GPUTaggedPageAllocator.h"
#include "luth/renderer/backend/vulkan/VulkanAllocator.h"
#include "luth/scene/systems/AnimationSystem.h"
#include "luth/scene/SceneSerializer.h"
#include "luth/scene/reflection/PropertyAccess.h"
#include "luth/scene/Components.h"
#include "luth/core/diagnostics/JsonLogSink.h"
#include "luth/renderer/material/Material.h"
#include "luth/tools/ScreenshotHarness.h"
#include "luth/tools/FrameBenchmark.h"
#include "luth/core/time/Timer.h"

#include <Jolt/Jolt.h>
#include <Jolt/Core/Factory.h>
#include <Jolt/RegisterTypes.h>

#include <cstring>
#include <cstdlib>
#include <cstdio>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace Luth
{
    namespace
    {
#if defined(TRACY_ENABLE)
        // Tracy stores the plot-name POINTER, not a copy; names must be process-stable string literals,
        // never runtime-built strings. Indexed by Memory::Category.
        const char* const kMemPlotNames[] = {
            "Mem General", "Mem Rendering", "Mem Scene", "Mem Jobs", "Mem Resources",
            "Mem Editor", "Mem FrameLinear", "Mem FrameTagged", "Mem GPU",
        };
        static_assert(sizeof(kMemPlotNames) / sizeof(kMemPlotNames[0]) == (size_t)Memory::Category::Count,
                      "kMemPlotNames out of sync with Memory::Category");

        void ConfigureProfilingPlots()
        {
            for (const char* n : kMemPlotNames)
                LH_PROFILE_PLOT_CONFIG(n, LH_PLOT_FORMAT_MEMORY, true, true, 0);
            LH_PROFILE_PLOT_CONFIG("Mem Total",          LH_PLOT_FORMAT_MEMORY, true, true, 0);
            LH_PROFILE_PLOT_CONFIG("GPU Mem Used",        LH_PLOT_FORMAT_MEMORY, true, true, 0);
            LH_PROFILE_PLOT_CONFIG("GPU Heap In-Flight",  LH_PLOT_FORMAT_MEMORY, true, true, 0);
        }
#endif

        // Once-per-frame Tracy plots of stats the engine already collects. Engine-side so runtime
        // (non-editor) builds plot too; compiles away without TRACY_ENABLE.
        void EmitFrameProfilingPlots()
        {
        #if defined(TRACY_ENABLE)
            static bool configured = false;
            if (!configured) { ConfigureProfilingPlots(); configured = true; }

            const JobSystem::Stats js = JobSystem::GetStats();
            LH_PROFILE_PLOT("Jobs/Frame",        (i64)js.JobsExecuted);
            LH_PROFILE_PLOT("Steal Attempts",    (i64)js.StealAttempts);
            LH_PROFILE_PLOT("Steal Successes",   (i64)js.StealSuccesses);
            LH_PROFILE_PLOT("Fiber Yields",      (i64)js.FiberYields);
            LH_PROFILE_PLOT("Fibers In Use",     (i64)js.TotalFibers - (i64)js.FreeFibers);
            LH_PROFILE_PLOT("Peak Fibers",       (i64)js.PeakFibers);
            LH_PROFILE_PLOT("High Queue Depth",  (i64)js.HighQueueSize);
            LH_PROFILE_PLOT("Background Queue Depth", (i64)js.BackgroundQueueSize);
            LH_PROFILE_PLOT("Background Running", (i64)js.BackgroundRunning);
            LH_PROFILE_PLOT("Game Stage (ms)",   (double)js.GameStageMs);
            LH_PROFILE_PLOT("Render Stage (ms)", (double)js.RenderStageMs);

            // Bottleneck-triage plots: present stall, PSO-compile hitches, and the two silent draw/asset-drop counters.
            LH_PROFILE_PLOT("Present Acquire (ms)", VulkanSwapchain::GetLastAcquireMs());
            LH_PROFILE_PLOT("Present (ms)",         VulkanSwapchain::GetLastPresentMs());

            const PipelineCache::CompileStats pso = PipelineCache::ConsumeFrameStats();
            LH_PROFILE_PLOT("PSO Compiles/Frame", (i64)pso.count);
            LH_PROFILE_PLOT("PSO Compile (ms)",   pso.totalMs);

            LH_PROFILE_PLOT("IO Callback Stalls", (i64)IOThread::GetCallbackStallCount());

            const Memory::MemoryTracker::Snapshot mem = Memory::MemoryTracker::GetSnapshot();
            LH_PROFILE_PLOT("Mem Total", (i64)mem.TotalCurrent);
            for (u32 i = 0; i < (u32)Memory::Category::Count; ++i)
                LH_PROFILE_PLOT(kMemPlotNames[i], (i64)mem.Categories[i].Current);

            // VMA stats walk allocations; throttle so the per-frame cost stays negligible.
            static u32 frame = 0;
            if ((frame++ % 8) == 0)
            {
                LH_PROFILE_PLOT("GPU Mem Used", (i64)VulkanAllocator::GetStats().UsedBytes);
                LH_PROFILE_PLOT("GPU Heap In-Flight", (i64)Memory::GPUTaggedPageAllocator::Get().GetStats().BytesInFlight);
            }
        #endif
        }
    }

    // ---- Engine Root Discovery ----

    // The first ancestor (up to 6 levels) holding luth/assets, or empty.
    static fs::path FindEngineRootAbove(fs::path dir)
    {
        for (int i = 0; i < 6; ++i)
        {
            fs::path candidate = dir / "luth";
            std::error_code ec;
            if (fs::is_directory(candidate / "assets", ec))
                return candidate;
            if (!dir.has_parent_path() || dir == dir.parent_path())
                break;
            dir = dir.parent_path();
        }
        return {};
    }

    // CWD first (a checkout run from its root), then the executable's folder, so a harness started from any
    // directory still finds the engine it was built from. Empty when neither holds an engine.
    static fs::path DiscoverEngineRoot()
    {
        if (fs::path r = FindEngineRootAbove(fs::current_path()); !r.empty())
            return r;
#ifdef _WIN32
        wchar_t exe[MAX_PATH];
        const DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
        if (n > 0 && n < MAX_PATH)
            return FindEngineRootAbove(fs::path(exe).parent_path());
#endif
        return {};
    }

    // Read only by the fatal handler's flush; set once in the ctor of a headless or harness run.
    static App* s_FatalApp = nullptr;

    // ---- Engine Boot: no project needed ----

    App::App(int argc, char** argv)
    {
        // Parsed first so the JSON log sink can attach before any subsystem logs; the WindowSpec it
        // returns is consumed further down, once the renderer is ready for a window.
        WindowSpec ws = ParseCommandLineArgs(argc, argv);
        if (m_Harness.CountsErrors())
        {
            m_JsonLog = std::make_unique<JsonLogSink>();
            Log::AddSink(m_JsonLog.get());
        }

        // Headless (no editor hook registered) or harness runs are unattended: a modal assert or abort
        // box would hang the caller, so every fatal path logs, flushes the JSON log and exits nonzero.
        if (m_Harness.IsActive() || !EditorHooks::Get())
        {
            s_FatalApp = this;
            CrashHandler::InstallHeadless([] {
                if (s_FatalApp && s_FatalApp->m_JsonLog) s_FatalApp->m_JsonLog->Flush(s_FatalApp->m_Harness.logPath);
            });
        }

        if (const char* error = m_Harness.RequestError())
        {
            LH_CORE_ERROR("Harness request refused: {}", error);
            std::fprintf(stderr, "Luth: %s\n", error);
            if (m_JsonLog) m_JsonLog->Flush(m_Harness.logPath);
            std::exit(1);
        }

        // Engine root before any subsystem starts: without engine assets nothing can boot, so fail with exit 1 (the
        // harness's failed-run code) while there is still nothing to tear down.
        const fs::path engineRoot = DiscoverEngineRoot();
        if (engineRoot.empty())
        {
            LH_CORE_ERROR("Engine root not found: no luth/assets above '{}' or the executable",
                          fs::current_path().string());
            std::fprintf(stderr, "Luth: engine root not found (run from a checkout or beside its bin folder)\n");
            if (m_JsonLog) m_JsonLog->Flush(m_Harness.logPath);
            std::exit(1);
        }

        // Core systems
        Memory::MemoryTracker::Init();
        Memory::TaggedPageAllocator::Get().Init();
        JobSystem::Init();

        // Harness self-test of the fatal paths; a "-job" suffix raises it on a worker fiber's stack.
        for (int i = 1; i + 1 < argc; ++i)
        {
            if (std::strcmp(argv[i], "--fatal-test") != 0) continue;
            static std::string kind;
            kind = argv[i + 1];
            if (kind.ends_with("-job"))
            {
                kind.resize(kind.size() - 4);
                JobSystem::Execute([](JobSystem::JobArgs) { CrashHandler::TriggerForTest(kind.c_str()); },
                                   nullptr, nullptr, "FatalTest");
                for (int t = 0; t < 100; ++t) std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            CrashHandler::TriggerForTest(kind.c_str());
        }

        // Jolt global state must come up before SystemRegistry::Init constructs PhysicsSystem (which
        // builds a JPH::PhysicsSystem in its ctor). Factory + RegisterTypes register Jolt's serializable
        // types and collision dispatch tables; required before any body creation.
        JPH::RegisterDefaultAllocator();
        JPH::Factory::sInstance = new JPH::Factory();
        JPH::RegisterTypes();

        IOThread::Init();
        m_FrameData.Init();
        DebugDraw::Init();
        Image::Init();   // sets stb's global flip flag to 0; no other site touches it

        // Engine root + engine assets
        // Before the first scan: even registering an asset can write a sidecar.
        AssetDatabase::SetSourcesReadOnly(m_Harness.IsActive() && !m_Harness.importAssets);
        FileSystem::InitEngine(engineRoot);
        AssetManager::Init();
        AssetDatabase::InitEngine(FileSystem::EngineAssetsPath());
        AssetManager::ImportDirty();
        AssetDatabase::ClearDirtyAssets();

        // Window + Renderer
        SetAppTitle(ws);
        m_Window = Window::Create(ws);
        Input::Init();

        // Must precede Renderer::Init: the swapchain reads the preference when it first creates itself.
        VulkanSwapchain::SetPreferredPresentMode(m_Harness.presentMode);
        VulkanSwapchain::SetSyncPresent(m_Harness.presentSync);

        Renderer::Init(m_Window->GetNativeWindow());
        Renderer::SetFrameData(&m_FrameData);
        ShaderLibrary::Init();

        // Scene & Systems (RenderingSystem loads engine shaders; no project needed)
        m_Scene = std::make_shared<Scene>();
        SystemRegistry::Init();
        SystemRegistry::SetScene(m_Scene.get());
        if (auto rs = SystemRegistry::GetSystem<RenderingSystem>())
            RenderSettingsIO::CaptureDefaults(*rs);

        // A model reload that reordered, dropped or added meshes: the active scene's renderers follow it before
        // the game stage captures them (the render stage skips the frame's rows still naming the old topology).
        m_ReloadListener = AssetManager::AddReloadListener(
            [](UUID id, const std::shared_ptr<Asset>& prev, const std::shared_ptr<Asset>& next) {
                Scene* scene = SystemRegistry::GetScene();
                if (!scene || prev == next || next->GetType() != AssetType::Model) return;
                ModelReload::Apply(*scene, id, static_cast<const Model&>(*prev), static_cast<const Model&>(*next));
            });

        // Editor + Launcher (no-op in runtime-only builds with no hooks registered)
        if (auto* h = EditorHooks::Get())
        {
            h->Init(m_Window.get());
            h->SetActiveScene(m_Scene);
        }

        // Check CLI args for a .luthproj to open immediately
        fs::path projectHint;
        for (int i = 1; i < argc; ++i)
        {
            fs::path arg(argv[i]);
            if (arg.extension() == ".luthproj" || fs::is_directory(arg))
            {
                projectHint = arg;
                break;
            }
        }

        // Try to auto-discover project from CLI arg or CWD
        if (!projectHint.empty())
        {
            ProjectFile project;
            if (project.Discover(projectHint))
            {
                LoadProject(project.FilePath);
            }
            else
            {
                LH_CORE_WARN("CLI project hint not found: {}", projectHint.string());
                if (auto* h = EditorHooks::Get()) h->ShowProjectLauncher();
            }
        }
        else
        {
            // No project specified: show the launcher
            LH_CORE_INFO("No project specified -- showing Project Launcher");
            if (auto* h = EditorHooks::Get()) h->ShowProjectLauncher();
        }

        // Capture mode loads its scene explicitly: there is no editor to restore lastSceneUUID, and the
        // requested scene has to win regardless. Must follow LoadProject so asset UUIDs resolve.
        // Applied before the first frame so no measured frame runs under the compiled default.
        if (auto* rs = SystemRegistry::GetSystem<RenderingSystem>())
        {
            // Precedence, least to most explicit, so the most specific thing the caller typed wins:
            // saved project settings (LoadProject) -> harness determinism defaults -> --half -> --set.

            if (m_Harness.IsActive() && !m_Harness.wind)
                rs->GetWindSettings().enabled = false;

            if (m_Harness.halfDi   >= 0) rs->GetRestirSettings().halfResolution      = (m_Harness.halfDi   != 0);
            if (m_Harness.halfGi   >= 0) rs->GetRestirGiSettings().halfResolution    = (m_Harness.halfGi   != 0);
            if (m_Harness.halfRefl >= 0) rs->GetReflectionsSettings().halfResolution = (m_Harness.halfRefl != 0);

            if (m_Harness.shadeMode >= 0)
                rs->SetShadeMode(static_cast<ShadeMode>(m_Harness.shadeMode));

            if (m_Harness.reference)
            {
                rs->SetRenderMode(RenderMode::PathTrace);
                rs->GetPathTraceSettings().fireflyClamp = 0.0f;
                rs->GetPathTraceSettings().maxBounces   = HarnessSpec::k_ReferenceMaxBounces;
            }

            for (const auto& assignment : m_Harness.overrides)
            {
                if (HarnessSpec::IsSceneOverride(assignment)) continue;   // applied once the scene loads
                if (!RenderSettingsIO::ApplyOverride(*rs, assignment)) {
                    // Fatal on purpose: a mistyped sweep key would otherwise render the default and be
                    // written up as a measurement of the value the caller thought they set.
                    LH_CORE_ERROR("Aborting: bad --set '{}'", assignment);
                    m_ExitCode = 1;
                    m_Running = false;
                }
            }
        }

        // Pin the clock before the first frame so no captured or measured frame samples the wall clock.
        if (m_Harness.IsActive())
        {
            if (m_Harness.timeStep >= 0.0f) Time::SetFixedDelta(m_Harness.timeStep);
            else                            Time::ClearFixedDelta();
        }

        if (m_Harness.IsActive())
        {
            if (LoadScene(m_Harness.scenePath))
            {
                m_ScreenshotHarness = std::make_unique<ScreenshotHarness>(m_Harness);
                if (m_Harness.WantsBenchmark())
                    m_FrameBenchmark = std::make_unique<FrameBenchmark>(m_Harness);
                else if (m_Harness.WantsTiming() && m_Harness.WantsCapture())
                {
                    // Samples the back half of the capture warmup: converged enough to be steady, and the
                    // capture still ends the run on its own schedule.
                    HarnessSpec t  = m_Harness;
                    t.benchPath    = t.timingPath;
                    t.warmupFrames = std::max(1u, t.warmupFrames / 2);
                    t.benchFrames  = UINT32_MAX;
                    m_FrameBenchmark = std::make_unique<FrameBenchmark>(t);
                    m_TimingOnly = true;
                }
            }
            else
            {
                m_ExitCode = 1;
                m_Running  = false;
            }
        }

        EventBus::Subscribe<WindowResizeEvent>(BusType::MainThread, [this](Event& e) {
            OnWindowResize(static_cast<WindowResizeEvent&>(e));
        });

        EventBus::Subscribe<WindowCloseEvent>(BusType::MainThread, [this](Event& e) {
            OnWindowClose(static_cast<WindowCloseEvent&>(e));
        });

        EventBus::Subscribe<FileDropEvent>(BusType::MainThread, [this](Event& e) {
            OnFileDrop(static_cast<FileDropEvent&>(e));
        });
    }

    App::~App() {}

    // ---- Pipelined Engine Loop: Game(N) | Render(N-1) | GPU(N-2) ----
    // invariant: see arch/frame-pipeline.md for the full pipeline diagram and ring-slot ownership.
    // Main thread is V2-isolated: it pumps OS events, drives editor ImGui, dispatches the two
    // stage fibers, and busy-spins on their counters; never steals worker jobs.
    //
    // Frames 0/1 run synchronously (game then render against Current()) to seed the pipeline. From frame 2
    // onward, Render of Previous() is dispatched before the GameReady wait, so Game(N) and Render(N-1)
    // overlap on separate worker fibers. The frame boundary is the RenderSnapshot captured at end of game
    // stage; render reads it from a different FrameContext slot, so the two stages never race on the same data.

    // Resolve the sky the active scene wants and re-bake when it changes: the harness --env override, else the
    // scene's SceneEnvironment.sky.hdri, else the default (the editor's preference or the engine HDRI). The sun
    // threshold is part of the key because extraction edits the bake itself.
    void App::SyncSkyEnvironment()
    {
        auto* rs = SystemRegistry::GetSystem<RenderingSystem>();
        if (!rs || !m_Scene) return;
        const SceneEnvironment& env = m_Scene->GetEnvironment();

        fs::path path = m_Harness.envPath;
        if (path.empty() && env.sky.hdri.IsValid() && AssetDatabase::Exists(env.sky.hdri))
            path = AssetDatabase::GetMetadata(env.sky.hdri).Path;
        if (path.empty()) path = rs->GetDefaultSkyPath();
        if (path.empty()) path = FileSystem::ResolveAsset("textures/environment.hdr");

        const std::string key = path.string() + "|" + std::to_string(env.sky.sunThreshold);
        if (key == m_SkyKey) { m_SkyPendingFrames = 0; return; }
        // A bake stalls the main thread (device idle + CPU extraction), so a value still being dragged waits until
        // it has held for a few frames. The first bake of a project is immediate.
        if (key != m_SkyPendingKey) { m_SkyPendingKey = key; m_SkyPendingFrames = 0; }
        if (!m_SkyKey.empty() && ++m_SkyPendingFrames < 15) return;
        m_SkyKey = key;
        rs->ReloadSkybox(path, env.sky.sunThreshold);
    }

    void App::Run()
    {
        OnInit();

        while (m_Running)
        {
            LH_PROFILE_FRAME("MainThread");

            u64 frameIndex = m_FrameData.GetFrameIndex();

            // ---- OS Message Pump ----
            Time::Update();
            m_Window->OnUpdate();
            EventBus::ProcessEvents(BusType::MainThread);
            MainThreadPump::Drain();

            if (auto* h = EditorHooks::Get(); h && h->ConsumeQuitRequest())
                m_Running = false;

            // Check if user selected a project from launcher
            if (auto* h = EditorHooks::Get(); h && h->HasPendingProject())
            {
                LoadProject(h->ConsumePendingProject());
            }

            if (m_Window->IsMinimized())
            {
                std::this_thread::yield();
                continue;
            }

            // ---- GPU Reclaim (N-2) ----
            FrameContext& currentFrame = m_FrameData.Current();
            if (frameIndex >= MAX_FRAMES_IN_FLIGHT)
            {
                FrameContext& gpuFrame = m_FrameData.GPU();
                (void)gpuFrame;
            }

            // ---- Begin Vulkan Frame ----
            // Skip on swapchain rebuild (resize / DPI change); same frameIndex retries (Advance is at end of loop).
            if (!Renderer::BeginFrame(frameIndex))
            {
                std::this_thread::yield();
                continue;
            }

            currentFrame.Reset();
            currentFrame.Params.DeltaTime = Time::DeltaTime();
            currentFrame.Params.TotalTime = Time::GetTime();
            currentFrame.Params.FrameNumber = frameIndex;

            // ---- Editor + Asset Update (must precede stage dispatch) ----
            if (auto* h = EditorHooks::Get()) h->BeginFrame();
            OnUpdate();

            if (m_ProjectLoaded)
            {
                AssetManager::Update();
                AssetDatabase::ProcessPendingChanges();
                AssetManager::ImportDirty();
                AssetDatabase::ClearDirtyAssets();
            }

            if (auto* h = EditorHooks::Get())
            {
                h->Render();
                h->EndFrame();
            }

            // After the editor (which may have edited the sky) and before any stage dispatches: the previous
            // render stage has been waited on, so the bake can replace the IBL images safely.
            if (m_ProjectLoaded) SyncSkyEnvironment();

            // Snapshot editor state once per frame; reused for camera setup and play-mode system gating below.
            // Headless runtime (no editor hook) leaves defaults: hasCamera=false, playState=Editing,
            // previewAnimationInEditor=true -> game systems always tick.
            EditorViewportState viewState;
            bool haveEditor  = false;
            PlayState playState = PlayState::Editing;
            bool stepThisFrame = false;
            if (auto* h = EditorHooks::Get())
            {
                h->GetViewportState(viewState);
                playState     = h->GetPlayState();
                stepThisFrame = h->ConsumeStepRequest();
                haveEditor    = true;
            }

            // Feed camera/editor state into RenderingSystem before its Update
            if (auto rs = SystemRegistry::GetSystem<RenderingSystem>())
            {
                CameraParams cp;
                if (haveEditor)
                {
                    if (viewState.hasCamera)
                    {
                        cp.view       = viewState.view;
                        cp.projection = viewState.projection;
                        cp.position   = viewState.position;
                        cp.nearZ      = viewState.nearZ;
                        cp.farZ       = viewState.farZ;
                        cp.historyReset = viewState.historyReset;
                    }
                    cp.selectedEntities = std::move(viewState.selectedEntities);

                    cp.outlineColor          = viewState.outlineColor;
                    cp.outlineWidth          = viewState.outlineWidth;
                    cp.outlineOccludedAlpha  = viewState.outlineOccludedAlpha;

                    cp.gridAxisXColor    = viewState.gridAxisXColor;
                    cp.gridAxisZColor    = viewState.gridAxisZColor;
                    cp.gridColor         = viewState.gridColor;
                    cp.gridMajorScale    = viewState.gridMajorScale;
                    cp.gridFadeStart     = viewState.gridFadeStart;
                    cp.gridFadeEnd       = viewState.gridFadeEnd;
                    cp.gridLineThickness = viewState.gridLineThickness;

                    cp.lightsSelected  = viewState.lightsSelected;   cp.lightsAll  = viewState.lightsAll;
                    cp.camerasSelected = viewState.camerasSelected;  cp.camerasAll = viewState.camerasAll;
                    cp.boundsSelected  = viewState.boundsSelected;   cp.boundsAll  = viewState.boundsAll;
                    cp.bonesSelected   = viewState.bonesSelected;    cp.bonesAll   = viewState.bonesAll;
                    cp.fogSelected     = viewState.fogSelected;      cp.fogAll     = viewState.fogAll;
                    cp.windSelected    = viewState.windSelected;     cp.windAll    = viewState.windAll;
                    cp.gizmoAlphaUnselected   = viewState.gizmoAlphaUnselected;
                    cp.gizmoCameraColor       = viewState.gizmoCameraColor;
                    cp.gizmoAABBColor         = viewState.gizmoAABBColor;
                    cp.gizmoAABBSelectedColor = viewState.gizmoAABBSelectedColor;
                    cp.gizmoBoneLineColor     = viewState.gizmoBoneLineColor;
                    cp.gizmoBoneJointColor    = viewState.gizmoBoneJointColor;
                    cp.gizmoFogColor          = viewState.gizmoFogColor;
                    cp.gizmoWindColor         = viewState.gizmoWindColor;
                }

                // Environment weights come from RenderingSystem for BOTH paths, editor and headless. They
                // used to arrive only via EditorViewportState, so a capture (which registers no hooks)
                // silently rendered iblIntensity 1.0 while the editor ran the user's saved value -- any
                // capture-vs-viewport comparison was invalid. see ViewRenderSettings.h
                const auto& vrs = rs->GetViewRenderSettings();
                cp.enableVolumetricFog = vrs.enableVolumetricFog;

                // Primary view source: the editor's viewport (above), else capture mode, else the scene's active
                // camera (a runtime with no editor). Capture mode owns the camera; until the scene resolves, cp stays
                // default and the frame renders an empty view, which is fine because those frames are not captured.
                if (m_ScreenshotHarness)
                    m_ScreenshotHarness->ResolveCamera(cp);
                else if (!haveEditor && m_Scene && m_Window && m_Window->GetHeight() > 0)
                    CameraSystem::ResolveView(*m_Scene, cp,
                                              (f32)m_Window->GetWidth() / (f32)m_Window->GetHeight());

                rs->SetCameraParams(cp);
            }

            // Game systems tick only in Playing, Paused+Step, or Editing when the preview toggle is on.
            // Standalone runtime (no editor) always ticks them. Read by GameStageFn through m_RunGameSystems.
            m_RunGameSystems = !haveEditor
                || (playState == PlayState::Playing)
                || (playState == PlayState::Paused && stepThisFrame)
                || (playState == PlayState::Editing && viewState.previewAnimationInEditor);

            // One simulation state for every simulating system (physics reads it; the gameplay systems ride
            // m_RunGameSystems). The frame debugger's Frozen state holds the whole scene still for per-draw replay;
            // it is read here, on the main thread, between stages.
            const auto* renderSys = SystemRegistry::GetSystem<RenderingSystem>();
            const bool frozen = renderSys && renderSys->GetDebuggerState() == DebuggerState::Frozen;
            m_SimulationMode = SimulationOrder::ResolveMode(haveEditor, playState, stepThisFrame, frozen);
            if (frozen) m_RunGameSystems = false;
            if (auto* physics = SystemRegistry::GetSystem<PhysicsSystem>())
                physics->SetSimulationMode(m_SimulationMode);

            // ---- Stage Dispatch: pipelined Game(N) | Render(N-1) ----
            const bool isSteady = (frameIndex >= 2);

            // Cycle DebugDraw's producer slot before the Game stage spawns. Slot = frameIndex mod 2;
            // Render(N-1) reads the previous slot, which was filled by Game(N-1) and is stable until
            // BeginGameFrame is called for that index again two frames out.
            DebugDraw::BeginGameFrame(frameIndex);

            // invariant: the synchronous warm-up recorded render frame 1, and the first pipelined render records it
            // again, rewriting its per-frame descriptor slot: retire every submit first so none still reads that slot.
            if (frameIndex == 2) Renderer::WaitForSubmittedFrames();

            JobSystem::Execute(GameStageFn, this, &currentFrame.GameReady, "GameStage");

            FrameContext* renderFrame = nullptr;
            if (isSteady)
            {
                renderFrame = &m_FrameData.Previous();
                m_FrameData.SetRenderFrameIndex(frameIndex - 1);
                JobSystem::Execute(RenderStageFn, this, &renderFrame->RenderReady, "RenderStage");
            }

            JobSystem::WaitForCounter(&currentFrame.GameReady);

            if (isSteady)
            {
                JobSystem::WaitForCounter(&renderFrame->RenderReady);
            }
            else
            {
                renderFrame = &currentFrame;
                m_FrameData.SetRenderFrameIndex(frameIndex);
                JobSystem::Execute(RenderStageFn, this, &renderFrame->RenderReady, "RenderStage");
                JobSystem::WaitForCounter(&renderFrame->RenderReady);
            }

            // ---- Mouse picking + Frame end (main thread) ----
            // PickingSystem reads back the EntityID texture written by the render stage, so it must follow
            // RenderReady. EndFrame is a no-op today (Submit + Present happens inside the render stage).
            SystemRegistry::Update<PickingSystem>();
            if (auto* h = EditorHooks::Get()) h->OnFrameRendered();

            // Same placement rationale as picking: the render stage has finished writing the view's targets.
            // With --bench the capture no longer ends the run: the measurement window outlives it, so the
            // PNG lands at its warmup point and the benchmark keeps going.
            if (m_ScreenshotHarness && m_Harness.WantsCapture() && !m_ShotDone
                && m_ScreenshotHarness->CaptureIfReady())
            {
                if (m_ScreenshotHarness->Failed()) m_ExitCode = 1;
                m_ShotDone = true;
                if (!m_FrameBenchmark || m_TimingOnly) m_Running = false;
            }

            Renderer::EndFrame();

            // ---- Advance Frame ----
            m_FrameData.Advance();
            EmitFrameProfilingPlots();   // plot the frame's accumulated counters before they reset

            // Reads the same per-frame counters EmitFrameProfilingPlots does, so it must land before
            // the reset below. Held shut until the camera resolves and streaming settles, so the
            // window covers steady state rather than the load ramp.
            if (m_FrameBenchmark)
            {
                const bool ready = m_ScreenshotHarness && m_ScreenshotHarness->IsResolved()
                                && !AssetManager::AnyLoading() && m_ScreenshotHarness->LinksChecked();
                if (m_FrameBenchmark->Sample(ready) && !m_TimingOnly) m_Running = false;
            }

            // Consumers re-request each frame they draw; clearing here is what makes a closed panel
            // stop paying for snapshot detail. see RenderPipeline::RequestSnapshotDetail
            RenderPipeline::ClearSnapshotDetail();

            JobSystem::ResetFrameStats();
        }

        OnShutdown();
        Close();

        // Serializes buffered rows only, so it is safe after teardown and belongs with the log flush.
        if (m_FrameBenchmark && !m_FrameBenchmark->Write() && m_ExitCode == 0)
            m_ExitCode = 1;

        // A capture rendered through invalid API usage measured undefined behaviour, so it fails even when
        // the image looks right. Distinct code so a script can tell it from a failed capture (1) or other
        // logged errors (2). After Close so teardown errors count too.
        if (m_Harness.IsActive())
        {
            const u32 valErrors = VulkanContext::ValidationErrorCount();
            if (valErrors > 0)
            {
                LH_CORE_ERROR("Harness: {} Vulkan validation error(s) during the run", valErrors);
                if (m_ExitCode == 0 || m_ExitCode == 2) m_ExitCode = 3;
            }
        }

        // The image is real but not of this scene: part of it is drawn without its materials, and a comparison with
        // the path tracer agrees because both miss them.
        if (m_Harness.IsActive() && m_ExitCode == 0 && m_ScreenshotHarness && m_ScreenshotHarness->SawDeadLinks())
            m_ExitCode = 5;   // 4 is CrashHandler::FatalExitCode

        // After Close so teardown errors are counted; the exit code is final once Run returns.
        if (m_JsonLog)
        {
            if (m_ExitCode == 0 && m_JsonLog->ErrorCount() > 0)
                m_ExitCode = 2;
            m_JsonLog->Flush(m_Harness.logPath);
        }
    }

    // ---- Stage entry points ----

    void App::GameStageFn(JobSystem::JobArgs args)
    {
        // Stage tag propagates to sub-jobs dispatched from this fiber so stage-isolated subsystems
        // (MaterialSystem, BoneMatrixBuffer) can assert their callers are on the right stage.
        JobSystem::SetCurrentStage(JobSystem::Stage::Game);
        Timer stageTimer;

        auto* app = static_cast<App*>(args.data);

        // Propagate, simulate (player input is a stub driving CharacterController.desiredVelocity; gated with the
        // other gameplay systems so Editing doesn't walk characters on WASD), then propagate what moved, attach to
        // posed bones and propagate again. See SimulationOrder.h.
        SimulationOrder::Systems systems;
        systems.transforms = SystemRegistry::GetSystem<TransformSystem>();
        systems.player     = SystemRegistry::GetSystem<PlayerControllerSystem>();
        systems.physics    = SystemRegistry::GetSystem<PhysicsSystem>();
        systems.animation  = SystemRegistry::GetSystem<AnimationSystem>();
        systems.camera     = SystemRegistry::GetSystem<CameraSystem>();
        SimulationOrder::Run(app->m_Scene.get(), systems, app->m_RunGameSystems, Time::DeltaTime());

        // Editor in-world gizmos (lights/cameras/bounds/bones/fog/wind) -> DebugDraw. Game-stage producer:
        // shares DebugDraw's single-writer slot, reads post-Animation transforms, gated per category
        // by CameraParams (all-off in a runtime build). DebugDrawSubsystem flushes them in the scene view.
        if (auto* rs = SystemRegistry::GetSystem<RenderingSystem>())
            Gizmos::Draw(*app->m_Scene, rs->GetCameraParams(), rs->GetWindSettings());

        // CaptureSnapshot must run after all ECS mutations for the frame; it freezes the state
        // Render(N-1) will read next iteration.
        FrameContext& cf = Renderer::GetFrameData()->Current();
        CaptureSnapshot(*app->m_Scene, cf.LogicMemory, cf.Snapshot);

        JobSystem::RecordStageTime(JobSystem::Stage::Game, stageTimer.ElapsedMillis());
    }

    void App::RenderStageFn(JobSystem::JobArgs args)
    {
        JobSystem::SetCurrentStage(JobSystem::Stage::Render);
        Timer stageTimer;

        (void)args;
        SystemRegistry::Update<RenderingSystem>();

        JobSystem::RecordStageTime(JobSystem::Stage::Render, stageTimer.ElapsedMillis());
    }

    // ---- Shutdown ----

    void App::Close()
    {
        // Every in-flight job (imports, loads, ingests, bakes, IO callbacks) finishes before anything it touches is
        // torn down; loads and imports cut themselves short while this waits.
        JobSystem::Quiesce();
        Renderer::WaitForGPU();
        AssetManager::RemoveReloadListener(m_ReloadListener);

        // Persist the Vulkan pipeline cache to the active project before tearing down systems / the renderer.
        // SaveToProject is a no-op if no project.
        PipelineCache::SaveToProject();

        if (auto* h = EditorHooks::Get()) h->Shutdown();
        SystemRegistry::Shutdown();

        // Jolt global teardown: must come after SystemRegistry::Shutdown so PhysicsSystem's destructor
        // (which holds a JPH::PhysicsSystem) finishes while Jolt globals are still alive.
        JPH::UnregisterTypes();
        delete JPH::Factory::sInstance;
        JPH::Factory::sInstance = nullptr;

        AssetManager::Shutdown();
        AssetDatabase::Shutdown();
        ShaderLibrary::Shutdown();

        if (m_Scene) m_Scene->Clear();

        Renderer::FlushDeletionQueues();
        Renderer::Shutdown();

        if (m_Window) {
            m_Window->Shutdown();
        }

        DebugDraw::Shutdown();
        m_FrameData.Shutdown();
        IOThread::Shutdown();
        JobSystem::Quiesce();   // IO callbacks the IO thread dispatched while it drained
        JobSystem::Shutdown();
        EventBus::FlushAll();
        Memory::TaggedPageAllocator::Get().Shutdown();
        Memory::MemoryTracker::Shutdown();
    }

    // ---- Project Loading ----

    void App::LoadProject(const fs::path& luthprojPath)
    {
        ProjectFile project;
        if (!project.Load(luthprojPath))
        {
            LH_CORE_ERROR("Failed to load project: {}", luthprojPath.string());
            return;
        }

        LH_CORE_INFO("Loading project '{}' at '{}'", project.Name, project.ProjectRoot.string());

        // If switching away from an existing project, clean up first
        if (m_ProjectLoaded)
        {
            // The previous project's imports, loads and bakes must not run against the next project's database.
            JobSystem::Quiesce();

            // Drain GPU before tearing down asset / scene state; pending cmd buffers must not
            // reference resources about to be destroyed.
            Renderer::WaitForGPU();

            if (auto* h = EditorHooks::Get()) h->SaveSettings();
            PipelineCache::SaveToProject();
            if (auto rs = SystemRegistry::GetSystem<RenderingSystem>())
                rs->OnProjectUnloaded();
            AssetManager::ClearReloads();   // the old project's pending reloads must not land in the new one
            AssetDatabase::UnloadProject();
            if (m_Scene) m_Scene->Clear();
        }

        FileSystem::SetProjectRoot(project.ProjectRoot);

        // Every route into a project (CLI, launcher, File > Open Project, switch) loads its render settings
        // here, before anything can save them; otherwise the first save writes defaults or the previous
        // project's values over this project's file.
        if (auto rs = SystemRegistry::GetSystem<RenderingSystem>(); rs && !m_Harness.defaultSettings)
            RenderSettingsIO::Load(*rs, RenderSettingsIO::DefaultPath(FileSystem::ProjectPath()));

        PipelineCache::LoadFromProject();

        // Scan project assets
        AssetDatabase::LoadProject(FileSystem::AssetsPath());

        AssetManager::ImportDirty();

        AssetDatabase::StartWatching();

        if (auto* h = EditorHooks::Get()) h->OnProjectChanged();

        // RenderPipeline::Initialize ran before any project existed, so IBL is still the dummy-cubemap
        // fallback. The editor re-bakes via OnProjectChanged; without hooks nothing does, leaving a
        // headless runtime with no ambient and no skybox.
        m_SkyKey.clear();   // SyncSkyEnvironment bakes the scene's sky on the first frame

        // Notify systems that depend on project paths (e.g. shader hot-reload watcher)
        if (auto rs = SystemRegistry::GetSystem<RenderingSystem>())
            rs->OnProjectLoaded();

        if (auto* h = EditorHooks::Get())
        {
            h->AddRecentProject(project.Name, project.FilePath);
            h->HideProjectLauncher();
        }

        m_ProjectLoaded = true;
        LH_CORE_INFO("Project loaded: '{}'", project.Name);
    }

    // ---- Utility ----

    // Engine-side scene open. The editor has its own path through Editor::OpenScene; this exists so a
    // hookless runtime can load a scene at all.
    bool App::LoadScene(const fs::path& scenePath)
    {
        if (!fs::exists(scenePath)) {
            LH_CORE_ERROR("Scene not found: {}", scenePath.string());
            return false;
        }
        if (!SceneSerializer::Load(*m_Scene, scenePath)) {
            LH_CORE_ERROR("Failed to load scene: {}", scenePath.string());
            return false;
        }

        // Scene --set overrides land before the asset walk below, so a swapped model or material streams in.
        for (const auto& assignment : m_Harness.overrides)
        {
            if (!m_Harness.IsActive() || !HarnessSpec::IsSceneOverride(assignment)) continue;
            std::string error;
            if (!Reflect::ApplyAssignment(*m_Scene, assignment, error)) {
                // Fatal for the same reason as a bad render key: the run would measure the unset value.
                LH_CORE_ERROR("Aborting: bad --set '{}': {}", assignment, error);
                return false;
            }
            LH_CORE_INFO("--set {}", assignment);
        }

        AssetLinks::Load(*m_Scene);   // the harness checks the links once everything has loaded

        LH_CORE_INFO("Scene loaded: '{}'", scenePath.string());
        return true;
    }

    // Flags are "--name value" pairs; the project is still selected positionally by the .luthproj scan in
    // the ctor, so it needs no flag of its own. Unknown tokens are ignored rather than fatal: argv also
    // carries that positional path.
    WindowSpec App::ParseCommandLineArgs(int argc, char** argv)
    {
        WindowSpec spec;

        auto wantsValue = [&](int i, const char* name) {
            return std::strcmp(argv[i], name) == 0 && i + 1 < argc;
        };
        auto toU32 = [](const char* s, u32 fallback) -> u32 {
            char* end = nullptr;
            const unsigned long v = std::strtoul(s, &end, 10);
            return (end && *end == '\0' && v > 0) ? static_cast<u32>(v) : fallback;
        };

        // Separate from toU32 because 0 is a meaningful --time-step (freeze) and negatives select the
        // live wall clock, both of which toU32's `v > 0` guard would silently drop to the fallback.
        auto toF32 = [](const char* s, f32 fallback) -> f32 {
            char* end = nullptr;
            const float v = std::strtof(s, &end);
            return (end && *end == '\0') ? v : fallback;
        };

        auto toPresent = [](const char* s, PresentMode fallback) -> PresentMode {
            if (std::strcmp(s, "immediate") == 0) return PresentMode::Immediate;
            if (std::strcmp(s, "mailbox")   == 0) return PresentMode::Mailbox;
            if (std::strcmp(s, "fifo")      == 0) return PresentMode::Fifo;
            return fallback;
        };

        const char* halfSpec = nullptr;

        for (int i = 1; i < argc; ++i)
        {
            if      (wantsValue(i, "--half"))   halfSpec = argv[++i];
            else if (wantsValue(i, "--scene"))  m_Harness.scenePath = argv[++i];
            else if (wantsValue(i, "--shot"))   m_Harness.shotPath  = argv[++i];
            else if (wantsValue(i, "--log"))    m_Harness.logPath   = argv[++i];
            else if (wantsValue(i, "--bench"))  m_Harness.benchPath = argv[++i];
            else if (wantsValue(i, "--timing")) m_Harness.timingPath = argv[++i];
            else if (wantsValue(i, "--env"))    m_Harness.envPath    = argv[++i];
            else if (std::strcmp(argv[i], "--reference") == 0) m_Harness.reference = true;
            else if (wantsValue(i, "--width"))  m_Harness.width  = toU32(argv[++i], m_Harness.width);
            else if (wantsValue(i, "--height")) m_Harness.height = toU32(argv[++i], m_Harness.height);
            else if (wantsValue(i, "--frames")) m_Harness.warmupFrames = toU32(argv[++i], m_Harness.warmupFrames);
            else if (wantsValue(i, "--bench-frames")) m_Harness.benchFrames = toU32(argv[++i], m_Harness.benchFrames);
            else if (wantsValue(i, "--present")) m_Harness.presentMode = toPresent(argv[++i], m_Harness.presentMode);
            else if (std::strcmp(argv[i], "--present-sync") == 0) m_Harness.presentSync = true;
            else if (std::strcmp(argv[i], "--import") == 0) m_Harness.importAssets = true;
            else if (std::strcmp(argv[i], "--default-settings") == 0) m_Harness.defaultSettings = true;
            else if (wantsValue(i, "--wind"))   m_Harness.wind = (std::string(argv[++i]) == "on");
            else if (wantsValue(i, "--fog"))    m_Harness.fog  = (std::string(argv[++i]) == "on");
            else if (wantsValue(i, "--grid"))   m_Harness.grid = (std::string(argv[++i]) == "on");
            else if (wantsValue(i, "--near"))   m_Harness.camNear = toF32(argv[++i], m_Harness.camNear);
            else if (wantsValue(i, "--time-step")) m_Harness.timeStep = toF32(argv[++i], m_Harness.timeStep);
            else if (wantsValue(i, "--set"))    m_Harness.overrides.emplace_back(argv[++i]);
            else if (wantsValue(i, "--accumulate"))
            {
                m_Harness.accumulate = toU32(argv[++i], 0);
                m_Harness.overrides.emplace_back("harness.jitterPhases=" + std::to_string(m_Harness.accumulate));
                m_Harness.overrides.emplace_back("postProcess.taaEnabled=0");
            }
            else if (wantsValue(i, "--hdr"))       m_Harness.hdrPath      = argv[++i];
            else if (wantsValue(i, "--compare"))   m_Harness.comparePath  = argv[++i];
            else if (wantsValue(i, "--metrics"))   m_Harness.metricsPath  = argv[++i];
            else if (wantsValue(i, "--error-map")) m_Harness.errorMapPath = argv[++i];
            else if (wantsValue(i, "--spp"))       m_Harness.spp = toU32(argv[++i], m_Harness.spp);
            else if (wantsValue(i, "--expect"))    m_Harness.expectLum = toF32(argv[++i], m_Harness.expectLum);
            else if (std::strcmp(argv[i], "--hdr-exposed") == 0) m_Harness.hdrExposed = true;
            else if (wantsValue(i, "--ldr-metrics")) m_Harness.ldrMetricsPath = argv[++i];
            else if (wantsValue(i, "--sequence"))  m_Harness.sequencePath = argv[++i];
            else if (wantsValue(i, "--camera"))
            {
                const char* s = argv[++i];
                auto& h = m_Harness;
                h.hasCamera = std::sscanf(s, "%f,%f,%f,%f,%f,%f,%f", &h.camEye[0], &h.camEye[1], &h.camEye[2],
                                          &h.camTarget[0], &h.camTarget[1], &h.camTarget[2], &h.camFovDeg) == 7;
                if (!h.hasCamera) LH_CORE_ERROR("--camera expects ex,ey,ez,tx,ty,tz,fovDeg; got '{}'", s);
            }
            else if (wantsValue(i, "--seq-frames")) m_Harness.seqFrames = toU32(argv[++i], m_Harness.seqFrames);
            else if (std::strcmp(argv[i], "--seq-post-taa") == 0) m_Harness.seqPostTaa = true;
            else if (wantsValue(i, "--seq-dump"))      m_Harness.seqDumpDir  = argv[++i];
            else if (wantsValue(i, "--seq-dump-from")) m_Harness.seqDumpFrom = toU32(argv[++i], 0);
            else if (wantsValue(i, "--seq-dump-ids"))  m_Harness.seqDumpIdsDir = argv[++i];
            else if (std::strcmp(argv[i], "--bench-stats") == 0) m_Harness.benchStats = true;
            else if (wantsValue(i, "--shade"))     m_Harness.shadeMode = static_cast<i32>(toU32(argv[++i], 0));
            else if (wantsValue(i, "--dump"))
            {
                const std::string d = argv[++i];
                const auto eq = d.find('=');
                if (eq == std::string::npos) LH_CORE_ERROR("--dump expects <NamedTexture>=<path>; got '{}'", d);
                else m_Harness.dumps.emplace_back(d.substr(0, eq), d.substr(eq + 1));
            }
            else if (wantsValue(i, "--seq-event"))
            {
                const std::string ev = argv[++i];
                const auto colon = ev.find(':');
                if (colon == std::string::npos)
                    LH_CORE_ERROR("--seq-event expects <frame>:<kind>; got '{}'", ev);
                else
                    m_Harness.seqEvents.emplace_back(toU32(ev.substr(0, colon).c_str(), 0), ev.substr(colon + 1));
            }
            else if (wantsValue(i, "--roi"))
            {
                const char* s = argv[++i];
                if (std::sscanf(s, "%f,%f,%f", &m_Harness.roiCx, &m_Harness.roiCy, &m_Harness.roiR) != 3)
                    LH_CORE_ERROR("--roi expects cx,cy,r; got '{}'", s);
            }
        }

        // A benchmark measures render work, so default it off the presentation engine: Mailbox would
        // otherwise charge frame pacing to acquire and flatter or distort the numbers.
        if (m_Harness.WantsBenchmark() && m_Harness.presentMode == PresentMode::Default)
            m_Harness.presentMode = PresentMode::Immediate;

        // --half is all-or-nothing: naming any channel also switches the unnamed ones OFF, so an A/B
        // never leaves one channel at whatever the compiled default happened to be.
        if (halfSpec)
        {
            const std::string s = halfSpec;
            const bool all = (s == "all");
            m_Harness.halfDi   = (all || s.find("di")   != std::string::npos) ? 1 : 0;
            m_Harness.halfGi   = (all || s.find("gi")   != std::string::npos) ? 1 : 0;
            m_Harness.halfRefl = (all || s.find("refl") != std::string::npos) ? 1 : 0;
        }

        // Match the swapchain to the capture size so the unused primary view stays cheap, and keep the
        // window off-screen: nobody is looking at it, and a visible flash would be noise in CI.
        if (m_Harness.IsActive())
        {
            spec.Width  = m_Harness.width;
            spec.Height = m_Harness.height;
            spec.Hidden = true;
        }

        return spec;
    }

    void App::SetAppTitle(WindowSpec& ws)
    {
		std::string title = Luth::GetFullTitleString();

#ifdef _WIN32
		title += " - Windows";
#endif

		ws.Title = title;
    }

    void App::OnWindowResize(WindowResizeEvent& e)
    {
        if (e.GetWidth() == 0 || e.GetHeight() == 0)
            return;

        Renderer::OnResize(e.GetWidth(), e.GetHeight());
    }

    void App::OnWindowClose(WindowCloseEvent& e)
    {
        if (auto* h = EditorHooks::Get(); h && !h->RequestClose()) return;
        m_Running = false;
    }

    // ---- File Drop Handling ----

    void App::OnFileDrop(FileDropEvent& e)
    {
        for (const auto& srcPath : e.GetPaths()) {
            if (srcPath.extension() == ".luthproj")
            {
                if (auto* h = EditorHooks::Get())
                {
                    h->AddRecentProject(srcPath.stem().string(), srcPath);
                    h->SetPendingProject(srcPath);
                }
                return;
            }
        }

        if (!m_ProjectLoaded) return;

        fs::path destDir = FileSystem::AssetsPath();
        if (auto* h = EditorHooks::Get())
        {
            auto dir = h->GetProjectCurrentDir();
            if (!dir.empty()) destDir = dir;
        }

        for (const auto& srcPath : e.GetPaths()) {
            if (srcPath.extension() == ".luthproj") continue;
            // Off the app loop: a dropped model copies hundreds of MB of textures and runs a full
            // Assimp+bake import, which must not freeze the frame.
            AssetDatabase::IngestFileAsync(srcPath, destDir);
        }
    }
}
