#include "luthpch.h"
#include "luth/renderer/subsystems/SvgfDenoiser.h"
#include "luth/renderer/RenderPipeline.h"
#include "luth/renderer/Renderer.h"
#include "luth/renderer/FrameTargets.h"
#include "luth/renderer/settings/SvgfSettings.h"
#include "luth/renderer/shader/ShaderLibrary.h"
#include "luth/scene/systems/RenderingSystem.h"
#include "luth/renderer/backend/vulkan/VulkanContext.h"
#include "luth/renderer/backend/vulkan/VulkanTexture.h"
#include "luth/core/FrameData.h"

namespace Luth
{
    namespace {
        // gbufferScale/dispatchW/dispatchH let a channel run at a working resolution below the full
        // G-buffer (half-res GI). scale==1 + dispatch==full is the identity path for full-res channels.
        // Mirrors svgf_reproject.slang's push_constant (7 floats + 3 ints + 1 uint = 44 B); the spec variant
        // shares the layout (confidenceScale unused there: a traced reflection has no reservoir).
        struct SvgfReprojectPC {
            f32 alphaColor;
            f32 alphaMoments;
            f32 historyCap;
            f32 depthThreshold;
            f32 normalThreshold;
            i32 gbufferScale;
            i32 dispatchW;
            i32 dispatchH;
            f32 antiFireflySigma;   // 3x3 mean + k*sigma clamp on the incoming sample; 0 = off
            f32 confidenceScale;    // reservoir-confidence history-cap shortening; 0 = off / spec variant
            u32 historyValid;       // 0: the view reset (ViewHistory), every history tap is rejected
        };
        static_assert(sizeof(SvgfReprojectPC) == 44, "SvgfReprojectPC must match svgf_reproject.slang push_constant");

        // Mirrors svgf_moments.slang's push_constant (2 floats + 3 ints = 20 B).
        struct SvgfMomentsPC {
            f32 phiDepth;
            f32 phiNormal;
            i32 gbufferScale;
            i32 dispatchW;
            i32 dispatchH;
        };
        static_assert(sizeof(SvgfMomentsPC) == 20, "SvgfMomentsPC must match svgf_moments.slang push_constant");

        // Mirrors svgf_atrous.slang's push_constant (2 ints + 3 floats + 3 ints + 1 float = 36 B).
        struct SvgfAtrousPC {
            i32 stepSize;
            i32 writeFinal;
            f32 phiColor;
            f32 phiNormal;
            f32 phiDepth;
            i32 gbufferScale;
            i32 dispatchW;
            i32 dispatchH;
            f32 phiRough;   // roughness edge-stop; spec channels only, diffuse channels pass 0
        };
        static_assert(sizeof(SvgfAtrousPC) == 36, "SvgfAtrousPC must match svgf_atrous.slang push_constant");

        // The signal's fields in ViewResources (four flat parallel sets). Array fields are length 2, the rest single.
        struct SignalRefs {
            std::shared_ptr<Texture>* colorHist;   // [2]
            std::shared_ptr<Texture>* moments;     // [2]
            std::shared_ptr<Texture>* geom;        // [2]
            std::shared_ptr<Texture>* atrous;      // [2]
            std::shared_ptr<Texture>* denoised;    // single
            std::shared_ptr<Texture>* noisy;       // single: the signal's radiance + hitDist image
            std::shared_ptr<Texture>* confidence;  // single, null for a signal without reservoirs
            VkDescriptorSet*          passthroughSet;
            VkDescriptorSet*          reprojectSet; // [2]
            VkDescriptorSet*          momentsSet;   // [2]
            VkDescriptorSet*          atrousSet;    // [2]
        };
        SignalRefs Resolve(DenoiseSignalId id, ViewResources& vr) {
            if (id == DenoiseSignalId::IndirectSpecular)
            {
                // Half-res reflections: a-trous final + passthrough write svgfSpecHalf (a bilateral upscale
                // resolves it into the full svgfSpecDenoised). Detect from the history extent vs the full
                // denoised image; mirrors the DiSpecular/Gi half detection, no setting plumbing.
                const bool specHalf = vr.svgfSpecHalf && vr.svgfSpecColorHist[0] && vr.svgfSpecDenoised
                    && std::static_pointer_cast<VKTexture>(vr.svgfSpecColorHist[0])->GetWidth()
                       < std::static_pointer_cast<VKTexture>(vr.svgfSpecDenoised)->GetWidth();
                return { vr.svgfSpecColorHist, vr.svgfSpecMoments, vr.svgfSpecGeom, vr.svgfSpecAtrous,
                         specHalf ? &vr.svgfSpecHalf : &vr.svgfSpecDenoised, &vr.reflRadiance, nullptr,
                         &vr.svgfSpecPassthroughDescSet, vr.svgfSpecReprojectDescSet,
                         vr.svgfSpecMomentsDescSet, vr.svgfSpecAtrousDescSet };
            }
            if (id == DenoiseSignalId::DirectSpecular)
            {
                const bool diSpecHalf = vr.svgfDiSpecHalf && vr.svgfDiSpecColorHist[0] && vr.svgfDiSpecDenoised
                    && std::static_pointer_cast<VKTexture>(vr.svgfDiSpecColorHist[0])->GetWidth()
                       < std::static_pointer_cast<VKTexture>(vr.svgfDiSpecDenoised)->GetWidth();
                return { vr.svgfDiSpecColorHist, vr.svgfDiSpecMoments, vr.svgfDiSpecGeom, vr.svgfDiSpecAtrous,
                         diSpecHalf ? &vr.svgfDiSpecHalf : &vr.svgfDiSpecDenoised, &vr.restirDISpec, &vr.restirConfidence,
                         &vr.svgfDiSpecPassthroughDescSet, vr.svgfDiSpecReprojectDescSet,
                         vr.svgfDiSpecMomentsDescSet, vr.svgfDiSpecAtrousDescSet };
            }
            if (id == DenoiseSignalId::IndirectDiffuse)
            {
                // Half-res GI: the chain runs below full res, so the a-trous final + passthrough write the
                // half svgfGiHalf (a bilateral upscale resolves it into the full svgfGiDenoised). Detect
                // from the history extent vs the full-res denoised image; no setting plumbing needed.
                const bool giHalf = vr.svgfGiHalf && vr.svgfGiColorHist[0] && vr.svgfGiDenoised
                    && std::static_pointer_cast<VKTexture>(vr.svgfGiColorHist[0])->GetWidth()
                       < std::static_pointer_cast<VKTexture>(vr.svgfGiDenoised)->GetWidth();
                return { vr.svgfGiColorHist, vr.svgfGiMoments, vr.svgfGiGeom, vr.svgfGiAtrous,
                         giHalf ? &vr.svgfGiHalf : &vr.svgfGiDenoised, &vr.restirGiDI, &vr.restirGiConfidence,
                         &vr.svgfGiPassthroughDescSet, vr.svgfGiReprojectDescSet,
                         vr.svgfGiMomentsDescSet, vr.svgfGiAtrousDescSet };
            }
            const bool diHalf = vr.svgfDiHalf && vr.svgfColorHist[0] && vr.svgfDenoised
                && std::static_pointer_cast<VKTexture>(vr.svgfColorHist[0])->GetWidth()
                   < std::static_pointer_cast<VKTexture>(vr.svgfDenoised)->GetWidth();
            return { vr.svgfColorHist, vr.svgfMoments, vr.svgfGeom, vr.svgfAtrous,
                     diHalf ? &vr.svgfDiHalf : &vr.svgfDenoised, &vr.restirDI, &vr.restirConfidence,
                     &vr.svgfPassthroughDescSet, vr.svgfReprojectDescSet,
                     vr.svgfMomentsDescSet, vr.svgfAtrousDescSet };
        }

