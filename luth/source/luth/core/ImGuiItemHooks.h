#pragma once

struct ImGuiContext;
struct ImRect;
struct ImGuiLastItemData;

// ImGui is built with IMGUI_ENABLE_TEST_ENGINE so a tool can observe every item it submits (label, rect, status).
// ImGui calls free functions it declares extern; they live here, in Luth.lib, so every executable that links
// ImGui resolves them, and forward to whoever installed a callback (the editor control channel). Callbacks run
// only while ImGuiContext::TestEngineHookItems is set.
namespace Luth::ImGuiItemHooks
{
    using ItemAddFn  = void (*)(ImGuiContext*, unsigned int id, const ImRect& bb, const ImGuiLastItemData* data);
    using ItemInfoFn = void (*)(ImGuiContext*, unsigned int id, const char* label, int statusFlags);

    void Install(ItemAddFn add, ItemInfoFn info);
}
