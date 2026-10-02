#include "lepch.h"
#include "luthien/control/UiProbe.h"
#include "luthien/control/WindowCapture.h"
#include "luth/core/ImGuiItemHooks.h"
#include "luth/resources/Image.h"

#include <imgui.h>
#include <imgui_internal.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace Luth::Control
{
    using json = nlohmann::json;

    namespace
    {
        // Main thread only (ImGui calls the hooks from the thread running the frame).
        // Synthesized mouse click: one event batch per frame so ImGui sees move, press and release separately.
        struct MouseScript { ImVec2 pos; int button = 0; int clicks = 1; int step = -1; };
        MouseScript s_Mouse;

        std::vector<UiItem> s_Building;
        std::vector<UiItem> s_LastFrame;
        bool s_Enabled = false;

        // Visible text, or for a hidden-label widget ("##Cast Shadows", common in property rows) the ID text, so
        // every addressable item has a name.
        std::string DisplayLabel(const char* label)
        {
            if (!label) return {};
            const char* end = ImGui::FindRenderedTextEnd(label);
            if (end != label) return std::string(label, end);
            std::string id(label);
            const std::size_t hashes = id.find_first_not_of('#');
            return hashes == std::string::npos ? std::string{} : id.substr(hashes);
        }

        UiItem* FindBuilding(u32 id)
        {
            // Items arrive add-then-info, so the match is nearly always the last one.
            for (auto it = s_Building.rbegin(); it != s_Building.rend() && it - s_Building.rbegin() < 8; ++it)
                if (it->id == id) return &*it;
            return nullptr;
        }

        void OnItemAdd(ImGuiContext* ctx, unsigned int id, const ImRect& bb, const ImGuiLastItemData*)
        {
            if (!s_Enabled || id == 0) return;
            UiItem item;
            item.id = id;
            item.window = ctx->CurrentWindow ? ctx->CurrentWindow->Name : "";
            // The ID stack is briefly empty while a window is being set up (its title bar items are added then).
            if (ImGuiWindow* w = ctx->CurrentWindow) item.seed = w->IDStack.empty() ? w->ID : w->IDStack.back();
            item.x = bb.Min.x; item.y = bb.Min.y; item.w = bb.GetWidth(); item.h = bb.GetHeight();
            s_Building.push_back(std::move(item));
        }

        void OnItemInfo(ImGuiContext* ctx, unsigned int id, const char* label, int flags)
        {
            if (!s_Enabled) return;
            UiItem* item = FindBuilding(id);
            if (!item)
            {
                s_Building.push_back({});
                item = &s_Building.back();
                item->id = id;
                item->window = ctx->CurrentWindow ? ctx->CurrentWindow->Name : "";
            }
            item->label  = DisplayLabel(label);
            item->status = flags;
        }

        json ItemJson(const UiItem& it)
        {
            json flags = json::array();
            if (it.status & ImGuiItemStatusFlags_Checkable) flags.push_back(it.status & ImGuiItemStatusFlags_Checked ? "checked" : "unchecked");
            if (it.status & ImGuiItemStatusFlags_Openable)  flags.push_back(it.status & ImGuiItemStatusFlags_Opened ? "open" : "closed");
            if (it.status & ImGuiItemStatusFlags_Edited)    flags.push_back("edited");
            if (it.status & ImGuiItemStatusFlags_HoveredRect) flags.push_back("hovered");
            return { { "id", it.id }, { "window", it.window }, { "label", it.label },
                     { "rect", { it.x, it.y, it.w, it.h } }, { "flags", flags } };
        }

        bool Contains(const std::string& hay, const std::string& needle)
        {
            if (needle.empty()) return true;
            auto lower = [](std::string s) { for (auto& c : s) c = (char)std::tolower((unsigned char)c); return s; };
            return lower(hay).find(lower(needle)) != std::string::npos;
        }
    }

    void UiProbe::Install() { ImGuiItemHooks::Install(&OnItemAdd, &OnItemInfo); }

    void UiProbe::SetEnabled(bool enabled)
    {
        s_Enabled = enabled;
        if (ImGuiContext* ctx = ImGui::GetCurrentContext()) ctx->TestEngineHookItems = enabled;
        if (!enabled) { s_Building.clear(); s_LastFrame.clear(); }
    }

    void UiProbe::BeginFrame()
    {
        if (!s_Enabled) return;
        if (s_Mouse.step >= 0)
        {
            ImGuiIO& io = ImGui::GetIO();
            const int s = s_Mouse.step++;
            if (s == 0) io.AddMousePosEvent(s_Mouse.pos.x, s_Mouse.pos.y);
            // The position goes with every press and release: with the window focused and the cursor elsewhere,
            // the GLFW backend queues the real cursor position each frame, and the last position event wins.
            else if (s <= 2 * s_Mouse.clicks)
            {
                io.AddMousePosEvent(s_Mouse.pos.x, s_Mouse.pos.y);
                io.AddMouseButtonEvent(s_Mouse.button, (s % 2) == 1);
            }
            else s_Mouse.step = -1;
        }
        s_LastFrame.swap(s_Building);
        s_Building.clear();
        // Items without a label (combos, colour buttons: ImGui reports no info for them) stay, addressable by the
        // ID their label hashes to; ItemsJson leaves them out.
    }

    const std::vector<UiItem>& UiProbe::Items() { return s_LastFrame; }

    json UiProbe::ItemsJson(const std::string& window, const std::string& filter)
    {
        json out = json::array();
        for (const auto& it : s_LastFrame)
            if (!it.label.empty() && Contains(it.window, window) && Contains(it.label, filter))
                out.push_back(ItemJson(it));
        return out;
    }

    bool UiProbe::Click(const std::string& label, const std::string& window, u32 index, int mouse, bool contains,
                        std::string& error, json& matched)
    {
        // Exact labels only unless the caller opts in: a substring fallback once pressed a file cell whose name
        // contained "Delete" when the Delete menu item was not open.
        std::vector<const UiItem*> pool, similar;
        const std::string hidden = "##" + label;
        for (const auto& it : s_LastFrame)
        {
            if (!Contains(it.window, window)) continue;
            if (it.label.empty())
            {
                // ImGui computes an item ID as ImHashStr(label, seed); match a combo's "##CullMode" that way.
                if (ImHashStr(label.c_str(), 0, it.seed) == it.id || ImHashStr(hidden.c_str(), 0, it.seed) == it.id)
                {
                    pool.push_back(&it);
                    const_cast<UiItem&>(it).label = label;   // named from here on for the reply
                }
                continue;
            }
            if (it.label == label || (contains && Contains(it.label, label))) pool.push_back(&it);
            else if (Contains(it.label, label) && similar.size() < 8) similar.push_back(&it);
        }
        if (pool.empty() || index >= pool.size())
        {
            error = pool.empty() ? "no item labelled '" + label + "'" + (window.empty() ? "" : " in '" + window + "'")
                                 : "only " + std::to_string(pool.size()) + " items match '" + label + "'";
            if (pool.empty() && !similar.empty())
            {
                error += "; similar:";
                for (const UiItem* n : similar) error += " '" + n->label + "'";
            }
            return false;
        }
        const UiItem* hit = pool[index];
        matched = ItemJson(*hit);
        if (mouse == 0) ImGui::ActivateItemByID(hit->id);
        else s_Mouse = { ImVec2(hit->x + hit->w * 0.5f, hit->y + hit->h * 0.5f), mouse == 1 ? 1 : 0, mouse == 2 ? 2 : 1, 0 };
        return true;
    }

    json UiProbe::WindowsJson()
    {
        json out = json::array();
        ImGuiContext& g = *ImGui::GetCurrentContext();
        for (ImGuiWindow* w : g.Windows)
        {
            // Docked windows carry the child flag while docked; real child windows are not top-level panels.
            if (!w->WasActive || ((w->Flags & ImGuiWindowFlags_ChildWindow) && !w->DockIsActive)) continue;
            json j = { { "name", w->Name },
                       { "pos", { w->Pos.x, w->Pos.y } }, { "size", { w->Size.x, w->Size.y } },
                       { "collapsed", w->Collapsed }, { "hidden", w->Hidden },
                       { "focused", g.NavWindow && g.NavWindow->RootWindow == w },
                       { "popup", (w->Flags & ImGuiWindowFlags_Popup) != 0 },
                       { "modal", (w->Flags & ImGuiWindowFlags_Modal) != 0 } };
            if (w->DockNode)
            {
                j["dockNode"] = w->DockNode->ID;
                j["dockTabSelected"] = w->DockNode->SelectedTabId == w->TabId;
            }
            if (w->Viewport) j["viewport"] = w->Viewport->ID;
            out.push_back(std::move(j));
        }
        return out;
    }

    bool UiProbe::FocusWindow(const std::string& name)
    {
        ImGuiContext& g = *ImGui::GetCurrentContext();
        for (ImGuiWindow* w : g.Windows)
        {
            if ((w->Flags & ImGuiWindowFlags_ChildWindow) && !w->DockIsActive) continue;
            const std::string_view title(w->Name);
            if (title.size() >= name.size() && title.substr(title.size() - name.size()) == name)
            {
                ImGui::SetWindowFocus(w->Name);
                return true;
            }
        }
        return false;
    }

    std::string UiProbe::LayoutIni()
    {
        // SaveIniSettingsToMemory clears the pending imgui.ini autosave timer; keep it so a layout read does not
        // cancel saving a dock change the user just made.
        ImGuiContext& g = *ImGui::GetCurrentContext();
        const float timer = g.SettingsDirtyTimer;
        std::size_t size = 0;
        const char* ini = ImGui::SaveIniSettingsToMemory(&size);
        g.SettingsDirtyTimer = timer;
        return ini ? std::string(ini, size) : std::string{};
    }

    bool UiProbe::Screenshot(const std::filesystem::path& path, u32& outW, u32& outH, std::string& error)
    {
        HWND hwnd = static_cast<HWND>(ImGui::GetMainViewport()->PlatformHandleRaw);
        RECT rc{};
        if (!hwnd || !GetClientRect(hwnd, &rc) || rc.right <= 0 || rc.bottom <= 0)
        {
            error = "no editor window";
            return false;
        }
        // Windows.Graphics.Capture first: it reads the composed window, so it works occluded and with the display
        // off. PrintWindow is the fallback (older Windows); it returns white for an occluded Vulkan window.
        {
            std::vector<u8> rgba;
            u32 cw = 0, ch = 0;
            std::string wgcError;
            if (WindowCapture::Capture(hwnd, rgba, cw, ch, wgcError))
            {
                std::error_code ec;
                if (path.has_parent_path()) std::filesystem::create_directories(path.parent_path(), ec);
                if (!Image::SavePng(path, rgba.data(), cw, ch, 4))
                {
                    error = "cannot write " + path.string();
                    return false;
                }
                outW = cw; outH = ch;
                return true;
            }
            LH_LOG(Editor, warn, "UiProbe: {} - falling back to PrintWindow", wgcError);
        }

        const int w = rc.right, h = rc.bottom;
        HDC screen = GetDC(hwnd);
        HDC mem = CreateCompatibleDC(screen);
        HBITMAP bmp = CreateCompatibleBitmap(screen, w, h);
        HGDIOBJ old = SelectObject(mem, bmp);
        // PW_RENDERFULLCONTENT (2) captures a swapchain-presented (Vulkan) client area through DWM.
        const BOOL ok = PrintWindow(hwnd, mem, PW_CLIENTONLY | 0x2);

        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biWidth = w;
        bi.bmiHeader.biHeight = -h;   // top-down
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        std::vector<u8> bgra(static_cast<std::size_t>(w) * h * 4);
        const int lines = ok ? GetDIBits(mem, bmp, 0, h, bgra.data(), &bi, DIB_RGB_COLORS) : 0;

        SelectObject(mem, old);
        DeleteObject(bmp);
        DeleteDC(mem);
        ReleaseDC(hwnd, screen);
        if (lines != h)
        {
            error = "PrintWindow failed";
            return false;
        }
        for (std::size_t i = 0; i < bgra.size(); i += 4) { std::swap(bgra[i], bgra[i + 2]); bgra[i + 3] = 255; }

        std::error_code ec;
        if (path.has_parent_path()) std::filesystem::create_directories(path.parent_path(), ec);
        if (!Image::SavePng(path, bgra.data(), w, h, 4))
        {
            error = "cannot write " + path.string();
            return false;
        }
        outW = static_cast<u32>(w); outH = static_cast<u32>(h);
        return true;
    }
}
