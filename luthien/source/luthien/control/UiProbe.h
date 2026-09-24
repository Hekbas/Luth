#pragma once

#include "luth/core/types/LuthTypes.h"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <string>
#include <vector>

namespace Luth::Control
{
    // What ImGui drew last frame, recorded through its test-engine item hooks (luth/core/ImGuiItemHooks.h)
    // while a control client is connected. Enough to find a button or checkbox by label and press it through
    // ImGui's own activation path, with no OS input or pixel matching.
    struct UiItem
    {
        u32 id = 0;
        u32 seed = 0;         // ID-stack top when submitted: label -> id is ImHashStr(label, seed)
        std::string window;   // innermost window name (popup, child or panel)
        std::string label;    // display label (text before "##")
        f32 x = 0, y = 0, w = 0, h = 0;
        int status = 0;       // ImGuiItemStatusFlags
    };

    class UiProbe
    {
    public:
        static void Install();
        static void SetEnabled(bool enabled);

        // Call once per ImGui frame, after NewFrame: publishes the previous frame's items.
        static void BeginFrame();

        static const std::vector<UiItem>& Items();
        static nlohmann::json ItemsJson(const std::string& window, const std::string& filter);
        // Finds a labelled item (window substring optional, `index` picks among duplicates) and queues its
        // activation for the next frame. False with `error` set when nothing matches.
        // `mouse` 0 = activate (left click semantics through ImGui navigation); 1 = right click and 2 = double
        // click, synthesized as ImGui mouse events at the item's centre over the next frames (context menus and
        // double-click handlers only react to the mouse).
        static bool Click(const std::string& label, const std::string& window, u32 index, int mouse, bool contains,
                          std::string& error, nlohmann::json& matched);

        // Open windows, popups and dock nodes from ImGui's own state.
        static nlohmann::json WindowsJson();
        static std::string LayoutIni();
        // Focuses (and for a docked window, brings to front) the top-level window whose title ends with `name`:
        // panel titles carry an icon prefix ("<icon>  Render").
        static bool FocusWindow(const std::string& name);

        // The editor's top-level window as the compositor shows it (PrintWindow), saved as PNG.
        static bool Screenshot(const std::filesystem::path& path, u32& w, u32& h, std::string& error);
    };
}
