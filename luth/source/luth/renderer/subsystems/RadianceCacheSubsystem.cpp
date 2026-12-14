#include "luthpch.h"
#include "luth/renderer/subsystems/RadianceCacheSubsystem.h"
#include "luth/renderer/subsystems/RtSubsystem.h"
#include "luth/renderer/RenderPipeline.h"
#include "luth/renderer/Renderer.h"
#include "luth/renderer/settings/RadianceCacheSettings.h"
#include "luth/renderer/shader/ShaderLibrary.h"
#include "luth/renderer/material/MaterialSystem.h"
#include "luth/renderer/backend/vulkan/VulkanContext.h"
#include "luth/renderer/backend/vulkan/VulkanComputePipeline.h"
#include "luth/scene/systems/RenderingSystem.h"
#include "luth/core/FrameData.h"
#include "luth/core/RenderSnapshot.h"
#include "luth/renderer/settings/HarnessRenderSettings.h"
#include "luth/scene/systems/SystemRegistry.h"
#include "luth/scene/systems/LightingSystem.h"

namespace Luth
{
    namespace
    {
        // Bytes per entry in each buffer: 64-bit key, uint4 accumulation, uint4 resolved (radiance_cache.slang).
        constexpr u64 k_KeyBytes = 8, k_AccumBytes = 16, k_ResolvedBytes = 16;

        // CACHE_* flags in radiance_cache.slang.
        constexpr u32 k_FlagOn = 1u, k_FlagRoughSpec = 2u, k_FlagTransparent = 4u, k_FlagEnvIs = 8u;

        struct UpdatePC
        {
            u64 accum;
            u64 geomTable;
            u32 frameSeed;
            u32 tile;
            u32 tilesX;
            u32 tilesY;
            u32 maxVertices;
            f32 fireflyClamp;
            f32 viewW, viewH;
            u32 trustCache;
        };
        static_assert(sizeof(UpdatePC) == 56, "UpdatePC must match radiance_cache_update.slang");

        struct ResolvePC
        {
            u64 keys;
            u64 accum;
            u64 resolved;
            u32 capacity;
            u32 window;
            u32 staleMax;
            f32 invPreExposure;
            u32 resetHistory;   // 1: a lighting change; every entry restarts from this update's samples
            u32 _pad;
        };
        static_assert(sizeof(ResolvePC) == 48, "ResolvePC must match radiance_cache_resolve.slang");

        constexpr u32 k_UpdatePCSize = 128;
    }

