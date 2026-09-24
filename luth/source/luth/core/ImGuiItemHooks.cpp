#include "luthpch.h"
#include "luth/core/ImGuiItemHooks.h"

#include <imgui.h>
#include <imgui_internal.h>

namespace Luth::ImGuiItemHooks
{
    namespace
    {
        ItemAddFn  s_Add  = nullptr;
        ItemInfoFn s_Info = nullptr;
    }

    void Install(ItemAddFn add, ItemInfoFn info)
    {
        s_Add  = add;
        s_Info = info;
    }

    void Forward(ImGuiContext* ctx, ImGuiID id, const ImRect& bb, const ImGuiLastItemData* data)
    {
        if (s_Add) s_Add(ctx, id, bb, data);
    }

    void ForwardInfo(ImGuiContext* ctx, ImGuiID id, const char* label, ImGuiItemStatusFlags flags)
    {
        if (s_Info) s_Info(ctx, id, label, flags);
    }
}

void ImGuiTestEngineHook_ItemAdd(ImGuiContext* ctx, ImGuiID id, const ImRect& bb, const ImGuiLastItemData* data)
{
    Luth::ImGuiItemHooks::Forward(ctx, id, bb, data);
}

void ImGuiTestEngineHook_ItemInfo(ImGuiContext* ctx, ImGuiID id, const char* label, ImGuiItemStatusFlags flags)
{
    Luth::ImGuiItemHooks::ForwardInfo(ctx, id, label, flags);
}

void ImGuiTestEngineHook_Log(ImGuiContext*, const char*, ...) {}

const char* ImGuiTestEngine_FindItemDebugLabel(ImGuiContext*, ImGuiID) { return nullptr; }
