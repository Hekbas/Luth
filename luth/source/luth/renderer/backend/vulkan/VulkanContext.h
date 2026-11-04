#pragma once

#include "luth/core/types/LuthTypes.h"
#include "luth/core/FrameData.h"
#include "luth/jobs/SpinLock.h"
#include <vulkan/vulkan.h>
#include <vector>
#include <functional>
#include <deque>
#include <mutex>
#include "luth/renderer/backend/vulkan/VulkanDescriptors.h"
#include "luth/renderer/backend/vulkan/GpuTracy.h"
#include "luth/renderer/rendergraph/RenderResourceCache.h"

// Forward declare VMA types to avoid including the huge header here
typedef struct VmaAllocator_T* VmaAllocator;

namespace Luth
{
    // Singleton context holding the VkInstance, VkDevice, queues, VMA allocator, surface, the
    // global bindless descriptor set, the RenderGraph resource cache, and the deletion queues
    // that subsystems push retired GPU resources into. Created by VulkanBackend::Init; shared
    // across every backend module that needs raw Vulkan handles.
    class VulkanContext
    {
    public:
        static void Init(void* windowHandle);
        static void Shutdown();
        static VulkanContext& Get();

        // Device-level KHR ray-tracing entry points loaded by LoadRayTracingFunctions.
        // Populated at CreateLogicalDevice time; any null pointer is a fatal CRITICAL log
        // because RT-mandatory means missing fps are not a soft-fail.
        struct RtFunctions
        {
            PFN_vkCreateAccelerationStructureKHR        vkCreateAccelerationStructureKHR        = nullptr;
            PFN_vkDestroyAccelerationStructureKHR       vkDestroyAccelerationStructureKHR       = nullptr;
            PFN_vkGetAccelerationStructureBuildSizesKHR vkGetAccelerationStructureBuildSizesKHR = nullptr;
            PFN_vkCmdBuildAccelerationStructuresKHR     vkCmdBuildAccelerationStructuresKHR     = nullptr;
            PFN_vkGetAccelerationStructureDeviceAddressKHR vkGetAccelerationStructureDeviceAddressKHR = nullptr;
            PFN_vkCreateRayTracingPipelinesKHR          vkCreateRayTracingPipelinesKHR          = nullptr;
            PFN_vkGetRayTracingShaderGroupHandlesKHR    vkGetRayTracingShaderGroupHandlesKHR    = nullptr;
            PFN_vkCmdTraceRaysKHR                       vkCmdTraceRaysKHR                       = nullptr;
        };

        // VK_NV_device_diagnostic_checkpoints: optional NV-only diagnostic. Enabled when the
        // physical device advertises the extension; otherwise both pointers stay null and call
        // sites no-op. Used to localize the failing GPU command after VK_ERROR_DEVICE_LOST.
        struct CheckpointFunctions
        {
            PFN_vkCmdSetCheckpointNV         vkCmdSetCheckpointNV         = nullptr;
            PFN_vkGetQueueCheckpointDataNV   vkGetQueueCheckpointDataNV   = nullptr;
        };

        // VK_EXT_debug_utils: object names + cmd labels for RenderDoc/Nsight/Aftermath; null no-op when off.
        struct DebugUtilsFunctions
        {
            PFN_vkSetDebugUtilsObjectNameEXT vkSetDebugUtilsObjectNameEXT = nullptr;
            PFN_vkCmdBeginDebugUtilsLabelEXT vkCmdBeginDebugUtilsLabelEXT = nullptr;
            PFN_vkCmdEndDebugUtilsLabelEXT   vkCmdEndDebugUtilsLabelEXT   = nullptr;
        };

