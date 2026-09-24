#pragma once

namespace Luth
{
    // Must be called before App is constructed so engine code can query
    // EditorHooks::Get() safely during startup. Reads editor-only flags (--control-port).
    void InstallLuthienEditorHooks(int argc, char** argv);
}