    void RadianceCacheSubsystem::Init(RenderPipeline& pipeline)
    {
        LH_PROFILE_FUNCTION();
        m_Pipeline = &pipeline;
        VkDescriptorSetLayoutCreateInfo ci{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
        vkCreateDescriptorSetLayout(VulkanContext::Get().GetDevice(), &ci, nullptr, &m_EmptyLayout);

        if (auto sh = ShaderLibrary::LoadEngine("shaders/radiance_cache_update.slang"))  m_UpdateSpv  = sh->GetSpirV();
        if (auto sh = ShaderLibrary::LoadEngine("shaders/radiance_cache_resolve.slang")) m_ResolveSpv = sh->GetSpirV();
        if (m_UpdateSpv.empty() || m_ResolveSpv.empty())
        {
            LH_LOG(Renderer, error, "RadianceCacheSubsystem: failed to load radiance_cache_update/resolve.slang");
            return;
        }
        BuildPipelines();
    }

    void RadianceCacheSubsystem::BuildPipelines()
    {
        // Update traces and fetches hit materials: Set 0 globals (UBO, TLAS, sky, clamp stats), Set 1 lights,
        // Sets 3/4 material + bindless. Resolve only touches device addresses.
        const std::vector<VkDescriptorSetLayout> updateLayouts = {
            m_Pipeline->GetGlobal().GetSetLayout(),
            m_Pipeline->GetLighting().GetSetLayout(),
            m_EmptyLayout,
            MaterialSystem::GetDescriptorSetLayout(),
            VulkanContext::Get().GetBindlessSet().GetLayout(),
        };
        m_UpdatePipeline = std::make_unique<VKComputePipeline>(m_UpdateSpv, updateLayouts,
            std::vector<VkPushConstantRange>{ { VK_SHADER_STAGE_COMPUTE_BIT, 0, k_UpdatePCSize } });
        m_ResolvePipeline = std::make_unique<VKComputePipeline>(m_ResolveSpv, std::vector<VkDescriptorSetLayout>{},
            std::vector<VkPushConstantRange>{ { VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(ResolvePC) } });
    }

    bool RadianceCacheSubsystem::OnShaderReloaded(const std::string& name, const std::vector<u32>& spv)
    {
        if (!m_Pipeline) return false;
        if (name == "radiance_cache_update.slang")       m_UpdateSpv  = spv;
        else if (name == "radiance_cache_resolve.slang") m_ResolveSpv = spv;
        else return false;
        if (m_UpdatePipeline)  VulkanContext::Get().PushDeletion([p = m_UpdatePipeline.release()]()  { delete p; });
        if (m_ResolvePipeline) VulkanContext::Get().PushDeletion([p = m_ResolvePipeline.release()]() { delete p; });
        BuildPipelines();
        return true;
    }

    void RadianceCacheSubsystem::Shutdown()
    {
        m_UpdatePipeline.reset();
        m_ResolvePipeline.reset();
        if (m_EmptyLayout) vkDestroyDescriptorSetLayout(VulkanContext::Get().GetDevice(), m_EmptyLayout, nullptr);
        m_EmptyLayout = VK_NULL_HANDLE;
    }

    namespace
    {
        struct Fnv
        {
            u64 h = 1469598103934665603ull;
            void Bytes(const void* p, size_t n) { const u8* b = static_cast<const u8*>(p);
                                                  for (size_t i = 0; i < n; ++i) { h ^= b[i]; h *= 1099511628211ull; } }
            template <typename T> void Pod(const T& v) { Bytes(&v, sizeof v); }
        };

        // Everything that changes what the cache should converge to with the geometry held still: the gathered
        // light records (point, spot and area lights alike, byte for byte), the emissive-triangle list (its epoch,
        // size and total power: an emission edit moves the power), the sky and the harness isolation scales.
        u64 LightingHash(const RenderSnapshot& snap)
        {
            Fnv h;
            if (auto* ls = SystemRegistry::GetSystem<LightingSystem>())
            {
                const GatheredLights& L = ls->GetLights();
                h.Pod(L.dirLight);
                if (!L.locals.empty()) h.Bytes(L.locals.data(), L.locals.size() * sizeof(LocalLightData));
                h.Pod(L.triEpoch); h.Pod(static_cast<u64>(L.tris.size())); h.Pod(L.totalPower);
            }
            h.Pod(snap.environment.sky.intensity); h.Pod(snap.environment.sky.rotationDeg);
            h.Pod(snap.environment.sky.hdri);
            const auto& iso = HarnessRenderSettings::Get();
            h.Pod(iso.sun); h.Pod(iso.local); h.Pod(iso.emissive); h.Pod(iso.sky); h.Pod(iso.scale);
            return h.h;
        }

        // Instance transforms and geometry: a move leaves stale entries along the old and new positions, which the
        // short window ages out; it does not restart the cache (an animated scene would never converge).
        u64 GeometryHash(const RenderSnapshot& snap)
        {
            Fnv h;
            for (const auto& m : snap.meshes)
            {
                h.Pod(m.worldMatrix); h.Pod(m.meshIndex); h.Pod(m.entity); h.Pod(m.modelGeneration);
            }
            return h.h;
        }
    }

    void RadianceCacheSubsystem::BeginFrame(SceneResources& resources, const RadianceCacheSettings& s,
                                            const RenderSnapshot& snapshot)
    {
        const u64 lighting = LightingHash(snapshot);
        // A lighting change drops every entry's history (entries no path reaches turn untrusted instead of keeping light
        // that is gone), then runs a short window while feedback rebuilds the bounces.
        // invariant: two resetting updates: the light list changes in the frame it is edited, material emission (a
        // game-stage upload) one frame later, and an entry seeded in between would keep emission that is gone.
        if (lighting != m_LightingHash)
        {
            m_LightingHash = lighting;
            m_FastFrames = std::max(s.accumulationFrames, 1u);
            m_ResetUpdates = 2;
        }
        const u64 geometry = GeometryHash(snapshot);
        if (geometry != m_GeometryHash)
        {
            m_GeometryHash = geometry;
            m_FastFrames = std::max(s.accumulationFrames, 1u);
        }
        m_Resources = &resources;
        m_Active = s.enabled && m_UpdatePipeline && m_ResolvePipeline;
        if (!m_Active) return;
        const u32 capacity = 1u << std::clamp(s.log2Entries, 12u, 23u);
        m_Keys     = resources.Ensure("RadianceCacheKeys",     capacity * k_KeyBytes);
        m_Accum    = resources.Ensure("RadianceCacheAccum",    capacity * k_AccumBytes);
        m_Resolved = resources.Ensure("RadianceCacheResolved", capacity * k_ResolvedBytes);
        if (m_Keys == k_InvalidSceneBuffer || m_Accum == k_InvalidSceneBuffer || m_Resolved == k_InvalidSceneBuffer)
        {
            m_Active = false;
            return;
        }
        // A new capacity re-buckets every key: start over rather than strand entries in the wrong buckets.
        if (capacity != m_Capacity)
        {
            resources.RequestClear(m_Keys); resources.RequestClear(m_Accum); resources.RequestClear(m_Resolved);
            m_Capacity = capacity;
        }
        // Capture warm-up starts: drop what the load frames traced, their number differs from run to run.
        if (const u32 warmup = HarnessRenderSettings::Get().accumEpoch; warmup != m_WarmupEpoch)
        {
            m_WarmupEpoch = warmup;
            resources.RequestClear(m_Keys); resources.RequestClear(m_Accum); resources.RequestClear(m_Resolved);
            m_FastFrames = std::max(s.accumulationFrames, 1u);
            m_ResetUpdates = 2;
        }
    }

    void RadianceCacheSubsystem::FillUniforms(GlobalUniforms& ubo) const
    {
        const RadianceCacheSettings& s = m_Pipeline->GetSystem().GetRadianceCacheSettings();

        u32 flags = s.envSampling ? k_FlagEnvIs : 0u;
        ubo.cacheCapacity = 0;
        ubo.cacheKeysLo = ubo.cacheKeysHi = ubo.cacheResolvedLo = ubo.cacheResolvedHi = 0;
        if (m_Active)
        {
            const u64 keys = m_Resources->Get(m_Keys).address, res = m_Resources->Get(m_Resolved).address;
            ubo.cacheKeysLo     = static_cast<u32>(keys);  ubo.cacheKeysHi     = static_cast<u32>(keys >> 32);
            ubo.cacheResolvedLo = static_cast<u32>(res);   ubo.cacheResolvedHi = static_cast<u32>(res >> 32);
            ubo.cacheCapacity   = m_Capacity;
            flags |= k_FlagOn | (s.roughSpecular ? k_FlagRoughSpec : 0u) | (s.transparents ? k_FlagTransparent : 0u);
        }
        ubo.cacheFlags      = flags;
        ubo.cacheLevelBias  = s.levelBias;
        ubo.cacheMinSamples = std::max(s.minSamples, 1u);
        ubo.cacheAnchor     = Vec4(m_Anchor, std::max(s.sceneScale, 1.0e-3f));
    }

    void RadianceCacheSubsystem::AddPasses(RG::RenderGraph& rg, u32 viewWidth, u32 viewHeight, bool primary,
                                           const Vec3& cameraPos, f32 preExposure)
    {
        LH_PROFILE_FUNCTION();
        if (!m_Active || !m_Resources || m_Pipeline->GetRt().GetTlas() == VK_NULL_HANDLE) return;
        SceneResources& sr = *m_Resources;
        RG::BufferHandle keys = sr.Import(rg, m_Keys);
        RG::BufferHandle accum = sr.Import(rg, m_Accum);
        RG::BufferHandle resolved = sr.Import(rg, m_Resolved);
        if (!primary || !sr.ClaimFrameUpdate(m_Keys)) return;

        const RadianceCacheSettings& s = m_Pipeline->GetSystem().GetRadianceCacheSettings();
        UpdatePC upc{};
        upc.accum        = sr.Get(m_Accum).address;
        upc.geomTable    = m_Pipeline->GetRt().GetGeometryTableBDA();
        upc.frameSeed    = Renderer::GetFrameData()->GetSeedFrameIndex();
        // The tile grows with resolution once the budget binds, so the update costs the same at any output size.
        const f64 budgetTile = std::ceil(std::sqrt(f64(viewWidth) * viewHeight / std::max(s.maxUpdatePaths, 1024u)));
        upc.tile         = std::max({ s.updateTile, 1u, static_cast<u32>(budgetTile) });
        upc.tilesX       = (viewWidth + upc.tile - 1) / upc.tile;
        upc.tilesY       = (viewHeight + upc.tile - 1) / upc.tile;
        upc.maxVertices  = std::clamp(s.maxPathVertices, 1u, 6u);
        upc.fireflyClamp = std::max(s.fireflyClamp, 0.0f);   // <= 0: no clamp
        upc.viewW        = static_cast<f32>(viewWidth);
        upc.viewH        = static_cast<f32>(viewHeight);
        upc.trustCache   = m_ResetUpdates > 0 ? 0u : 1u;

        ResolvePC rpc{};
        rpc.keys           = sr.Get(m_Keys).address;
        rpc.accum          = upc.accum;
        rpc.resolved       = sr.Get(m_Resolved).address;
        rpc.capacity       = m_Capacity;
        // After a lighting change the history weight drops to two updates until the old light has washed out.
        rpc.window         = std::clamp(m_FastFrames > 0 ? std::min(s.accumulationFrames, 2u) : s.accumulationFrames, 1u, 255u);
        rpc.staleMax       = std::clamp(s.staleFrames, 2u, 255u);
        rpc.invPreExposure = 1.0f / std::max(preExposure, 1.0e-30f);
        rpc.resetHistory   = m_ResetUpdates > 0 ? 1u : 0u;
        if (m_ResetUpdates > 0) --m_ResetUpdates;
        if (m_FastFrames > 0) --m_FastFrames;
        // Next frame's keys follow this camera; this frame's views already published the previous anchor.
        m_Anchor = cameraPos;

        struct CacheData { RG::BufferHandle keys, accum, resolved; };
        RG::BufferHandle k2, a2, r2;
        rg.AddComputePass<CacheData>("RadianceCacheUpdate", RG::QueueFamily::AsyncCompute,
            [&](CacheData& d, RG::RenderPassBuilder& b) {
                d.keys = b.WriteBuffer(keys); d.accum = b.WriteBuffer(accum); d.resolved = b.ReadBuffer(resolved);
                k2 = d.keys; a2 = d.accum; r2 = d.resolved;
            },
            [this, upc](CacheData&, RG::RenderPassContext& ctx) {
                ViewResources* vr = m_Pipeline->GetCurrentViewResources();
                if (!vr || !m_UpdatePipeline) return;
                VkCommandBuffer cmd = ctx.commandBuffer;
                // AS build -> ray query in compute (COMPUTE dst, never RAY_TRACING: see RtRestirGiSubsystem).
                VkMemoryBarrier2 as{ VK_STRUCTURE_TYPE_MEMORY_BARRIER_2 };
                as.srcStageMask  = VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR;
                as.srcAccessMask = VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
                as.dstStageMask  = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
                as.dstAccessMask = VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR;
                VkDependencyInfo dep{ VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
                dep.memoryBarrierCount = 1; dep.pMemoryBarriers = &as;
                vkCmdPipelineBarrier2(cmd, &dep);

                const u32 slot = static_cast<u32>(Renderer::GetFrameData()->GetRenderFrameIndex()) % MAX_FRAMES_IN_FLIGHT;
                m_UpdatePipeline->Bind(cmd);
                VkDescriptorSet first[2] = { vr->globalDescriptorSet[slot], vr->lightDescSet[slot] };
                vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_UpdatePipeline->GetLayout(), 0, 2, first, 0, nullptr);
                VkDescriptorSet mats[2] = { MaterialSystem::GetDescriptorSet(slot), VulkanContext::Get().GetBindlessSet().GetSet() };
                vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_UpdatePipeline->GetLayout(), 3, 2, mats, 0, nullptr);
                PushFixedRange<k_UpdatePCSize>(cmd, m_UpdatePipeline->GetLayout(), VK_SHADER_STAGE_COMPUTE_BIT, upc);
                vkCmdDispatch(cmd, (upc.tilesX + 7) / 8, (upc.tilesY + 7) / 8, 1);
            });

        rg.AddComputePass<CacheData>("RadianceCacheResolve", RG::QueueFamily::AsyncCompute,
            [&](CacheData& d, RG::RenderPassBuilder& b) {
                d.keys = b.WriteBuffer(k2); d.accum = b.WriteBuffer(a2); d.resolved = b.WriteBuffer(r2);
            },
            [this, rpc](CacheData&, RG::RenderPassContext& ctx) {
                if (!m_ResolvePipeline) return;
                VkCommandBuffer cmd = ctx.commandBuffer;
                m_ResolvePipeline->Bind(cmd);
                vkCmdPushConstants(cmd, m_ResolvePipeline->GetLayout(), VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(rpc), &rpc);
                vkCmdDispatch(cmd, (rpc.capacity + 255) / 256, 1, 1);   // resolve groups are 256 wide
                // invariant: consumers read the cache through device addresses the graph cannot see; every later
                // compute pass of this command buffer must observe the resolve (other queues: the semaphore chain).
                VkMemoryBarrier2 mb{ VK_STRUCTURE_TYPE_MEMORY_BARRIER_2 };
                mb.srcStageMask  = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
                mb.srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
                mb.dstStageMask  = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
                mb.dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT;
                VkDependencyInfo dep{ VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
                dep.memoryBarrierCount = 1; dep.pMemoryBarriers = &mb;
                vkCmdPipelineBarrier2(cmd, &dep);
            });
    }

    u64 RadianceCacheSubsystem::Bytes() const
    {
        if (!m_Resources || m_Keys == k_InvalidSceneBuffer) return 0;
        return m_Resources->Get(m_Keys).region.size + m_Resources->Get(m_Accum).region.size
             + m_Resources->Get(m_Resolved).region.size;
    }
}
