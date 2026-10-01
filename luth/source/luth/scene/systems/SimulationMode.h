#pragma once

#include "luth/core/types/LuthTypes.h"

namespace Luth
{
    // What the simulation does this frame. App derives it once from the play state, the step request and the frame
    // debugger, and every simulating system obeys it instead of reading editor state itself.
    enum class SimulationMode : u8
    {
        Stopped,   // Editing, Paused, or the frame debugger is Frozen: nothing advances, authored state is not touched
        Running,   // Playing, or a runtime with no editor
        Step       // Paused with a step request: exactly one fixed physics step this frame
    };
}