        enum PassIndex { k_Reproject, k_Moments, k_Atrous, k_Passthrough };
        const char* PassName(DenoiseSignalId id, PassIndex pass)
        {
            static const char* names[][4] = {
                { "SvgfReproject",       "SvgfMoments",       "SvgfAtrous",       "SvgfPassthrough" },
                { "SvgfDiSpecReproject", "SvgfDiSpecMoments", "SvgfDiSpecAtrous", "SvgfDiSpecPassthrough" },
                { "SvgfGiReproject",     "SvgfGiMoments",     "SvgfGiAtrous",     "SvgfGiPassthrough" },
                { "SvgfSpecReproject",   "SvgfSpecMoments",   "SvgfSpecAtrous",   "SvgfSpecPassthrough" },
            };
            static_assert(std::size(names) == static_cast<size_t>(DenoiseSignalId::Count));
            return names[static_cast<size_t>(id)][pass];
        }

        HistoryChannel ChannelOf(DenoiseSignalId id)
        {
            switch (id)
            {
                case DenoiseSignalId::DirectSpecular:   return HistoryChannel::SvgfDiSpec;
                case DenoiseSignalId::IndirectDiffuse:  return HistoryChannel::SvgfGi;
                case DenoiseSignalId::IndirectSpecular: return HistoryChannel::SvgfRefl;
                default:                                return HistoryChannel::SvgfDi;
            }
        }

        constexpr const char* k_ReprojectShaders[2] = { "svgf_reproject.slang", "svgf_spec_reproject.slang" };
    }

    const SvgfSettings& SvgfDenoiser::Settings(DenoiseSignalId id) const
    {
        auto& sys = m_Pipeline->GetSystem();
        switch (id)
        {
            case DenoiseSignalId::DirectSpecular:   return sys.GetSvgfDiSpecSettings();
            case DenoiseSignalId::IndirectDiffuse:  return sys.GetSvgfGiSettings();
            case DenoiseSignalId::IndirectSpecular: return sys.GetSvgfSpecSettings();
            default:                                return sys.GetSvgfSettings();
        }
    }

