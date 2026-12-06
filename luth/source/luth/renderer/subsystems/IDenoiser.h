#pragma once

#include "luth/core/types/LuthTypes.h"
#include "luth/renderer/rendergraph/RenderGraph.h"

#include <array>
#include <span>
#include <string>
#include <vector>

namespace Luth
{
    class FrameTargets;
    class RenderPipeline;
    struct ViewResources;

    // The noisy signals of the realtime chain. The id names the images, settings and history channel behind a handle.
    enum class DenoiseSignalId : u8 { DirectDiffuse, DirectSpecular, IndirectDiffuse, IndirectSpecular, Count };

    constexpr bool IsSpecular(DenoiseSignalId id)
    {
        return id == DenoiseSignalId::DirectSpecular || id == DenoiseSignalId::IndirectSpecular;
    }

    // Primary-surface guides at the internal extent. viewZ and normalRoughness are the packed pair (denoise_guides.slang),
    // valid only for a denoiser that asks for them (IDenoiser::UsesPackedGuides).
    struct DenoiseGuides
    {
        RG::ResourceHandle depth;             // hardware depth
        RG::ResourceHandle normal;            // octahedral world normal (RG16F)
        RG::ResourceHandle roughness;         // perceptual roughness (R8)
        RG::ResourceHandle motion;            // de-jittered curr - prev NDC (RG16F)
        RG::ResourceHandle materialID;        // bindless material slot (R16U)
        RG::ResourceHandle viewZ;             // linear view depth (R32F), finite on sky
        RG::ResourceHandle normalRoughness;   // RGB10A2
    };

    // invariant: radiance is demodulated (the forward pass multiplies the material back in) and pre-exposed; hitDist is
    // the world distance from the surface to the point that lit it, 0 where the pixel has no sample.
    struct DenoiseSignal
    {
        DenoiseSignalId    id = DenoiseSignalId::DirectDiffuse;
        RG::ResourceHandle radianceHitDist;   // rgb radiance, a hitDist (RGBA16F)
        RG::ResourceHandle confidence;        // reservoir confidence 0..1 (R16F); invalid = the signal has none
    };

    struct DenoiseInputs
    {
        DenoiseGuides                  guides;
        std::span<const DenoiseSignal> signals;
    };

    // One handle per signal; invalid when the signal was not passed or had no input this render.
    struct DenoiseOutputs
    {
        std::array<RG::ResourceHandle, static_cast<size_t>(DenoiseSignalId::Count)> denoised{};

        RG::ResourceHandle&       operator[](DenoiseSignalId id)       { return denoised[static_cast<size_t>(id)]; }
        const RG::ResourceHandle& operator[](DenoiseSignalId id) const { return denoised[static_cast<size_t>(id)]; }
    };

    // A realtime denoiser for a group of signals. AddPasses takes the group together, because a filter may need them in
    // one dispatch. Each signal's extent is its image's: GI and reflections have separate half-resolution settings.
    // History lives on ViewResources: the implementation allocates its descriptor sets from the view pool and asks the
    // view's ViewHistory, once per signal, whether last render's history still holds. An invalid input handle gives an
    // invalid output, and the consumer skips the read. see arch/rendering-pipeline.md
    class IDenoiser
    {
    public:
        virtual ~IDenoiser() = default;

        virtual void Init(RenderPipeline& pipeline) = 0;
        virtual void Shutdown() = 0;
        virtual bool OnShaderReloaded(const std::string& name, const std::vector<u32>& spv) = 0;

        // Allocate the per-view descriptor sets from vr.descPool; WriteView points them at the view's images.
        virtual void AllocateViewSets(ViewResources& vr) = 0;
        virtual void WriteView(ViewResources& vr, FrameTargets& targets) = 0;

        // True when AddPasses reads guides.viewZ / guides.normalRoughness: the pipeline then allocates and fills them.
        virtual bool UsesPackedGuides() const = 0;

        virtual DenoiseOutputs AddPasses(RG::RenderGraph& rg, const DenoiseInputs& in) = 0;
    };
}
