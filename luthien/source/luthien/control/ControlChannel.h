#pragma once

namespace Luth::Control
{
    // Editor side of the control channel: parses --control-port, starts ControlServer, and runs requests on the
    // main thread at two points of the frame. OnEditorFrame (after ImGui::NewFrame, before any stage dispatch)
    // handles everything that reads or edits editor and scene state; OnFrameRendered (render stage finished)
    // handles frame captures and shader reloads. Methods and wire format: tools/mcp/README.md.
    class ControlChannel
    {
    public:
        static void ParseArgs(int argc, char** argv);
        static void Init();
        static void Shutdown();
        static void OnEditorFrame();
        static void OnFrameRendered();
    };
}
