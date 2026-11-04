#pragma once

#include "luth/core/types/LuthTypes.h"
#include "luth/core/FrameData.h"
#include "luth/platform/Window.h"
#include <vulkan/vulkan.h>
#include <vector>

namespace Luth
{
    // Thin wrapper around VkSwapchainKHR. Owns the surface, swapchain handle, image views, and
    // the deferred-rebuild flag that Present sets on OUT_OF_DATE. AcquireNextImage returns
    // UINT32_MAX when the caller should skip this frame (rebuild handled internally), giving
    // App::Run a clean retry path that doesn't break the pipelined frame counter.
    class VulkanSwapchain
    {
    public:
        VulkanSwapchain(void* windowHandle);
        ~VulkanSwapchain();

        void Init();
        void Recreate(u32 width, u32 height);
        void Cleanup();

        // Returns the image index, or UINT32_MAX to skip this frame (rebuild self-handled).
        u32 AcquireNextImage(VkSemaphore signalSemaphore);

        // Present runs one frame late: QueuePresent parks this frame's image and FlushPendingPresent hands it to the
        // presentation engine just before the next frame's first submit. vkQueuePresentKHR blocks until every GPU
        // submission queued ahead of it has finished (any queue), so presenting right after the submit stalled the
        // render stage for this frame's whole GPU time, with the GPU idle while the next frame recorded.
        // OUT_OF_DATE flags a deferred rebuild for next Acquire. see arch/frame-pipeline.md
        void QueuePresent(VkSemaphore waitSemaphore);
        void FlushPendingPresent();

        // Perf observability: last-frame CPU time spent in acquire / present. A large acquire
        // time means the CPU is stalling on the presentation engine (vsync / present-bound).
        static f64 GetLastAcquireMs();
        static f64 GetLastPresentMs();

        // Set before Init (LuthShot --present); unsupported requests fall back to Fifo. Static because
        // the swapchain is built from a raw window handle inside Renderer::Init, with no spec to thread.
        static void SetPreferredPresentMode(PresentMode mode);
        // Set before Init (LuthShot --present-sync): present in the submitting frame, the pre-deferral behaviour.
        static void SetSyncPresent(bool sync);

        VkFormat GetImageFormat() const { return m_ImageFormat; }
        VkExtent2D GetExtent() const { return m_Extent; }
        u32 GetImageCount() const { return (u32)m_Images.size(); }
        
        VkImageView GetImageView(u32 index) const { return m_ImageViews[index]; }
        VkImage GetImage(u32 index) const { return m_Images[index]; }

        u32 GetCurrentFrameIndex() const { return m_CurrentFrameIndex; }

    private:
        void CreateSurface();
        void CreateSwapchain(u32 width, u32 height);
        void CreateImageViews();

        void* m_WindowHandle;
        VkSurfaceKHR m_Surface = VK_NULL_HANDLE;
        VkSwapchainKHR m_Swapchain = VK_NULL_HANDLE;

        VkFormat m_ImageFormat;
        VkExtent2D m_Extent;

        std::vector<VkImage> m_Images;
        std::vector<VkImageView> m_ImageViews;

        u32 m_CurrentFrameIndex = 0; // Index of the image currently being rendered to

        VkResult PresentImage(VkSemaphore waitSemaphore, u32 imageIndex);

        // Parked present (render fiber). Deferral holds two images at once (the parked one + the next acquire), so
        // it needs imageCount >= minImageCount + 2 or the acquire could wait forever; otherwise present is direct.
        u32         m_PendingImage     = UINT32_MAX;
        VkSemaphore m_PendingSemaphore = VK_NULL_HANDLE;
        bool        m_CanDefer         = false;

        // Set by Present (render fiber); consumed by Acquire (main thread, V2).
        bool m_NeedsRebuild = false;
    };
}
