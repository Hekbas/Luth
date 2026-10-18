#include "luthpch.h"
#include "luth/platform/WinWindow.h"
#include "luth/events/EventBus.h"
#include "luth/events/AppEvent.h"
#include "luth/events/KeyEvent.h"
#include "luth/events/MouseEvent.h"
#include "luth/events/FileDropEvent.h"
#include "luth/resources/FileSystem.h"

#include <backends/imgui_impl_glfw.h>
#include <imgui.h>
#include <stb/stb_image.h>

#ifdef _WIN32
#include <windows.h>
#include <dwmapi.h>
#pragma comment(lib, "dwmapi.lib")
#endif

namespace Luth
{
    namespace
    {
        // invariant: only forward to the ImGui GLFW backend once it is initialised. A runtime without the editor
        // (LuthShot) has no ImGui context, and a monitor change is broadcast to every process at once: forwarding it
        // dereferenced the backend's null data.
        bool ImGuiBackendLive() { return ImGui::GetCurrentContext() && ImGui::GetIO().BackendPlatformUserData; }
    }

    static void GLFW_ErrorCallback(int error, const char* description) {
        LH_CORE_ERROR("GLFW Error ({0}): {1}", error, description);
    }

    WinWindow::WinWindow(const WindowSpec& spec)
    {
        Init(spec);
    }

    WinWindow::~WinWindow()
    {
        Shutdown();
    }

    void WinWindow::Init(const WindowSpec& spec)
    {
        m_Data.Title = spec.Title;
        m_Data.Width = spec.Width;
        m_Data.Height = spec.Height;

        static bool s_GLFWInitialized = false;
        if (!s_GLFWInitialized) {
            bool init = glfwInit();
            LH_CORE_ASSERT(init, "Failed to initialize GLFW!");
            glfwSetErrorCallback(GLFW_ErrorCallback);
            s_GLFWInitialized = true;
        }

        // Set hints BEFORE creating the window
        glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
        glfwWindowHint(GLFW_RESIZABLE, GLFW_TRUE);
        glfwWindowHint(GLFW_VISIBLE, spec.Hidden ? GLFW_FALSE : GLFW_TRUE);

        GLFWmonitor* monitor = spec.Fullscreen ? glfwGetPrimaryMonitor() : nullptr;

        m_GLFWwindow = glfwCreateWindow((int)spec.Width, (int)spec.Height, spec.Title.c_str(), monitor, nullptr);

        if (!m_GLFWwindow) {
            LH_CORE_CRITICAL("Failed to create GLFW window!");
            glfwTerminate();
            return;
        }

        auto path = FileSystem::EngineAssetsPath("icons/image");
		SetWindowIcon(m_GLFWwindow, path);

        // Center on the primary monitor's work area (excludes the taskbar).
        if (!spec.Fullscreen) {
            if (GLFWmonitor* primary = glfwGetPrimaryMonitor()) {
                int mx, my, mw, mh;
                glfwGetMonitorWorkarea(primary, &mx, &my, &mw, &mh);
                int ww, wh;
                glfwGetWindowSize(m_GLFWwindow, &ww, &wh);
                glfwSetWindowPos(m_GLFWwindow, mx + (mw - ww) / 2, my + (mh - wh) / 2);
            }
        }

        glfwSetWindowUserPointer(m_GLFWwindow, &m_Data);

        glfwSetWindowSizeCallback(m_GLFWwindow, [](GLFWwindow* window, int width, int height) {
            WindowData& data = *(WindowData*)glfwGetWindowUserPointer(window);
            data.Width = width;
            data.Height = height;
            EventBus::Enqueue<WindowResizeEvent>(BusType::MainThread, width, height);
        });

        glfwSetWindowCloseCallback(m_GLFWwindow, [](GLFWwindow* window) {
            WindowData& data = *(WindowData*)glfwGetWindowUserPointer(window);
            EventBus::Enqueue<WindowCloseEvent>(BusType::MainThread);
        });

        glfwSetDropCallback(m_GLFWwindow, [](GLFWwindow* window, int count, const char** paths) {
            WindowData& data = *(WindowData*)glfwGetWindowUserPointer(window);
            std::vector<std::filesystem::path> files;
            for (int i = 0; i < count; i++) files.emplace_back(paths[i]);
            EventBus::Enqueue<FileDropEvent>(BusType::MainThread, std::move(files));
        });

        // ---- Centralized Input Callbacks ----

        glfwSetKeyCallback(m_GLFWwindow, [](GLFWwindow* window, int key, int scancode, int action, int mods) {
            if (ImGuiBackendLive()) ImGui_ImplGlfw_KeyCallback(window, key, scancode, action, mods);

            // Dispatch to the engine even when ImGui captures: global hotkeys (F11, Alt+F4) must be able to
            // override UI. Handlers filter with ImGui::GetIO().WantCaptureKeyboard where needed.
            
            switch (action) {
                case GLFW_PRESS:    EventBus::Enqueue<KeyPressedEvent>(BusType::MainThread, key, 0); break;
                case GLFW_RELEASE:  EventBus::Enqueue<KeyReleasedEvent>(BusType::MainThread, key); break;
                case GLFW_REPEAT:   EventBus::Enqueue<KeyPressedEvent>(BusType::MainThread, key, 1); break;
            }
        });

        glfwSetMouseButtonCallback(m_GLFWwindow, [](GLFWwindow* window, int button, int action, int mods) {
            if (ImGuiBackendLive()) ImGui_ImplGlfw_MouseButtonCallback(window, button, action, mods);
            
            switch (action) {
                case GLFW_PRESS:    EventBus::Enqueue<MouseButtonPressedEvent>(BusType::MainThread, button); break;
                case GLFW_RELEASE:  EventBus::Enqueue<MouseButtonReleasedEvent>(BusType::MainThread, button); break;
            }
        });

        glfwSetScrollCallback(m_GLFWwindow, [](GLFWwindow* window, double xOffset, double yOffset) {
            if (ImGuiBackendLive()) ImGui_ImplGlfw_ScrollCallback(window, xOffset, yOffset);
            EventBus::Enqueue<MouseScrolledEvent>(BusType::MainThread, (float)xOffset, (float)yOffset);
        });

        glfwSetCursorPosCallback(m_GLFWwindow, [](GLFWwindow* window, double xPos, double yPos) {
            if (ImGuiBackendLive()) ImGui_ImplGlfw_CursorPosCallback(window, xPos, yPos);
            EventBus::Enqueue<MouseMovedEvent>(BusType::MainThread, (float)xPos, (float)yPos);
        });

        glfwSetCharCallback(m_GLFWwindow, [](GLFWwindow* window, unsigned int keycode) {
            if (ImGuiBackendLive()) ImGui_ImplGlfw_CharCallback(window, keycode);
            EventBus::Enqueue<KeyTypedEvent>(BusType::MainThread, keycode);
        });

        // Forward other necessary callbacks to ImGui
        glfwSetWindowFocusCallback(m_GLFWwindow, [](GLFWwindow* window, int focused) {
            if (ImGuiBackendLive()) ImGui_ImplGlfw_WindowFocusCallback(window, focused);
        });
        glfwSetCursorEnterCallback(m_GLFWwindow, [](GLFWwindow* window, int entered) {
            if (ImGuiBackendLive()) ImGui_ImplGlfw_CursorEnterCallback(window, entered);
        });
        glfwSetMonitorCallback([](GLFWmonitor* monitor, int event) {
            if (ImGuiBackendLive()) ImGui_ImplGlfw_MonitorCallback(monitor, event);
        });

        LH_CORE_INFO("Created window '{0}' ({1}x{2})", spec.Title, spec.Width, spec.Height);
    }