        VkInstance GetInstance() const { return m_Instance; }
        VkPhysicalDevice GetPhysicalDevice() const { return m_PhysicalDevice; }
        VkDevice GetDevice() const { return m_Device; }
        VmaAllocator GetAllocator() const { return m_Allocator; }
        const VkPhysicalDeviceProperties& GetPhysicalDeviceProperties() const { return m_PhysicalDeviceProperties; }
        // True iff pipelineStatisticsQuery + inheritedQueries were both available and enabled at device creation.
        bool SupportsPipelineStats() const { return m_PipelineStatsSupported; }
        const RtFunctions& GetRtFn() const { return m_RtFn; }
        const CheckpointFunctions& GetCheckpointFn() const { return m_CheckpointFn; }
        const DebugUtilsFunctions& GetDebugUtilsFn() const { return m_DebugUtilsFn; }
        bool HasCheckpoints() const { return m_CheckpointFn.vkCmdSetCheckpointNV != nullptr; }
        bool HasMemoryBudget() const { return m_MemoryBudgetAvailable; }
        const VkPhysicalDeviceRayTracingPipelinePropertiesKHR&    GetRtPipelineProperties() const { return m_RtPipelineProperties; }
        const VkPhysicalDeviceAccelerationStructurePropertiesKHR& GetAsProperties()         const { return m_AsProperties; }
        // UBO descriptor base offsets (and size) must satisfy this when sub-allocating from a tagged page.
        u64 GetMinUniformBufferAlignment() const { return m_PhysicalDeviceProperties.limits.minUniformBufferOffsetAlignment; }
        BindlessDescriptorSet& GetBindlessSet() { return m_BindlessSet; }
        RG::RenderResourceCache& GetResourceCache() { return m_ResourceCache; }

        // Queue access: graphics is always present; compute/transfer alias to graphics on single-family GPUs.
        VkQueue GetGraphicsQueue() const { return m_GraphicsQueue; }
        VkQueue GetComputeQueue()  const { return m_ComputeQueue;  }
        VkQueue GetTransferQueue() const { return m_TransferQueue; }
        u32 GetGraphicsFamily() const { return m_GraphicsFamily; }
        u32 GetComputeFamily()  const { return m_ComputeFamily;  }
        u32 GetTransferFamily() const { return m_TransferFamily; }
        bool IsAsyncCompute()   const { return m_ComputeIsAsync;  }
        bool IsAsyncTransfer()  const { return m_TransferIsAsync; }

        // Tracy GPU profiling contexts: one per queue; compute aliases graphics when not async-compute.
        GpuTracyCtx GetGraphicsTracyCtx() const { return m_GraphicsTracyCtx; }
        GpuTracyCtx GetComputeTracyCtx()  const { return m_ComputeTracyCtx; }

        // Deduped {graphics, compute, transfer} family list for VK_SHARING_MODE_CONCURRENT resource creation.
        // Single-family layouts collapse to size 1; callers should fall back to EXCLUSIVE in that case.
        const std::vector<u32>& GetConcurrentFamilyIndices() const { return m_ConcurrentFamilyIndices; }

        // Apply CONCURRENT sharing across all in-use queue families. When the deduped set is size 1, leaves the
        // create-info at the caller's default (typically EXCLUSIVE); CONCURRENT with one family is spec UB.
        // See docs/development/arch/multi-queue.md for the per-resource opt-in policy.
        void ApplyConcurrentSharing(VkBufferCreateInfo& info) const;
        void ApplyConcurrentSharing(VkImageCreateInfo&  info) const;

        // Manual memory-type lookup for the rare non-VMA allocation path.
        u32 FindMemoryType(u32 typeFilter, VkMemoryPropertyFlags properties);

        // Submits on the graphics queue and blocks on a fence. Main thread only, outside the stages; a call from a
        // job-system worker counts as a validation error. see arch/multi-queue.md "Blocking submit paths"
        void ImmediateSubmit(std::function<void(VkCommandBuffer)>&& function);

