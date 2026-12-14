#include "luthpch.h"
#include "luth/renderer/subsystems/AutoExposureSubsystem.h"
#include "luth/renderer/RenderPipeline.h"
#include "luth/renderer/Renderer.h"
#include "luth/renderer/PhotometricUnits.h"
#include "luth/renderer/shader/ShaderLibrary.h"
#include "luth/renderer/backend/vulkan/VulkanContext.h"
#include "luth/renderer/backend/vulkan/VulkanComputePipeline.h"
#include "luth/scene/systems/RenderingSystem.h"
#include "luth/core/FrameData.h"
#include "luth/core/RenderSnapshot.h"
#include "luth/core/time/Time.h"
#include "luth/memory/GPUTaggedPageAllocator.h"

#include <cstring>

namespace Luth
{
    namespace
    {
        // The per-view buffer: ExposureState (exposure_adapt.slang), then the histogram's counts and position sums.
        constexpr u32 k_Bins        = 256;
        constexpr u64 k_CountsAt    = 64;
        constexpr u64 k_CountsBytes = 2u * k_Bins * sizeof(u32);
        constexpr u64 k_BufferBytes = k_CountsAt + k_CountsBytes;

        // log2 nits covered. Anything brighter or darker counts as the end bin.
        constexpr f32 k_MinLog2 = -14.0f, k_MaxLog2 = 22.0f;
        constexpr f32 k_BinsPerStop = f32(k_Bins) / (k_MaxLog2 - k_MinLog2);

        // Readings sit behind the clamp counters of the same ring slot (common/clamp_stats.slang uses the first 80 B).
        constexpr u64 k_ReadbackAt = 128;
        static_assert(k_ReadbackAt + sizeof(AutoExposure::Readback) <= ViewResources::kClampStatsSlotBytes);

        struct HistogramPC
        {
            u64 counts;
            f32 invPreExposure;
            f32 minLog2;
            f32 binsPerStop;
            u32 _pad;
        };
        static_assert(sizeof(HistogramPC) == 24, "HistogramPC must match exposure_histogram.slang");

        struct AdaptPC
        {
            u64 state, counts, readback;
            f32 minLog2, binsPerStop;
            f32 lowFraction, highFraction;
            f32 log2MidGrey, bias;
            f32 minEV, maxEV, fallbackEV;
            f32 blendUp, blendDown;
            f32 displayGain;
            u32 flags;
            u32 renderIndex;
        };
        static_assert(sizeof(AdaptPC) == 80, "AdaptPC must match exposure_adapt.slang");

        constexpr u32 k_Snap = 1u, k_Void = 2u;   // AdaptPC::flags

        // A capture with a frozen clock shows the settled exposure: no time passes for the eye to adapt in.
        bool ClockFrozen()
        {
            return Time::IsFixedDelta() && Renderer::GetFrameData()->RenderFrame().Params.DeltaTime <= 0.0f;
        }

        u64 Address(const Memory::GPUSubRegion& r)
        {
            if (!r.buffer) return 0;
            VkBufferDeviceAddressInfo info{ VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO };
            info.buffer = r.buffer;
            return vkGetBufferDeviceAddress(VulkanContext::Get().GetDevice(), &info) + r.offset;
        }

        const AutoExposure::Readback* Slot(const ViewResources& vr, u32 slot)
        {
            if (!vr.clampStats.mappedPtr) return nullptr;
            return reinterpret_cast<const AutoExposure::Readback*>(static_cast<const u8*>(vr.clampStats.mappedPtr)
                   + u64(slot) * ViewResources::kClampStatsSlotBytes + k_ReadbackAt);
        }

        u32 FrameSlot()
        {
            return static_cast<u32>(Renderer::GetFrameData()->GetRenderFrameIndex()) % MAX_FRAMES_IN_FLIGHT;
        }

        std::unique_ptr<VKComputePipeline> Build(const std::vector<u32>& spv, VkDescriptorSetLayout layout, u32 pcBytes)
        {
            if (spv.empty()) return nullptr;
            std::vector<VkDescriptorSetLayout> layouts;
            if (layout) layouts.push_back(layout);
            return std::make_unique<VKComputePipeline>(spv, layouts,
                std::vector<VkPushConstantRange>{ { VK_SHADER_STAGE_COMPUTE_BIT, 0, pcBytes } });
        }
    }