    void WinWindow::Shutdown()
    {
        if (m_GLFWwindow) {
            glfwDestroyWindow(m_GLFWwindow);
            LH_CORE_INFO("Destroyed window '{0}'", m_Data.Title);
            m_GLFWwindow = nullptr;
        }
    }

    void WinWindow::OnUpdate()
    {
        glfwPollEvents();
    }

    void WinWindow::SetVSync(bool enabled)
    {
        m_Data.VSync = enabled;
        // VSync is handled via Swapchain present mode
    }

    void WinWindow::ToggleFullscreen()
    {
        m_Data.Fullscreen = !m_Data.Fullscreen;

        if (m_Data.Fullscreen) {
            GLFWmonitor* monitor = glfwGetPrimaryMonitor();
            const GLFWvidmode* mode = glfwGetVideoMode(monitor);
            glfwSetWindowMonitor(m_GLFWwindow, monitor, 0, 0, mode->width, mode->height, mode->refreshRate);
        }
        else {
            glfwSetWindowMonitor(m_GLFWwindow, nullptr, 100, 100, (int)m_Data.Width, (int)m_Data.Height, 0);
        }
    }

    bool WinWindow::IsMinimized()
    {
        return glfwGetWindowAttrib(m_GLFWwindow, GLFW_ICONIFIED);
    }

    void WinWindow::SetWindowColors(const Vec3& caption, const Vec3& border, const Vec3& text)
    {
        HWND hwnd = glfwGetWin32Window(m_GLFWwindow);

        // DWM caption/border/text color attributes require Windows 10 build 1903+.
        if (WINVER >= 0x0A00)
        {
            COLORREF captionColor = RGB(caption.x, caption.y, caption.z);
            DwmSetWindowAttribute(hwnd, DWMWA_CAPTION_COLOR, &captionColor, sizeof(captionColor));

            COLORREF borderColor = RGB(border.x, border.y, border.z);
            DwmSetWindowAttribute(hwnd, DWMWA_BORDER_COLOR, &borderColor, sizeof(borderColor));

            COLORREF textColor = RGB(text.x, text.y, text.z);
            DwmSetWindowAttribute(hwnd, DWMWA_TEXT_COLOR, &textColor, sizeof(textColor));
        }
        else
        {
            // Pre-1903 Windows: no DWM color attributes; leave system defaults.
        }
    }

    void WinWindow::SetWindowIcon(GLFWwindow* window, fs::path iconPath)
    {
        std::vector<int> sizes = { 16, 24, 32, 48, 64, 96, 128, 256 };
        std::vector<GLFWimage> icons;

        for (int size : sizes) {
            std::string fullPath = iconPath.string() + "Luth" + std::to_string(size) + ".png";
            GLFWimage icon;
            icon.pixels = stbi_load(fullPath.c_str(), &icon.width, &icon.height, 0, 4);
            if (icon.pixels) { 
                icons.push_back(icon);
            }
        }

        if (!icons.empty()) {
            glfwSetWindowIcon(window, icons.size(), icons.data());
        }

        // GLFW copies the icon data, so the stb buffers can be freed immediately.
        for (auto& icon : icons) {
            stbi_image_free(icon.pixels);
        }
    }
}
