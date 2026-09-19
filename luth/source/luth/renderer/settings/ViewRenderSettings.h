#pragma once

#include "luth/core/types/LuthTypes.h"

namespace Luth
{
    // View toggles that reach the shader through CameraParams. Engine-side (not EditorSettings) so a headless
    // capture renders what the editor shows. Sky intensity and exposure live on the scene (SceneEnvironment).
    struct ViewRenderSettings
    {
        bool enableVolumetricFog = true;
    };
}
