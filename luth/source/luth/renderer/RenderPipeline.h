#pragma once

#include "luth/core/types/LuthMath.h"
#include "luth/core/UUID.h"
#include "luth/renderer/CameraParams.h"
#include "luth/renderer/QueueRecorders.h"
#include "luth/renderer/SceneResources.h"
#include "luth/renderer/ViewHistory.h"
#include "luth/renderer/rendergraph/RenderGraph.h"
#include "luth/renderer/rendergraph/RenderGraphSnapshot.h"
#include "luth/renderer/lighting/LightTypes.h"
#include "luth/renderer/backend/vulkan/VulkanPipeline.h"
#include "luth/renderer/backend/vulkan/VulkanComputePipeline.h"
#include "luth/renderer/backend/vulkan/VulkanBuffer.h"
#include "luth/renderer/backend/vulkan/GPUTimerPool.h"
#include "luth/renderer/pipeline/PipelineManager.h"
#include "luth/renderer/resources/Texture.h"
#include "luth/renderer/shader/ShaderWatcher.h"
#include "luth/renderer/subsystems/GlobalSubsystem.h"
#include "luth/renderer/subsystems/LightingSubsystem.h"
#include "luth/renderer/subsystems/GeometrySubsystem.h"
#include "luth/renderer/subsystems/GTAOSubsystem.h"
#include "luth/renderer/subsystems/VolumetricSubsystem.h"
#include "luth/renderer/subsystems/TransparencySubsystem.h"
#include "luth/renderer/subsystems/PostProcessSubsystem.h"
#include "luth/renderer/subsystems/EditorOverlaysSubsystem.h"
#include "luth/renderer/subsystems/DebugDrawSubsystem.h"
#include "luth/renderer/subsystems/RtSubsystem.h"
#include "luth/renderer/subsystems/RtRestirSubsystem.h"
#include "luth/renderer/subsystems/RtRestirGiSubsystem.h"
#include "luth/renderer/subsystems/RadianceCacheSubsystem.h"
#include "luth/renderer/subsystems/AutoExposureSubsystem.h"
#include "luth/renderer/subsystems/SlangParityGuard.h"
#include "luth/renderer/subsystems/PathTraceSubsystem.h"
#include "luth/renderer/subsystems/ReflectionsSubsystem.h"
#include "luth/renderer/subsystems/DenoiseGuidesSubsystem.h"
#include "luth/renderer/subsystems/SkinningSubsystem.h"
#include "luth/renderer/subsystems/IDenoiser.h"
#include "luth/renderer/FrameTargets.h"
#include "luth/memory/GPUTaggedPageAllocator.h"

