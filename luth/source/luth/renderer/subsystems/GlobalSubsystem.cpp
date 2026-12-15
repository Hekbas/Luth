#include "luthpch.h"
#include "luth/renderer/subsystems/GlobalSubsystem.h"
#include "luth/renderer/RenderPipeline.h"
#include "luth/renderer/Renderer.h"
#include "luth/renderer/TaaJitter.h"
#include "luth/renderer/backend/vulkan/VulkanContext.h"
#include "luth/scene/systems/RenderingSystem.h"
#include "luth/core/FrameData.h"
#include "luth/core/time/Time.h"
#include "luth/jobs/JobSystem.h"
#include "luth/memory/GPUTaggedPageAllocator.h"
#include "luth/renderer/material/MaterialLayoutGuard.h"
#include "luth/resources/FileSystem.h"
#include "luth/renderer/PhotometricUnits.h"
#include "luth/renderer/settings/HarnessRenderSettings.h"
#include "luth/core/RenderSnapshot.h"

namespace Luth
{
    void GlobalSubsystem::Init(RenderPipeline& pipeline)
    {
        LH_PROFILE_FUNCTION();
        m_Pipeline = &pipeline;
        VkDevice device = VulkanContext::Get().GetDevice();

        // Loud init-time guard: GlobalUniforms (Set 0 UBO) must stay byte-identical to globals.slang's
        // std140 mirror; a reordered/inserted field silently desyncs every shader that reads the UBO.
        #define LH_GU(f) MaterialLayoutGuard::CppField{ #f, offsetof(GlobalUniforms, f) }
        static constexpr MaterialLayoutGuard::CppField kGuFields[] = {
            LH_GU(viewProjRel), LH_GU(prevViewProjRel), LH_GU(view), LH_GU(projection),
            LH_GU(cameraPos), LH_GU(time), LH_GU(iblIntensity), LH_GU(skyboxIntensity), LH_GU(viewportSize),
            LH_GU(nearZ), LH_GU(farZ), LH_GU(fogMedium), LH_GU(fogAlbedoG), LH_GU(fogGrid), LH_GU(prevFogGrid),
            LH_GU(fogFrame),
            LH_GU(volNoiseParams), LH_GU(volNoiseWind), LH_GU(fogScatter), LH_GU(fogBounds), LH_GU(fogSun), LH_GU(specAaParams),
            LH_GU(taaParams), LH_GU(prevJitter), LH_GU(rtShadowParams), LH_GU(restirParams),
            LH_GU(pathTraceParams), LH_GU(reflParams), LH_GU(invViewProjRel),
            LH_GU(prevInvViewProjRel), LH_GU(prevCameraPos), LH_GU(exposureParams),
            LH_GU(skyParams), LH_GU(sunDisk), LH_GU(sunToward),
            MaterialLayoutGuard::CppField{ "geomTable", offsetof(GlobalUniforms, geomTableLo) },
            MaterialLayoutGuard::CppField{ "cacheTable", offsetof(GlobalUniforms, cacheKeysLo) },
            MaterialLayoutGuard::CppField{ "cacheParams", offsetof(GlobalUniforms, cacheCapacity) },
            LH_GU(cacheAnchor),
            MaterialLayoutGuard::CppField{ "envTable", offsetof(GlobalUniforms, envTableLo) },
            LH_GU(internalSize), LH_GU(outputSize), LH_GU(upscaleParams),
        };
        #undef LH_GU
        MaterialLayoutGuard::Validate(FileSystem::EngineAssetsPath("shaders/common/globals.slang"),
                                      "GlobalUniforms", kGuFields, sizeof(GlobalUniforms));

        // Set 0 layout: 0 = GlobalUBO, 1-3 = IBL samplers, 4 = GTAO sampler, 5 = GTAO UBO, 6 = TLAS,
        // 7 = full-resolution environment cube, 8 = clamped-energy stats (common/clamp_stats.slang),
        // 9 = area-light LTC table, 10 = glass interface energy table.
        VkDescriptorSetLayoutBinding bindings[11] = {};

        bindings[0].binding = 0;
        bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        bindings[0].descriptorCount = 1;
        // COMPUTE added so VolumetricSubsystem's inject pass + rt_sun_shadows.comp can sample
        // camera uniforms (the *Rel matrices, rtShadowParams) via rayQuery-in-compute.
        bindings[0].stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT
                               | VK_SHADER_STAGE_COMPUTE_BIT;

        for (u32 i = 1; i <= 4; ++i)
        {
            bindings[i].binding = i;
            bindings[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            bindings[i].descriptorCount = 1;
            // COMPUTE added so VolumetricSubsystem's inject pass can sample IBL irradiance (b1)
            // for the 2nd-order multi-scatter ambient term.
            bindings[i].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT;
        }

        bindings[5].binding = 5;
        bindings[5].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        bindings[5].descriptorCount = 1;
        bindings[5].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;

        // TLAS binding. Stage flags span ray-query (frag/compute) + future RT-pipeline consumers.
        // PARTIALLY_BOUND keeps boot / scene-empty frames legal: shaders that don't statically
        // access binding 6 don't require the descriptor to be populated.
        bindings[6].binding         = 6;
        bindings[6].descriptorType  = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
        bindings[6].descriptorCount = 1;
        bindings[6].stageFlags      = VK_SHADER_STAGE_FRAGMENT_BIT
                                    | VK_SHADER_STAGE_COMPUTE_BIT
                                    | VK_SHADER_STAGE_RAYGEN_BIT_KHR
                                    | VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR
                                    | VK_SHADER_STAGE_MISS_BIT_KHR;

        bindings[7].binding         = 7;
        bindings[7].descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        bindings[7].descriptorCount = 1;
        bindings[7].stageFlags      = VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT;

        bindings[8].binding         = 8;
        bindings[8].descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        bindings[8].descriptorCount = 1;
        bindings[8].stageFlags      = VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT;

        // Area-light LTC table (common/ltc.slang).
        bindings[9].binding         = 9;
        bindings[9].descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        bindings[9].descriptorCount = 1;
        bindings[9].stageFlags      = VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT;

        // Glass interface energy table (common/brdf.slang).
        bindings[10].binding         = 10;
        bindings[10].descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        bindings[10].descriptorCount = 1;
        bindings[10].stageFlags      = VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT;

        // invariant: cycled per-frame slots still need UAB; write-vs-still-pending
        // races slip past the slot rotation in practice (validation layer 03047).
        VkDescriptorBindingFlags bindingFlags[11] = {};
        for (u32 i = 0; i < 6; ++i)
            bindingFlags[i] = VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT;
        bindingFlags[6] = VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT
                        | VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT;
        // Partially bound like the TLAS: written with the other IBL bindings once IBL is ready.
        bindingFlags[7] = VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT
                        | VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT;
        bindingFlags[8] = VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT
                        | VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT;
        bindingFlags[9] = VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT
                        | VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT;
        bindingFlags[10] = VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT
                         | VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT;
        VkDescriptorSetLayoutBindingFlagsCreateInfo bindingFlagsCI{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO };
        bindingFlagsCI.bindingCount  = 11;
        bindingFlagsCI.pBindingFlags = bindingFlags;

        VkDescriptorSetLayoutCreateInfo layoutInfo{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
        layoutInfo.pNext        = &bindingFlagsCI;
        layoutInfo.flags        = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT;
        layoutInfo.bindingCount = 11;
        layoutInfo.pBindings    = bindings;
        vkCreateDescriptorSetLayout(device, &layoutInfo, nullptr, &m_GlobalSetLayout);
    }

    void GlobalSubsystem::Shutdown()
    {
        LH_PROFILE_FUNCTION();
        if (m_GlobalSetLayout)
        {
            vkDestroyDescriptorSetLayout(VulkanContext::Get().GetDevice(), m_GlobalSetLayout, nullptr);
            m_GlobalSetLayout = VK_NULL_HANDLE;
        }
    }

    // Allocates a per-frame UBO region from GPUTaggedPageAllocator and rebinds Set 0 binding 0 + Grid set
    // binding 0 to it. invariant: the Grid set's binding 0 shares this exact region AND the same per-frame
    // slot; the two writes MUST stay in one batched call to avoid double-allocating per frame, and both must
    // use the same `slot` so the next frame's allocator doesn't overwrite a region the previous frame's
    // Grid binding still references (see arch/rendering-pipeline.md).
    void GlobalSubsystem::UpdateUBO(const CameraParams& camera, const DirectionalLightShadowParams& shadowParams)
    {
        LH_PROFILE_FUNCTION();
        m_FrameShadowParams = shadowParams;

        GlobalUniforms ubo{};
        ubo.view = camera.view;
        ubo.projection = camera.projection;
        ubo.projection[1][1] *= -1.0f;  // Vulkan Y-flip (shader only, not ImGuizmo)
        // Un-jittered projection snapshot, taken before ApplyJitter mutates ubo.projection: feeds the
        // TAA resolve's sky reprojection (depth == 1 rasterizes no motion vector).
        const Mat4 projNoJitter = ubo.projection;

        // Per-view prev-VP + viewport size: stored on ViewResources, NOT on GlobalSubsystem. A single
        // global cross-contaminates between Scene + Game panels (huge motion vectors for static geometry).
        ViewResources* vr = m_Pipeline->GetCurrentViewResources();
        const PostProcessSettings& pps = m_Pipeline->GetSystem().GetPostProcessSettings();

        // Exposure first: every emitter this view uploads (sky below, light SSBO in BuildGraph) is
        // pre-exposed with it. Compensation is a display grade, not part of pre-exposure, so clamps keep
        // their meaning at the scene's EV. see PhotometricUnits.h
        const RenderSnapshot& snap = Renderer::GetFrameData()->RenderFrame().Snapshot;
        const HarnessRenderSettings& iso = HarnessRenderSettings::Get();
        ViewResources::ExposureState es{};
        es.ev100       = (vr ? m_Pipeline->GetAutoExposure().Resolve(*vr, snap.environment.exposure)
                             : snap.environment.exposure.ev100) + iso.evOffset;
        es.preExposure = Units::ExposureFromEV100(es.ev100);
        es.exposure    = es.preExposure * std::exp2(pps.exposureCompensation);
        // A fresh view (allocation, resize) has preExposure 0: no history to rescale.
        // A reset view has no history to rescale either.
        const bool historyReset = vr && vr->history.ResetThisRender();
        es.prevPreExposure = (vr && vr->exposure.preExposure > 0.0f && !historyReset) ? vr->exposure.preExposure : es.preExposure;
        if (vr) vr->exposure = es;
        ubo.exposureParams = Vec4(es.preExposure, es.preExposure / es.prevPreExposure, es.exposure, es.ev100);

        // TAA jitter: Halton(2,3) sub-pixel offset on the projection matrix BEFORE the view-projection
        // compute. All rendered passes (DepthPrepass, SlimGBuffer, Geometry, Shadow, Skybox) use the
        // jittered projection; motion vectors naturally absorb the jitter delta (standard Karis recipe).
        // Disabled when TAA is off so users don't see pure shimmer with no resolve pass to integrate it.
        // Also disabled in PathTrace mode: the reference accumulates over a STATIC view-projection (the
        // megakernel does its own per-sample jitter), so a moving Halton jitter would restart the
        // accumulation every frame (it feeds the PT reset hash via m_CachedViewProj).
        const bool ptMode   = m_Pipeline->ViewPathTraced();
        const bool jittered = m_Pipeline->ViewJitteredKernel();
        Vec2 thisFrameJitter{ 0.0f, 0.0f };
        const bool viewJitters = vr && (pps.taaEnabled || iso.jitterPhases > 0) && iso.jitter != 0 && !ptMode && vr->width > 0 && vr->height > 0;
        if (viewJitters)
        {
            const u64 seedFrame = Renderer::GetFrameData()->GetSeedFrameIndex();
            const u32 phases    = iso.jitterPhases > 0 ? iso.jitterPhases
                                : jittered ? TAA::PhaseCount(vr->width, vr->outputWidth) : 0u;
            thisFrameJitter    = phases > 0 ? TAA::SampleHaltonN(seedFrame, phases) : TAA::SampleHalton(seedFrame);
            ubo.projection     = TAA::ApplyJitter(ubo.projection, thisFrameJitter, vr->width, vr->height);
        }
        // Shader matrices take camera-relative positions (WorldToClip in globals.slang): with the translation inside, a
        // float32 matrix loses |camera| / near in depth, and surfaces far from the origin reconstruct behind themselves.
        // Doubles for the product and the inverse: the near plane makes both ill-conditioned.
        const DMat4 vpRel  = DMat4(ubo.projection) * DMat4(Mat3(ubo.view));
        ubo.viewProjRel    = Mat4(vpRel);
        ubo.invViewProjRel = Mat4(Math::Inverse(vpRel));
        const Mat4 vpRelNoJitter = Mat4(DMat4(projNoJitter) * DMat4(Mat3(ubo.view)));
        const Mat4 viewProj = ubo.projection * ubo.view;

        if (vr && historyReset)
        {
            // Reset: the previous camera does not continue into this render, so reprojection must not use it.
            // Snapping every prev term to the current frame gives zero camera motion and a rescale of 1.
            vr->prevViewProjRel      = ubo.viewProjRel;
            vr->prevViewProjRelNoJitter = vpRelNoJitter;
            vr->prevCameraPos        = camera.position;
            vr->currentJitter        = thisFrameJitter;
        }
        if (vr) {
            ubo.prevViewProjRel    = vr->prevViewProjRel;
            vr->prevViewProjRel    = ubo.viewProjRel;
            // Sky reprojection for the TAA resolve: un-jittered pair so a static camera maps sky to itself exactly (matches
            // the de-jittered raster motion convention). The upscaler also reprojects surfaces through it to tell a moving
            // object from a moving camera.
            m_CachedSkyReproj = TAA::CameraReprojection(vr->prevViewProjRelNoJitter, vr->prevCameraPos, vpRelNoJitter, camera.position);
            vr->prevViewProjRelNoJitter = vpRelNoJitter;
            // Prev inverse-VP + camera pos for DI temporal BASIC (reproject the previous surface).
            ubo.prevInvViewProjRel    = Mat4(Math::Inverse(DMat4(ubo.prevViewProjRel)));
            ubo.prevCameraPos         = Vec4(vr->prevCameraPos, 0.0f);
            vr->prevCameraPos         = camera.position;
            ubo.viewportSize       = Vec2(static_cast<float>(vr->width), static_cast<float>(vr->height));
            // Cache prev/curr jitter. ubo.prevJitter feeds slim_gbuffer.slang's source-side de-jitter
            // and the ReSTIR passes' prev-surface DejitterReconUV; the resolve carries no jitter PC.
            vr->prevJitter    = vr->currentJitter;
            vr->currentJitter = thisFrameJitter;
            ubo.prevJitter    = iso.jitterMvControl ? Vec4(0.0f) : Vec4(vr->prevJitter, 0.0f, 0.0f);
        } else {
            ubo.prevViewProjRel    = ubo.viewProjRel;  // no view yet -> zero motion
            ubo.prevInvViewProjRel = ubo.invViewProjRel;
            m_CachedSkyReproj      = Mat4(1.0f);
            ubo.prevCameraPos      = Vec4(camera.position, 0.0f);
            ubo.viewportSize       = Vec2(0.0f);
            ubo.prevJitter         = Vec4(0.0f);
        }
        if (vr && vr->width > 0 && vr->outputWidth > 0)
        {
            const Vec2 in(static_cast<f32>(vr->width), static_cast<f32>(vr->height));
            const Vec2 out(static_cast<f32>(vr->outputWidth), static_cast<f32>(vr->outputHeight));
            ubo.internalSize  = Vec4(in, 1.0f / in);
            ubo.outputSize    = Vec4(out, 1.0f / out);
            // Texture footprints follow the output pixel, or an upscaled image keeps the internal extent's blur. The jitter
            // then samples a finer mip at several points per pixel, so mipOffset is safe only while the view jitters.
            const f32 extentBias = vr->width < vr->outputWidth ? std::log2(in.x / out.x) : 0.0f;
            const f32 offset     = viewJitters ? m_Pipeline->GetSystem().GetUpscalerSettings().mipOffset : 0.0f;
            ubo.upscaleParams = Vec4(extentBias + offset, extentBias, 0.0f, 0.0f);
        }
        ubo.nearZ = camera.nearZ;
        ubo.farZ  = camera.farZ;
        ubo.cameraPos = camera.position;
        ubo.time = Time::GetTime();
        // One sky radiance: what the camera sees is what lights the scene.
        const f32 sky = snap.environment.sky.intensity * iso.sky * iso.scale * es.preExposure;
        ubo.iblIntensity    = sky;
        ubo.skyboxIntensity = sky;

        const f32 yaw = Math::Radians(snap.environment.sky.rotationDeg);
        // An authored light carries no angular size: give it the real sun's (0.2665 deg). An extracted sun keeps
        // the size of the region it came from.
        const f32 sunRadius = (snap.directionalLight.count == 0 && snap.skySun.found)
                            ? Math::Clamp(snap.skySun.angularRadius, 0.002f, 0.09f) : 0.00465f;
        // w = 1 once the environment cube (Set 0 b7, partially bound) is written: sky.slang reads it only then.
        ubo.skyParams = Vec4(std::cos(yaw), std::sin(yaw), std::cos(sunRadius),
                             m_Pipeline->GetLighting().IsIBLReady() ? 1.0f : 0.0f);
        ubo.sunDisk   = Vec4(0.0f);
        ubo.sunToward = Vec4(0.0f, 1.0f, 0.0f, 0.0f);
        if (snap.directionalLight.present)
        {
            const auto& dl = snap.directionalLight;
            const f32 solidAngle = Math::TwoPi<f32> * (1.0f - std::cos(sunRadius));
            Vec3 disk = dl.color * (dl.intensity * iso.sun * iso.scale * es.preExposure / solidAngle);
            const f32 maxc = std::max({ disk.x, disk.y, disk.z });
            if (maxc > 60000.0f) disk *= 60000.0f / maxc;   // display only; keeps SceneColor and TAA finite in fp16
            ubo.sunDisk   = Vec4(disk, 1.0f);
            ubo.sunToward = Vec4(Math::Normalize(-dl.direction), 0.0f);
        }
        {
            const u64 gt = static_cast<u64>(m_Pipeline->GetRt().GetGeometryTableBDA());
            ubo.geomTableLo = static_cast<u32>(gt);
            ubo.geomTableHi = static_cast<u32>(gt >> 32);
            // A random-sequence index (fog inject, RT coverage): two captures must draw the same samples however
            // many frames their assets took to stream, so it counts from the harness's seed reset.
            ubo.frameIndex  = Renderer::GetFrameData()->GetSeedFrameIndex();
        }
        m_Pipeline->GetRadianceCache().FillUniforms(ubo);
        {
            const LightingSubsystem& lit = m_Pipeline->GetLighting();
            const u64 env = lit.GetEnvTableAddress();
            ubo.envTableLo = static_cast<u32>(env);
            ubo.envTableHi = static_cast<u32>(env >> 32);
            ubo.envTableW  = env ? lit.GetEnvTableWidth()  : 0u;
            ubo.envTableH  = env ? lit.GetEnvTableHeight() : 0u;
        }

        // Participating medium (the scene's) + froxel fog controls. The medium is active for light paths only while
        // this view renders fog, so raster, fog and the path tracer agree on whether light crosses it.
        {
            const VolumetricSettings&     vs  = m_Pipeline->GetSystem().GetVolumetricSettings();
            const SceneEnvironment::Fog&  fog = snap.environment.fog;
            const bool active = camera.enableVolumetricFog && fog.enabled && fog.extinction > 0.0f;
            ubo.fogMedium  = Vec4(fog.extinction, fog.baseHeight, std::max(fog.falloff, 0.0f), active ? 1.0f : 0.0f);
            ubo.fogBounds  = Vec4(fog.baseHeight + std::max(fog.height, 0.0f), 0.0f, 0.0f, 0.0f);
            ubo.fogAlbedoG = Vec4(Math::Clamp(fog.albedo, Vec3(0.0f), Vec3(1.0f)), Math::Clamp(fog.anisotropy, -0.95f, 0.95f));

            ubo.fogGrid = Volumetric::FogGrid(vs, camera.farZ, vr ? vr->volDimZ : 0u);
            if (vr)
            {
                if (historyReset || vr->prevFogGrid.w <= 0.0f) vr->prevFogGrid = ubo.fogGrid;
                ubo.prevFogGrid  = vr->prevFogGrid;
                vr->prevFogGrid  = ubo.fogGrid;
            }
            else ubo.prevFogGrid = ubo.fogGrid;

            // Zero-mean froxel jitter from the R3 sequence (Roberts), per render frame: the temporal filter
            // integrates it into a supersampled froxel. The dither offset is the R1 sequence of the same frame.
            const f64 n  = static_cast<f64>(Renderer::GetFrameData()->GetSeedFrameIndex());
            auto frac = [](f64 v) { return static_cast<f32>(v - std::floor(v)); };
            const f64 phi3 = 1.2207440846057596;
            ubo.fogFrame   = Vec4(frac(0.5 + n / phi3) - 0.5f, frac(0.5 + n / (phi3 * phi3)) - 0.5f,
                                  frac(0.5 + n / (phi3 * phi3 * phi3)) - 0.5f, Math::Clamp(vs.temporalAlpha, 0.001f, 1.0f));
            ubo.volNoiseParams = Vec4(vs.noiseScale, vs.noiseStrength, 0.0f, 0.0f);
            ubo.volNoiseWind   = Vec4(vs.noiseWind, 0.0f);
            ubo.fogScatter     = Vec4(std::max(vs.scatteringIntensity, 0.0f), vs.blueNoiseDither ? 1.0f : 0.0f,
                                      frac(n * 0.6180339887498949), std::max(vs.skyScattering, 0.0f));
            ubo.fogSun = Vec4(0.0f);
            if (snap.directionalLight.present)
            {
                const auto& dl = snap.directionalLight;
                ubo.fogSun = Vec4(dl.color * (dl.intensity * iso.sun * iso.scale * es.preExposure), dl.volumetricScattering);
            }
        }

        // Image-quality toggles. Tail of GlobalUniforms: pbr.frag's common/globals.glsl mirrors
        // the std140 layout exactly so offsets stay in lockstep.
        ubo.specAaParams = Vec4(pps.specularAaEnabled ? 1.0f : 0.0f, pps.specularAaSigma, 0.0f, 0.0f);
        ubo.taaParams    = Vec4(pps.taaEnabled ? 1.0f : 0.0f, pps.taaTemporalAlpha,
                                thisFrameJitter.x, thisFrameJitter.y);
        // x = the sun casts shadows (the RT mask and transparent sun rays early-out on 0); y/z = RT ray epsilons;
        // w = the TLAS holds transmissive glass (shadow rays then fold its coloured transmittance, visibility.slang).
        ubo.rtShadowParams = Vec4(shadowParams.castShadows ? 1.0f : 0.0f,
                                  shadowParams.rtOriginEpsilon,
                                  shadowParams.rtNormalEpsilon,
                                  m_Pipeline->GetRt().HasTransmissive() ? 1.0f : 0.0f);

        // ReSTIR DI consumption flag: set only when the subsystem is enabled AND this view's DI
        // image exists AND a TLAS is available (the conditions under which AddPasses actually writes
        // the DI). Otherwise pbr.frag must run its own point-light loop, so leave x = 0.
        const bool restirActive = m_Pipeline->GetRestir().IsEnabled()
                               && vr && vr->restirDI
                               && m_Pipeline->GetRt().GetTlas() != VK_NULL_HANDLE;
        // .y mirrors .x for the GI path; pbr.frag adds the demodulated indirect-diffuse image when set.
        const bool restirGiActive = m_Pipeline->GetRestirGi().IsEnabled()
                                 && vr && vr->restirGiDI
                                 && m_Pipeline->GetRt().GetTlas() != VK_NULL_HANDLE;
        // .z = ReSTIR-DI specular gate x intensity; 0 when DI inactive or the specular toggle is off.
        const RestirSettings& restirS = m_Pipeline->GetSystem().GetRestirSettings();
        const float specZ = (restirActive && restirS.specular) ? restirS.specularIntensity : 0.0f;
        ubo.restirParams = Vec4(restirActive ? 1.0f : 0.0f, restirGiActive ? 1.0f : 0.0f, specZ, 0.0f);

        // Path-traced reference mode (informational: PT bypasses pbr.frag; the megakernel reads its own
        // push constants). x gates nothing in pbr.frag; carried for debug viz + frame-debugger UBO dumps.
        const bool ptActive = m_Pipeline->ViewPathTraced();
        const PathTraceSettings& ptS = m_Pipeline->GetSystem().GetPathTraceSettings();
        const u32 ptSamples = (ptActive && vr) ? vr->ptSampleCount : 0u;
        ubo.pathTraceParams = Vec4(ptActive ? 1.0f : 0.0f, static_cast<f32>(ptS.samplesPerFrame),
                                   static_cast<f32>(ptS.maxBounces), static_cast<f32>(ptSamples));

        // RT reflections: gate the pbr.frag composite on enabled AND a valid TLAS (the reflection
        // pass + denoiser no-op before the first build, leaving svgfSpecDenoised stale).
        const ReflectionsSettings& reflS = m_Pipeline->GetSystem().GetReflectionsSettings();
        const bool reflActive = m_Pipeline->GetReflections().IsEnabled() && m_Pipeline->GetRt().GetTlas() != VK_NULL_HANDLE;
        ubo.reflParams = Vec4(reflActive ? 1.0f : 0.0f, reflS.roughnessFadeStart, reflS.roughnessFadeEnd, 0.0f);

        // m_CachedViewProj is read this frame by the per-object frustum cull, the path tracer's reset and the frame debugger.
        // Per-view; gets overwritten on each view's UpdateUBO and consumed by the same view's Execute.
        m_CachedViewProj = viewProj;

        // Cache GPU-true bytes for the frame debugger's per-view UBO snapshot.
        // FinalizeCapture pulls these out via GetLastUboBytes for replay.
        m_LastUboBytes.resize(sizeof(GlobalUniforms));
        std::memcpy(m_LastUboBytes.data(), &ubo, sizeof(GlobalUniforms));

        if (!vr || vr->globalDescriptorSet[0] == VK_NULL_HANDLE) return;

        auto* jobCtx = JobSystem::GetCurrentJobContext();
        if (!jobCtx) return;
        const u32 frameAbs = static_cast<u32>(Renderer::GetFrameData()->GetRenderFrameIndex());
        const u32 slot     = frameAbs % MAX_FRAMES_IN_FLIGHT;
        jobCtx->GpuCache.CurrentTag = frameAbs;

        auto& heap   = Memory::GPUTaggedPageAllocator::Get();
        const u64 al = VulkanContext::Get().GetMinUniformBufferAlignment();
        Memory::GPUSubRegion region = heap.Allocate(jobCtx->GpuCache, sizeof(GlobalUniforms), al);
        if (!region.buffer) return;

        memcpy(region.mappedPtr, &ubo, sizeof(GlobalUniforms));
        heap.FlushRegion(region);

        VkDescriptorBufferInfo bi{};
        bi.buffer = region.buffer;
        bi.offset = region.offset;
        bi.range  = region.size;

        // TLAS write rides the same per-frame slot rotation as binding 0. Reads the handle the current
        // frame's TlasBuildPass published into RtSubsystem; on frame 0 the handle is null (TlasBuildPass
        // hasn't run yet), legal under PARTIALLY_BOUND + UAB when no shader statically accesses binding 6.
        VkAccelerationStructureKHR tlas = m_Pipeline->GetRt().GetTlas();
        VkWriteDescriptorSetAccelerationStructureKHR asWrite{
            VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR };
        asWrite.accelerationStructureCount = 1;
        asWrite.pAccelerationStructures    = &tlas;

        // Clamp stats: this slot last ran MAX_FRAMES_IN_FLIGHT frames ago and has retired; read it, zero
        // it, and bind it for this frame.
        VkDescriptorBufferInfo statsBi{};
        const bool haveStats = vr->clampStats.buffer != VK_NULL_HANDLE && vr->clampStats.mappedPtr;
        if (haveStats)
        {
            auto* words = reinterpret_cast<u32*>(static_cast<u8*>(vr->clampStats.mappedPtr) + slot * ViewResources::kClampStatsSlotBytes);
            auto  u64At = [&](u32 w) { return f64((u64(words[w + 1]) << 32) | words[w]) / 256.0; };
            for (u32 p = 0; p < 5; ++p)
            {
                vr->clampLatest.seen[p]    = u64At(p * 4u);
                vr->clampLatest.removed[p] = u64At(p * 4u + 2u);
            }
            std::memset(words, 0, 80u);
            m_Pipeline->SetLastClampReadout(vr->clampLatest);
            statsBi = { vr->clampStats.buffer, vr->clampStats.offset + slot * ViewResources::kClampStatsSlotBytes, 80u };
        }

        VkWriteDescriptorSet writes[4] = {};
        writes[0] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
        writes[0].dstSet          = vr->globalDescriptorSet[slot];
        writes[0].dstBinding      = 0;
        writes[0].descriptorType  = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        writes[0].descriptorCount = 1;
        writes[0].pBufferInfo     = &bi;

        u32 n = 1;
        if (vr->gridDescSet[0] != VK_NULL_HANDLE)
        {
            writes[1] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
            writes[1].dstSet          = vr->gridDescSet[slot];
            writes[1].dstBinding      = 0;
            writes[1].descriptorType  = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
            writes[1].descriptorCount = 1;
            writes[1].pBufferInfo     = &bi;
            ++n;
        }

        // TLAS write skipped when handle is null; descriptor stays in its prior populated state
        // (or unbound first frame) per PARTIALLY_BOUND semantics; saves an extra descriptor write.
        if (tlas != VK_NULL_HANDLE)
        {
            writes[n] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
            writes[n].pNext           = &asWrite;
            writes[n].dstSet          = vr->globalDescriptorSet[slot];
            writes[n].dstBinding      = 6;
            writes[n].descriptorType  = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
            writes[n].descriptorCount = 1;
            ++n;
        }

        if (haveStats)
        {
            writes[n] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
            writes[n].dstSet          = vr->globalDescriptorSet[slot];
            writes[n].dstBinding      = 8;
            writes[n].descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            writes[n].descriptorCount = 1;
            writes[n].pBufferInfo     = &statsBi;
            ++n;
        }

        vkUpdateDescriptorSets(VulkanContext::Get().GetDevice(), n, writes, 0, nullptr);
    }

    void GlobalSubsystem::WriteView(ViewResources& vr, const GlobalViewWriteContext& ctx)
    {
        LH_PROFILE_FUNCTION();
        if (vr.globalDescriptorSet[0] == VK_NULL_HANDLE) return;

        VkDevice device = VulkanContext::Get().GetDevice();

        VkDescriptorImageInfo irrInfo{}, pfInfo{}, lutInfo{}, envInfo{}, glassInfo{};
        if (ctx.haveIBL)
        {
            irrInfo.sampler     = ctx.iblSampler;
            irrInfo.imageView   = ctx.irradianceView;
            irrInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

            pfInfo.sampler      = ctx.iblSampler;
            pfInfo.imageView    = ctx.prefilteredView;
            pfInfo.imageLayout  = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

            lutInfo.sampler     = ctx.iblSampler;
            lutInfo.imageView   = ctx.brdfView;
            lutInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

            envInfo.sampler     = ctx.iblSampler;
            envInfo.imageView   = ctx.environmentView;
            envInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

            glassInfo.sampler     = ctx.iblSampler;
            glassInfo.imageView   = ctx.glassEnergyView;
            glassInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        }

        VkDescriptorImageInfo ltcInfo{};
        ltcInfo.sampler     = ctx.ltcSampler;
        ltcInfo.imageView   = ctx.ltcView;
        ltcInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

        VkDescriptorImageInfo gtaoFinalInfo{};
        gtaoFinalInfo.sampler     = ctx.gtaoSampler;
        gtaoFinalInfo.imageView   = ctx.gtaoFinalView;
        gtaoFinalInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

        // Stable bindings: propagate to every cycled slot. No in-flight command buffer binds these sets: a view rebuild
        // (RenderPipeline::EnsureViewResources) allocates new ones, and ReloadSkybox waits for the GPU first.
        VkWriteDescriptorSet writes[7 * MAX_FRAMES_IN_FLIGHT] = {};
        u32 n = 0;
        for (u32 s = 0; s < MAX_FRAMES_IN_FLIGHT; ++s)
        {
            if (ctx.haveIBL)
            {
                writes[n] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
                writes[n].dstSet          = vr.globalDescriptorSet[s];
                writes[n].dstBinding      = 1;
                writes[n].descriptorCount = 1;
                writes[n].descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                writes[n].pImageInfo      = &irrInfo;
                ++n;

                writes[n] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
                writes[n].dstSet          = vr.globalDescriptorSet[s];
                writes[n].dstBinding      = 2;
                writes[n].descriptorCount = 1;
                writes[n].descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                writes[n].pImageInfo      = &pfInfo;
                ++n;

                writes[n] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
                writes[n].dstSet          = vr.globalDescriptorSet[s];
                writes[n].dstBinding      = 3;
                writes[n].descriptorCount = 1;
                writes[n].descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                writes[n].pImageInfo      = &lutInfo;
                ++n;

                writes[n] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
                writes[n].dstSet          = vr.globalDescriptorSet[s];
                writes[n].dstBinding      = 7;
                writes[n].descriptorCount = 1;
                writes[n].descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                writes[n].pImageInfo      = &envInfo;
                ++n;

                writes[n] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
                writes[n].dstSet          = vr.globalDescriptorSet[s];
                writes[n].dstBinding      = 10;
                writes[n].descriptorCount = 1;
                writes[n].descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                writes[n].pImageInfo      = &glassInfo;
                ++n;
            }

            if (ctx.ltcView != VK_NULL_HANDLE)
            {
                writes[n] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
                writes[n].dstSet          = vr.globalDescriptorSet[s];
                writes[n].dstBinding      = 9;
                writes[n].descriptorCount = 1;
                writes[n].descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                writes[n].pImageInfo      = &ltcInfo;
                ++n;
            }

            writes[n] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
            writes[n].dstSet          = vr.globalDescriptorSet[s];
            writes[n].dstBinding      = 4;
            writes[n].descriptorCount = 1;
            writes[n].descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            writes[n].pImageInfo      = &gtaoFinalInfo;
            ++n;
        }

        if (n > 0) vkUpdateDescriptorSets(device, n, writes, 0, nullptr);
    }
}
