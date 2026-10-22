#pragma once

#include "luth/core/types/LuthTypes.h"
#include "luth/core/HarnessSpec.h"
#include "luth/platform/Window.h"
#include "luth/events/EventBus.h"
#include "luth/events/AppEvent.h"
#include "luth/events/FileDropEvent.h"
#include "luth/scene/Scene.h"
#include "luth/core/FrameData.h"
#include "luth/jobs/JobSystem.h"
#include "luth/scene/systems/SimulationMode.h"

#include <vector>
#include <memory>

namespace Luth
{
    // The engine's top-level entry point. Owns Window, FrameData, and JobSystem lifecycles, and drives
    // the pipelined Game(N) / Render(N-1) / GPU(N-2) frame loop. The main thread stays V2-isolated:
    // it pumps OS events, dispatches stage fibers, and presents; never enters the worker steal loop.
    // Luthien subclasses this to hook OnInit/OnUpdate/OnUIRender for the editor runtime.
    // See arch/frame-pipeline.md.
    class App
    {
    public:
        App(int argc, char** argv);
        virtual ~App();

        void Run();
        void Close();

        // 0 = success, 1 = capture failed, 2 = captured but the engine logged errors. Only meaningful
        // in capture mode; an interactive run always returns 0.
        int GetExitCode() const { return m_ExitCode; }

        // Fills m_Harness as a side effect; the returned WindowSpec carries any window-affecting flags.
        WindowSpec ParseCommandLineArgs(int argc, char** argv);
        Window& GetWindow() { return *m_Window; }
        const HarnessSpec& GetHarnessSpec() const { return m_Harness; }

    protected:
        virtual void OnInit() {}
        virtual void OnUpdate() {}
        virtual void OnUIRender() {}
        virtual void OnShutdown() {}

    private:
        void SetAppTitle(WindowSpec& ws);

        void OnWindowResize(WindowResizeEvent& e);
        void OnWindowClose(WindowCloseEvent& e);
        void OnFileDrop(FileDropEvent& e);

        // Load or switch to a project. Wires FileSystem, AssetDatabase, asset import, and
        // editor refresh in the right order; see LoadProject's body for the full sequence.
        void LoadProject(const std::filesystem::path& luthprojPath);
        void SyncSkyEnvironment();

        // Deserialize a scene into m_Scene. Must follow LoadProject so asset UUIDs resolve.
        bool LoadScene(const std::filesystem::path& scenePath);

        // Stage entry points dispatched onto worker fibers from Run().
        // GameStage: Transform/Animation systems + CaptureSnapshot.
        // RenderStage: RenderingSystem record + submit.
        // args.data is the App* pointer.
        static void GameStageFn(JobSystem::JobArgs args);
        static void RenderStageFn(JobSystem::JobArgs args);

        std::shared_ptr<Window> m_Window;
        std::shared_ptr<Scene> m_Scene;

        // Frame Pipelining
        FrameData m_FrameData;

        HarnessSpec m_Harness;
        // Non-null in capture OR benchmark mode: it owns camera resolution and the offscreen resize
        // that both jobs need, and writes the PNG only when --shot asked for one.
        std::unique_ptr<class ScreenshotHarness> m_ScreenshotHarness;
        // Non-null only with --bench; owns the loop length when present, since the measurement window
        // outlives the single frame a capture needs.
        std::unique_ptr<class FrameBenchmark>    m_FrameBenchmark;
        std::unique_ptr<class JsonLogSink>       m_JsonLog;
        bool m_DeadLinks = false;   // the harness scene names assets that do not exist (exit 4)
        int  m_ExitCode = 0;
        bool m_ShotDone = false;
        bool m_TimingOnly = false;   // m_FrameBenchmark records --timing and never ends the run

        bool m_Running = true;
        bool m_ProjectLoaded = false;
        std::string m_SkyKey;   // path + sun threshold of the current sky bake
        std::string m_SkyPendingKey;
        u32         m_SkyPendingFrames = 0;
        u32         m_ReloadListener = 0;   // AssetManager reload listener (model topology -> active scene)

        // Per-frame state set on main thread before dispatching the game stage. m_RunGameSystems gates the gameplay
        // systems (paused, no-step, no-preview, frozen); m_SimulationMode drives physics.
        bool m_RunGameSystems = true;
        SimulationMode m_SimulationMode = SimulationMode::Running;
    };

    App* CreateApp(int argc, char** argv);
}