#include <entt/entt.hpp>
#include <filesystem>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace Luth
{
    class Entity;
    class Material;
    class RenderingSystem;
    class FrameDebuggerContext;
    struct GeometryOutput;
    struct SelectionMaskOutput;
    struct RenderSnapshot;
    namespace fs = std::filesystem;

    // Per-view input to RenderPipeline::Execute. One RenderView per visible viewport. targets is non-owning.
    //
    // viewIndex selects the view's slice of the shared indirect buffer:
    // regions [viewIndex * k_IndirectRegionsPerView, +k_IndirectRegionsPerView).
    // emitImGuiPass: only the primary view records the ImGui pass (backbuffer write + ImGui::GetDrawData,
    // once per frame, after ImGui::Render).
    struct RenderView
    {
        FrameTargets* targets              = nullptr;
        CameraParams  camera;
        u32           viewIndex            = 0;
        bool          drawGrid             = true;
        bool          drawSelectionOutline = true;
        bool          drawDebugShapes      = false;  // off by default; scene view enables explicitly
        bool          emitImGuiPass        = true;
        // Set by the view's owner when the user has requested a Frame Debugger capture and selected this
        // view (Scene or Game) as the source. Drives the BeginCapture / archive-sink wiring in
        // RenderPipeline::Execute. Decoupled from emitImGuiPass so capture can target the game view.
        bool          captureRequested     = false;
    };

    // GPU resources bound to a specific FrameTargets. Keyed by targets pointer in
    // RenderPipeline::m_ViewResources, allocated on first use by EnsureViewResources, recreated on size
    // change, destroyed on ReleaseViewResources or pipeline shutdown. Having a distinct set per view lets
    // multiple subgraphs share one primary command buffer without mid-frame vkUpdateDescriptorSets aliasing.
    struct ViewResources
    {
        // Identity token minted at creation; survives resize, dies with ReleaseViewResources.
        // invariant: replay validates against this to catch FrameTargets-pointer reuse after panel close.
        u64 id     = 0;
        u32 width  = 0;          // internal extent: G-buffer, lighting, RT, everything before the upscaler
        u32 height = 0;
        u32 outputWidth  = 0;    // upscaler history, bloom, composite, overlays, path tracer
        u32 outputHeight = 0;
        ViewTier tier = ViewTier::Full;

        // Reset event + per-consumer validity for every history below. see arch/rendering-pipeline.md "Persistence"
        ViewHistory history;
        // The images and reservoirs read before they are written were just (re)created; Execute clears them first.
        bool needsBootstrapClear = false;
        // The HDR image the post chain read this render (TAA output, or scene colour when TAA did not run).
        std::shared_ptr<Texture> postInput;

        // Per-view so a second view neither steals this view's N-2 slot nor maps its timings onto a graph of
        // a different shape. Created on first record; shared_ptr only so the release can defer Shutdown.
        std::shared_ptr<GPUTimerPool> gpuTimers;

        // Owns every descriptor set below; one vkDestroyDescriptorPool frees them all on release.
        VkDescriptorPool descPool = VK_NULL_HANDLE;

        // Set 0 descriptor: bindings 0 (Global UBO) + 5 (GTAO UBO) are rebound per render-stage to fresh
        // GPUTaggedPageAllocator regions in UpdateGlobalUniforms / UpdateGTAOUBO against per-frame slot.
        // IBL samplers (1-3) and GTAO final sampler (4) are stable, replicated across all slots at WriteView time.
        std::array<VkDescriptorSet, MAX_FRAMES_IN_FLIGHT> globalDescriptorSet{};

        // Bloom pyramid mips (RGBA16F STORAGE+SAMPLED). mip[0] is half-res, each subsequent mip
        // halves again. Prefilter writes mip[0]; downsample fills 1..N-1; upsample accumulates
        // additively back down into mip[0], which the composite samples. see arch/rendering-pipeline.md.
        static constexpr u32 kBloomMipCount = 6;
        std::array<std::shared_ptr<Texture>, kBloomMipCount> bloomMip{};

        // GTAO half-res storage textures.
        std::shared_ptr<Texture> gtaoLinearDepth;
        std::shared_ptr<Texture> gtaoRawAO;
        std::shared_ptr<Texture> gtaoSpatial;                  // gtao_denoise output, gtao_temporal input
        std::shared_ptr<Texture> gtaoFinal;
        std::array<std::shared_ptr<Texture>, 2> gtaoHistory;   // RGBA16F (ao, view depth, n, 0), by render parity

        // Volumetric fog atlases (RGBA16F), view-aligned over the fog-owned grid. Allocated via the 3D VKTexture
        // ctor (STORAGE + SAMPLED, null internal sampler; VolumetricSubsystem owns the linear-clamp sampler). Dims
        // from VolumetricSettings::quality.
        //
        // volInScatter first holds the inject pass's raw (albedo * J, sigma_t) sample, then integrate overwrites it
        // with (in-scatter, transmittance): composite, transparents and viz read that. volInScatterHistA/B are the
        // temporal filter's ping-pong pair (read prev, write curr, by ViewHistory parity), before integration.
        std::shared_ptr<Texture> volInScatter;
        std::shared_ptr<Texture> volInScatterHistA;
        std::shared_ptr<Texture> volInScatterHistB;

        // Bloom pyramid descriptor sets. Prefilter is cycled: binding 0 (scene/TAA source) is
        // rebound per frame by UpdateBloomCompositeInput (UAB). Down/up sets are single: they
        // reference only stable per-view mip textures, written once per resize. Composite stays
        // cycled (UpdateUBO writes its UBO binding 2 against the per-frame slot).
        std::array<VkDescriptorSet, MAX_FRAMES_IN_FLIGHT>   bloomPrefilterDescSet{};
        std::array<VkDescriptorSet, kBloomMipCount - 1>     bloomDownDescSet{};
        std::array<VkDescriptorSet, kBloomMipCount - 1>     bloomUpDescSet{};
        std::array<VkDescriptorSet, MAX_FRAMES_IN_FLIGHT>   compositeDescSet{};

        // GTAO compute passes.
        VkDescriptorSet gtaoPrefilterDescSet = VK_NULL_HANDLE;
        std::array<VkDescriptorSet, MAX_FRAMES_IN_FLIGHT> gtaoMainDescSet{};
        VkDescriptorSet gtaoDenoiseDescSet   = VK_NULL_HANDLE;
        std::array<VkDescriptorSet, 2> gtaoTemporalDescSet{};   // [p] reads gtaoHistory[p ^ 1], writes [p]

        // Editor overlays: allocated for every view, bound only by the scene view
        // (game view's subgraph skips both passes via flags).
        VkDescriptorSet outlineDescSet = VK_NULL_HANDLE;
        std::array<VkDescriptorSet, MAX_FRAMES_IN_FLIGHT> gridDescSet{};

        // Slim G-buffer live viz (ShadeMode toggle). Single set, written once at AllocateViewResources
        // time pointing at the 4 slim FrameTargets. Bindings: 0=normal, 1=roughness, 2=motion, 3=matID.
        VkDescriptorSet slimVizDescSet = VK_NULL_HANDLE;

        // Forward+ cluster compute descriptor sets. Cycled: each frame the cluster AABB + grid
        // tagged-heap regions get rewritten into the slot's bindings before dispatch.
        std::array<VkDescriptorSet, MAX_FRAMES_IN_FLIGHT> clusterBuildDescSet{};
        std::array<VkDescriptorSet, MAX_FRAMES_IN_FLIGHT> lightAssignDescSet{};

        // Volumetric inject pass. Cycled: b2-b5 (Light, ClusterGrid, LightIndex, FogVolume SSBOs) rewrite per
        // frame; b0/b1 stable.
        std::array<VkDescriptorSet, MAX_FRAMES_IN_FLIGHT> volInjectScatterDescSet{};

        // Volumetric integrate pass. Cycled; b0 follows the history parity, b1 (volInScatter) is stable.
        std::array<VkDescriptorSet, MAX_FRAMES_IN_FLIGHT> volIntegrateDescSet{};

        // Volumetric resolve pass. Cycled; reads scratch + prev history (parity), writes curr
        // history (parity). Temporal filtering happens here, before integration.
        std::array<VkDescriptorSet, MAX_FRAMES_IN_FLIGHT> volResolveDescSet{};

        // Volumetric composite. Cycled: b0 (sceneDepth), b1 (integrated volInScatter), b2 (blue noise).
        std::array<VkDescriptorSet, MAX_FRAMES_IN_FLIGHT> volCompositeDescSet{};

        // Volumetric debug viz. Cycled: b1 follows the history parity.
        std::array<VkDescriptorSet, MAX_FRAMES_IN_FLIGHT> volVizDescSet{};

        // Set 3 (Lighting). Per-view because cluster grid + light index are per-view; LightSSBO
        // also lives in a per-view tagged-heap region. b3 (shadow sampler) written once at view
        // alloc time, propagates to all slots. b0/b1/b2 rebound each frame by UploadLightingResources.
        std::array<VkDescriptorSet, MAX_FRAMES_IN_FLIGHT> lightDescSet{};

        // Set 6 (transparent pass-local). Cycled: b0 (fog atlas sampler3D) parity-rewrites per
        // frame like volCompositeDescSet's b1; b1/b2 (OIT heads + nodes) written when the PPLL lands.
        std::array<VkDescriptorSet, MAX_FRAMES_IN_FLIGHT> transparentDescSet{};

        // PPLL OIT. heads: R32_Uint storage image (per-pixel list head; cleared per frame by
        // OITClear, so no bootstrap clear). nodes: Garlic device-local large-tagged buffer
        // `{count, pad[3], OITNode[W*H*budget]}` with ReSTIR-reservoir lifecycle (reserved tag, freed
        // only on resize / budget change / release). oitLayersCached mirrors volQualityCached so a
        // runtime budget change reallocates. Resolve set: b0 heads + b1 nodes + b2 refraction
        // backdrop (single, stable).
        std::shared_ptr<Texture> oitHeads;
        Memory::GPUSubRegion     oitNodes{};
        u32                      oitNodesTag = 0;
        u32                      oitLayersCached = ~0u;
        VkDescriptorSet          oitResolveDescSet = VK_NULL_HANDLE;

        // Cluster debug viz: single set, 1 binding = SceneDepth sampler. Stable per-view; written
        // by WriteClusterVizView at AllocateViewResources time.
        VkDescriptorSet clusterVizDescSet = VK_NULL_HANDLE;

        // Camera exposure for this view, resolved once per frame before any pass records (GlobalSubsystem).
        // preExposure scales every emitter on its way to the GPU, so stored radiance is already exposed;
        // prevPreExposure rescales histories written under last frame's value. preExposure 0 = fresh view.
        struct ExposureState
        {
            f32 ev100           = 0.0f;
            f32 exposure        = 1.0f;   // displayed: preExposure x 2^compensation
            f32 preExposure     = 0.0f;
            f32 prevPreExposure = 0.0f;
        } exposure;

        // Auto exposure (AutoExposureSubsystem): the CPU's half-stop pre-exposure value and, allocated on first use,
        // the device-local eye state + histogram (reserved tag). Its readings ride the clampStats ring below.
        bool                      autoExposure = false;
        AutoExposure::PreExposure preExposureStep{};
        Memory::GPUSubRegion      exposureBuffer{};
        u32                       exposureBufferTag = 0;
        bool                      exposureStateVoid = true;   // the buffer holds nothing of this view's eye yet

        // Clamped-energy stats (common/clamp_stats.slang) and the auto-exposure reading at +128 B: one slot per frame in
        // flight (strided to the largest minStorageBufferOffsetAlignment Vulkan allows), reserved tag,
        // host-mapped. A slot is read back when it comes round again, i.e. after its frame retired.
        // Paths: 0 DI specular, 1 GI, 2 reflections, 3 path tracer.
        static constexpr u32 kClampStatsSlotBytes = 256;
        Memory::GPUSubRegion clampStats{};
        u32 clampStatsTag = 0;
        struct ClampReadout { f64 seen[5] = {}; f64 removed[5] = {}; } clampLatest;   // clamp_stats.slang CLAMP_*

        // GPU-driven culling, owned by GeometrySubsystem (EnsureCullView / ReleaseCullView). Device-local, reserved
        // tags, view lifetime: visibility history per GPUScene slot, per-item flags, the three compacted command
        // lists (early, late, main) with their counts, the HZB pyramid, and a host-mapped stats ring.
        // invariant: commands/counts are imported in IndirectRead (last frame's draws), the rest in
        // StorageBufferWrite, so the first pass that touches them waits on the previous frame's readers.
        struct CullView
        {
            Memory::GPUSubRegion visibility{}, flags{}, commands{}, counts{}, hzb{}, stats{};
            u32  visTag = 0, flagsTag = 0, commandsTag = 0, countsTag = 0, hzbTag = 0, statsTag = 0;
            u32  slotCapacity = 0, itemCapacity = 0, bucketCapacity = 0;
            u32  hzbW = 0, hzbH = 0, hzbLevels = 0;
            u32  hzbOffset[16] = {}, hzbLevelW[16] = {}, hzbLevelH[16] = {};
            bool visWritten = false;   // a late cull has written the history at least once
            std::array<VkDescriptorSet, MAX_FRAMES_IN_FLIGHT> depthSets{};
            std::array<VkImageView, MAX_FRAMES_IN_FLIGHT>     depthViews{};   // what each set was last written with
            static constexpr u32 kStatsSlotBytes = 256;
            struct Readout { u32 draws[3] = {}; u32 triangles[3] = {}; u32 items = 0; bool valid = false; } latest;
        } cull;

        // Per-view previous-frame view-projection; feeds ubo.prevViewProjRel for motion vectors.
        // GlobalSubsystem::m_CachedViewProj is shared across views, so multi-view rendering (Scene +
        // Game panel) cross-contaminates the prev-VP. Per-view storage keeps each view's prev-VP
        // independent. A history reset (ViewHistory) snaps it to the current frame, so the first render of a view has
        // zero camera motion.
        Mat4 prevViewProjRel{ 1.0f };
        // Per-view previous-frame camera position; feeds ubo.prevCameraPos for DI temporal BASIC's
        // view-dependent spec target. Per-view for the same multi-view reason as prevViewProjRel.
        Vec3 prevCameraPos{ 0.0f };
        // Un-jittered twin of prevViewProjRel; pairs into GlobalSubsystem's cached sky reprojection
        // (prevVP * inv(currVP)) for the TAA resolve's depth==1 fallback (sky rasterizes no motion).
        Mat4 prevViewProjRelNoJitter{ 1.0f };

        // Last render's fog grid (ubo.fogGrid): the froxel history reprojects through it when the fog range or
        // slice count changes. w = 0 until the first fog render.
        Vec4 prevFogGrid{ 0.0f };

        // Volumetric atlas dimensions live here so changing VolumetricSettings::quality at runtime
        // re-allocates the atlases (mirrors width/height resize handling). volQualityCached tracks
        // the value at last allocation; EnsureViewResources compares + recreates on mismatch.
        u32 volDimX = 0, volDimY = 0, volDimZ = 0;
        u32 volQualityCached = ~0u;

        // TAA history (Karis14 YCoCg-clip recipe). Viewport-sized RGBA16F, persistent across frames,
        // ping-pong by the view's render parity (ViewHistory) matching volInScatterHistA/B shape; never read
        // after a reset, so fresh images need no clear. currentJitter / prevJitter are NDC-space
        // sub-pixel offsets stored on the view because GlobalSubsystem is shared across views.
        Vec2 currentJitter{ 0.0f, 0.0f };
        Vec2 prevJitter{ 0.0f, 0.0f };
        std::shared_ptr<Texture> taaHistoryA;
        std::shared_ptr<Texture> taaHistoryB;
        // RG16F, output extent, written and read with the history above (same parity): the luma of a highlight too thin
        // for every frame to sample, and packed counters: frames since one did, longest recent gap. see taa_resolve.slang
        std::shared_ptr<Texture> taaHighlight[2];
        // R8, internal extent: share of the pixel whose motion the motion vectors miss. Written by the transparent tier when it draws.
        std::shared_ptr<Texture> reactiveMask;
        std::array<VkDescriptorSet, MAX_FRAMES_IN_FLIGHT> taaResolveDescSet{};

        // Screen-space refraction backdrop: viewport-sized RGBA16F snapshot of the pre-transparent scene
        // (opaque + fog), copied each frame before the transparent pass so glass can sample the refracted
        // background (Set 6 b3). Persistent, recreated on resize like taaHistoryA/B.
        std::shared_ptr<Texture> refractionBackdrop;

        // RT sun-shadow mask: viewport-sized R8 storage image, written by raygen on
        // AsyncCompute and sampled by the forward pass (Set 3 binding 4). Lifetime mirrors taaHistoryA/B: persistent, recreated on resize. The cycled
        // descriptor set carries the pass-local bindings (SceneDepth + slimNormal + mask storage).
        std::shared_ptr<Texture> sunShadowMask;
        std::array<VkDescriptorSet, MAX_FRAMES_IN_FLIGHT> rtShadowPassDescSet{};

        // ReSTIR DI (Bitterli 2020). restirReservoir is a SINGLE Garlic device-local large-tagged
        // scratch buffer (w*h*32 B): initial writes it, temporal merges history into it in-place
        // (Set 2 b2); same-frame lifetime only. Destroyed on resize via FreeTagAndDestroy; tags stay
        // in NextReservoirTag's reserved high range, disjoint from the per-frame FreeTag(N-2) sweep.
        // restirDI is viewport-sized rgba16f STORAGE+SAMPLED (demodulated diffuse irradiance,
        // consumed by pbr.frag Set 3 b5). The cycled set carries Set 2's depth/normal + motion
        // samplers + reservoir SSBOs + DI storage image.
        Memory::GPUSubRegion restirReservoir{};
        u32 restirReservoirTag = 0;
        u64 restirLightSig = ~u64(0);     // GatheredLights::triEpoch the DI history was written against
        u64 restirLastFrame = ~u64(0);    // render frame of the last DI run: a view idle past the slot quarantine drops history
        // Spatial-reuse output AND temporal history (post-spatial topology): temporal reads it as
        // prev (Set 2 b4), spatial overwrites it (b6, RG WAR barrier on the shared import), shade
        // consumes it; it then persists as next frame's history with final visibility already folded
        // into W. Reserved high tag, freed only on resize/destroy.
        Memory::GPUSubRegion restirSpatial{};
        u32 restirSpatialTag = 0;
        std::shared_ptr<Texture> restirDI;
        // Demodulated specular DI: rgb = Li*[D*G/(4*NoL*NoV)]*NdotL*W (F0-free, remodulated by
        // pbr.frag's split-sum envBRDF at Set 3 b8). Shade writes it at Set 2 b8; the DiSpecular SVGF
        // channel denoises it. Same shape as restirDI; written every frame so no bootstrap clear.
        std::shared_ptr<Texture> restirDISpec;
        std::shared_ptr<Texture> restirConfidence;   // R16F reservoir confidence behind both DI signals (Set 2 b10)
        std::array<VkDescriptorSet, MAX_FRAMES_IN_FLIGHT> restirDescSet{};

        // ReSTIR GI (Ouyang 2021): sibling of the DI buffers above, w*h*64 B each (GIReservoir is
        // a world-space path vertex, not a light index). Same scratch + spatial/history shape;
        // tags mint from RtRestirGiSubsystem's disjoint 0xFFFF8000 reserved range. restirGiDI is the
        // viewport-sized rgba16f STORAGE+SAMPLED demodulated indirect-diffuse image (pbr.frag Set 3 b6).
        Memory::GPUSubRegion restirGiReservoir{};
        u32 restirGiReservoirTag = 0;
        Memory::GPUSubRegion restirGiSpatial{};
        u32 restirGiSpatialTag = 0;
        std::shared_ptr<Texture> restirGiDI;
        std::shared_ptr<Texture> restirGiConfidence;  // R16F GI reservoir confidence (Set 2 b7)
        std::array<VkDescriptorSet, MAX_FRAMES_IN_FLIGHT> restirGiDescSet{};
        VkDescriptorSet giReservoirVizDescSet = VK_NULL_HANDLE;  // ShadeMode::RestirGiReservoir debug viz (b0 depth, b1 spatial reservoir)

        // Packed denoiser guides at the internal extent (R32F view Z, RGB10A2 normal + roughness); 1x1 while nothing
        // reads them. denoiseGuidesCached drives realloc.
        std::shared_ptr<Texture> guideViewZ;
        std::shared_ptr<Texture> guideNormalRoughness;
        VkDescriptorSet denoiseGuidesDescSet = VK_NULL_HANDLE;
        u32 denoiseGuidesCached = ~0u;

        // SVGF denoiser output: viewport-sized RGBA16F STORAGE+SAMPLED, same shape as restirDI. The
        // denoiser reads restirDI (noisy demodulated DI) and writes the denoised result here; pbr.frag
        // Set 3 b5 samples THIS (not restirDI), so the denoiser owns the slot whenever ReSTIR is on and
        // the A/B is denoise-vs-raw with no binding swap. History + per-pass sets grow as the SVGF
        // passes land. see arch/rendering-pipeline.md
        std::shared_ptr<Texture> svgfDenoised;
        VkDescriptorSet svgfPassthroughDescSet = VK_NULL_HANDLE;

        // SVGF temporal history: RGBA16F storage images kept in GENERAL, ping-pong by the view's render parity
        // (curr = [p], prev = [p^1]). colorHist = integrated color (rgb) + variance (a); moments =
        // (mu1, mu2, histLen); geom = (linearZ, octN.x, octN.y) for the disocclusion test.
        // Bootstrap-cleared; a reset rejects every history tap. The two reproject sets are pre-built per parity
        // (set[p] reads [p^1], writes [p]); AddPasses binds svgfReprojectDescSet[history.Parity()].
        std::shared_ptr<Texture> svgfColorHist[2];
        std::shared_ptr<Texture> svgfMoments[2];
        std::shared_ptr<Texture> svgfGeom[2];
        VkDescriptorSet svgfReprojectDescSet[2] = { VK_NULL_HANDLE, VK_NULL_HANDLE };

        // A-trous ping-pong (RGBA16F storage, GENERAL). Moments writes svgfAtrous[0] (a-trous level-0
        // input); the wavelet levels ping-pong [0]/[1] by iteration parity, the final level also writes
        // svgfDenoised. Moments/a-trous sets are pre-built per parity, bound by index; no UAB rewrite.
        std::shared_ptr<Texture> svgfAtrous[2];
        VkDescriptorSet svgfMomentsDescSet[2] = { VK_NULL_HANDLE, VK_NULL_HANDLE };
        VkDescriptorSet svgfAtrousDescSet[2]  = { VK_NULL_HANDLE, VK_NULL_HANDLE };

        // ReSTIR GI SVGF: flat parallel set to the DI fields above (mirroring restirDI/restirGiDI).
        // DenoiseSignalId::IndirectDiffuse; svgfGiDenoised feeds Set 3
        // b6. Same shapes/clears as DI. see arch/rendering-pipeline.md
        std::shared_ptr<Texture> svgfGiDenoised;
        VkDescriptorSet svgfGiPassthroughDescSet = VK_NULL_HANDLE;
        std::shared_ptr<Texture> svgfGiColorHist[2];
        std::shared_ptr<Texture> svgfGiMoments[2];
        std::shared_ptr<Texture> svgfGiGeom[2];
        VkDescriptorSet svgfGiReprojectDescSet[2] = { VK_NULL_HANDLE, VK_NULL_HANDLE };
        std::shared_ptr<Texture> svgfGiAtrous[2];
        VkDescriptorSet svgfGiMomentsDescSet[2] = { VK_NULL_HANDLE, VK_NULL_HANDLE };
        VkDescriptorSet svgfGiAtrousDescSet[2]  = { VK_NULL_HANDLE, VK_NULL_HANDLE };
        // Half-res GI: svgfGi* history + reservoirs allocate at half extent; the a-trous final writes
        // svgfGiHalf, a bilateral upscale resolves it into the full-res svgfGiDenoised. giHalfCached
        // drives EnsureViewResources realloc on a runtime toggle.
        std::shared_ptr<Texture> svgfGiHalf;
        u32 giHalfCached = ~0u;
        VkDescriptorSet giUpscaleDescSet = VK_NULL_HANDLE;   // half-res GI bilateral-upscale set (Set 1)
        // Half-res DI (both channels): a-trous finals write svgfDiHalf / svgfDiSpecHalf; bilateral upscales
        // resolve them into the full-res svgfDenoised / svgfDiSpecDenoised. diHalfCached drives realloc.
        std::shared_ptr<Texture> svgfDiHalf;
        std::shared_ptr<Texture> svgfDiSpecHalf;
        u32 diHalfCached = ~0u;
        VkDescriptorSet diUpscaleDescSet     = VK_NULL_HANDLE;   // half-res DI diffuse upscale set
        VkDescriptorSet diSpecUpscaleDescSet = VK_NULL_HANDLE;   // half-res DI specular upscale set

        // RT-reflection specular SVGF: flat parallel to the GI SVGF fields.
        // DenoiseSignalId::IndirectSpecular denoises reflRadiance via the hit-distance
        // virtual-reprojection spec reproject; svgfSpecDenoised feeds pbr.frag Set 3 b7 (the reflection composite).
        // The geom-history's spare channel carries hitDist for reflected-depth disocclusion (vs the diffuse
        // geom's unused .a). Same shapes/clears as the GI SVGF.
        std::shared_ptr<Texture> svgfSpecDenoised;
        VkDescriptorSet svgfSpecPassthroughDescSet = VK_NULL_HANDLE;
        std::shared_ptr<Texture> svgfSpecColorHist[2];
        std::shared_ptr<Texture> svgfSpecMoments[2];
        std::shared_ptr<Texture> svgfSpecGeom[2];
        VkDescriptorSet svgfSpecReprojectDescSet[2] = { VK_NULL_HANDLE, VK_NULL_HANDLE };
        std::shared_ptr<Texture> svgfSpecAtrous[2];
        VkDescriptorSet svgfSpecMomentsDescSet[2] = { VK_NULL_HANDLE, VK_NULL_HANDLE };
        VkDescriptorSet svgfSpecAtrousDescSet[2]  = { VK_NULL_HANDLE, VK_NULL_HANDLE };
        // Half-res reflections: the a-trous final writes svgfSpecHalf; a bilateral upscale resolves it into
        // the full-res svgfSpecDenoised. reflHalfCached drives realloc. Mirrors the svgfDiSpecHalf trio.
        std::shared_ptr<Texture> svgfSpecHalf;

        // ReSTIR-DI specular SVGF: flat parallel to the spec fields above.
        // DenoiseSignalId::DirectSpecular denoises restirDISpec via the SURFACE-MOTION reproject
        // (direct point-light specular is surface-attached, not a reflection's virtual image, so it reuses
        // svgf_reproject.slang, not the hit-distance spec variant); svgfDiSpecDenoised feeds pbr.frag Set 3
        // b8. Same shapes/clears as the GI SVGF. see arch/rendering-pipeline.md
        std::shared_ptr<Texture> svgfDiSpecDenoised;
        VkDescriptorSet svgfDiSpecPassthroughDescSet = VK_NULL_HANDLE;
        std::shared_ptr<Texture> svgfDiSpecColorHist[2];
        std::shared_ptr<Texture> svgfDiSpecMoments[2];
        std::shared_ptr<Texture> svgfDiSpecGeom[2];
        VkDescriptorSet svgfDiSpecReprojectDescSet[2] = { VK_NULL_HANDLE, VK_NULL_HANDLE };
        std::shared_ptr<Texture> svgfDiSpecAtrous[2];
        VkDescriptorSet svgfDiSpecMomentsDescSet[2] = { VK_NULL_HANDLE, VK_NULL_HANDLE };
        VkDescriptorSet svgfDiSpecAtrousDescSet[2]  = { VK_NULL_HANDLE, VK_NULL_HANDLE };

        // Path-traced reference mode. ptAccum = viewport-sized RGBA32F STORAGE, the
        // in-place fp32 progressive running mean, kept GENERAL, only ever touched by the PT megakernel
        // (never sampled, so fp32 precision survives thousands of samples). ptColor = RGBA16F
        // STORAGE+SAMPLED display copy the post chain (bloom/tonemap) samples; written fresh each frame.
        // ptSampleCount is the CPU-side accumulated path count (running-mean weight); reset on
        // camera/scene change. ptDescSet binds b0=ptAccum, b1=ptColor; stable, single (not cycled).
        std::shared_ptr<Texture> ptAccum;
        std::shared_ptr<Texture> ptColor;
        VkDescriptorSet          ptDescSet = VK_NULL_HANDLE;
        u32                      ptSampleCount = 0;
        // FNV hash of the reset inputs (camera VP + scene instances + lights + settings + manual salt)
        // at the last accumulating frame. A mismatch this frame zeroes the accumulation. 0 means frame 0 resets.
        u64                      ptResetHash = 0;
        u32                      ptSeedBase  = 0;   // seed of the current accumulation's first sample

        // RT specular reflections. reflRadiance = viewport-sized RGBA16F STORAGE+SAMPLED;
        // rgb = demodulated specular radiance (Li*F*G1 / Fenv), a = hitDist. The trace writes every
        // pixel each frame (reflection or env fallback), so no cross-frame read and no bootstrap clear.
        // reflDescSet binds Set 2 b0 = reflRadiance (GENERAL) + b1-b3 = depth/slimNormal/slimRoughness
        // samplers; stable per-view (single, not cycled). The specular denoiser's svgfSpec* history
        // lands beside the GI SVGF fields above.
        std::shared_ptr<Texture> reflRadiance;
        VkDescriptorSet          reflDescSet = VK_NULL_HANDLE;
        VkDescriptorSet          reflUpscaleDescSet = VK_NULL_HANDLE;   // half-res reflection bilateral-upscale set
        u32                      reflHalfCached = ~0u;                  // last-applied halfResolution; drives realloc
    };

    // Orchestrates per-frame render-graph assembly and execution. Created by RenderingSystem and
    // invoked once per frame after the DrawList and GPUObjectBuffer have been populated. Owns the
    // per-domain subsystems; each subsystem contributes its render-graph passes and manages the
    // descriptor lifecycle for the
    // Sets it owns. See arch/rendering-pipeline.md.
    class RenderPipeline
    {
    public:
        explicit RenderPipeline(RenderingSystem& system);
        ~RenderPipeline();

        // One-time init: allocates all Vulkan pipeline resources (UBOs, descriptor sets, samplers, SPIR-V,
        // IBL maps, pipelines). Runs when the Vulkan backend is active; no-op otherwise. Called from
        // RenderingSystem::ctor after FrameTargets has been allocated.
        void Initialize(u32 viewportWidth, u32 viewportHeight);

        // Tear down all Vulkan resources. Called from RenderingSystem::dtor.
        void Shutdown();

        // Build and record the render graph for one view into the per-view QueueRecorders triplet (gA / compute /
        // gB primary command buffers). Begin/end/submit is owned by RenderingSystem::Update; all visible views
        // share the per-frame ring of recorders. Caches the active RenderView + ViewResources on the pipeline so
        // passes can read them without a per-pass parameter. Returns true iff any pass routed to async-compute,
        // for the backend's per-view submit topology to decide whether to issue the compute submit at all.
        bool Execute(const RenderView& view, QueueRecorders recorders);

        // Minimal graph (ImGui only). Used by the Frame Debugger Frozen state when the camera hasn't moved:
        // the LDR output still holds the last captured image, so redrawing just the UI is enough to keep
        // Dear ImGui responsive without rebuilding the full graph.
        void ExecuteMinimal();

        // Post-resize hook: rebuilds the scene view's ViewResources entry at the new size. Game panel
        // resizes route through its own FrameTargets and hit EnsureViewResources directly.
        void OnResize(u32 width, u32 height);

        // Cache m_CurrentViewResources before the per-view UBO writes in RenderingSystem::RecordView run
        // (they read it). Safe to call every frame; only re-allocates on target-size change.
        void PrepareForTargets(FrameTargets& targets);

        // Once per view per frame, before anything records: applies the view's tier and the upscaler's internal extent.
        // A change drains the GPU and reallocates, so every history of the view starts over.
        void PrepareExtents(FrameTargets& targets, ViewTier tier);

        // What the current view renders. Reduced views never run ReSTIR, reflections, denoisers or the path tracer.
        bool ViewFull()       const { return !m_CurrentViewResources || m_CurrentViewResources->tier == ViewTier::Full; }
        bool ViewPathTraced() const;
        // The TAAU kernel; always on when the view upscales, since the legacy kernel has no output-extent samples.
        bool ViewJitteredKernel() const;

        // Reload the environment HDR -> irradiance + prefiltered cubemaps + BRDF LUT.
        void ReloadSkybox(const fs::path& hdrPath, f32 sunThreshold = 0.0f);
        const ExtractedSun& GetSkySun() const { return m_Lighting.GetSkySun(); }

        // Per-frame CPU-side GPU state prep. Called from RenderingSystem::RenderToView before the graph
        // executes. The DirectionalLightShadowParams come from LightingSystem and are cached on GlobalSubsystem
        // for the remainder of the view.
        void UpdateGlobalUniforms(const CameraParams& camera, const DirectionalLightShadowParams& shadowParams);

        // Frame scope, once per render frame before any view records: scene change, scene-global allocations.
        void BeginFrame(const RenderSnapshot& snapshot);
        // Resolves the view's history reset for this render. After PrepareForTargets, before UpdateGlobalUniforms.
        void BeginViewHistory(const RenderView& view, const RenderSnapshot& snapshot);
        void EndViewHistory();
        SceneResources&       GetSceneResources()       { return m_SceneResources; }
        const SceneResources& GetSceneResources() const { return m_SceneResources; }
        // Whether this view's graph builds the TLAS (any RT consumer on). One definition for both callers.
        bool NeedsTlas(const RenderView& view, const DirectionalLightShadowParams& shadowParams) const;
        // Prepares this frame's TLAS when the view needs it. Call before UpdateGlobalUniforms.
        void PrepareFrameTlas(const RenderView& view, const DirectionalLightShadowParams& shadowParams);
        void UpdatePostProcessUBO();
        void UpdateGTAOUBO();
        // Allocates this frame's Object + Indirect regions from GPUTaggedPageAllocator, populates them from
        // snapshot, and rewrites Set 5 + cull descriptors. Tagged with the absolute render-frame index so
        // FreeTag(N-2) reclaims them once the GPU has retired the consuming frame.
        void BuildGPUObjectBuffer(const RenderSnapshot& snapshot, std::span<const GPUScene::LodCamera> lodCameras);
        u32  EnsureMaterialRegistered(std::shared_ptr<Material> material);

        // Editor + frame-debugger lookups (RenderingSystem forwards to these).
        std::shared_ptr<Texture> GetNamedTexture(const std::string& name) const;
        // Layout SceneDepth ended the last recorded view in (UNDEFINED when nothing drew it): its last reader varies.
        VkImageLayout GetSceneDepthLayout() const { return m_SceneDepthLayout; }
        // The layout the last rendered view's graph left an imported image in; UNDEFINED when it imported none.
        VkImageLayout GetImportedLayout(VkImage image) const;
        void ReplayPassUpToDraw(u32 passIdx, u32 localDrawIdx);
        void BlitArchivedDepthToPreview(u32 archiveIdx, int layer, float nearZ, float farZ);
        void BlitArchivedSlimToPreview(u32 archiveIdx, u32 mode, float scale);

        // Maps consumed by DrawListBuilder (populated by BuildGPUObjectBuffer).
        const std::unordered_map<entt::entity, u32>& GetEntityToSSBOIndex() const { return m_Geometry.GetEntityToSSBOIndex(); }

        // Entity lookup table for mouse picking (index 0 = null sentinel; valid entities start at 1).
        // Populated by BuildGPUObjectBuffer.
        const std::vector<entt::entity>& GetEntityLookup() const { return m_Geometry.GetEntityLookup(); }

        // Engine-side hot-reload service for .slang files. Project shader dirs register via
        // RenderingSystem::OnProjectLoaded, which forwards to this getter.
        ShaderWatcher& GetShaderWatcher() { return m_ShaderWatcher; }

        // Owning RenderingSystem (set by ctor). FrameDebuggerContext + future subsystems read scene state
        // through this accessor.
        RenderingSystem&       GetSystem()       { return m_System; }
        const RenderingSystem& GetSystem() const { return m_System; }

        // Active per-view scratch (set during Execute; consumed by FrameDebuggerContext + subsystems).
        const RenderView*    GetCurrentView()                { return m_CurrentView; }
        ViewResources*       GetCurrentViewResources()       { return m_CurrentViewResources; }
        const ViewResources* GetCurrentViewResources() const { return m_CurrentViewResources; }

        // Clamped-energy stats of the most recently read back view (editor readout, harness metrics).
        const ViewResources::ClampReadout& GetLastClampReadout() const { return m_LastClampReadout; }
        void SetLastClampReadout(const ViewResources::ClampReadout& c) { m_LastClampReadout = c; }

        // Subsystem accessors: preferred path for cross-subsystem reads.
        GlobalSubsystem&         GetGlobal()         { return m_Global; }
        const GlobalSubsystem&   GetGlobal()   const { return m_Global; }
        LightingSubsystem&       GetLighting()       { return m_Lighting; }
        const LightingSubsystem& GetLighting() const { return m_Lighting; }
        GeometrySubsystem&       GetGeometry()       { return m_Geometry; }
        const GeometrySubsystem& GetGeometry() const { return m_Geometry; }
        GTAOSubsystem&           GetGTAO()         { return m_GTAO; }
        const GTAOSubsystem&     GetGTAO()   const { return m_GTAO; }
        VolumetricSubsystem&         GetVolumetric()        { return m_Volumetric; }
        const VolumetricSubsystem&   GetVolumetric()  const { return m_Volumetric; }
        TransparencySubsystem&       GetTransparency()       { return m_Transparency; }
        const TransparencySubsystem& GetTransparency() const { return m_Transparency; }
        PostProcessSubsystem&       GetPostProcess()       { return m_PostProcess; }
        const PostProcessSubsystem& GetPostProcess() const { return m_PostProcess; }

    private:
        void RegisterNamedTextures();

        // ImGui pass: single-view residual on the orchestrator.
        void AddImGuiPass(RG::RenderGraph& rg, RG::ResourceHandle sceneColor);

        RG::RenderGraphSnapshot CaptureSnapshot(const RG::RenderGraph& rg);

        RenderingSystem& m_System;
        std::unique_ptr<FrameDebuggerContext> m_Debugger;

        // Active RenderView + ViewResources for the current Execute call.
        // Passes read these instead of taking the view as a parameter.
        const RenderView*  m_CurrentView          = nullptr;
        ViewResources::ClampReadout m_LastClampReadout{};
        ViewResources*     m_CurrentViewResources = nullptr;

        // Per-view resource cache. Entries are owned here; panels call ReleaseViewResources on destruction.
        std::unordered_map<FrameTargets*, ViewResources> m_ViewResources;
        bool m_VramOverBudgetLogged = false;

        // ---- Constants (shared with RS-side callers when needed) ----
    public:
        static constexpr u32 k_MaxViews               = 2; // scene + game; bump for PIP / reflections later
        static constexpr u32 k_IndirectRegionsPerView = 1;
        static constexpr u32 k_IndirectRegionCount    = k_MaxViews * k_IndirectRegionsPerView;
        // Per-object indirect regions are GeometrySubsystem::GetIndirectStride() commands apart: the frame's
        // object capacity, grown with the scene (no fixed object cap).

        // Return the cached ViewResources for targets, allocating on first use and rebuilding
        // textures/descriptors on size change. Release* is called from the owning panel's dtor.
        // Host-only; safe to call outside a frame.
        ViewResources& EnsureViewResources(FrameTargets& targets);
        void           ReleaseViewResources(FrameTargets& targets);

        // True iff `targets` has a cached ViewResources whose identity token matches `expectedId`.
        // Replay path uses this to validate that the captured FrameTargets is still the same instance;
        // pointer reuse after panel close + reopen would mint a different id.
        bool HasViewResources(FrameTargets* targets, u64 expectedId) const;

        // Lookup without minting: returns nullptr if `targets` isn't in the map.
        // Used by replay to fetch the captured view's resources.
        ViewResources*       GetViewResources(FrameTargets* targets);
        const ViewResources* GetViewResources(FrameTargets* targets) const;

    private:
        // Split allocation + per-group descriptor writes for readability.
        void AllocateViewResources(ViewResources& vr, FrameTargets& targets);
        void RecreateViewTextures(ViewResources& vr, u32 fullW, u32 fullH, u32 halfW, u32 halfH);
        void RecordBootstrapClear(ViewResources& vr, VkCommandBuffer cmd);
        void DestroyViewResources(ViewResources& vr);

        u64 HistorySettingsSignature(const RenderView& view) const;
        void AddSceneProbePass(RG::RenderGraph& rg);

        SceneResources m_SceneResources;
        SceneBufferId  m_ProbeBuffer = k_InvalidSceneBuffer;   // harness.sceneProbe tenant
    public:
        static constexpr u32 k_SceneProbeWords = 1024;   // ring of frame stamps, longer than any harness run
        SceneBufferId GetSceneProbeBuffer() const { return m_ProbeBuffer; }
    private:
        u32            m_HistoryContractLogged = 0;

        // ---- Subsystems (own their domain state + lifecycle + passes) ----
        GlobalSubsystem         m_Global;
        LightingSubsystem       m_Lighting;
        GeometrySubsystem       m_Geometry;
        GTAOSubsystem           m_GTAO;
        VolumetricSubsystem     m_Volumetric;
        TransparencySubsystem   m_Transparency;
        PostProcessSubsystem    m_PostProcess;
        EditorOverlaysSubsystem m_EditorOverlays;
        DebugDrawSubsystem      m_DebugDraw;
        RtSubsystem             m_Rt;
        RtRestirSubsystem       m_Restir;
        RtRestirGiSubsystem     m_RestirGi;
        RadianceCacheSubsystem  m_RadianceCache;
        AutoExposureSubsystem   m_AutoExposure;
        SlangParityGuard        m_SlangParity;   // GLSL vs Slang bindless-SPIR-V parity guard (default-OFF)
        PathTraceSubsystem      m_PathTrace;
        ReflectionsSubsystem    m_Reflections;
        SkinningSubsystem       m_Skinning;
        DenoiseGuidesSubsystem     m_DenoiseGuides;
        std::unique_ptr<IDenoiser> m_DenoiseDirect;     // ReSTIR DI diffuse + specular
        std::unique_ptr<IDenoiser> m_DenoiseIndirect;   // ReSTIR GI + reflections
        bool NeedsDenoiseGuides() const;                // a denoiser or the harness reads the packed guides

    public:
        EditorOverlaysSubsystem&       GetEditorOverlays()       { return m_EditorOverlays; }
        const EditorOverlaysSubsystem& GetEditorOverlays() const { return m_EditorOverlays; }
        RtSubsystem&                   GetRt()                   { return m_Rt; }
        const RtSubsystem&             GetRt()             const { return m_Rt; }
        RtRestirSubsystem&             GetRestir()               { return m_Restir; }
        const RtRestirSubsystem&       GetRestir()         const { return m_Restir; }
        RtRestirGiSubsystem&           GetRestirGi()             { return m_RestirGi; }
        const RtRestirGiSubsystem&     GetRestirGi()       const { return m_RestirGi; }
        RadianceCacheSubsystem&        GetRadianceCache()        { return m_RadianceCache; }
        const RadianceCacheSubsystem&  GetRadianceCache()  const { return m_RadianceCache; }
        AutoExposureSubsystem&         GetAutoExposure()         { return m_AutoExposure; }
        const AutoExposureSubsystem&   GetAutoExposure()   const { return m_AutoExposure; }
        PathTraceSubsystem&            GetPathTrace()            { return m_PathTrace; }
        const PathTraceSubsystem&      GetPathTrace()      const { return m_PathTrace; }
        ReflectionsSubsystem&          GetReflections()          { return m_Reflections; }
        const ReflectionsSubsystem&    GetReflections()    const { return m_Reflections; }
        SkinningSubsystem&             GetSkinning()             { return m_Skinning; }
        const SkinningSubsystem&       GetSkinning()       const { return m_Skinning; }

    private:
        // ---- Graph snapshot + GPU timers + named-texture registry ----
        RG::RenderGraphSnapshot m_GraphSnapshot;
        GPUTimerPool            m_GPUTimers;   // fallback when no view resources are bound
        GPUTimerPool& ViewTimers();
        std::unordered_map<std::string, std::shared_ptr<Texture>> m_NamedTextures;
        VkImageLayout m_SceneDepthLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        std::vector<std::pair<VkImage, VkImageLayout>> m_ImportedLayouts;

        // ---- Shader hot-reload (engine + project dirs) ----
        ShaderWatcher m_ShaderWatcher;

    public:
        // Accessors forwarded to the frame-debugger context so editor panels can sample preview textures
        // and invalidate caches without needing access to the context class directly.
        VkImageView GetPerDrawPreviewView()  const;
        u64         GetPerDrawPreviewKey()   const;
        u32         GetPerDrawPreviewWidth() const;
        u32         GetPerDrawPreviewHeight()const;
        VkImageView GetDepthPreviewView()    const;
        u32         GetDepthPreviewWidth()   const;
        u32         GetDepthPreviewHeight()  const;
        VkImageView GetSlimPreviewView()     const;
        u32         GetSlimPreviewWidth()    const;
        u32         GetSlimPreviewHeight()   const;
        const RG::RenderGraphSnapshot& GetGraphSnapshot() const { return m_GraphSnapshot; }

        // Per-pass read/write lists and the resource table are Frame-Debugger-only, but the snapshot is
        // rebuilt every frame for every view, so capturing them unconditionally spends several hundred
        // heap-allocated strings per frame on data nothing reads. Pass names, GPU times and draw counts
        // are always captured, so the Profiler panel and LuthShot's benchmark see no difference.
        //
        // invariant: this is a per-frame request, not a latch. A consumer re-requests every frame it
        // needs detail and App clears it at frame end, so a panel that stops drawing (closed, or its
        // dock tab hidden) stops paying without needing to notice that it closed.
        static void RequestSnapshotDetail() { s_SnapshotDetail.store(true, std::memory_order_relaxed); }
        static void ClearSnapshotDetail()   { s_SnapshotDetail.store(false, std::memory_order_relaxed); }
        static bool SnapshotDetail()        { return s_SnapshotDetail.load(std::memory_order_relaxed); }

        // Resets the per-draw preview cache key; called from RS::ExitCapture.
        void ResetPreviewCacheKeys();

    private:
        static inline std::atomic<bool> s_SnapshotDetail{ false };
    };
}
