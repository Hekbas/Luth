#include "luthpch.h"
#include "luth/renderer/subsystems/PathTraceSubsystem.h"
#include "luth/renderer/subsystems/RtSubsystem.h"
#include "luth/renderer/RenderPipeline.h"
#include "luth/renderer/Renderer.h"
#include "luth/renderer/shader/ShaderLibrary.h"
#include "luth/scene/systems/RenderingSystem.h"
#include "luth/scene/systems/SystemRegistry.h"
#include "luth/scene/systems/LightingSystem.h"
#include "luth/core/RenderSnapshot.h"
#include "luth/core/FrameData.h"
#include "luth/renderer/settings/HarnessRenderSettings.h"
#include "luth/renderer/backend/vulkan/VulkanContext.h"
#include "luth/renderer/backend/vulkan/VulkanTexture.h"
#include "luth/renderer/material/MaterialSystem.h"
#include "luth/core/RenderSnapshot.h"
#include "luth/core/FrameData.h"
#include "luth/core/types/LuthMath.h"

#include <algorithm>
#include <cstring>

namespace Luth
{
    namespace {
        // Megakernel push constants. The pipeline reserves a fixed 128 B range (k_PtPCSize) so growing
        // this struct never touches the pipeline layout (geomTableBDA + bounce params land in the
        // reserved tail).
        struct PtPC {
            Mat4  invViewProj;
            u32   frameSeed;
            u32   sampleCount;       // paths accumulated BEFORE this frame (running-mean weight)
            u32   samplesPerFrame;
            u32   maxBounces;
            u32   rrStartDepth;
            u32   reset;             // 1 = ignore the accumulator this frame
            f32   fireflyClamp;
            u32   harness;           // finite-scrub gate: harness.injectNonFinite | harness.noScrub << 8
            u32   envReady;          // 1 = IBL prefiltered env bound (else ray-miss returns black)
            u32   nee;               // 1 = next-event estimation (debug off: BSDF sampling only)
            u64   geomTableBDA;      // secondary-hit material fetch (paired with the bound TLAS)
        };
        static_assert(sizeof(PtPC) == 112, "PtPC must match path_trace.comp push_constant");
        constexpr u32 k_PtPCSize = 128;  // fixed range: leaves tail headroom for future fields
    }

    bool PathTraceSubsystem::IsEnabled() const
    {
        return m_Pipeline && m_Pipeline->GetSystem().GetRenderMode() == RenderMode::PathTrace;
    }

