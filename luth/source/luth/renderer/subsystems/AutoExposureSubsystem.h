#pragma once

#include "luth/core/types/LuthTypes.h"
#include "luth/renderer/AutoExposure.h"
#include "luth/renderer/rendergraph/RenderGraph.h"

#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace Luth
{
    class RenderPipeline;
    class VKComputePipeline;
    struct ViewResources;

    // Histogram auto exposure, per view (SceneEnvironment::Exposure::Mode::Auto). Resolve picks the pre-exposure's
    // EV before the view uploads anything; AddPasses meters the image the post chain reads and adapts the state the
    // composite multiplies by. A Manual view allocates nothing and records no pass.
    // see arch/rendering-pipeline.md "Auto exposure"
    class AutoExposureSubsystem
    {
    public:
        void Init(RenderPipeline& pipeline);
        void Shutdown();
        bool OnShaderReloaded(const std::string& name, const std::vector<u32>& spv);

        // From GlobalSubsystem::UpdateUBO, after ViewHistory::Begin: steps the view's pre-exposure from the reading
        // this frame's ring slot holds (its frame has retired) and returns the EV100 to pre-expose with.
        f32 Resolve(ViewResources& vr, const SceneEnvironment::Exposure& settings);

        // After the upscaler, before bloom. meter = false (debug views) holds the eye where it is. Returns the handle
        // the composite must read; invalid when the view is Manual.
        RG::BufferHandle AddPasses(RG::RenderGraph& rg, RG::ResourceHandle hdr, bool meter);

        // Device address of the state the composite reads; 0 when the view is Manual.
        u64 StateAddress(const ViewResources& vr) const;

        // The newest reading in the view's ring, for tools that have waited for the GPU; renderIndex 0 = none.
        static AutoExposure::Readback Newest(const ViewResources& vr);

        void ReleaseView(ViewResources& vr);

        // A resize replaces the view's resources but not what it looks at: the new ones start from the old eye.
        void Remember(const void* view, const ViewResources& vr);
        void Recall(const void* view, ViewResources& vr);

    private:
        void BuildPipelines();

        RenderPipeline* m_Pipeline = nullptr;
        std::unordered_map<const void*, f32> m_Remembered;   // adapted EV100 of views whose resources are gone
        std::vector<u32> m_HistogramSpv, m_AdaptSpv;
        std::unique_ptr<VKComputePipeline> m_HistogramPipeline, m_AdaptPipeline;
    };
}
