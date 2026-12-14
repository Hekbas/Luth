#pragma once

#include "luth/core/types/LuthTypes.h"
#include "luth/core/types/LuthMath.h"
#include "luth/renderer/SceneResources.h"
#include "luth/renderer/rendergraph/RenderGraph.h"

#include <memory>
#include <string>
#include <vector>
#include <vulkan/vulkan.h>

namespace Luth
{
    class RenderPipeline;
    class VKComputePipeline;
    struct GlobalUniforms;
    struct RadianceCacheSettings;
    struct RenderSnapshot;

    // World-space radiance cache (SHaRC-style spatial hash) in three scene-global buffers: 64-bit keys, per-entry
    // fixed-point accumulation, resolved absolute irradiance. The primary view runs the update paths and the resolve
    // on AsyncCompute once per frame; every view reads the entries through the device addresses in its globals.
    // see arch/rendering-pipeline.md "World-space lighting"
    class RadianceCacheSubsystem
    {
    public:
        void Init(RenderPipeline& pipeline);
        void Shutdown();
        bool OnShaderReloaded(const std::string& name, const std::vector<u32>& spv);

        // Frame setup window (RenderPipeline::BeginFrame): allocates or grows the buffers for this frame's settings
        // and notices lighting changes (they shorten the accumulation window for a while).
        void BeginFrame(SceneResources& resources, const RadianceCacheSettings& settings, const RenderSnapshot& snapshot);

        // Publishes the cache to a view's globals: buffer addresses, flags and the anchor camera.
        void FillUniforms(GlobalUniforms& ubo) const;

        // After the TLAS build. Imports the buffers (zero fill after a scene change). In the primary view, once per
        // frame, records the update paths and the resolve, then moves the anchor to this view's camera for the next
        // frame; ends with a barrier for later compute readers of the same graph.
        // invariant: the primary view (the scene viewport; the only view outside the editor) owns the update and the
        // anchor, so opening a Game panel neither steals the update nor re-keys the cache.
        void AddPasses(RG::RenderGraph& rg, u32 viewWidth, u32 viewHeight, bool primary, const Vec3& cameraPos,
                       f32 preExposure);

        bool Active() const { return m_Active; }
        u64  Bytes() const;

    private:
        void BuildPipelines();

        RenderPipeline* m_Pipeline = nullptr;
        SceneResources* m_Resources = nullptr;
        std::unique_ptr<VKComputePipeline> m_UpdatePipeline;
        std::unique_ptr<VKComputePipeline> m_ResolvePipeline;
        std::vector<u32> m_UpdateSpv, m_ResolveSpv;
        VkDescriptorSetLayout m_EmptyLayout = VK_NULL_HANDLE;   // pipeline-layout placeholder for the unused Set 2

        SceneBufferId m_Keys = k_InvalidSceneBuffer, m_Accum = k_InvalidSceneBuffer, m_Resolved = k_InvalidSceneBuffer;
        u32  m_Capacity = 0;
        bool m_Active = false;

        Vec3 m_Anchor{ 0.0f };           // the primary view's camera at the last update; keys every view this frame
        u64  m_LightingHash = 0;
        u64  m_GeometryHash = 0;
        u32  m_WarmupEpoch = 0;          // HarnessRenderSettings::accumEpoch the entries belong to
        u32  m_FastFrames = 0;           // updates left on the short window after a lighting or geometry change
        u32  m_ResetUpdates = 0;         // updates left that restart every entry and trust none
    };
}