    void AutoExposureSubsystem::Init(RenderPipeline& pipeline)
    {
        LH_PROFILE_FUNCTION();
        m_Pipeline = &pipeline;
        if (auto sh = ShaderLibrary::LoadEngine("shaders/exposure_histogram.slang")) m_HistogramSpv = sh->GetSpirV();
        if (auto sh = ShaderLibrary::LoadEngine("shaders/exposure_adapt.slang"))     m_AdaptSpv     = sh->GetSpirV();
        if (m_HistogramSpv.empty() || m_AdaptSpv.empty())
            LH_LOG(Renderer, error, "AutoExposureSubsystem: failed to load exposure_histogram/adapt.slang");
        BuildPipelines();
    }

    // invariant: PostProcessSubsystem is initialised first. The histogram reads the post chain's source through the
    // bloom prefilter's set (b0), which UpdateBloomCompositeInput rebinds every frame.
    void AutoExposureSubsystem::BuildPipelines()
    {
        m_HistogramPipeline = Build(m_HistogramSpv, m_Pipeline->GetPostProcess().GetBloomComputeLayout(), sizeof(HistogramPC));
        m_AdaptPipeline     = Build(m_AdaptSpv, VK_NULL_HANDLE, sizeof(AdaptPC));
    }

    bool AutoExposureSubsystem::OnShaderReloaded(const std::string& name, const std::vector<u32>& spv)
    {
        if (!m_Pipeline) return false;
        if (name == "exposure_histogram.slang")  m_HistogramSpv = spv;
        else if (name == "exposure_adapt.slang") m_AdaptSpv     = spv;
        else return false;
        if (m_HistogramPipeline) VulkanContext::Get().PushDeletion([p = m_HistogramPipeline.release()]() { delete p; });
        if (m_AdaptPipeline)     VulkanContext::Get().PushDeletion([p = m_AdaptPipeline.release()]()     { delete p; });
        BuildPipelines();
        return true;
    }

    void AutoExposureSubsystem::Shutdown()
    {
        m_HistogramPipeline.reset();
        m_AdaptPipeline.reset();
    }

    f32 AutoExposureSubsystem::Resolve(ViewResources& vr, const SceneEnvironment::Exposure& settings)
    {
        LH_PROFILE_FUNCTION();
        vr.autoExposure = settings.IsAuto() && m_HistogramPipeline && m_AdaptPipeline && vr.clampStats.mappedPtr;
        if (vr.autoExposure && vr.exposureBufferTag == 0)
        {
            vr.exposureBufferTag = m_Pipeline->GetRestir().NextReservoirTag();
            vr.exposureBuffer = Memory::GPUTaggedPageAllocator::Get().AllocateLargeTaggedDeviceLocal(vr.exposureBufferTag, k_BufferBytes, 16);
            vr.autoExposure = vr.exposureBuffer.buffer != VK_NULL_HANDLE;
            vr.exposureStateVoid = true;
        }
        if (!vr.autoExposure)
        {
            vr.preExposureStep = {};   // Auto starts over from the manual value
            vr.exposureStateVoid = true;
            return settings.ev100;
        }

        const bool reset = !vr.history.Valid(HistoryChannel::Exposure);
        const bool fresh = (vr.history.Reasons() & (HistoryReset::Created | HistoryReset::Scene)) != 0;
        const f32 before = vr.preExposureStep.ev;
        const f32 tolerance = !m_Pipeline->ViewPathTraced() ? AutoExposure::k_Step
                            : ClockFrozen() ? AutoExposure::k_PathTraceFrozenTolerance : AutoExposure::k_PathTraceTolerance;
        AutoExposure::Step(vr.preExposureStep, settings, Slot(vr, FrameSlot()), vr.history.RenderIndex(), reset, fresh, tolerance);
        if (vr.preExposureStep.ev != before)
            LH_LOG(Renderer, trace, "Auto exposure: view {} pre-exposes for EV100 {:.1f} (eye {:.2f})", vr.id, vr.preExposureStep.ev,
                   vr.preExposureStep.eye);
        return vr.preExposureStep.ev;
    }