    void PathTraceSubsystem::Init(RenderPipeline& pipeline)
    {
        LH_PROFILE_FUNCTION();
        m_Pipeline = &pipeline;
        VkDevice device = VulkanContext::Get().GetDevice();

        // Set 2 (pass-local): b0 fp32 accumulator (in-place running mean), b1 fp16 display color.
        // Both STORAGE_IMAGE, kept GENERAL, stable per-view (no per-frame swap -> no UAB).
        VkDescriptorSetLayoutBinding bindings[2]{};
        bindings[0].binding         = 0;
        bindings[0].descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        bindings[0].descriptorCount = 1;
        bindings[0].stageFlags      = VK_SHADER_STAGE_COMPUTE_BIT;
        bindings[1].binding         = 1;
        bindings[1].descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        bindings[1].descriptorCount = 1;
        bindings[1].stageFlags      = VK_SHADER_STAGE_COMPUTE_BIT;

        VkDescriptorSetLayoutCreateInfo layoutCI{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
        layoutCI.bindingCount = 2;
        layoutCI.pBindings    = bindings;
        vkCreateDescriptorSetLayout(device, &layoutCI, nullptr, &m_SetLayout);

        if (auto sh = ShaderLibrary::LoadEngine("shaders/path_trace.slang"))
            m_Spv = sh->GetSpirV();
        if (m_Spv.empty())
        {
            LH_LOG(Renderer, error, "PathTraceSubsystem: failed to load path_trace.slang SPIR-V");
            return;
        }

        // Sets: 0 = global (UBO b0 + TLAS b6), 1 = light SSBO, 2 = pass-local, 3 = Material SSBO,
        // 4 = bindless textures. Matches restir_gi_initial's layout so the secondary-hit material
        // fetch drops in without a layout change.
        const std::vector<VkDescriptorSetLayout> layouts = {
            m_Pipeline->GetGlobal().GetSetLayout(),
            m_Pipeline->GetLighting().GetSetLayout(),
            m_SetLayout,
            MaterialSystem::GetDescriptorSetLayout(),
            VulkanContext::Get().GetBindlessSet().GetLayout(),
        };
        VkPushConstantRange pcRange{ VK_SHADER_STAGE_COMPUTE_BIT, 0, k_PtPCSize };
        m_PtPipeline = std::make_unique<VKComputePipeline>(
            m_Spv, layouts, std::vector<VkPushConstantRange>{ pcRange });
    }

    void PathTraceSubsystem::Shutdown()
    {
        LH_PROFILE_FUNCTION();
        VkDevice device = VulkanContext::Get().GetDevice();
        m_PtPipeline.reset();
        if (m_SetLayout) vkDestroyDescriptorSetLayout(device, m_SetLayout, nullptr);
        m_SetLayout = VK_NULL_HANDLE;
        m_Spv.clear();
        m_Pipeline = nullptr;
    }

    bool PathTraceSubsystem::OnShaderReloaded(const std::string& name, const std::vector<u32>& spv)
    {
        LH_PROFILE_FUNCTION();
        if (m_SetLayout == VK_NULL_HANDLE || !m_Pipeline) return false;
        if (name != "path_trace.slang") return false;

        const std::vector<VkDescriptorSetLayout> layouts = {
            m_Pipeline->GetGlobal().GetSetLayout(),
            m_Pipeline->GetLighting().GetSetLayout(),
            m_SetLayout,
            MaterialSystem::GetDescriptorSetLayout(),
            VulkanContext::Get().GetBindlessSet().GetLayout(),
        };
        VkPushConstantRange pcRange{ VK_SHADER_STAGE_COMPUTE_BIT, 0, k_PtPCSize };
        m_Spv = spv;
        if (auto* raw = m_PtPipeline.release(); raw)
            VulkanContext::Get().PushDeletion([raw]() { delete raw; });
        m_PtPipeline = std::make_unique<VKComputePipeline>(
            m_Spv, layouts, std::vector<VkPushConstantRange>{ pcRange });
        return true;
    }

    void PathTraceSubsystem::WriteView(ViewResources& vr)
    {
        LH_PROFILE_FUNCTION();
        if (vr.ptDescSet == VK_NULL_HANDLE || !vr.ptAccum || !vr.ptColor) return;

        VkDescriptorImageInfo accumInfo{};
        accumInfo.imageView   = std::static_pointer_cast<VKTexture>(vr.ptAccum)->GetImageView();
        accumInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;

        VkDescriptorImageInfo colorInfo{};
        colorInfo.imageView   = std::static_pointer_cast<VKTexture>(vr.ptColor)->GetImageView();
        colorInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;

        VkWriteDescriptorSet writes[2]{};
        writes[0] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
        writes[0].dstSet          = vr.ptDescSet;
        writes[0].dstBinding      = 0;
        writes[0].descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        writes[0].descriptorCount = 1;
        writes[0].pImageInfo      = &accumInfo;
        writes[1] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
        writes[1].dstSet          = vr.ptDescSet;
        writes[1].dstBinding      = 1;
        writes[1].descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        writes[1].descriptorCount = 1;
        writes[1].pImageInfo      = &colorInfo;
        vkUpdateDescriptorSets(VulkanContext::Get().GetDevice(), 2, writes, 0, nullptr);
    }

    u64 PathTraceSubsystem::ComputeResetHash() const
    {
        LH_PROFILE_FUNCTION();
        auto mix  = [](u64 h, u64 v) { return (h ^ v) * 0x100000001b3ull; };
        auto mixF = [&](u64 h, f32 f) { u32 b; std::memcpy(&b, &f, 4); return mix(h, static_cast<u64>(b)); };

        u64 h = 0xcbf29ce484222325ull;          // FNV-1a basis
        h = mix(h, static_cast<u64>(m_ResetSalt));

        // Camera VP: covers position / rotation / FOV. Copy to a local (accessor may return by value).
        Mat4 vp = m_Pipeline->GetGlobal().GetCachedViewProj();
        const f32* vpF = &vp[0][0];
        for (int i = 0; i < 16; ++i) h = mixF(h, vpF[i]);

        // Scene instances: full world matrix + material + mesh + entity. Hashes more than the TLAS
        // dirty-skip (translation only) so a pure rotation also restarts: never stale, only slower.
        const RenderSnapshot& snap = m_Pipeline->GetSystem().GetActiveSnapshot();
        for (const auto& m : snap.meshes)
        {
            const f32* wm = &m.worldMatrix[0][0];
            for (int i = 0; i < 16; ++i) h = mixF(h, wm[i]);
            h = mix(h, m.materialUUID.GetHalf0());
            h = mix(h, m.materialUUID.GetHalf1());
            h = mix(h, (static_cast<u64>(m.meshIndex) << 32) ^ static_cast<u64>(m.entity));
            h = mix(h, m.modelGeneration);   // a model reload changes the geometry under the same UUID
            h = mix(h, m_Pipeline->GetGeometry().GetGPUScene().LodOf(m.entity));   // an LOD switch changes the TLAS
        }

        // Light edits don't rebuild the TLAS, so they need their own accumulation-reset signal.
        if (auto* ls = SystemRegistry::GetSystem<LightingSystem>())
        {
            const GatheredLights& L = ls->GetLights();
            h = mixF(h, L.dirLight.direction.x); h = mixF(h, L.dirLight.direction.y); h = mixF(h, L.dirLight.direction.z);
            h = mixF(h, L.dirLight.intensity);
            h = mixF(h, L.dirLight.color.x); h = mixF(h, L.dirLight.color.y); h = mixF(h, L.dirLight.color.z);
            for (const auto& p : L.locals)
            {
                h = mixF(h, p.position.x);  h = mixF(h, p.position.y);  h = mixF(h, p.position.z);  h = mixF(h, p.range);
                h = mixF(h, p.intensity.x); h = mixF(h, p.intensity.y); h = mixF(h, p.intensity.z); h = mixF(h, p.radius);
                h = mixF(h, p.direction.x); h = mixF(h, p.direction.y); h = mixF(h, p.direction.z);
                h = mixF(h, p.cosOuter);    h = mixF(h, p.cosInner);    h = mix(h, static_cast<u64>(p.flags));
            }
        }

        // Sky radiance and pre-exposure: the accumulator holds pre-exposed radiance, so an EV change restarts
        // it (a rescale would also do; a reference restarting is simpler and exact).
        {
            const RenderSnapshot& snap = Renderer::GetFrameData()->RenderFrame().Snapshot;
            h = mixF(h, snap.environment.sky.intensity);
            h = mixF(h, snap.environment.sky.rotationDeg);
            const SceneEnvironment::Fog& fog = snap.environment.fog;   // the view's fog toggle resets via ViewHistory
            h = mix(h, fog.enabled ? 1ull : 0ull);
            h = mixF(h, fog.extinction); h = mixF(h, fog.baseHeight); h = mixF(h, fog.falloff); h = mixF(h, fog.anisotropy); h = mixF(h, fog.height);
            h = mixF(h, fog.albedo.x);   h = mixF(h, fog.albedo.y);   h = mixF(h, fog.albedo.z);
            if (const ViewResources* vr = m_Pipeline->GetCurrentViewResources()) h = mixF(h, vr->exposure.preExposure);
            const HarnessRenderSettings& iso = HarnessRenderSettings::Get();
            h = mixF(h, iso.sky); h = mixF(h, iso.scale);
            h = mix(h, static_cast<u64>(iso.accumEpoch));
            h = mix(h, static_cast<u64>(m_Pipeline->GetLighting().GetSkyGeneration()));
        }

        // Settings: changing the integrator (bounces / samples / RR / clamp) restarts the reference.
        const PathTraceSettings& s = m_Pipeline->GetSystem().GetPathTraceSettings();
        h = mix(h, static_cast<u64>(s.samplesPerFrame));
        h = mix(h, static_cast<u64>(s.maxBounces));
        h = mix(h, static_cast<u64>(s.rrStartDepth));
        h = mixF(h, s.fireflyClamp);
        h = mix(h, s.accumulate ? 1ull : 0ull);
        h = mix(h, s.nee ? 1ull : 0ull);
        return h;
    }

    RG::ResourceHandle PathTraceSubsystem::AddPasses(RG::RenderGraph& rg)
    {
        LH_PROFILE_FUNCTION();
        if (!IsEnabled() || !m_PtPipeline) return {};
        ViewResources* vr = m_Pipeline ? m_Pipeline->GetCurrentViewResources() : nullptr;
        if (!vr || !vr->ptAccum || !vr->ptColor || vr->ptDescSet == VK_NULL_HANDLE) return {};
        if (m_Pipeline->GetRt().GetTlas() == VK_NULL_HANDLE) return {};

        const u32 frameAbs = static_cast<u32>(Renderer::GetFrameData()->GetRenderFrameIndex());
        const PathTraceSettings& s = m_Pipeline->GetSystem().GetPathTraceSettings();

        // Reset detection (CPU, once per view per frame): a mismatch in the radiance-affecting state
        // restarts the running mean. accumulate=off forces a single-frame (noisy) preview every frame.
        const bool accumulate = s.accumulate;
        const u64  sceneHash   = ComputeResetHash();
        // The view's reset (cut, scene change, ...) restarts the reference too, as does any render without PT.
        const bool viewValid = vr->history.Valid(HistoryChannel::PathTrace);
        vr->history.Written(HistoryChannel::PathTrace);
        const bool reset = (vr->ptResetHash != sceneHash) || !accumulate || !viewValid;
        vr->ptResetHash = sceneHash;
        if (reset)
        {
            vr->ptSampleCount = 0u;
            // Seed the new accumulation from the seed sequence: a reset every frame (moving camera) must not
            // freeze the noise, and the harness restarts that sequence with the warmup, so it stays deterministic.
            vr->ptSeedBase = Renderer::GetFrameData()->GetSeedFrameIndex() * 65536u;
        }

        PtPC pc{};
        pc.invViewProj     = Math::Inverse(m_Pipeline->GetGlobal().GetCachedViewProj());
        // Accumulating, a sample's seed is the accumulation's base plus the paths already in the mean, so a
        // reference is the same image however many frames passed before its accumulation (re)started.
        pc.frameSeed       = accumulate ? vr->ptSeedBase + vr->ptSampleCount : Renderer::GetFrameData()->GetSeedFrameIndex();
        pc.sampleCount     = vr->ptSampleCount;
        pc.samplesPerFrame = std::max(s.samplesPerFrame, 1u);
        pc.maxBounces      = std::max(s.maxBounces, 1u);   // >=1: at least the primary hit
        pc.rrStartDepth    = s.rrStartDepth;
        pc.reset           = reset ? 1u : 0u;
        pc.fireflyClamp    = s.fireflyClamp;
        pc.envReady        = m_Pipeline->GetLighting().IsIBLReady() ? 1u : 0u;
        pc.nee             = s.nee ? 1u : 0u;
        {
            const auto& hs = HarnessRenderSettings::Get();
            pc.harness = (static_cast<u32>(hs.injectNonFinite) & 0xFFu) | (hs.noScrub ? 1u << 8 : 0u);
        }
        // Geometry-table BDA read at preflight, paired with the same m_LastResult that binds Set 0 b6,
        // so the table can't desync from the bound TLAS. Zero before the first real build (all rays miss).
        pc.geomTableBDA    = m_Pipeline->GetRt().GetGeometryTableBDA();

        struct PtData { RG::ResourceHandle accum; RG::ResourceHandle color; };
        RG::ResourceHandle colorHandle{};
        rg.AddComputePass<PtData>(
            "PathTrace",
            RG::QueueFamily::AsyncCompute,
            [&, this](PtData& data, RG::RenderPassBuilder& builder) {
                ViewResources* v = m_Pipeline->GetCurrentViewResources();

                // fp32 accumulator: imported in its LEFT state (ComputeWrite, where last frame's
                // WriteStorageImage left it) so the RG emits the cross-frame RAW barrier that makes
                // last frame's write visible to this frame's imageLoad. Read+Write in one pass = an
                // in-place RMW (no intra-pass barrier; the GIReservoir temporal uses the same shape).
                auto accTex = std::static_pointer_cast<VKTexture>(v->ptAccum);
                RG::TextureDesc accDesc;
                accDesc.name   = "PathTraceAccum";
                accDesc.width  = accTex->GetWidth();
                accDesc.height = accTex->GetHeight();
                accDesc.format = RG::TextureFormat::RGBA16_Float;   // informational for an import; real image is RGBA32F
                data.accum = rg.ImportResource(accDesc,
                    (void*)accTex->GetImage(), (void*)accTex->GetImageView(),
                    RG::ResourceState::ComputeWrite);
                data.accum = builder.ReadStorageImageGeneral(data.accum);
                data.accum = builder.WriteStorageImage(data.accum);

                // fp16 display copy: fully overwritten each frame -> Undefined import (restirGiDI pattern).
                // The post chain Reads colorHandle, so the RG transitions it GENERAL -> SHADER_READ_ONLY for
                // the bloom/composite sample (cross-queue, semaphore-gated by the per-view 3-submit topology).
                auto colTex = std::static_pointer_cast<VKTexture>(v->ptColor);
                RG::TextureDesc colDesc;
                colDesc.name   = "PathTraceColor";
                colDesc.width  = colTex->GetWidth();
                colDesc.height = colTex->GetHeight();
                colDesc.format = RG::TextureFormat::RGBA16_Float;
                data.color  = rg.ImportResource(colDesc,
                    (void*)colTex->GetImage(), (void*)colTex->GetImageView(),
                    RG::ResourceState::Undefined);
                data.color  = builder.WriteStorageImage(data.color);
                colorHandle = data.color;
            },
            [this, pc](PtData&, RG::RenderPassContext& ctx) {
                VkCommandBuffer cmd = ctx.commandBuffer;
                ViewResources*  v   = m_Pipeline->GetCurrentViewResources();
                if (!v || v->ptDescSet == VK_NULL_HANDLE) return;

                // AS-build -> AS-read barrier. dstStageMask is COMPUTE_SHADER (NOT RAY_TRACING):
                // rayQuery executes in the compute stage; a RAY_TRACING dst here is a TDR trap.
                VkMemoryBarrier2 asBarrier{ VK_STRUCTURE_TYPE_MEMORY_BARRIER_2 };
                asBarrier.srcStageMask  = VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR;
                asBarrier.srcAccessMask = VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
                asBarrier.dstStageMask  = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
                asBarrier.dstAccessMask = VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR;
                VkDependencyInfo asDep{ VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
                asDep.memoryBarrierCount = 1;
                asDep.pMemoryBarriers    = &asBarrier;
                vkCmdPipelineBarrier2(cmd, &asDep);

                const u32 slot = static_cast<u32>(Renderer::GetFrameData()->GetRenderFrameIndex()) % MAX_FRAMES_IN_FLIGHT;
                m_PtPipeline->Bind(cmd);
                VkDescriptorSet sets[5] = {
                    v->globalDescriptorSet[slot],
                    v->lightDescSet[slot],
                    v->ptDescSet,
                    MaterialSystem::GetDescriptorSet(slot),
                    VulkanContext::Get().GetBindlessSet().GetSet(),
                };
                vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                    m_PtPipeline->GetLayout(), 0, 5, sets, 0, nullptr);
                PushFixedRange<k_PtPCSize>(cmd, m_PtPipeline->GetLayout(), VK_SHADER_STAGE_COMPUTE_BIT, pc);

                const u32 groupX = (v->width + 7) / 8;
                const u32 groupY = (v->height + 7) / 8;
                vkCmdDispatch(cmd, groupX, groupY, 1);
            });

        // Advance the accumulated-sample count for next frame (clamped: keeps the running-mean weight
        // 1/(n+1) from collapsing to fp32 epsilon over a very long parked-camera session).
        if (accumulate)
            vr->ptSampleCount = std::min(vr->ptSampleCount + pc.samplesPerFrame, 65536u);
        m_LastSampleCount = vr->ptSampleCount;   // editor convergence readout

        return colorHandle;
    }
}