        // First-use commands of a new image (its initial clear and layout), recorded into the next graphics work instead
        // of a submit of their own: a view's graphics-A primary, or ahead of an ImmediateSubmit. `record` runs later, so
        // it captures by value. An image destroyed before that cancels its entry.
        void DeferImageInit(VkImage image, std::function<void(VkCommandBuffer)>&& record);
        void CancelImageInit(VkImage image);
        void RecordImageInits(VkCommandBuffer cmd);
        // Submits and waits when any are queued. For work that goes to the graphics queue outside the frame's primaries
        // and reads images made since (ImGui's detached windows, the inspector preview). Main thread only.
        void FlushImageInits();

        // Thread-safe queue submission. Per-queue mutex guards the kernel syscall (vkQueueSubmit*); this is the
        // documented case where std::mutex is correct on a hot path per arch/memory.md (exceeds SpinLock contract).
        bool Submit(const VkSubmitInfo& submitInfo, VkFence fence);
        bool Submit2(const VkSubmitInfo2& submitInfo, VkFence fence);          // Alias of SubmitGraphics2; back-compat.
        bool SubmitGraphics2(const VkSubmitInfo2& submitInfo, VkFence fence);
        bool SubmitCompute2 (const VkSubmitInfo2& submitInfo, VkFence fence);
        bool SubmitTransfer2(const VkSubmitInfo2& submitInfo, VkFence fence);
        VkResult Present(const VkPresentInfoKHR& presentInfo);

        // Safe Resource Deletion
        void PushDeletion(std::function<void()>&& function);
        void FlushDeletionQueue();
        void FlushAllDeletionQueues();

        // On VK_ERROR_DEVICE_LOST from any submit: dump the last checkpoint per queue to the log.
        // Idempotent: only fires once per process lifetime; subsequent calls are no-ops.
        // No-op when VK_NV_device_diagnostic_checkpoints isn't enabled on this device.
        void DumpCheckpointsOnDeviceLost(const char* originLabel);

        // Called by RendererAPI
        void SetCurrentFrameIndex(u32 index) { m_CurrentFrameIndex = index; }

        // VK_EXT_debug_utils tag: validation / RenderDoc / Nsight / Aftermath print `name` alongside
        // the raw handle. No-op when debug-utils is off. Core takes a raw handle + type; typed overloads
        // cover the common objects so call sites stay terse.
        static void SetDebugName(u64 objectHandle, VkObjectType type, const char* name);
        static void SetDebugName(VkImage h, const char* name);
        static void SetDebugName(VkImageView h, const char* name);
        static void SetDebugName(VkBuffer h, const char* name);
        static void SetDebugName(VkPipeline h, const char* name);
        static void SetDebugName(VkDescriptorSet h, const char* name);
        static void SetDebugName(VkAccelerationStructureKHR h, const char* name);

        // Validation-layer ERROR messages since process start. The harness fails a run on any, because a
        // capture rendered through invalid API usage measures undefined behaviour, not the renderer.
        static u32  ValidationErrorCount();
        // An engine-side check the layer cannot make (or makes unreliably) counts as a validation error.
        static void ReportValidationError(const char* what);
        bool        ValidationEnabled() const { return m_EnableValidationLayers; }
        // LUTH_VALIDATION token "blasprobe" (Debug): TlasBuilder feeds one destroyed BLAS to its stale-reference check.
        bool        StaleBlasProbe() const { return m_ValTiers.blasProbe; }

    private:
        void SubmitAndWait(const std::function<void(VkCommandBuffer)>& function);
        void CreateInstance();
        void SetupDebugMessenger();
        void PickPhysicalDevice();
        void CreateLogicalDevice();
        void LoadRayTracingFunctions();
        void LoadCheckpointFunctions();
        void LoadDebugUtilsFunctions();
        void InitAllocator();
        void InitGpuProfilerContexts();
        void ShutdownGpuProfilerContexts();

        // Validation layers gated by LUTH_ENABLE_VALIDATION (luth/core/BuildConfig.h).
        // Default: on in Debug, off in Release/Dist. Override per-config or via the LUTH_VALIDATION env.
        bool CheckValidationLayerSupport();
        // Resolve LUTH_VALIDATION -> m_EnableValidationLayers + m_ValTiers (any-build runtime opt-in).
        // see arch/gpu-crash-debugging.md
        void ResolveValidationConfig();
        std::vector<const char*> m_ValidationLayers = { "VK_LAYER_KHRONOS_validation" };
        bool m_EnableValidationLayers = (LUTH_ENABLE_VALIDATION != 0);

