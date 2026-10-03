// Window capture through Windows.Graphics.Capture. PrintWindow(PW_RENDERFULLCONTENT) reads a window's DWM
// redirection surface, which a Vulkan flip-model swapchain does not keep: it returns white whenever the window is
// occluded or the monitor is off. Windows.Graphics.Capture reads the composed window content from DWM itself, so
// it works occluded and with the display asleep. Its own translation unit: the C++/WinRT headers are heavy and
// define names that clash with the editor's.

#include "lepch.h"
#include "luthien/control/WindowCapture.h"

#include <d3d11.h>
#include <dxgi1_2.h>
#include <dwmapi.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Metadata.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>

#include <chrono>
#include <thread>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "windowsapp.lib")

namespace Luth::WindowCapture
{
    namespace wgc = winrt::Windows::Graphics::Capture;
    namespace wdx = winrt::Windows::Graphics::DirectX;

    bool Capture(HWND hwnd, std::vector<u8>& rgba, u32& outW, u32& outH, std::string& error)
    {
        try
        {
            if (!wgc::GraphicsCaptureSession::IsSupported()) { error = "Windows.Graphics.Capture unsupported"; return false; }

            // No apartment init: C++/WinRT falls back to an implicit MTA, and joining one here would turn the
            // editor's main thread MTA for the session (shell file dialogs expect an STA).

            winrt::com_ptr<ID3D11Device> d3d;
            winrt::com_ptr<ID3D11DeviceContext> ctx;
            if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                         nullptr, 0, D3D11_SDK_VERSION, d3d.put(), nullptr, ctx.put())))
            {
                error = "D3D11CreateDevice failed";
                return false;
            }
            auto dxgi = d3d.as<IDXGIDevice>();
            winrt::com_ptr<::IInspectable> inspectable;
            winrt::check_hresult(CreateDirect3D11DeviceFromDXGIDevice(dxgi.get(), inspectable.put()));
            auto device = inspectable.as<wdx::Direct3D11::IDirect3DDevice>();

            auto interop = winrt::get_activation_factory<wgc::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
            wgc::GraphicsCaptureItem item{ nullptr };
            winrt::check_hresult(interop->CreateForWindow(hwnd, winrt::guid_of<wgc::GraphicsCaptureItem>(),
                                                          winrt::put_abi(item)));

            const auto size = item.Size();
            auto pool = wgc::Direct3D11CaptureFramePool::CreateFreeThreaded(
                device, wdx::DirectXPixelFormat::B8G8R8A8UIntNormalized, 1, size);
            auto session = pool.CreateCaptureSession(item);
            // No yellow capture border and no cursor in the image (both properties need a recent Windows build).
            if (winrt::Windows::Foundation::Metadata::ApiInformation::IsPropertyPresent(
                    L"Windows.Graphics.Capture.GraphicsCaptureSession", L"IsBorderRequired"))
                session.IsBorderRequired(false);
            if (winrt::Windows::Foundation::Metadata::ApiInformation::IsPropertyPresent(
                    L"Windows.Graphics.Capture.GraphicsCaptureSession", L"IsCursorCaptureEnabled"))
                session.IsCursorCaptureEnabled(false);
            session.StartCapture();

            wgc::Direct3D11CaptureFrame frame{ nullptr };
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
            while (!(frame = pool.TryGetNextFrame()) && std::chrono::steady_clock::now() < deadline)
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            if (!frame) { session.Close(); pool.Close(); error = "no frame from Windows.Graphics.Capture"; return false; }

            auto access = frame.Surface().as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
            winrt::com_ptr<ID3D11Texture2D> tex;
            winrt::check_hresult(access->GetInterface(winrt::guid_of<ID3D11Texture2D>(), tex.put_void()));

            D3D11_TEXTURE2D_DESC desc{};
            tex->GetDesc(&desc);
            desc.Usage = D3D11_USAGE_STAGING;
            desc.BindFlags = 0;
            desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            desc.MiscFlags = 0;
            winrt::com_ptr<ID3D11Texture2D> staging;
            winrt::check_hresult(d3d->CreateTexture2D(&desc, nullptr, staging.put()));
            ctx->CopyResource(staging.get(), tex.get());

            // The frame is the window's visible bounds; crop to its client area (no title bar or borders).
            RECT frameRect{}, client{};
            POINT origin{ 0, 0 };
            DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &frameRect, sizeof(frameRect));
            GetClientRect(hwnd, &client);
            ClientToScreen(hwnd, &origin);
            const int offX = (std::max)(0, static_cast<int>(origin.x - frameRect.left));
            const int offY = (std::max)(0, static_cast<int>(origin.y - frameRect.top));
            const int w = (std::min<int>)(client.right, static_cast<int>(desc.Width) - offX);
            const int h = (std::min<int>)(client.bottom, static_cast<int>(desc.Height) - offY);

            D3D11_MAPPED_SUBRESOURCE mapped{};
            winrt::check_hresult(ctx->Map(staging.get(), 0, D3D11_MAP_READ, 0, &mapped));
            rgba.resize(static_cast<std::size_t>((std::max)(w, 0)) * (std::max)(h, 0) * 4);
            for (int y = 0; y < h; ++y)
            {
                const u8* src = static_cast<const u8*>(mapped.pData) + static_cast<std::size_t>(y + offY) * mapped.RowPitch
                              + static_cast<std::size_t>(offX) * 4;
                u8* dst = rgba.data() + static_cast<std::size_t>(y) * w * 4;
                for (int x = 0; x < w; ++x)
                {
                    dst[x * 4 + 0] = src[x * 4 + 2];
                    dst[x * 4 + 1] = src[x * 4 + 1];
                    dst[x * 4 + 2] = src[x * 4 + 0];
                    dst[x * 4 + 3] = 255;
                }
            }
            ctx->Unmap(staging.get(), 0);
            frame.Close();
            session.Close();
            pool.Close();

            if (w <= 0 || h <= 0) { error = "empty capture"; return false; }
            outW = static_cast<u32>(w);
            outH = static_cast<u32>(h);
            return true;
        }
        catch (const winrt::hresult_error& e)
        {
            error = "Windows.Graphics.Capture: " + winrt::to_string(e.message());
            return false;
        }
    }
}
