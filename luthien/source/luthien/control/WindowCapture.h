#pragma once

#include "luth/core/types/LuthTypes.h"

#include <string>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace Luth::WindowCapture
{
    // The window's client area as composed by DWM (RGBA8, top-down), through Windows.Graphics.Capture: works while
    // the window is occluded or the display is off, where PrintWindow returns white for a Vulkan flip-model
    // swapchain.
    bool Capture(HWND hwnd, std::vector<u8>& rgba, u32& outW, u32& outH, std::string& error);
}