        // Feature tiers selected by LUTH_VALIDATION; core is always implied when validation is on.
        struct ValidationTiers { bool sync=false, gpuav=false, bestPractices=false, rtValidation=false, uncapped=false,
                                 asBuilds=false, blasProbe=false; };
        ValidationTiers m_ValTiers{};

        VkInstance m_Instance = VK_NULL_HANDLE;
        VkDebugUtilsMessengerEXT m_DebugMessenger = VK_NULL_HANDLE;
        VkPhysicalDevice m_PhysicalDevice = VK_NULL_HANDLE;
        VkPhysicalDeviceProperties m_PhysicalDeviceProperties;
        VkPhysicalDeviceRayTracingPipelinePropertiesKHR    m_RtPipelineProperties{};
        VkPhysicalDeviceAccelerationStructurePropertiesKHR m_AsProperties{};
        VkDevice m_Device = VK_NULL_HANDLE;
        RtFunctions m_RtFn{};
        CheckpointFunctions m_CheckpointFn{};
        DebugUtilsFunctions m_DebugUtilsFn{};
        bool m_CheckpointsAvailable = false;
        bool m_MemoryBudgetAvailable = false;
        bool m_PipelineStatsSupported = false;  // pipelineStatisticsQuery + inheritedQueries both enabled
        
        // Queue handles. Compute/transfer alias to graphics when no distinct family exists; callers route through
        // SubmitCompute2/SubmitTransfer2 regardless, so the alias is invisible at the call site. Each queue has its
        // own mutex (vkQueueSubmit2 is a kernel syscall; std::mutex is the right primitive here, see arch/memory.md).
        VkQueue m_GraphicsQueue = VK_NULL_HANDLE;
        VkQueue m_ComputeQueue  = VK_NULL_HANDLE;
        VkQueue m_TransferQueue = VK_NULL_HANDLE;
        GpuTracyCtx m_GraphicsTracyCtx = nullptr;  // graphics-queue Tracy GPU context
        GpuTracyCtx m_ComputeTracyCtx  = nullptr;  // async-compute context; aliases graphics on single-family GPUs
        std::mutex m_QueueMutex;
        std::mutex m_ComputeQueueMutex;
        std::mutex m_TransferQueueMutex;
        u32 m_GraphicsFamily = (u32)-1;
        u32 m_ComputeFamily  = (u32)-1;
        u32 m_TransferFamily = (u32)-1;
        bool m_ComputeIsAsync  = false;  // true iff compute family distinct from graphics
        bool m_TransferIsAsync = false;  // true iff transfer family distinct from graphics
        std::vector<u32> m_ConcurrentFamilyIndices;  // Deduped list; used for CONCURRENT sharing-mode resources.
        std::mutex m_CommandPoolMutex;
        VkCommandPool m_CommandPool = VK_NULL_HANDLE;
        BindlessDescriptorSet m_BindlessSet;
        RG::RenderResourceCache m_ResourceCache;

        VmaAllocator m_Allocator = VK_NULL_HANDLE;
        void* m_WindowHandle = nullptr; // Raw GLFW window handle

        // Per-frame ring; resource dtors push from any thread (V1 SpinLock; push/swap stays under <100 cycles).
        struct DeletionQueue { std::deque<std::function<void()>> deletors; };
        DeletionQueue m_DeletionQueues[MAX_FRAMES_IN_FLIGHT];
        SpinLock m_DeletionLock;

        struct ImageInit { VkImage image; std::function<void(VkCommandBuffer)> record; };
        std::vector<ImageInit> m_ImageInits;
        SpinLock m_ImageInitLock;
        u32 m_CurrentFrameIndex = 0;
    };
}