    void SvgfDenoiser::Init(RenderPipeline& pipeline)
    {
        LH_PROFILE_FUNCTION();
        m_Pipeline = &pipeline;
        VkDevice device = VulkanContext::Get().GetDevice();

        // Linear clamp-to-edge: matches the ReSTIR/RT pass samplers for SceneDepth/SlimNormal.
        VkSamplerCreateInfo sampCI{ VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
        sampCI.magFilter    = VK_FILTER_LINEAR;
        sampCI.minFilter    = VK_FILTER_LINEAR;
        sampCI.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        sampCI.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        sampCI.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        sampCI.mipmapMode   = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        vkCreateSampler(device, &sampCI, nullptr, &m_Sampler);

        // Nearest for the reproject b10 matID binding (R16_UINT: integer formats lack
        // SAMPLED_IMAGE_FILTER_LINEAR_BIT, so the LINEAR sampler above trips VUID 04553).
        sampCI.magFilter = VK_FILTER_NEAREST;
        sampCI.minFilter = VK_FILTER_NEAREST;
        vkCreateSampler(device, &sampCI, nullptr, &m_NearestSampler);

        // Passthrough set (pass-local): b0 demodulated-DI sampler, b1 output storage image.
        {
            VkDescriptorSetLayoutBinding b[2]{};
            b[0].binding = 0; b[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; b[0].descriptorCount = 1; b[0].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
            b[1].binding = 1; b[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;          b[1].descriptorCount = 1; b[1].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
            VkDescriptorSetLayoutCreateInfo ci{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
            ci.bindingCount = 2; ci.pBindings = b;
            vkCreateDescriptorSetLayout(device, &ci, nullptr, &m_PassLayout);
        }

        // Reproject set (pass-local): b0-b3 current-frame samplers (DI, depth, normal, motion);
        // b4-b6 prev history storage (color+variance, moments+histLen, geom); b7-b9 curr history
        // storage; b10 slim matID sampler and b11 reservoir confidence (the motion variant's history gate and
        // cap; the spec variant's shader declares neither). History stays GENERAL (storage), so no UAB / per-frame rewrite;
        // the two sets are pre-built per parity and bound by the view's render parity. The denoised output moved to
        // the a-trous final level, so the reproject no longer binds it.
        {
            VkDescriptorSetLayoutBinding b[12]{};
            for (u32 i = 0; i < 12; ++i)
            {
                b[i].binding         = i;
                b[i].descriptorCount = 1;
                b[i].stageFlags      = VK_SHADER_STAGE_COMPUTE_BIT;
                b[i].descriptorType  = (i < 4 || i >= 10) ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER
                                                          : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            }
            VkDescriptorSetLayoutCreateInfo ci{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
            ci.bindingCount = 12; ci.pBindings = b;
            vkCreateDescriptorSetLayout(device, &ci, nullptr, &m_ReprojectLayout);
        }

        // Moments set (pass-local): b0 colorHist[curr] storage, b1 moments[curr] storage, b2 depth
        // sampler, b3 normal sampler, b4 svgfAtrous[0] storage (a-trous level-0 input).
        {
            VkDescriptorSetLayoutBinding b[5]{};
            const VkDescriptorType types[5] = {
                VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
            };
            for (u32 i = 0; i < 5; ++i)
            {
                b[i].binding = i; b[i].descriptorCount = 1; b[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
                b[i].descriptorType = types[i];
            }
            VkDescriptorSetLayoutCreateInfo ci{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
            ci.bindingCount = 5; ci.pBindings = b;
            vkCreateDescriptorSetLayout(device, &ci, nullptr, &m_MomentsLayout);
        }

        // A-trous set (pass-local): b0 svgfAtrous[IN] storage, b1 depth sampler, b2 normal sampler,
        // b3 svgfAtrous[OUT] storage, b4 svgfDenoised storage (final level), b5 slim roughness sampler
        // (spec channels' edge-stop; diffuse channels disable via phiRough 0). Two sets by iter parity.
        {
            VkDescriptorSetLayoutBinding b[6]{};
            const VkDescriptorType types[6] = {
                VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
            };
            for (u32 i = 0; i < 6; ++i)
            {
                b[i].binding = i; b[i].descriptorCount = 1; b[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
                b[i].descriptorType = types[i];
            }
            VkDescriptorSetLayoutCreateInfo ci{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
            ci.bindingCount = 6; ci.pBindings = b;
            vkCreateDescriptorSetLayout(device, &ci, nullptr, &m_AtrousLayout);
        }

        for (const char* name : { "svgf_passthrough.slang", k_ReprojectShaders[0], k_ReprojectShaders[1],
                                  "svgf_moments.slang", "svgf_atrous.slang" })
        {
            auto sh = ShaderLibrary::LoadEngine(std::string("shaders/") + name);
            if (sh && !sh->GetSpirV().empty()) BuildPipeline(name, sh->GetSpirV());
            else LH_LOG(Renderer, error, "SvgfDenoiser: failed to load {} SPIR-V", name);
        }
    }

    bool SvgfDenoiser::BuildPipeline(const std::string& name, const std::vector<u32>& spv)
    {
        std::unique_ptr<VKComputePipeline>* slot = nullptr;
        VkDescriptorSetLayout passLayout = VK_NULL_HANDLE;
        u32 pcSize = 0;
        if (name == "svgf_passthrough.slang")   { slot = &m_PassthroughPipeline;  passLayout = m_PassLayout; }
        else if (name == k_ReprojectShaders[0]) { slot = &m_ReprojectPipeline[0]; passLayout = m_ReprojectLayout; pcSize = sizeof(SvgfReprojectPC); }
        else if (name == k_ReprojectShaders[1]) { slot = &m_ReprojectPipeline[1]; passLayout = m_ReprojectLayout; pcSize = sizeof(SvgfReprojectPC); }
        else if (name == "svgf_moments.slang")  { slot = &m_MomentsPipeline;      passLayout = m_MomentsLayout;   pcSize = sizeof(SvgfMomentsPC); }
        else if (name == "svgf_atrous.slang")   { slot = &m_AtrousPipeline;       passLayout = m_AtrousLayout;    pcSize = sizeof(SvgfAtrousPC); }
        if (!slot || passLayout == VK_NULL_HANDLE) return false;

        // An in-flight frame may still bind the old pipeline.
        if (*slot) VulkanContext::Get().PushDeletion([p = slot->release()]() { delete p; });

        // The passthrough reads no globals; the rest bind Set 0 (nearZ/farZ, viewportSize) ahead of the pass-local set.
        std::vector<VkDescriptorSetLayout> layouts;
        std::vector<VkPushConstantRange>   ranges;
        if (pcSize > 0)
        {
            layouts.push_back(m_Pipeline->GetGlobal().GetSetLayout());
            ranges.push_back({ VK_SHADER_STAGE_COMPUTE_BIT, 0, pcSize });
        }
        layouts.push_back(passLayout);
        *slot = std::make_unique<VKComputePipeline>(spv, layouts, ranges);
        return true;
    }

    void SvgfDenoiser::Shutdown()
    {
        LH_PROFILE_FUNCTION();
        VkDevice device = VulkanContext::Get().GetDevice();
        m_PassthroughPipeline.reset();
        for (auto& p : m_ReprojectPipeline) p.reset();
        m_MomentsPipeline.reset();
        m_AtrousPipeline.reset();
        if (m_Sampler)        vkDestroySampler(device, m_Sampler, nullptr);
        if (m_NearestSampler) vkDestroySampler(device, m_NearestSampler, nullptr);
        if (m_PassLayout)      vkDestroyDescriptorSetLayout(device, m_PassLayout, nullptr);
        if (m_ReprojectLayout) vkDestroyDescriptorSetLayout(device, m_ReprojectLayout, nullptr);
        if (m_MomentsLayout)   vkDestroyDescriptorSetLayout(device, m_MomentsLayout, nullptr);
        if (m_AtrousLayout)    vkDestroyDescriptorSetLayout(device, m_AtrousLayout, nullptr);
        m_Sampler         = VK_NULL_HANDLE;
        m_NearestSampler  = VK_NULL_HANDLE;
        m_PassLayout      = VK_NULL_HANDLE;
        m_ReprojectLayout = VK_NULL_HANDLE;
        m_MomentsLayout   = VK_NULL_HANDLE;
        m_AtrousLayout    = VK_NULL_HANDLE;
        m_Pipeline = nullptr;
    }

    bool SvgfDenoiser::OnShaderReloaded(const std::string& name, const std::vector<u32>& spv)
    {
        LH_PROFILE_FUNCTION();
        return m_Pipeline && BuildPipeline(name, spv);
    }

    void SvgfDenoiser::AllocateViewSets(ViewResources& vr)
    {
        for (DenoiseSignalId id : m_Signals) AllocateSignalSets(id, vr);
    }

    void SvgfDenoiser::WriteView(ViewResources& vr, FrameTargets& targets)
    {
        for (DenoiseSignalId id : m_Signals) WriteSignalView(id, vr, targets);
    }

    void SvgfDenoiser::AllocateSignalSets(DenoiseSignalId id, ViewResources& vr)
    {
        LH_PROFILE_FUNCTION();
        if (vr.descPool == VK_NULL_HANDLE) return;
        VkDevice device = VulkanContext::Get().GetDevice();
        SignalRefs c = Resolve(id, vr);
        auto setName = [id](PassIndex pass, const char* suffix) { return std::string("View.") + PassName(id, pass) + suffix; };

        if (m_PassLayout != VK_NULL_HANDLE)
        {
            VkDescriptorSetAllocateInfo ai{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
            ai.descriptorPool = vr.descPool; ai.descriptorSetCount = 1; ai.pSetLayouts = &m_PassLayout;
            if (vkAllocateDescriptorSets(device, &ai, c.passthroughSet) != VK_SUCCESS)
            {
                LH_LOG(Renderer, error, "SvgfDenoiser: passthrough set alloc failed; bump view pool sizes");
                *c.passthroughSet = VK_NULL_HANDLE;
            }
            else VulkanContext::SetDebugName(*c.passthroughSet, setName(k_Passthrough, "").c_str());
        }

        if (m_ReprojectLayout != VK_NULL_HANDLE)
        {
            VkDescriptorSetLayout layouts[2] = { m_ReprojectLayout, m_ReprojectLayout };
            VkDescriptorSetAllocateInfo ai{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
            ai.descriptorPool = vr.descPool; ai.descriptorSetCount = 2; ai.pSetLayouts = layouts;
            if (vkAllocateDescriptorSets(device, &ai, c.reprojectSet) != VK_SUCCESS)
            {
                LH_LOG(Renderer, error, "SvgfDenoiser: reproject sets alloc failed; bump view pool sizes");
                c.reprojectSet[0] = c.reprojectSet[1] = VK_NULL_HANDLE;
            }
            else
            {
                VulkanContext::SetDebugName(c.reprojectSet[0], setName(k_Reproject, "0").c_str());
                VulkanContext::SetDebugName(c.reprojectSet[1], setName(k_Reproject, "1").c_str());
            }
        }

        if (m_MomentsLayout != VK_NULL_HANDLE)
        {
            VkDescriptorSetLayout layouts[2] = { m_MomentsLayout, m_MomentsLayout };
            VkDescriptorSetAllocateInfo ai{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
            ai.descriptorPool = vr.descPool; ai.descriptorSetCount = 2; ai.pSetLayouts = layouts;
            if (vkAllocateDescriptorSets(device, &ai, c.momentsSet) != VK_SUCCESS)
            {
                LH_LOG(Renderer, error, "SvgfDenoiser: moments sets alloc failed; bump view pool sizes");
                c.momentsSet[0] = c.momentsSet[1] = VK_NULL_HANDLE;
            }
            else
            {
                VulkanContext::SetDebugName(c.momentsSet[0], setName(k_Moments, "0").c_str());
                VulkanContext::SetDebugName(c.momentsSet[1], setName(k_Moments, "1").c_str());
            }
        }

        if (m_AtrousLayout != VK_NULL_HANDLE)
        {
            VkDescriptorSetLayout layouts[2] = { m_AtrousLayout, m_AtrousLayout };
            VkDescriptorSetAllocateInfo ai{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
            ai.descriptorPool = vr.descPool; ai.descriptorSetCount = 2; ai.pSetLayouts = layouts;
            if (vkAllocateDescriptorSets(device, &ai, c.atrousSet) != VK_SUCCESS)
            {
                LH_LOG(Renderer, error, "SvgfDenoiser: atrous sets alloc failed; bump view pool sizes");
                c.atrousSet[0] = c.atrousSet[1] = VK_NULL_HANDLE;
            }
            else
            {
                VulkanContext::SetDebugName(c.atrousSet[0], setName(k_Atrous, "0").c_str());
                VulkanContext::SetDebugName(c.atrousSet[1], setName(k_Atrous, "1").c_str());
            }
        }
    }

    void SvgfDenoiser::WriteSignalView(DenoiseSignalId id, ViewResources& vr, FrameTargets& targets)
    {
        LH_PROFILE_FUNCTION();
        VkDevice device = VulkanContext::Get().GetDevice();
        SignalRefs c = Resolve(id, vr);
        auto viewOf = [](const std::shared_ptr<Texture>& t) {
            return std::static_pointer_cast<VKTexture>(t)->GetImageView();
        };

        // Passthrough set: b0 noisy input sampler, b1 denoised storage.
        if (*c.passthroughSet != VK_NULL_HANDLE && *c.noisy && *c.denoised)
        {
            VkDescriptorImageInfo diIn{ m_Sampler, viewOf(*c.noisy), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
            VkDescriptorImageInfo outImg{ VK_NULL_HANDLE, viewOf(*c.denoised), VK_IMAGE_LAYOUT_GENERAL };
            VkWriteDescriptorSet w[2]{};
            w[0] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
            w[0].dstSet = *c.passthroughSet; w[0].dstBinding = 0;
            w[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; w[0].descriptorCount = 1; w[0].pImageInfo = &diIn;
            w[1] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
            w[1].dstSet = *c.passthroughSet; w[1].dstBinding = 1;
            w[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE; w[1].descriptorCount = 1; w[1].pImageInfo = &outImg;
            vkUpdateDescriptorSets(device, 2, w, 0, nullptr);
        }

        // Reproject sets: pre-build both parities (set[p] reads prev = [p^1], writes curr = [p]).
        // Reproject b3: DI/GI bind slim MOTION; the specular variant binds slim ROUGHNESS (it computes
        // the reflection's own motion internally via hit-distance virtual reprojection). b10 slim matID
        // is written for every signal (layout parity), b11 confidence only where the signal has one: the motion
        // variant's shader alone reads them.
        const std::shared_ptr<Texture> b3Tex = (id == DenoiseSignalId::IndirectSpecular)
            ? targets.GetSlimRoughness() : targets.GetSlimMotion();
        if (c.reprojectSet[0] != VK_NULL_HANDLE && *c.noisy
            && c.colorHist[0] && c.moments[0] && c.geom[0]
            && targets.GetSceneDepth() && targets.GetSlimNormal() && b3Tex
            && targets.GetSlimMaterialID() && (!c.confidence || *c.confidence))
        {
            const u32 bindings = c.confidence ? 12u : 11u;
            const VkImageView depthV  = viewOf(targets.GetSceneDepth());
            const VkImageView normalV = viewOf(targets.GetSlimNormal());
            const VkImageView motionV = viewOf(b3Tex);
            const VkImageView diV     = viewOf(*c.noisy);
            const VkImageView matIdV  = viewOf(targets.GetSlimMaterialID());

            for (u32 p = 0; p < 2; ++p)
            {
                const u32 q = p ^ 1u;  // prev parity
                VkDescriptorImageInfo info[12]{};
                info[0]  = { m_Sampler, diV,     VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
                info[1]  = { m_Sampler, depthV,  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
                info[2]  = { m_Sampler, normalV, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
                info[3]  = { m_Sampler, motionV, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
                info[4]  = { VK_NULL_HANDLE, viewOf(c.colorHist[q]), VK_IMAGE_LAYOUT_GENERAL };
                info[5]  = { VK_NULL_HANDLE, viewOf(c.moments[q]),   VK_IMAGE_LAYOUT_GENERAL };
                info[6]  = { VK_NULL_HANDLE, viewOf(c.geom[q]),      VK_IMAGE_LAYOUT_GENERAL };
                info[7]  = { VK_NULL_HANDLE, viewOf(c.colorHist[p]), VK_IMAGE_LAYOUT_GENERAL };
                info[8]  = { VK_NULL_HANDLE, viewOf(c.moments[p]),   VK_IMAGE_LAYOUT_GENERAL };
                info[9]  = { VK_NULL_HANDLE, viewOf(c.geom[p]),      VK_IMAGE_LAYOUT_GENERAL };
                info[10] = { m_NearestSampler, matIdV,  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
                if (c.confidence) info[11] = { m_Sampler, viewOf(*c.confidence), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };

                VkWriteDescriptorSet w[12]{};
                for (u32 i = 0; i < bindings; ++i)
                {
                    w[i] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
                    w[i].dstSet          = c.reprojectSet[p];
                    w[i].dstBinding      = i;
                    w[i].descriptorType  = (i < 4 || i >= 10) ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER
                                                              : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
                    w[i].descriptorCount = 1;
                    w[i].pImageInfo      = &info[i];
                }
                vkUpdateDescriptorSets(device, bindings, w, 0, nullptr);
            }
        }

        // Moments sets: per parity p, b0/b1 = colorHist[p]/moments[p] (the reproject's curr output),
        // b2/b3 depth/normal samplers, b4 svgfAtrous[0] (a-trous level-0 input; shared, not ping-ponged).
        if (c.momentsSet[0] != VK_NULL_HANDLE
            && c.colorHist[0] && c.moments[0] && c.atrous[0]
            && targets.GetSceneDepth() && targets.GetSlimNormal())
        {
            const VkImageView depthV  = viewOf(targets.GetSceneDepth());
            const VkImageView normalV = viewOf(targets.GetSlimNormal());
            const VkImageView a0V     = viewOf(c.atrous[0]);

            for (u32 p = 0; p < 2; ++p)
            {
                VkDescriptorImageInfo info[5]{};
                info[0] = { VK_NULL_HANDLE, viewOf(c.colorHist[p]), VK_IMAGE_LAYOUT_GENERAL };
                info[1] = { VK_NULL_HANDLE, viewOf(c.moments[p]),   VK_IMAGE_LAYOUT_GENERAL };
                info[2] = { m_Sampler, depthV,  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
                info[3] = { m_Sampler, normalV, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
                info[4] = { VK_NULL_HANDLE, a0V, VK_IMAGE_LAYOUT_GENERAL };

                const VkDescriptorType types[5] = {
                    VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                    VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                    VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                };
                VkWriteDescriptorSet w[5]{};
                for (u32 i = 0; i < 5; ++i)
                {
                    w[i] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
                    w[i].dstSet = c.momentsSet[p]; w[i].dstBinding = i;
                    w[i].descriptorType = types[i]; w[i].descriptorCount = 1; w[i].pImageInfo = &info[i];
                }
                vkUpdateDescriptorSets(device, 5, w, 0, nullptr);
            }
        }

        // A-trous sets: per iter parity ip, b0 = svgfAtrous[ip] (in), b3 = svgfAtrous[ip^1] (out),
        // b1/b2 depth/normal samplers, b4 svgfDenoised (final-level output), b5 slim roughness (spec
        // channels' edge-stop; bound for every channel, diffuse ones disable via phiRough 0).
        if (c.atrousSet[0] != VK_NULL_HANDLE
            && c.atrous[0] && c.atrous[1] && *c.denoised
            && targets.GetSceneDepth() && targets.GetSlimNormal() && targets.GetSlimRoughness())
        {
            const VkImageView depthV  = viewOf(targets.GetSceneDepth());
            const VkImageView normalV = viewOf(targets.GetSlimNormal());
            const VkImageView denV    = viewOf(*c.denoised);
            const VkImageView roughV  = viewOf(targets.GetSlimRoughness());

            for (u32 ip = 0; ip < 2; ++ip)
            {
                const u32 op = ip ^ 1u;
                VkDescriptorImageInfo info[6]{};
                info[0] = { VK_NULL_HANDLE, viewOf(c.atrous[ip]), VK_IMAGE_LAYOUT_GENERAL };
                info[1] = { m_Sampler, depthV,  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
                info[2] = { m_Sampler, normalV, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
                info[3] = { VK_NULL_HANDLE, viewOf(c.atrous[op]), VK_IMAGE_LAYOUT_GENERAL };
                info[4] = { VK_NULL_HANDLE, denV, VK_IMAGE_LAYOUT_GENERAL };
                info[5] = { m_Sampler, roughV,  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };

                const VkDescriptorType types[6] = {
                    VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                    VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                    VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                    VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                };
                VkWriteDescriptorSet w[6]{};
                for (u32 i = 0; i < 6; ++i)
                {
                    w[i] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
                    w[i].dstSet = c.atrousSet[ip]; w[i].dstBinding = i;
                    w[i].descriptorType = types[i]; w[i].descriptorCount = 1; w[i].pImageInfo = &info[i];
                }
                vkUpdateDescriptorSets(device, 6, w, 0, nullptr);
            }
        }
    }

    DenoiseOutputs SvgfDenoiser::AddPasses(RG::RenderGraph& rg, const DenoiseInputs& in)
    {
        DenoiseOutputs out;
        for (const DenoiseSignal& signal : in.signals) out[signal.id] = AddSignal(rg, in.guides, signal);
        return out;
    }

    RG::ResourceHandle SvgfDenoiser::AddSignal(RG::RenderGraph& rg, const DenoiseGuides& guides, const DenoiseSignal& signal)
    {
        LH_PROFILE_FUNCTION();
        if (!signal.radianceHitDist.IsValid()) return {};

        ViewResources* vr = m_Pipeline ? m_Pipeline->GetCurrentViewResources() : nullptr;
        if (!vr) return {};
        SignalRefs c = Resolve(signal.id, *vr);
        if (!*c.denoised) return {};

        const bool chainReady = m_ReprojectPipeline[ReprojectVariant(signal.id)] && m_MomentsPipeline && m_AtrousPipeline
            && c.reprojectSet[0] != VK_NULL_HANDLE
            && c.momentsSet[0] != VK_NULL_HANDLE
            && c.atrousSet[0] != VK_NULL_HANDLE
            && c.colorHist[0] && c.moments[0] && c.atrous[0] && c.atrous[1];
        if (Settings(signal.id).enabled && chainReady)
            return AddDenoiseChain(rg, guides, signal);
        if (m_PassthroughPipeline && *c.passthroughSet != VK_NULL_HANDLE)
            return AddPassthroughPass(rg, signal);
        return {};
    }

    RG::ResourceHandle SvgfDenoiser::AddDenoiseChain(RG::RenderGraph& rg, const DenoiseGuides& guides,
                                                     const DenoiseSignal& signal)
    {
        LH_PROFILE_FUNCTION();
        const DenoiseSignalId id = signal.id;
        const SvgfSettings&   s  = Settings(id);

        // Working resolution = the signal's history-texture extent. Half-res GI runs the whole chain
        // below the full G-buffer; full-res channels keep chW/chH == full -> scale 1 (identity remap).
        ViewResources* vrTop = m_Pipeline ? m_Pipeline->GetCurrentViewResources() : nullptr;
        u32 chW = vrTop ? vrTop->width  : 0u;
        u32 chH = vrTop ? vrTop->height : 0u;
        if (vrTop)
        {
            SignalRefs cr = Resolve(id, *vrTop);
            if (cr.colorHist[0])
            {
                auto wt = std::static_pointer_cast<VKTexture>(cr.colorHist[0]);
                chW = wt->GetWidth();
                chH = wt->GetHeight();
            }
        }
        const i32 gbufScale = (vrTop && chW == vrTop->width && chH == vrTop->height) ? 1 : 2;

        SvgfReprojectPC rpc{};
        rpc.alphaColor       = s.alphaColor;
        rpc.alphaMoments     = s.alphaMoments;
        rpc.historyCap       = static_cast<f32>(s.historyCap);
        rpc.depthThreshold   = s.depthThreshold;
        rpc.normalThreshold  = s.normalThreshold;
        rpc.gbufferScale     = gbufScale;
        rpc.dispatchW        = static_cast<i32>(chW);
        rpc.dispatchH        = static_cast<i32>(chH);
        rpc.antiFireflySigma = s.antiFireflySigma;
        rpc.confidenceScale  = signal.confidence.IsValid() ? s.confidenceScale : 0.0f;
        const HistoryChannel hc = ChannelOf(id);
        rpc.historyValid = vrTop && vrTop->history.Valid(hc) ? 1u : 0u;
        if (vrTop) vrTop->history.Written(hc);

        SvgfMomentsPC mpc{};
        mpc.phiDepth     = s.phiDepth;
        mpc.phiNormal    = s.phiNormal;
        mpc.gbufferScale = gbufScale;
        mpc.dispatchW    = static_cast<i32>(chW);
        mpc.dispatchH    = static_cast<i32>(chH);

        const u32 frameAbs = static_cast<u32>(Renderer::GetFrameData()->GetRenderFrameIndex());
        const u32 fp       = vrTop ? vrTop->history.Parity() : 0u;                     // reproject/moments curr parity
        const u32 N        = std::max(1u, s.atrousIterations);

        // Import each distinct VkImage at most ONCE per frame: re-importing aliases distinct RG nodes
        // (a known hazard). colorHist[fp], moments[fp], svgfAtrous[0], svgfAtrous[1], svgfDenoised each
        // get exactly one ImportResource; their handles thread forward across the chain so the RG inserts
        // the within-frame barriers. History geom[fp] (reproject b9) stays descriptor-only (cross-frame).
        auto importTex = [&rg](const std::shared_ptr<Texture>& t, const char* name) {
            auto vt = std::static_pointer_cast<VKTexture>(t);
            RG::TextureDesc d;
            d.name   = name;
            d.width  = vt->GetWidth();
            d.height = vt->GetHeight();
            d.format = RG::TextureFormat::RGBA16_Float;
            return rg.ImportResource(d, (void*)vt->GetImage(), (void*)vt->GetImageView(),
                                     RG::ResourceState::Undefined);
        };

        // Reproject: writes colorHist[fp] (integrated color + temporal variance) + moments[fp]. The
        // current-frame inputs (DI/depth/normal/motion) come in through the RG; the curr history images
        // are imported here and their handles (hColor/hMom) thread into the moments read.
        struct ReprojData {
            RG::ResourceHandle noisy, depth, normal, b3, matId, confidence;
            RG::ResourceHandle color, mom;
        };
        RG::ResourceHandle hColor{}, hMom{};
        rg.AddComputePass<ReprojData>(
            PassName(id, k_Reproject),
            RG::QueueFamily::AsyncCompute,
            [&, this](ReprojData& data, RG::RenderPassBuilder& builder) {
                const RG::ResourceHandle b3 = (id == DenoiseSignalId::IndirectSpecular) ? guides.roughness : guides.motion;
                data.noisy = builder.ReadStorageImage(signal.radianceHitDist);
                if (guides.depth.IsValid())      data.depth      = builder.ReadStorageImage(guides.depth);
                if (guides.normal.IsValid())     data.normal     = builder.ReadStorageImage(guides.normal);
                if (b3.IsValid())                data.b3         = builder.ReadStorageImage(b3);
                if (signal.confidence.IsValid()) data.confidence = builder.ReadStorageImage(signal.confidence);
                // b10 matID is bound for every signal, so it must be declared for every signal too:
                // the slim pass leaves it COLOR_ATTACHMENT_OPTIMAL and only this read moves it to the
                // SHADER_READ_ONLY the descriptor claims (VUID 09600).
                if (guides.materialID.IsValid()) data.matId = builder.ReadStorageImage(guides.materialID);

                ViewResources* vr = m_Pipeline->GetCurrentViewResources();
                SignalRefs c = Resolve(id, *vr);
                data.color = importTex(c.colorHist[fp], "SvgfColorHistCurr");
                data.color = builder.WriteStorageImage(data.color);
                hColor     = data.color;
                data.mom   = importTex(c.moments[fp], "SvgfMomentsCurr");
                data.mom   = builder.WriteStorageImage(data.mom);
                hMom       = data.mom;
            },
            [this, rpc, id](ReprojData&, RG::RenderPassContext& ctx) {
                VkCommandBuffer cmd = ctx.commandBuffer;
                ViewResources*  vr  = m_Pipeline->GetCurrentViewResources();
                if (!vr) return;
                SignalRefs c = Resolve(id, *vr);
                const u32 fa = static_cast<u32>(Renderer::GetFrameData()->GetRenderFrameIndex());
                const u32 parity = vr->history.Parity();
                const u32 sl     = fa % MAX_FRAMES_IN_FLIGHT;
                if (c.reprojectSet[parity] == VK_NULL_HANDLE) return;

                VKComputePipeline& pipeline = *m_ReprojectPipeline[ReprojectVariant(id)];
                pipeline.Bind(cmd);
                VkDescriptorSet sets[2] = { vr->globalDescriptorSet[sl], c.reprojectSet[parity] };
                vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                    pipeline.GetLayout(), 0, 2, sets, 0, nullptr);
                vkCmdPushConstants(cmd, pipeline.GetLayout(),
                    VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(SvgfReprojectPC), &rpc);

                const u32 gx = (static_cast<u32>(rpc.dispatchW) + 7) / 8;
                const u32 gy = (static_cast<u32>(rpc.dispatchH) + 7) / 8;
                vkCmdDispatch(cmd, gx, gy, 1);
            });

        // Moments: reads colorHist[fp] + moments[fp] (threaded hColor/hMom -> reproject->moments RAW
        // barrier), writes svgfAtrous[0]. Depth/normal are descriptor-only (already SHADER_READ_ONLY
        // from the reproject's RG reads). svgfAtrous[0] is imported ONCE here; hA0 threads into a-trous.
        struct MomentsData {
            RG::ResourceHandle color, mom, out;
        };
        RG::ResourceHandle hA0{};
        rg.AddComputePass<MomentsData>(
            PassName(id, k_Moments),
            RG::QueueFamily::AsyncCompute,
            [&, this](MomentsData& data, RG::RenderPassBuilder& builder) {
                // GENERAL-preserving reads: colorHist/moments are STORAGE images (imageLoad in the
                // shader), so they must stay GENERAL; ReadStorageImage would transition them to
                // SHADER_READ_ONLY and mismatch the STORAGE_IMAGE descriptor.
                data.color = builder.ReadStorageImageGeneral(hColor);
                data.mom   = builder.ReadStorageImageGeneral(hMom);

                ViewResources* vr = m_Pipeline->GetCurrentViewResources();
                SignalRefs c = Resolve(id, *vr);
                data.out = importTex(c.atrous[0], "SvgfAtrous0");
                data.out = builder.WriteStorageImage(data.out);
                hA0      = data.out;
            },
            [this, mpc, id](MomentsData&, RG::RenderPassContext& ctx) {
                VkCommandBuffer cmd = ctx.commandBuffer;
                ViewResources*  vr  = m_Pipeline->GetCurrentViewResources();
                if (!vr) return;
                SignalRefs c = Resolve(id, *vr);
                const u32 fa = static_cast<u32>(Renderer::GetFrameData()->GetRenderFrameIndex());
                const u32 parity = vr->history.Parity();
                const u32 sl     = fa % MAX_FRAMES_IN_FLIGHT;
                if (c.momentsSet[parity] == VK_NULL_HANDLE) return;

                m_MomentsPipeline->Bind(cmd);
                VkDescriptorSet sets[2] = { vr->globalDescriptorSet[sl], c.momentsSet[parity] };
                vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                    m_MomentsPipeline->GetLayout(), 0, 2, sets, 0, nullptr);
                vkCmdPushConstants(cmd, m_MomentsPipeline->GetLayout(),
                    VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(SvgfMomentsPC), &mpc);

                const u32 gx = (static_cast<u32>(mpc.dispatchW) + 7) / 8;
                const u32 gy = (static_cast<u32>(mpc.dispatchH) + 7) / 8;
                vkCmdDispatch(cmd, gx, gy, 1);
            });

        // A-trous: N levels ping-ponging svgfAtrous[0]/[1] with a doubling step. hA[2] tracks the live
        // handle per slot: hA[0] starts as the moments output; svgfAtrous[1] is imported ONCE (the first
        // time it is written, i==0). Each level reads hA[in] and writes hA[out] (threaded -> per-level
        // RAW barrier). The final level also writes svgfDenoised (imported once -> hDen).
        RG::ResourceHandle hA[2] = { hA0, {} };
        RG::ResourceHandle hDen{};
        for (u32 i = 0; i < N; ++i)
        {
            const u32  inPar   = i & 1u;
            const u32  outPar  = inPar ^ 1u;
            const bool isFinal = (i == N - 1);
            const i32  stepSize = 1 << i;

            SvgfAtrousPC apc{};
            apc.stepSize     = stepSize;
            apc.writeFinal   = isFinal ? 1 : 0;
            apc.phiColor     = s.phiColor;
            apc.phiNormal    = s.phiNormal;
            apc.phiDepth     = s.phiDepth;
            apc.gbufferScale = gbufScale;
            apc.dispatchW    = static_cast<i32>(chW);
            apc.dispatchH    = static_cast<i32>(chH);
            apc.phiRough     = IsSpecular(id) ? s.phiRough : 0.0f;

            struct AtrousData {
                RG::ResourceHandle in, out, den, rough;
            };
            rg.AddComputePass<AtrousData>(
                PassName(id, k_Atrous),
                RG::QueueFamily::AsyncCompute,
                [&, this](AtrousData& data, RG::RenderPassBuilder& builder) {
                    data.in = builder.ReadStorageImageGeneral(hA[inPar]);  // STORAGE imageLoad; keep GENERAL
                    // b5 slim roughness is bound for every signal, so every signal declares it: otherwise a
                    // diffuse signal running before any other roughness reader samples a COLOR_ATTACHMENT image.
                    if (guides.roughness.IsValid()) data.rough = builder.ReadStorageImage(guides.roughness);

                    ViewResources* vr = m_Pipeline->GetCurrentViewResources();
                    SignalRefs c = Resolve(id, *vr);
                    if (!hA[outPar].IsValid())
                        hA[outPar] = importTex(c.atrous[outPar], "SvgfAtrousAlt");
                    data.out   = builder.WriteStorageImage(hA[outPar]);
                    hA[outPar] = data.out;

                    // b4 svgfDenoised is bound on EVERY level (only the final one stores, via writeFinal),
                    // so every level must declare it or the non-final dispatches see it still in the
                    // SHADER_READ_ONLY the previous frame's consumer left, against a GENERAL descriptor.
                    if (!hDen.IsValid())
                        hDen = importTex(*c.denoised, "SvgfDenoised");
                    data.den = builder.WriteStorageImage(hDen);
                    hDen     = data.den;
                },
                [this, apc, inPar, id](AtrousData&, RG::RenderPassContext& ctx) {
                    VkCommandBuffer cmd = ctx.commandBuffer;
                    ViewResources*  vr  = m_Pipeline->GetCurrentViewResources();
                    if (!vr) return;
                    SignalRefs c = Resolve(id, *vr);
                    const u32 sl = static_cast<u32>(Renderer::GetFrameData()->GetRenderFrameIndex())
                                 % MAX_FRAMES_IN_FLIGHT;
                    if (c.atrousSet[inPar] == VK_NULL_HANDLE) return;

                    m_AtrousPipeline->Bind(cmd);
                    VkDescriptorSet sets[2] = { vr->globalDescriptorSet[sl], c.atrousSet[inPar] };
                    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                        m_AtrousPipeline->GetLayout(), 0, 2, sets, 0, nullptr);
                    vkCmdPushConstants(cmd, m_AtrousPipeline->GetLayout(),
                        VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(SvgfAtrousPC), &apc);

                    const u32 gx = (static_cast<u32>(apc.dispatchW) + 7) / 8;
                    const u32 gy = (static_cast<u32>(apc.dispatchH) + 7) / 8;
                    vkCmdDispatch(cmd, gx, gy, 1);
                });
        }

        return hDen;
    }

    RG::ResourceHandle SvgfDenoiser::AddPassthroughPass(RG::RenderGraph& rg, const DenoiseSignal& signal)
    {
        LH_PROFILE_FUNCTION();
        const DenoiseSignalId id = signal.id;
        struct PassData {
            RG::ResourceHandle noisy;
            RG::ResourceHandle out;
        };
        RG::ResourceHandle outHandle{};
        rg.AddComputePass<PassData>(
            PassName(id, k_Passthrough),
            RG::QueueFamily::AsyncCompute,
            [&, this](PassData& data, RG::RenderPassBuilder& builder) {
                data.noisy = builder.ReadStorageImage(signal.radianceHitDist);

                ViewResources* vr = m_Pipeline->GetCurrentViewResources();
                SignalRefs c = Resolve(id, *vr);
                auto outTex = std::static_pointer_cast<VKTexture>(*c.denoised);
                RG::TextureDesc desc;
                desc.name   = "SvgfDenoised";
                desc.width  = outTex->GetWidth();
                desc.height = outTex->GetHeight();
                desc.format = RG::TextureFormat::RGBA16_Float;
                data.out = rg.ImportResource(desc,
                    (void*)outTex->GetImage(), (void*)outTex->GetImageView(),
                    RG::ResourceState::Undefined);
                data.out = builder.WriteStorageImage(data.out);
                outHandle = data.out;
            },
            [this, id](PassData&, RG::RenderPassContext& ctx) {
                VkCommandBuffer cmd = ctx.commandBuffer;
                ViewResources*  vr  = m_Pipeline->GetCurrentViewResources();
                if (!vr) return;
                SignalRefs c = Resolve(id, *vr);
                if (*c.passthroughSet == VK_NULL_HANDLE) return;

                m_PassthroughPipeline->Bind(cmd);
                VkDescriptorSet sets[1] = { *c.passthroughSet };
                vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                    m_PassthroughPipeline->GetLayout(), 0, 1, sets, 0, nullptr);

                auto outTex = (c.denoised && *c.denoised)
                    ? std::static_pointer_cast<VKTexture>(*c.denoised) : nullptr;
                const u32 groupX = ((outTex ? outTex->GetWidth()  : vr->width)  + 7) / 8;
                const u32 groupY = ((outTex ? outTex->GetHeight() : vr->height) + 7) / 8;
                vkCmdDispatch(cmd, groupX, groupY, 1);
            });
        return outHandle;
    }
}