    RG::BufferHandle AutoExposureSubsystem::AddPasses(RG::RenderGraph& rg, RG::ResourceHandle hdr, bool meter)
    {
        LH_PROFILE_FUNCTION();
        ViewResources* vr = m_Pipeline->GetCurrentViewResources();
        if (!vr || !vr->autoExposure || !hdr.IsValid()) return {};
        vr->history.Written(HistoryChannel::Exposure);

        const auto& frame = Renderer::GetFrameData()->RenderFrame();
        const SceneEnvironment::Exposure& s = frame.Snapshot.environment.exposure;
        const f32 dt  = frame.Params.DeltaTime;
        const f32 pre = vr->exposure.preExposure;
        const u32 slot = FrameSlot();
        const u64 base = Address(vr->exposureBuffer);

        HistogramPC hpc{};
        hpc.counts         = base + k_CountsAt;
        hpc.invPreExposure = 1.0f / pre;
        hpc.minLog2        = k_MinLog2;
        hpc.binsPerStop    = k_BinsPerStop;

        AdaptPC apc{};
        apc.state        = base;
        apc.counts       = hpc.counts;
        apc.readback     = Address(vr->clampStats) + u64(slot) * ViewResources::kClampStatsSlotBytes + k_ReadbackAt;
        apc.minLog2      = k_MinLog2;
        apc.binsPerStop  = k_BinsPerStop;
        apc.lowFraction  = Math::Clamp(s.lowPercent * 0.01f, 0.0f, 0.99f);
        apc.highFraction = Math::Clamp(s.highPercent * 0.01f, apc.lowFraction + 0.01f, 1.0f);
        apc.log2MidGrey  = std::log2(Units::kMeterMidGrey * 1.2f);
        apc.bias         = s.bias;
        apc.minEV        = std::min(s.minEV100, s.maxEV100);
        apc.maxEV        = std::max(s.minEV100, s.maxEV100);
        apc.fallbackEV   = vr->preExposureStep.eye;
        apc.blendUp      = 1.0f - std::exp(-dt * std::max(s.speedUp, 0.0f));
        apc.blendDown    = 1.0f - std::exp(-dt * std::max(s.speedDown, 0.0f));
        apc.displayGain  = std::exp2(m_Pipeline->GetSystem().GetPostProcessSettings().exposureCompensation) / (1.2f * pre);
        apc.flags        = (vr->preExposureStep.settling || ClockFrozen() ? k_Snap : 0u)
                         | (vr->preExposureStep.fresh || vr->exposureStateVoid ? k_Void : 0u);
        vr->exposureStateVoid = false;
        apc.renderIndex  = static_cast<u32>(vr->history.RenderIndex());

        // The last reader was the previous frame's composite.
        RG::BufferDesc desc;
        desc.name = "ExposureState";
        desc.size = k_BufferBytes;
        RG::BufferHandle h = rg.ImportBuffer(desc, (void*)vr->exposureBuffer.buffer, RG::ResourceState::FragmentStorageRead);

        struct PassData { RG::ResourceHandle src; RG::BufferHandle buf; };
        rg.AddComputePass<PassData>("ExposureClear",
            [&](PassData& d, RG::RenderPassBuilder& b) { d.buf = h = b.WriteBufferTransfer(h); },
            [buf = vr->exposureBuffer](PassData&, RG::RenderPassContext& ctx) {
                vkCmdFillBuffer(ctx.commandBuffer, buf.buffer, buf.offset + k_CountsAt, k_CountsBytes, 0u);
            });

        if (meter)
        {
            const auto& src = vr->postInput ? vr->postInput : m_Pipeline->GetCurrentView()->targets->GetSceneColor();
            const u32 gx = (src->GetWidth() + 15) / 16, gy = (src->GetHeight() + 15) / 16;
            rg.AddComputePass<PassData>("ExposureHistogram",
                [&](PassData& d, RG::RenderPassBuilder& b) {
                    d.src = b.ReadStorageImage(hdr);
                    d.buf = b.ReadBuffer(h);   // atomics read what the clear wrote
                    d.buf = h = b.WriteBuffer(h);
                },
                [this, hpc, gx, gy, set = vr->bloomPrefilterDescSet[slot]](PassData&, RG::RenderPassContext& ctx) {
                    VkCommandBuffer cmd = ctx.commandBuffer;
                    // The graph's barriers make the clear visible to reads only; the atomics also write.
                    VkMemoryBarrier2 mb{ VK_STRUCTURE_TYPE_MEMORY_BARRIER_2 };
                    mb.srcStageMask  = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
                    mb.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
                    mb.dstStageMask  = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
                    mb.dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
                    VkDependencyInfo dep{ VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
                    dep.memoryBarrierCount = 1; dep.pMemoryBarriers = &mb;
                    vkCmdPipelineBarrier2(cmd, &dep);
                    m_HistogramPipeline->Bind(cmd);
                    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_HistogramPipeline->GetLayout(), 0, 1, &set, 0, nullptr);
                    vkCmdPushConstants(cmd, m_HistogramPipeline->GetLayout(), VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(hpc), &hpc);
                    vkCmdDispatch(cmd, gx, gy, 1);
                });
        }

        rg.AddComputePass<PassData>("ExposureAdapt",
            [&](PassData& d, RG::RenderPassBuilder& b) {
                d.buf = b.ReadBuffer(h);
                d.buf = h = b.WriteBuffer(h);
            },
            [this, apc](PassData&, RG::RenderPassContext& ctx) {
                VkCommandBuffer cmd = ctx.commandBuffer;
                m_AdaptPipeline->Bind(cmd);
                vkCmdPushConstants(cmd, m_AdaptPipeline->GetLayout(), VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(apc), &apc);
                vkCmdDispatch(cmd, 1, 1, 1);
                // The ring slot is read by the CPU once this frame has retired; the graph does not track it.
                VkMemoryBarrier2 mb{ VK_STRUCTURE_TYPE_MEMORY_BARRIER_2 };
                mb.srcStageMask  = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
                mb.srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
                mb.dstStageMask  = VK_PIPELINE_STAGE_2_HOST_BIT;
                mb.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
                VkDependencyInfo dep{ VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
                dep.memoryBarrierCount = 1; dep.pMemoryBarriers = &mb;
                vkCmdPipelineBarrier2(cmd, &dep);
            });
        return h;
    }

    u64 AutoExposureSubsystem::StateAddress(const ViewResources& vr) const
    {
        return vr.autoExposure ? Address(vr.exposureBuffer) : 0;
    }

    AutoExposure::Readback AutoExposureSubsystem::Newest(const ViewResources& vr)
    {
        AutoExposure::Readback newest{};
        for (u32 s = 0; s < MAX_FRAMES_IN_FLIGHT; ++s)
            if (const auto* r = Slot(vr, s); r && r->renderIndex > newest.renderIndex) newest = *r;
        return newest;
    }

    void AutoExposureSubsystem::Remember(const void* view, const ViewResources& vr)
    {
        if (vr.autoExposure && vr.preExposureStep.started) m_Remembered[view] = vr.preExposureStep.eye;
    }

    void AutoExposureSubsystem::Recall(const void* view, ViewResources& vr)
    {
        const auto it = m_Remembered.find(view);
        if (it == m_Remembered.end()) return;
        vr.preExposureStep.eye     = it->second;
        vr.preExposureStep.carried = true;
        m_Remembered.erase(it);
    }

    void AutoExposureSubsystem::ReleaseView(ViewResources& vr)
    {
        if (vr.exposureBufferTag == 0) return;
        Memory::GPUTaggedPageAllocator::Get().FreeTagAndDestroy(vr.exposureBufferTag);
        m_Pipeline->GetRestir().ReleaseReservoirTag(vr.exposureBufferTag);
        vr.exposureBufferTag = 0;
        vr.exposureBuffer = {};
    }
}
