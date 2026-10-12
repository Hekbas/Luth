# Rendering Pipeline — Architecture Details

## Descriptor Set Allocation

| Set | Content | Updated |
|-----|---------|---------|
| 0 | GlobalUniforms + IBL irradiance + IBL prefiltered env + BRDF LUT + GTAO sampler + GTAO settings UBO + TLAS handle + full-res environment cube + clamped-energy stats SSBO (9 bindings) | Per frame — cycled across `MAX_FRAMES_IN_FLIGHT` slots |
| 1 | b0: Bindless textures (16384 combined image-samplers) + b1: Canonical sampler array (32 slots, 4 reserved at the front: LinearRepeatAnisoMip / LinearClampAnisoMip / NearestRepeatNoMip / NearestClampNoMip) | b0 on upload-fence retire (UPDATE_AFTER_BIND, partially-bound; deferred via `UploadContext` pump per `texture-async-uploads` v2.8.14). b1 fixed-allocated for canonical samplers at startup; `BindSampler`/`UnbindSampler` LIFO over the remaining slots (UPDATE_AFTER_BIND, partially-bound). |
| 2 | b0: Material SSBO (16384 entries) + b1: `gMatParams` graph-constant SSBO (16384 × `MAT_GRAPH_STRIDE` = 16 float4) | Per game stage — cycled across `MAX_FRAMES_IN_FLIGHT` slots |
| 3 | LightSSBO (`lights.slang` layout: header + `LocalLightData[]` stable slots + `TriLightData[]` + alias table; intensities pre-exposed per view) + ClusterGrid SSBO (uvec2 offset+count per cluster) + LightIndex SSBO (flat indices) + b4-b8 per-view images (RT sun mask, denoised DI / GI / reflections / DI specular; b3 unused) | Per frame: cycled across `MAX_FRAMES_IN_FLIGHT` slots; **per-view** (cluster grid + index differ between Scene + Game panel views; see `forward-plus` v3.0.2) |
| 4 | `BoneMatrixBuffer` SSBO (per-entity skinning blocks) | Per game stage — cycled across `MAX_FRAMES_IN_FLIGHT` slots |
| 5 | `GPUObjectData` SSBO — per-draw transforms/IDs for indirect dispatch | Per render stage — cycled across `MAX_FRAMES_IN_FLIGHT` slots |
| 6 | Transparent pass-local (`TransparencySubsystem`): b0 fog atlas sampler3D + b1 OIT heads storage image + b2 OIT nodes SSBO | b0 rewritten per frame to the integrated atlas (UAB); b1/b2 rewritten on view alloc/resize/budget change (UAB + partially-bound; the sorted pipeline never statically uses them) |

> Set 0 expanded from 4 → 6 bindings across `csm` (v1.3.0 — cascade array) and `gtao` (v1.5.0 — AO sampler + settings UBO). Set 4 added by `animation-gpu-skinning`; Set 5 by `compute-gpu-culling` (v1.2.0). Sets 2/4/5 moved to per-stage rebind in `gpu-tagged-heap` (v2.8.10) — backing storage allocated each frame from `GPUTaggedPageAllocator`, descriptors rewritten via `vkUpdateDescriptorSets`. The cull descriptor (binding into Set 5 + Indirect Buffer for compute) follows the same pattern. Set 1 bindless registration moved from synchronous-in-VKTexture-ctor to a `UploadContext` pending-bind pump in `texture-async-uploads` (v2.8.14) — `VKTexture` ctor pushes `{outIndex, view, sampler, fence}`; pump drains in `AssetManager::Update` once `IsComplete(fence)` and writes the slot through `outIndex`. Until then `m_BindlessIndex == INVALID_BINDLESS_SLOT` and `Material::BindlessOrNull` keeps shaders on reserved white slot 0. `~VKTexture` cancels by view-handle. Set 1 second binding (`rt-renderer.1-bindless`) adds a 32-slot pure-sampler array — canonical samplers (linear/nearest × repeat/clamp) live at fixed slots 0-3 for shader paths that want to pick a sampler independently of the texture's baked one; `BindSampler/UnbindSampler` LIFO-vend the remaining slots for ad-hoc registrations. Today's PBR sampling still rides binding 0's combined image-samplers; `slim-gbuffer` (A.2) and downstream consumers wire actual sampler-by-index usage.

> **Per-frame descriptor cycling (`per-frame-descriptor-set-cycling` v2.9.13).** Every set whose binding is rewritten per stage to a fresh tagged-heap region — Sets 0, 2, 3, 4, 5, the cull descriptor, the 4 PostProcess sets, the GTAO main set, and the Grid set — is now `std::array<VkDescriptorSet, MAX_FRAMES_IN_FLIGHT>`. Render-stage bind sites index by `Renderer::GetFrameData()->GetRenderFrameIndex() % MAX_FRAMES_IN_FLIGHT`; game-stage `Update()` writes the GAME-frame slot (`GetFrameIndex() % N`). Game frame K writes slot K%N while render stage of frame K-1 reads slot (K-1)%N — distinct slots, race-free, no UAB needed. Set 1 (bindless) keeps UAB because of its partial-bind / late-fence-retire pattern. The descriptor-array slot rotation is orthogonal to the heap-region tag (which stays absolute frame index, freed by `FreeTag(N-2)`). The three cross-set co-batched UBO writes (`Global b0 + Grid b0`, `Global b5 + GTAOMain b2`, `4× PP b2`) preserve their atomic-write invariant — both/all writes use the same cached `slot`.

> **Buffer device address (`rt-renderer.1-bindless`).** `bufferDeviceAddress` is enabled in `features12` and propagated to VMA (`VMA_ALLOCATOR_CREATE_BUFFER_DEVICE_ADDRESS_BIT`). Mesh vertex/index buffers and `GPUTaggedPageAllocator` backings carry `VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT`. `VKVertexBuffer::GetDeviceAddress()` / `VKIndexBuffer::GetDeviceAddress()` cache the result of `vkGetBufferDeviceAddress` at ctor time. **No shader path consumes BDA yet** — addresses sit dormant on the buffers. Consumers in later efforts plumb addresses to shaders through one of: extending `GPUObjectData` (Set 5) with two `uint64_t` BDA fields per draw, per-draw push constants, or RT SBTs. The consumer arc picks; A.1 only provisions the foundation.

> **RT extensions + factory classes (`rt-renderer.B.1`).** Four extensions enabled: `VK_KHR_acceleration_structure`, `VK_KHR_ray_tracing_pipeline`, `VK_KHR_ray_query`, `VK_KHR_deferred_host_operations`. Three RT feature structs (`accelerationStructure`, `rayTracingPipeline`, `rayQuery`) enabled + validated at device pick; missing RT means the device fails baseline (RT-mandatory). `VulkanContext::RtFunctions` POD caches 8 PFN_ entry points loaded via `vkGetDeviceProcAddr`. `VulkanContext::GetRtPipelineProperties()` / `GetAsProperties()` cache the RT physical-device properties (handle sizes / alignments / recursion limit). Three new classes: `VKRayTracingPipeline` (RT analog of `VKComputePipeline`, takes `RayTracingStages` POD), `RtShaderBindingTable` (persistent HOST_VISIBLE buffer with 4 canonical regions raygen→miss→hit→callable, alignment math via cached properties), and the `RtSubsystem` lifecycle host.

> **BLAS + TLAS + per-frame skinned refit (`rt-renderer.B.2`).** Per-mesh BLAS built at `Model::ProcessMeshData` for both static and skinned meshes (synchronous main-thread `ImmediateSubmit` on the graphics queue, `PREFER_FAST_TRACE` flag). Skinned meshes additionally allocate per-mesh persistent "skin input" (tight-packed pos + boneIDs + weights, 48 B/vert) and "deformed positions" (12 B/vert) buffers; the source SkinnedVertex VB is kept for raster. New `skinning.comp` compute shader writes deformed positions per frame, reading bone matrices from the existing `BoneMatrixBuffer` SSBO (set 0 binding 0 for the compute pipeline; the binding stageFlags gained `COMPUTE_BIT`). Per-frame TLAS rebuild from `RenderSnapshot::meshes` via `TlasBuildPass` on `QueueFamily::AsyncCompute` (`vkCmdBuildAccelerationStructuresKHR` requires `VK_QUEUE_COMPUTE_BIT` per spec; NVIDIA RTX best-practices recommend async-compute for AS building). Pass body orchestrates: skinning dispatch → compute-write → AS-build-read memory barrier → batched skinned-BLAS refit (one `vkCmdBuildAccelerationStructuresKHR(N, ...)` call with per-mesh scratch sub-regions per NVIDIA's "unique scratch" rule) → AS-build-write → AS-build-read memory barrier → TLAS build with FNV-1a hash dirty short-circuit (skip rebuild when entity+translation set matches the previous frame, keep last TLAS handle alive across frames). Multi-view guard on `RtSubsystem::m_LastBuildFrame` short-circuits the second view (TLAS is scene-global). **TLAS storage + instance buffer per-frame `VulkanAllocator::AllocateBuffer` + `PushDeletion`** (drains N+2 — NOT extending tagged-heap backings); **TLAS + per-mesh-refit scratch via `GPUTaggedPageAllocator::AllocateLargeTagged`** (pure STORAGE_BUFFER consumers, freed N-2). **Set 0 binding 6** added: `VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR` with `UPDATE_AFTER_BIND_BIT | PARTIALLY_BOUND_BIT` — pre-scene null-handle writes are legal per partially-bound when no shader statically reads the binding (B.2 ships none). The per-frame TLAS write is batched into `GlobalSubsystem::UpdateUBO`'s existing cross-set co-batched call (`writes[2]` → `writes[3]`). `ResourceState::AccelerationStructure{Build,Read}` enum entries + `GetStateInfo` arms added so B.3's RT shadow consumer can use the RG barrier solver natively. **Set 6 RT-output/SBT layout deferred to B.3** when its first RT shader writes outputs. Later retired by the deformation-seam arc (#161): the per-mesh "skin input" buffer is gone — `skinning.comp` reads the `SkinnedVertex` VB directly via scalar `buffer_reference` — and the deformed buffer widened to the full interleaved Vertex (post-skin pos/normal/uv/tangent, 52 B/vert × 2 curr/prev regions), consumed by both raster and the RT BLAS/geometry-table.

> **Deformation seam + procedural wind (`vertex-deformation` #161, v3.3.0).** One graphics-queue compute pass at frame start (`SkinningSubsystem::AddDeformPass`) writes each deformable mesh's **per-asset** double-buffered deformed buffer (interleaved `Vertex`, 52 B/vert × 2 curr/prev), consumed by BOTH the raster vertex shaders AND the RT BLAS refit + geometry table — so **raster==RT geometry is structural**. Two compute writers feed it: `skinning.comp` (bones, reads the `SkinnedVertex` VB) and `deform.comp` (procedural wind, reads the static `Vertex` VB); one global `VkMemoryBarrier2` covers both. A three-flag model routes draws: **`isSkinned`** (has bones; also drives the VS-LBS `selectionMask` pass, which hard-expects the 84 B skinned VB), **`isDeformable`** (static wind opt-in via the `MarkDeformable` import setting → `MeshData::IsDeformable`, model artifact V5 + asset self-heal), **`isDeformed = isSkinned ‖ isDeformable`** (reads the deformed buffer — the 6 deformed raster loops + `GPUObjectData` BDA populate + BLAS refit + geometry table gate on this; selectionMask stays on `isSkinned`). Wind splits a global **FIELD** (`WindSettings`: world-space direction, strength, height-scaled main bend + per-vertex detail per Crysis GPU Gems 3, gust amplitude envelope, in-shader 2-octave turbulence) from a per-entity **RESPONSE** (`Component::Wind`: strength/gust/detail multipliers, phase offset, direction override; absent component → full global response). The world-space dir is transformed into each mesh's object space per instance via `inverse(mat3(world))` (a contravariant flow vector — NOT the inverse-transpose normal matrix; length-guarded vs a singular matrix). All inputs ride a **72 B `DeformPC` push constant** + BDAs — the deform pipeline has **EMPTY descriptor-set layouts** (no Set 0, no texture; turbulence is in-shader hash noise), and wind animation is stateless (`Time::GetTime()` + phase, no history) so it composes with the frozen snapshot. The buffer is per-asset, so instances of one mesh deform in lockstep (per-entity params are last-writer-wins — meaningful for single-instance hero meshes). Normal/tangent pass through bind-pose (low-frequency bend; recompute-from-gradient deferred). Bounded RT-correct hero deformables only — cheap per-instance forest wind is a separate raster-only VS-wind path (RT-static), researched and deferred.

> **ReSTIR DI direct lighting (`rt-renderer.C.1`).** Four compute passes on `QueueFamily::AsyncCompute`, between the TLAS build and `GeometryPass`: `RestirInitial` (RIS over the flat point-light list + one `rayQueryEXT` visibility ray on the selected sample — first ray-query-in-compute; **AS-build→read barrier dst = `COMPUTE_SHADER_BIT`**, not the `RAY_TRACING_SHADER_BIT` the B.3 SBT pass uses) → `RestirTemporal` (motion-vector reprojection + linear-depth/normal validation + confidence-weighted combine, Bitterli relative M-cap `prev.M ≤ mCap·curr.M`) → `RestirSpatial` (k-neighbour disk merge into a separate output — neighbours read un-modified, never in-place; no Jacobian since punctual lights store a light index) → `RestirShade` (demodulated diffuse irradiance `E = Li·NdotL·W`). Pass-local **Set 2** (b0/b1 depth+normal samplers, b2/b4 curr/prev reservoir SSBOs UAB-swapped by `frameAbs&1`, b3 DI storage image, b5 motion sampler, b6 spatial output). The reservoir **ping-pong pair** + spatial-output buffer are **device-local Garlic** (`GPUTaggedPageAllocator::AllocateLargeTaggedDeviceLocal`, persistent per-view, reserved `0xFFFF0000+` tags freed only on resize — S0). The reservoir self-carries its pixel geometry in the struct's 3 `_pad` floats, so temporal validation needs no previous-frame G-buffer. `pbr.slang` Set 3 b5 samples the DI image and remodulates `albedo·(1-metallic)/π`, gated on `GlobalUniforms::restirParams.x`; the unshadowed cluster loop is the A/B fallback. Tuning via `RestirSettings` (RenderPanel). **C.2 SVGF** slots between `RestirShade` and `GeometryPass`, denoising the demodulated signal before remodulation.

> **SVGF denoiser (`rt-renderer.C.2`).** Schied 2017 SVGF over the demodulated DI, between `RestirShade` and `GeometryPass`, all `AsyncCompute`: `svgf_reproject` (motion reproject + 2×2 bilinear disocclusion via relative linear-depth + normal dot — compute has no `fwidth` — + EMA color/luminance-moments) → `svgf_moments` (temporal variance, or 7×7 spatial bilateral for `histLen<4` ×`4/histLen`) → `svgf_atrous ×N` (5×5 B-spline edge-aware; depth-gradient/normal/luma edge-stops, the luma stop on the pair's smaller variance so highlights keep their energy (the paper's center-only sigma deletes it, #192); variance co-filtered with **squared** weights; the final level writes the consumed image). Per-view history is **RGBA16F images, not Garlic buffers** (à-trous + reprojection need bilinear taps): `colorHist`/`moments`/`geom` cross-frame ping-pong + `svgfAtrous` within-frame ping-pong + `svgfDenoised`, all kept **GENERAL** + bootstrap-cleared and threaded through the RG via the new **`ReadStorageImageGeneral`** (a storage read that stays GENERAL across passes — `ResourceState::ComputeReadStorage`; plain `ReadStorageImage` transitions to SHADER_READ_ONLY, which mismatches a storage `imageLoad`). `pbr.slang` Set 3 b5 binds `svgfDenoised` (the denoiser owns the slot whenever ReSTIR is on; disabled = raw passthrough). **feedbackTap = −1** (reproject's integrated color is the temporal feedback; à-trous is a pure post-filter) — the research-preferred feedbackTap = 1 + A-SVGF (Schied 2018) deferred. Wrapped in an `IDenoiser` interface (NRD/RELAX `RELAX_DIFFUSE` swap reserved). f16 moment-overflow clamped (luminance ≤ 255) + finite-guarded. Tuning via `SvgfSettings` (RenderPanel).

> **ReSTIR GI indirect diffuse (`rt-renderer.C.3`).** Ouyang 2021 — 1-bounce indirect-diffuse via per-pixel *path* reservoirs, four `AsyncCompute` passes after the TLAS build, sibling to C.1: `GiInitial` (cosine-hemisphere bounce → rayQuery **commit-hit** → secondary-hit `L_o` → 64 B `GIReservoir`) → `GiTemporal` → `GiSpatial` → `GiShade` (demodulated `E = L_o·NdotL·W`). Reuse carries a **reconnection Jacobian** (Ouyang Eq. 11; crossed cos/dist² ratios, both cosines at the sample point, reject [1/10,10] → clamp [1/3,3]) — the piece C.1 skipped (light-index reservoirs → identity shift). Spatial uses **RTXDI BASIC** `pi/piSum` bias correction. Device-local Garlic reservoir ping-pong + spatial buffer, reserved tags from `0xFFFF8000` (disjoint from DI's `0xFFFF0000`); the reservoir self-carries receiver pos+packed-normal (the packed normal MUST be a `uint` SSBO field via `packHalf2x16` — a `float` round-trip canonicalizes denormals). **Cross-frame reservoir reads import `prev` as `StorageBufferWrite`, not `Undefined`** — else the read barrier carries `srcAccess=0`, no availability op, and temporal never accumulates (the async-compute queue is chained frame-to-frame). **Real secondary-hit material (S3):** `instanceCustomIndex` is repurposed (was the unused entity id) to index a per-frame **geometry table** built in `TlasBuilder` in lockstep with the packed instances (`{vertexBDA, indexBDA, materialSlot, vertexStride}`, 24 B); `restir_gi_initial.slang` deref's the hit triangle via `GL_EXT_buffer_reference2` → barycentric UV + world-space geometric normal → bindless Material SSBO (set 3) + textures (set 4). The table's BDA rides the `GiPC` push constant, read at preflight from the same `m_LastResult` that binds Set 0 b6, so the table can never desync from the bound TLAS; `materialUUID` is folded into the TLAS rebuild hash so a runtime material swap on a static mesh forces a rebuild. **Denoise (S4):** a second channel-parameterized `SvgfDenoiser` instance (`DenoiserChannel::Gi`) over the C.2 chain, driving flat-parallel `svgfGi*` ViewResources history + a separate `SvgfGiSettings`; `pbr.slang` Set 3 **b6** binds `svgfGiDenoised` (the GI denoiser owns the slot, mirroring DI's b5) and adds `E·albedo·(1-metallic)/π` under `restirParams.y`. Tuning via `RestirGiSettings` + `SvgfGiSettings` (RenderPanel). GTAO modulates only the IBL ambient term, never the RT GI (no double-darken).

> **Path-traced reference mode (`rt-renderer.C.5`).** *BSDF, light-record and MIS details below are superseded by "Single-path contracts".* A top-level `RenderMode::PathTrace` toggle (distinct from the `ShadeMode` debug-blit enum) swaps the raster + ReSTIR chain for a single rayQuery-in-compute **megakernel** (`path_trace.slang`, `PathTraceSubsystem`, AsyncCompute after the TLAS build). It traces its OWN jittered primary camera rays (no G-buffer dependency → free progressive AA), walks a multi-bounce NEE path — full Cook-Torrance BRDF matching `pbr.slang` (D/G/F + kD), point+sun NEE, emission, IBL prefiltered-env on miss — with cosine-diffuse + GGX VNDF specular sampling under **one-sample lobe MIS**, and Russian-roulette termination. The reference accumulates an fp32 running mean (`ptAccum`, **in-place RMW**, cross-frame RAW via the `ComputeWrite` import + `ReadStorageImageGeneral`/`WriteStorageImage` — the GI-reservoir cross-frame pattern) reset on a per-view FNV hash of camera VP + scene instances + lights + exposure + settings + a manual salt. The fp16 display copy (`ptColor`) replaces `sceneColor` ahead of bloom/tonemap via the `UpdateBloomCompositeInput` PT branch; the raster chain dead-pass-culls. **TAA + scene overlays gated off** in PT (the projection jitter is held static so the accumulation doesn't restart every frame). `common/material.slang` shares the hit-surface deref — smooth `s.ns` (barycentric vertex normals, matches raster `v_Normal`) for shading, geometric `s.ng` for ray-origin offsets — with `restir_gi_initial.slang` (which keeps `s.ng`). MIS is degenerate across the engine's disjoint light pathways (punctual NEE / emissive-on-hit / env-on-miss) — the genuine MIS is the diffuse↔specular lobe pdf; the BRDF deliberately matches `pbr.slang`'s approximate Smith-G (A/B isolates light transport) while the VNDF pdf uses the analytic Smith G1 (unbiased). The RT path was opaque-only until `dielectric-transmission` (v3.12.0) gave the megakernel a glass BSDF (transmission refracts / absorbs / TIRs); cutout still commits as opaque (the `gl_RayFlagsOpaqueEXT` phrasing was always stale GLSL; opacity is C++-side FORCE_OPAQUE). Tuning + convergence readout via `PathTraceSettings` (RenderPanel).

> **GPU perf pass + PathTrace gating (`engine-optimization`, v3.5.0).** ReSTIR DI/GI and RT reflections each trace + denoise at **half resolution** behind a default-off `halfResolution` toggle, then a shared `bilateral_upscale.comp` (depth/normal joint-bilateral) resolves back to full. The SVGF chain is scale-aware — it detects half-res from the channel's history-texture extent vs the full denoised image and remaps G-buffer reads via a `gbufferScale` + `dispatchW/H` push constant; the trace shaders carry the matching `GbufCoord`/`SvgfGuide` remap. DiSpecular rides the DI toggle. **Feature/mode gating happens at pass *registration*, not via dead-cull** — this corrects the PT note above ("the raster chain dead-pass-culls" is false): `CullDeadPasses` keeps any pass alive that has attachments **or writes an external (imported) resource**, and every ReSTIR/SVGF/GI/reflections/volumetric pass imports + writes its persistent reservoirs/history/atlases, so the cull can never drop them. So `BuildGraph` skips *registering* the realtime chain when PT is active (`ptEnabled` folds a TLAS-ready check so it implies `ptActive`; a cold boot renders one realtime frame to warm the TLAS); only Deform + cluster/light-assign + TLAS + PathTrace + post run in PT. The same rule gates DiSpec SVGF (on `RestirSettings::specular`) and the GTAO + bloom chains when off — safe with no layout bootstrap because the `VKTexture` ctor leaves un-written color targets in `SHADER_READ_ONLY`, so the consumer binding stays valid and ignores the stale content via its flag (`gtao.enabled`, `bloomStrength`); the bloom add is `bloomStrength`-guarded in `postprocess.frag` for NaN-safety.

> **ReSTIR reuse visibility + post-spatial history (`rt-noise` E3).** Reverses C.1/C.3's pre-spatial history (a documented deviation; RTXDI/Bitterli pipeline shape): temporal now reads **last frame's SPATIAL output** as history, and the spatial pass ends with **one final-visibility rayQuery** on the selected sample — occluded ⇒ `W = 0`, `M` kept. **Superseded by single-path-contracts:** BASIC weights with unshadowed domain targets were biased (they darkened the lit side of shadow edges); temporal and spatial reuse now use RTXDI ray-traced bias correction (each domain's target times its visibility of the winner), see "Single-path contracts" below. Because visibility folds in *before* the reservoir becomes history, occluded samples stop persisting for `mCap` frames (the audited shadow lag/leak). Buffer topology per channel collapses from 3 to 2: a single **scratch** reservoir (initial → temporal in-place, Set 2 b2, same-frame lifetime) and the **spatial/history** buffer (temporal reads it at b4, spatial overwrites it at b6 — b4/b6 alias the same per-view Garlic buffer; shade reads b6). The curr/prev ping-pong pair, `frameAbs&1` parity swap, and per-frame `WriteReservoirBindings` rewrite are gone — all Set 2 bindings are stable per-view (UAB kept on b2/b4 only for resize-time rewrites). RG shape: the history buffer is imported ONCE per frame in its true state (`StorageBufferWrite`), `ReadBuffer` in temporal, and the SAME handle threads into spatial's `WriteBuffer` so the solver emits the temporal-read → spatial-write WAR barrier (re-importing would alias distinct nodes). Both spatial passes adopt the initial pass's 5-set layout (Material + Bindless for the cutout alpha test; TLAS already in Set 0 b6; the initial pass's AS-build → COMPUTE barrier covers the later same-queue trace) and carry `geomTableBDA` in their PCs (DI spatial 112 B, GI spatial 104 B; both DI and GI pipelines share fixed 128 B ranges). The DI geometry self-carry (`_pad0-2` = raw depth + oct normal) moved from the temporal tail to the spatial tail; GI spatial already wrote `visPos`/`visNormalPacked`. Saves one reservoir buffer per channel per view (32 B/px DI, 64 B/px GI).

> **Jitter-consistent ReSTIR reconstruction (`rt-noise` E6).** Every ReSTIR pass (DI/GI initial, temporal, spatial, shade) reconstructs the primary surface on the UN-jittered pixel centre: `DejitterReconUV(uv, jitterPx)` returns `uv - jitterPx / viewportSize` (`common/globals.slang`), applied before the `invViewProj` unprojection at all 11 recon sites. Rationale: the jittered depth stores whatever surface lands at the pixel centre under this frame's TAA jitter, a sub-pixel point that wobbles frame to frame; feeding that wobble into reservoir reuse, the DI/GI visibility-ray origins, and the GI bounce origin is what flickered heavily under TAA (stable with TAA off). Reconstructing on the fixed centre makes a static scene map to the same world point every frame, so temporal reuse accumulates. Current sites use `ubo.taaParams.zw`; the DI-temporal prev surface pairs `ubo.prevJitter.xy` with `prevInvViewProjection`. Both shade passes de-jitter too, or the demodulated `E = Li*NdotL*W` mismatches the domain its `W` was normalized on. Zero jitter (TAA off / PathTrace) is an exact passthrough. Deliberate deviation from RTXDI (which keeps the jittered recon and absorbs the wobble via de-jittered motion vectors + NRD + permutation sampling): Luth's motion vectors are already de-jittered and SVGF is weaker than NRD, so the wobble is removed at the source; this also aligns with NRD ReLAX, which requires non-jittered matrices.

> **Emissive area lights (`emissive-area-lights`, v3.10.0).** *BSDF, light-record and MIS details below are superseded by "Single-path contracts".* Emissive-material triangles become sampled area lights. A render-side CPU `EmissiveLightGatherer` (snapshot walk + `AssetManager` resolve, instance-set-hash cached) transforms each emissive instance's triangles to world space (`TriangleLightData` = v0/area/e1/e2/avgLe, two-sided power `Φ = 2π·A·Lum(avgLe)`) and builds a **flat power-weighted alias table** over the unified `[points | triangles]` local-light list. Both **append to the per-frame LightSSBO** after `spots[]` (counts in the header's free pads) — **no new descriptor binding, no PC field**; the ~10 readers that stop at `spots[]` are untouched. A shared `restir_common::ReSampleLight(lightIndex, uvPacked, receiver)` re-instantiates a point OR triangle sample: the reservoir stores `lightIndex` (**bit 31 = type**) + the triangle's barycentric `uv` (unorm16×2, quantized ONCE at draw) and re-instantiates it to the **same world point** at every reuse/shade site → **identity-shift reuse, no Jacobian** (triangle samples are born in *area* measure — `Li = avgLe·|cosθ_L|/d²`, area-measure `invSourcePdf = area/pmf` — so the shift is unit, unlike C.3's solid-angle path sample which needs the reconnection Jacobian). This amends C.1's "no Jacobian since punctual" and repacks the DI reservoir's 3 `_pad` floats to `{histDepth f32, histOctN uint, uvPacked uint}` (still 32 B; the oct normal packs to one `uint` per the C.3 denormal hazard). **MIS-free ownership partition** (preserves the disjoint-pathways philosophy the C.5 note states): ReSTIR **DI** owns emitter→primary (triangles enter its RIS candidate stream); ReSTIR **GI** drops its on-hit `Lo = emission` seed for a hit whose geometry-table **emitter bit** (`vertexStride` bit 31, set by `TlasBuilder` when the feature + DI are on, folded into the instance hash so an emissive edit re-masks) is set — DI already owns that transport — and instead adds emitters to its secondary-hit NEE (the 2nd-bounce emissive term; 1-bounce GI has no competing BSDF continuation at x_s, so no MIS). RT **reflections** keep on-hit emission (the delta/mirror case) and draw emitters into their NEE; because emissive triangles ARE geometry, `restir_shade` routes a triangle winner's specular **complementarily** to the reflection composite (`× smoothstep(reflParams.y, reflParams.z, rough)`, the complement of `reflWeight`) so DI-spec and reflections never double-count the emitter's glossy image on a low-roughness surface. `path_trace.slang` is unchanged (emissive-on-hit + lobe MIS) — the ground truth for the DI×GI toggle-matrix A/B. Gating is per-instance + data-driven: feature/DI off → no emitter bits, no triangles → legacy behavior exactly. Documented v1 scope-outs: skinned/deformable emitters (CPU bind-pose triangles would misplace light — a GPU deformed-buffer enumeration is the follow-up) and emissive-textured emitters (factor-only radiance, no per-triangle texel average yet) keep self-glow only.

> **TAA resolve hardening (`rt-noise` E7).** The Karis14 YCoCg-clip resolve (`taa_resolve.slang`) gains: NaN/inf history sanitize before the clip (an inf history goes to NaN through `clip_aabb`, a NaN skips the `>1` test; either sticks in the EMA and spreads via the neighbourhood taps); a Karis `1/(1+luma)` tonemap-weighted blend of current vs clipped history (an unweighted linear EMA lets one bright HDR spike pulse and sit above the mean, reads as TAA over-brightening and bloom amplifies it); an optimized 5-tap Catmull-Rom history resample (Jimenez 2016; bilinear-only resampling low-passes the accumulated detail every frame) with the Blackman-Harris weights renormalized to sum 1 (the raw slide sums 0.9956, a 0.4% steady-state darkening); and a sky-reprojection push constant `skyReproj = un-jittered prevVP * inv(currVP)` for depth == 1 pixels, which rasterize no motion vector so a rotating camera otherwise smears the skybox (per-view `prevViewProjNoJitter` on `ViewResources`, cached on `GlobalSubsystem` with the same per-view write/read-alternation guarantee as `m_CachedViewProj`). Output is clamped `max(rgb, 0)` (chroma-narrow + Catmull-Rom undershoot go slightly negative, and the image feeds bloom's Karis average + next frame's history). PC grows 4 -> 68 B.

> **Display chain + bloom energy (`fidelity-baseline`, #181).** The prefilter is a true Karis weighted MEAN (per-box
> weight from the box's own mean, divided by the weight sum) so a uniform field passes unchanged; the soft-knee
> threshold is off by default (`bloomThreshold <= 0`); each upsample averages `0.5 * (base + tent)` so mip0 is a
> normalised mix; the composite lerps toward bloom by `bloomIntensity` (default 0.04) instead of adding it. AgX is
> the default operator, its inset matrix is no longer transposed and it is wrapped in Rec.709 <-> Rec.2020; the
> encode stays pure 2.2 followed by grain and a +/-1 LSB triangular R2 dither, identical across channels so a
> neutral input stays neutral per pixel. The harness injects synthetic HDR here (`harness.inject`) and scores
> the 8-bit output (`--ldr-metrics`). The rest of this note describes the pyramid's structure.
>
> **Bloom pyramid (`bloom-pyramid`).** Post bloom is a Jimenez/CoD-AW progressive down/upsample pyramid
> (`PostProcessSubsystem`, compute Slang on the graphics queue, between TAA and composite). A prefilter
> (`bloom_downsample.slang` with a push-constant flag) writes mip0 at half-res with a soft-knee threshold +
> Karis partial-average (kills fireflies at the brightest source); 5 plain 13-tap downsamples build
> `bloomMip[1..5]`; 5 tent upsamples (`bloom_upsample.slang`, scatter-radius scaled) additively accumulate
> back down into mip0, which the composite samples × `bloomStrength`. Mips are per-view RGBA16F
> STORAGE+SAMPLED (`ViewResources::bloomMip[6]`); each is imported once and its RG handle threaded through
> the chain — re-importing would alias a node onto divergent state (the RG hazard above). The additive
> upsample is an in-place RMW, so it declares `ReadStorageImageGeneral` + `WriteStorageImage` on the dest
> (the PathTrace `ptAccum` barrier pattern) — `WriteStorageImage` alone leaves the `imageLoad` of the
> downsample content un-synchronized. The `bloomStrength==0` skip is safe with no bootstrap clear: the
> `VKTexture` ctor leaves un-written mips in `SHADER_READ_ONLY`, so the composite binding stays valid.
> Threshold/strength preserved; radius/scatter is a new knob (RenderPanel).

> **Subsystem ownership (`render-pipeline-subsystems`).** Each Vulkan descriptor Set's full lifecycle (layout + pool + per-view set + binding writes + per-frame upload) lives in one subsystem under `luth/source/luth/renderer/subsystems/`:
>
> | Set / domain | Subsystem |
> |---|---|
> | Set 0 (Global) | `GlobalSubsystem` (UpdateUBO writes binding 0 + Grid binding 0 atomically — both share the same heap region) |
> | Set 3 (Lighting + shadow) | `LightingSubsystem` (also owns IBL + shadow map + skybox) |
> | Set 5 (GPUObjectData) + cull descriptor | `GeometrySubsystem` (also owns PBR + DepthPrepass pipelines + entity↔SSBO maps) |
> | GTAO compute (3 layouts) | `GTAOSubsystem` (UpdateUBO writes Set 0 binding 5 + GTAOMain binding 2 atomically) |
> | PostProcess (4 sets, shared layout) | `PostProcessSubsystem` (bloom + tonemap pipelines, `UpdateUBO` rebinds binding 2 of all 4 sets) |
> | Outline + Grid | `EditorOverlaysSubsystem` (also owns SelectionMask pipelines + 3 `Add*Pass`) |
>
> Sets 1 (bindless), 2 (Material), 4 (BoneMatrixBuffer) live outside the subsystem split — owned by their respective scene-side systems. `RenderPipeline` is now a ~650-LOC orchestrator: holds the 6 subsystem instances, dispatches `Init`/`Shutdown`/`Update`/`Add*Pass` in dependency order, owns frame-scratch state (`m_CurrentView`, `m_CurrentViewResources`, `m_ViewResources` map), `AddImGuiPass`, named-texture registry, shader-reload dispatcher, and frame-debugger forwarders. Friend declarations between `RenderPipeline` ↔ `RenderingSystem` and `RenderPipeline` ↔ `FrameDebuggerContext` fully removed.

> **Material node graph + bounded surface (`slang-material` #157, v3.2.5–v3.2.8 + v3.7.3).** The material system is a
> **bounded surface** (Filament model): `common/material.slang` fixes the `MaterialInputs` contract (baseColor / normal /
> metallic / roughness / specular / occlusion / emissive) and one generic decode `EvalMaterialChannels<F : ITexFetch>`; the fetch
> policy is the **two-tier eval** — `RasterFetch` (auto-mip `Sample`) vs `RayFetch` (`SampleLevel 0`) vs the editor-only
> `PreviewFetch` (UBO). Authoring is a channel-routing node graph (`MaterialGraph` — `MatNode`/`MatLink` PODs on
> `Material`, persisted in the `.mat` `"graph"` key) whose **derivative-free vocabulary** makes the same generated body
> valid in both tiers. invariant: raster == RT by construction — any new node type must stay gradient-free (no ddx /
> screen-space ops), or it must split the tiers explicitly.
>
> `MaterialGraphCodegen` lowers the graph (canonical DFS post-order, all-float4 SSA) to a **value-free** module +
> consumers under `<project>/Library/Generated/shaders/`, keyed by an FNV-1a **structure hash** of the canonical source:
> structurally identical materials share one compiled shader + RT variant (`s_Structures`, memcmp collision guard).
> Constants are **data, not code** — `BuildParams` extracts node values in canonical order into `Material::m_GraphParams`,
> uploaded per frame by `MaterialSystem` into `gMatParams` (Set 2 b1, 16-float4 stride, tagged-heap region); the generated
> body reads `fetch.Param(k)`, so value edits never recompile (Unreal-Material-Instance / SRP-Batcher model). Exposed
> parameters (`MatNode::name/group/ui`) are authoring metadata the codegen never reads — naming a node cannot change the
> canonical source or split structure-shared shaders; the Inspector edits node values through
> `MaterialGraphCodegen::RefreshParams` (data-only).
>
> **Dispatch is two-mechanism by design.** Opaque raster binds the per-structure generated fragment pipeline
> (`DrawListBuilder` sets `dc.fragShaderUUID` only when the material's variant ≠ 0; `GeometrySubsystem` groups draws by
> it). RT megakernels + the raster transparent pass share one kernel over all materials and dispatch
> `EvalGraphVariant(GraphVariant(m.flags))` (variant in flags bits 8–15) through the generated
> `mat_graph_registry.slang` switch; a NEW structure regenerates the registry and reloads its 8 consumers (5 RT
> megakernels, `volumetric_inject_scatter`, both transparent shaders), **coalesced to one batch per `MainThreadPump`
> drain**. `kMaxGraphVariants = 64` bounds the switch arms (megakernel register pressure); beyond the cap a material
> falls to stock in **every** tier — the raster gate keeps parity with RT rather than silently diverging. A
> `StaticSwitch` node selects its emitted branch at codegen time (the canonical DFS visits only the chosen input, so
> the other side dead-strips from source + params); state flips are structure edits, hash-cached so revisited states
> swap without recompiling. Node vocabulary beyond channel math: `Noise` rides `common/graph_lib.slang`
> (derivative-free FBM; the import is emitted only when used so pre-existing structure hashes stay stable);
> WorldPos/ViewDir/Time/Fresnel read per-tier context through `ITexFetch` getters (filled at the decode sites that
> host graphs; `__init` zeroes keep stock paths clean — the Slang-41016 pattern); the `Custom` node emits a user
> float4 expression over block-scoped inputs a..d, gated by `ValidateCustomCode`'s banned-construct scan (rejects
> the stage-divergent class — derivatives/discard compile in fragment but not compute — so rejected materials render
> stock in every tier; hard compile errors already fail symmetrically).
>
> **Effect layers (`effect-layer`, v3.7.3).** The graph gains a second wire type, a `MaterialInputs`
> "layer" bundle, alongside the float4 value wires. `MakeLayer` bundles the six channels (UE
> MakeMaterialAttributes: stock base + connected-channel overrides), `LayerBlend` per-channel-lerps two
> layers by a float4 mask (normalized-lerp normal, not RNM), and `Output` grows a slot-6 Surface pin a
> layer drives before the channel overrides. Surface-detail effect nodes ride `common/effects.slang`
> (conditional import, the graph_lib precedent): `Triplanar` (world-projected 3-plane sample, weights from
> a new `ITexFetch::WorldNormal()` filled per tier) and `DetailNormal` (Reoriented-Normal-Mapping). All
> emit into the same `EvalGraph<F>` body, so **raster==RT holds by construction and the RT megakernel needs
> no new work**; effect scalars (tiling / strength) ride gMatParams as data. Layer and value wires stay
> apart at authoring via the editor's `AddLink` type guard (the vendored `AllowedLink` lacks slot indices).
> invariant: Output slot-6 + the effects import are emitted append-only, so a pre-slot-6 graph's canonical
> source is byte-identical and its structure hash / RT variant never churn.
>
> **Surface terminology (`material-authoring-redesign`).** Canonical names, defined by what the BRDF actually computes:
> - **Dielectric F0 / `specular`** — non-metal normal-incidence reflectance `((ior-1)/(ior+1))^2` scaled by the
>   `specular` weight [0,1] (glTF `KHR_materials_specular` / Filament `reflectance`), computed once in `MakeSurfaceBRDF`
>   as `SurfaceBRDF.dielectricF0`. `ior=1.5, specular=1` reproduces the historical 0.04 bit-for-bit; the clear-coat keeps
>   its own fixed 0.04 (IOR-1.5 lacquer), never the base `ior`.
> - **Transmission vs translucency vs subsurface** are three distinct concepts: *transmission* = refraction through solid
>   glass (weight + `ior`, Walter BTDF, `attenuationColor`/`attenuationDistance` Beer-Lambert over `thickness`);
>   *translucency* = the SSS thin-shell back-scatter glow (no separate field — driven by the subsurface channels);
>   *subsurface scattering* = volumetric diffusion (`subsurfaceColor` albedo A + `subsurfaceRadius` mean-free-path; PT
>   random-walk oracle). SSS folds off when transmission > 0, so a material is glass *or* SSS, never both.
> - **`thickness` is split** — `thickness` = glass volume (world units, glTF thicknessFactor); `subsurfaceThickness` = SSS
>   thin-shell depth [0,1]. One thickness map scales both. `GPUMaterialData` 160→176 B (`surfaceExt` vec4 = specular +
>   subsurfaceThickness). `scatterRadius` renamed to `subsurfaceRadius`.

> **Graph-declared inputs (`material-authoring-redesign`, v3.13.0).** The node graph gains a first-class
> **property list** (`MaterialGraph::properties`) — a Unity-Blackboard front-end over the existing
> params-as-data path. A `PropertyRef` node references a value property and lowers to the same `fetch.Param(k)`
> slot (the canonical source is independent of *which* property, so swapping is a value edit, not a recompile).
> Declared **texture** inputs lift the fixed-8-map ceiling: a per-material `gMatTexParams` SSBO — a second
> instance of the `gMatParams` primitive (Set 2 b2 / Set 3 b2, tagged-heap Onion region, reclaimed by
> `FreeTag(N-2)`, no fixed pool) — holds bindless indices resolved per frame from each property's UUID (the
> fixed-map lifecycle), reached through a new `ITexFetch::TexIndex(slot)` accessor so codegen emits
> `fetch.Sample(fetch.TexIndex(k), uv)`. invariant: the generated body touches per-material data only through
> `fetch.*` (never a bare SSBO), so raster==RT==PT holds by construction — every tier samples the same bindless
> `gTextures[]`. `MatNode::tex` high bit flags a declared-texture ref vs a fixed `MapType`. `.mat` gains a
> top-level `properties` array (decoupled from the graph so declared-but-unwired properties persist); the
> inspector Parameters section iterates properties. The deferred `subsurfaceThickness` Output/MakeLayer pin
> (slot 20/19) also landed here — append-only, hash-stable.

> **Clear-coat + anisotropy (`shading-models`, v3.12.0).** `MaterialInputs` + `brdf.slang` gain a clear-coat
> second lobe (fixed IOR 1.5 -> F0 = 0.04, own roughness) and anisotropic GGX (Filament `alpha_t/alpha_b` from a
> `[-1,1]` param over the mesh tangent, rotatable). All shading routes through one `SurfaceBRDF` built by
> `MakeSurfaceBRDF` (Gram-Schmidt tangent vs the perturbed N, handedness from raster `tangent.w` / RT `tSign`),
> so the raster fragment path and the `path_trace.slang` reference shade identically (raster==RT): analytic
> sun/spot/cluster lights, IBL (a coat env lobe + an anisotropic bent-reflection vector, base attenuated by
> `1 - Fc` so the RT-reflection composite stays correct), and the PT NEE + a 3-lobe one-sample-MIS BSDF sampler
> (coat + anisotropic-VNDF base + diffuse). The RT hit tangent (`HitGeometry.T`/`tSign`, already reconstructed)
> now threads through `HitSurface`. `GPUMaterialData` grew 96 -> 112 B (four factors, `MaterialLayoutGuard`
> cross-checked). invariant: at `clearcoat == 0 && anisotropy == 0` the eval calls `EvalBRDFTimesNdotL`
> verbatim -- bit-identical including the PT random-stream consumption order -- so existing materials are
> unchanged. **Documented deviation (Option A):** the slim G-buffer carries no tangent, so the screen-space
> ReSTIR DI-specular (point lights) + RT reflections keep the PRIMARY surface isotropic; the analytic
> sun/spot/cluster path and the PathTrace reference are fully anisotropic, so DI-off and PathTrace are the
> correct references. A slim-G-buffer tangent would close it (deferred). Coat/aniso texture maps + Kulla-Conty
> multiscatter compensation deferred. `path_trace.slang` also gained an indirect env-miss firefly clamp -- a
> sharp coat lobe mirroring a bright env light blew out at the grazing Fresnel rim because the env-on-miss
> bypassed the existing indirect clamp.

> **Dielectric transmission (`shading-models`, v3.12.0).** Glass refraction extends `MaterialInputs` +
> `brdf.slang`: `ior` / `transmission` / `thickness` / `attenuationColor` + `attenuationDistance` (glTF
> KHR_materials_transmission + _volume), `GPUMaterialData` 112 -> 128 B (`MaterialLayoutGuard` cross-checked).
> `brdf.slang` gains an exact IOR dielectric Fresnel (`F_Dielectric`, TIR ceiling) + a Walter-2007 rough GGX
> BTDF (`GlassHalfVector` / `EvalGlassBTDFTimesNdotL` / `PdfGlassBTDF`, reusing `D_GGX` + `G1_GGX`); `SurfaceBRDF`
> gains `transmission` + `relEta` (from `ior` + `frontFace`), and `EvalSurfBRDFTimesNdotL` blends the interface
> reflection to the dielectric Fresnel + re-routes `(1 - tw)` of the diffuse. The **PathTrace reference is the
> oracle**: `SampleBSDF` gains a 4th glass lobe (a Fresnel reflect/refract split that renormalizes the
> lobe-select draw, so it stays exactly 3 RNG draws), and `SamplePath` tracks one medium (enter/exit via the
> un-faced `HitSurface.frontFace`) applying Beer-Lambert `exp(-sigma_a * t)` over interior segments
> (`sigma_a = -ln(attenuationColor) / attenuationDistance`). invariant: at `transmission == 0` `pTrans` folds
> to `+0.0` (glass branch unreachable, medium never engages), so legacy PT paths stay bit-identical (RNG stream
> + arithmetic). **Corrected gap** (the ROADMAP's `gl_RayFlagsOpaqueEXT` note was stale GLSL): opacity is forced
> C++-side in `TlasBuilder` (transparent = GLASS mask + FORCE_OPAQUE), so world-class rays already hit + commit
> glass -- only the BSDF was missing, no TLAS change. **Transmission tint = the volume absorption
> (`attenuationColor`), NOT baseColor** -- an achromatic clear interface in both tiers, so raster==RT holds and
> a clear glass stays clear at any albedo. **Documented deviation (Option A, screen-space raster refraction):**
> the realtime transparent pass samples a per-view pre-transparent scene snapshot (`RefractionBackdrop`, an RG
> copy after the fog composite, Set 6 b3) along the refracted view ray, roughness-blurred (Vogel disk) +
> Beer-Lambert tinted -- single-layer, parallax-approximate, no internal scatter, so PT is the oracle for
> heavily-frosted glass; rt-reflections gets a bounded Fresnel + env glass tap (no sub-ray). **Deferred:**
> refracted NEE / colored shadows (shadow rays keep the SOLID mask so glass casts no colored shadow),
> anisotropic glass lobe, nested media, Kulla-Conty multiscatter.

> **Production sheen (`shading-models`, v3.12.0).** Estevez-Kulla 2017 cloth sheen (fabric / velvet /
> banners / robes): `MaterialInputs` + `brdf.slang` gain `sheenColor` + `sheenRoughness` (`GPUMaterialData`
> 128 -> 144 B, `MaterialLayoutGuard` cross-checked). `brdf.slang` adds the "Charlie" NDF (`D_Charlie`,
> `alpha = sheenRoughness^2`), the paper's fitted **soft** shadowing (`V_Charlie` -- height-uncorrelated
> Smith Lambda, NOT the cheaper Neubelt/Ashikhmin), and a bespoke analytic sheen directional albedo
> (`E_Sheen`, ~2% fit, no split-sum LUT touched -- published fits target the Neubelt lobe). The lobe is
> Fresnel-free (`sheenColor` is the reflectance) and layers **under** the coat in `EvalSurfBRDFTimesNdotL`,
> energy-compensated so the base attenuates by `1 - max(sheenColor) * E_Sheen(NoV)` (Filament view-side
> model). raster==RT through the one `SurfaceBRDF` seam: analytic sun/spot/cluster, IBL (a sheen env lobe
> folded into `envBRDF`/`specularIBL` so the RT-reflection swap stays correct), the PT NEE, and the PT
> `SampleBSDF` `fCos` -- sheen rides the existing diffuse cosine lobe (broad retroreflective, hemisphere
> support), so `SampleBSDF` gains no lobe and no RNG draw; it only folds `wSheen` into the diffuse-side
> selection weight. invariant: at `sheenColor == 0` the eval takes the fast path and `wSheen` folds to
> `+0.0`, so every consumer (incl. the PT random stream) is bit-identical. **Documented deviation (Option
> A):** the slim G-buffer carries no sheen channel, so screen-space ReSTIR DI point lights + RT
> reflections/GI secondary hits (diffuse-only reconnection) stay sheen-free; the analytic path and the
> PathTrace reference are the sheened refs. Graph pins (Output/MakeLayer slots 16/17, append-only) + glTF
> `KHR_materials_sheen` import. **Deferred:** sheen texture maps, the EK terminator-softening tweak,
> Kulla-Conty multiscatter.

> **Subsurface scattering (`shading-models`, v3.12.0).** Skin / wax / marble SSS. `MaterialInputs` +
> `brdf.slang` gain `subsurfaceColor` (diffusion surface albedo A) + `scatterRadius` (mean-free-path);
> `GPUMaterialData` 144 -> 160 B (`MaterialLayoutGuard` cross-checked). SSS is a diffusion / multi-scatter
> phenomenon, so raster and the path tracer are **different techniques converging on the same look** (the
> dielectric-effort pattern; research-backed + user-confirmed). **Raster / analytic: a LOCAL diffusion model
> in the shared `SurfaceBRDF`** -- a curvature-free Burley-profile wrapped diffuse (softened + per-RGB-reddened
> terminator via `s(A) = 1.85 - A + 7|A-0.8|^3`, monotone so a scalar radius auto-gives red-widest scatter) +
> a Frostbite thickness translucency term, both added past the `NdotL <= 0` horizon; no screen-space pass
> (the forward+ pass has no diffuse/spec separation, and UE itself restricts separable SSSS to deferred/PT).
> **PathTrace: a random-walk oracle** -- the `SampleBSDF` diffuse lobe enters a scattering interior (Chiang
> albedo -> sigma), a free-flight collision walk (per-channel scatter albedo, isotropic phase) reusing the
> glass medium machinery. raster==RT through the one `SurfaceBRDF` seam (analytic sun/spot/cluster + PT NEE);
> **screen-space DI/reflections stay SSS-free (Option A)**. invariant: at `subsurfaceColor == 0` every
> consumer -- including the PT `RandFromSeed` stream (`sigmaS == 0` skips the walk) -- is bit-identical.
> Authoring: subsurface + thickness texture maps (emissive pattern; the dead `alphaIndex` slot repurposed to
> `subsurfaceIndex`, 160 B held) + graph pins (Output/MakeLayer slots 18/19). **Deferred:** in-medium NEE +
> spectral free-flight MIS (direct-lit SSS rides the local model; the walk carries env/indirect non-local
> transport), tuning of `kSssWrap`/`kSssDistort`/`kSssPower`, screen-space separable SSSS (forward+ deviation).

> **Correctness baseline (`fidelity-baseline`, #181).** Contracts that later notes in this file predate:
> - **TLAS binding order.** `RtSubsystem::PrepareTlas` builds the frame's instance list, geometry table and TLAS
>   handle on the CPU before any view writes Set 0 b6 or captures the geometry-table BDA; the `TlasBuild` pass only
>   records the build. A frame with any deformable instance never hash-reuses the TLAS (its BLASes are refit in
>   place), and the refit batch lists each BLAS once.
> - **Emitter ownership.** The TLAS emitter bit follows `GatheredLights::emitterEntities` (instances that actually
>   produced triangle lights), not the material predicate; triangle radiance is factor x strength x the emissive
>   texture's mean, decoded off-thread from the source image.
> - **Environment.** Set 0 **b7** is the full-resolution radiance cube kept from the IBL bake; the skybox, mirror-ray
>   misses and the path tracer read it. The 128 px prefilter (b2) serves split-sum and the GI miss only.
> - **Split-sum.** The environment BRDF is `F0 * A + B` (the LUT already holds the Fresnel rise); the coat env lobe
>   scales with its weight; traced reflections take no screen-space AO.
> - **ReSTIR.** `ReSampleLight` rejects light indices past the current counts; DI temporal reuse is skipped when the
>   light counts changed; reservoirs are zero-filled at view allocation; passes draw per-pass seeds (`PassSeed`).
> - **Reflection reprojection.** SVGF-spec reprojects the virtual image `worldPos - V * hitDist`, blending to the
>   surface as roughness rises.
> - **Fog (interim).** `scatteringIntensity` defaults to 1, spot entries are skipped in the fog loop, and each
>   froxel step is scaled by its column's ray length.

### Participating media and froxel fog (`volumetrics`)

> - **One medium.** `SceneEnvironment::Fog` (scene-owned, beside the sky): `sigma_t(y) = extinction *
>   exp(-falloff (y - baseHeight))` below `baseHeight + height`, grey extinction, `sigma_s = albedo * sigma_t`, HG `g`.
>   `common/media.slang` holds every closed form: optical depth referenced to a segment's denser end, the exact
>   inverse (analytic free flight, log-space for descending rays), HG eval and sampling, sun and segment
>   transmittance. `ubo.fogMedium.w` is 1 only while the view renders fog and the medium is on.
> - **Path tracer.** Outside closed meshes every segment takes an analytic free-flight sample against the committed
>   surface: a collision scatters (albedo, NEE to one light and the sun through the phase, HG continuation, MIS of
>   the phase pdf against light sampling for triangle emitters) and counts as a bounce; no collision weighs 1. Every
>   NEE (surface or medium) carries the closed-form transmittance. No medium: no random numbers, bit-identical.
> - **Raster light paths.** Surfaces keep unattenuated light paths (UE convention): the raster has no multiple-scatter
>   return and GI/reflection segments are unfogged, so attenuating only the direct term would bias them further.
>   `lights.slang` stays free of the UBO (light_assign imports it standalone at set 0 b0).
> - **Froxel chain** (all AsyncCompute): inject, resolve, integrate, then the composite. The grid is fog-owned
>   (`ubo.fogGrid`: log slices over [fogNear, min(fogFar, camera far)]); presets 96x54x48 / 160x90x64 / 160x90x128.
>   - *Inject* samples each froxel at a zero-mean R3-jittered point: medium (scene medium + FogVolumes + optional
>     noise) and single scattering, every visibility through `VisibleFrom` (cutouts included): one sun ray (closed-form
>     sun transmittance), one local light by RIS over the cluster's lights plus one alias-table triangle draw (disjoint
>     domains, `J = f(y) wSum / target(y)`), one sky ray along an HG sample (unattenuated: the multiple-scatter
>     stand-in, exact in the albedo-1 furnace). A sample behind the depth at its own pixel is marked and spends no rays.
>   - *Resolve* blends with the history reprojected through last frame's un-jittered view and grid; a marked sample
>     leaves the history as it was, so a froxel averages only camera-visible samples (no light leaks into sealed rooms
>     from beyond their walls).
>   - *Integrate* marches each column front to back with the ray length across each slice; texel i holds in-scatter
>     and transmittance to the far face of slice i (slice 0 starts at the camera).
>   - *Apply* (`FogAlongRay`, composite + transparents): the atlas at the fragment depth, then beyond the grid the
>     closed-form tail (exact transmittance; unshadowed sun and mean-sky in-scatter, 8 samples at equal transmittance).
> - **Art scales.** `VolumetricSettings::scatteringIntensity` / `skyScattering` and a per-light `volumetricScattering`
>   (in the light records' former padding). 1 = physical; the path tracer ignores them.
> - **Gates.** `reference.ps1 -Suites fog`: transmittance and sun single scatter against per-pixel closed forms, the
>   furnace, cutout shafts against the single-scatter path tracer with a solid-roof control, a sealed room.
>   Results: `docs/development/quality/volumetrics.md`.

## Current RenderGraph Pass Order

```
GPU-driven (geometry.gpuDriven, default): CullEarly -> DepthPrepassEarly (clears) -> HzbBuild -> CullLate ->
DepthPrepassLate (loads); see "GPU-driven geometry". Otherwise / frame-debugger capture:
DepthPrepass (depth-only, main view, indirect draw)
  ↓
SlimGBufferPass (normal RG16F + roughness R8 + motion RG16F + matID R16U; opaque reads prepass depth via EQUAL test; cutout alpha-tests + writes its own depth via LESS_OR_EQUAL so RT shadows/reflections + GTAO reconstruct from the holed surface)
  ↓
ClusterBuildPass (compute, AsyncCompute) — per-cluster view-space AABB via Olsson log depth slicing
  ↓
LightAssignPass (compute, AsyncCompute) — sphere-vs-AABB per cluster, atomic-packs LightIndex + writes ClusterGrid (offset, count)
  ↓
GTAO: PrefilterPass → MainPass → DenoisePass (all on AsyncCompute, sequential after cluster passes on the same compute primary)
  ↓
CullComputePass (main scene) — populates per-draw indirect args
  ↓
GeometryPass (PBR forward — opaque/cutout only; reads prepass depth + AO + shadows + LightSSBO/ClusterGrid/LightIndex via per-view Set 3; specular AA inline via dFdx(N)/dFdy(N) curvature variance)
  ↓
SelectionMaskPass (entity-ID → mask for outline)
  ↓
SkyboxPass (depth = 1.0 trick, HDR; SceneEnvironment sky through SkyDir yaw + analytic sun disk)
  ↓
VolumetricCompositePass (alpha-blends fog into HDR sceneColor; inject, resolve, integrate ran on AsyncCompute)
  ↓
Transparent tier (TransparencySubsystem; skipped when the transparent bucket is empty or in PT mode):
  Sorted mode — TransparentPass (per-view back-to-front indirect draws, depth-test-no-write, alpha blend)
  OIT mode    — OITClear (heads → OIT_EMPTY + node-count → 0) → OITStore (depth-only raster; shades once,
                pushes PPLL nodes via Set 6 atomics) → OITResolve (fullscreen sort-K + ONE/SRC_ALPHA composite)
  Both shade via pbr_transparent_shading.slang: rayQuery sun shadow (geom_table candidate loop), cluster point-light loop, IBL ambient, froxel fog at the FRAGMENT's depth; never the
  opaque-coupled screen-space inputs (RT mask / ReSTIR DI / GI / GTAO). Writes EntityID (picking parity).
  ↓
TaaResolvePass (Karis14 YCoCg-clip — reads HDR sceneColor + slim G-buffer motion + parity-picked taaHistoryPrev; writes parity-picked taaHistoryCurr. Output flows through bloom + composite.)
  ↓
BloomPrefilter → BloomDown×5 → BloomUp×5 (compute pyramid; Karis-mean 13-tap downsample + tent upsample,
  6 RGBA16F mips, each upsample averages into the level above so mip0 is a normalised mix; reads TAA-resolved color)
  ↓
PostProcessPass (exposure compensation → vignette → common/color DisplayTransform: scene grade (contrast in log2
  about mid grey, saturation) → AgX [look None|Punchy, Rec.2020-wrapped, peak/paper-white parametrised] → encode
  [Gamma 2.2 | piecewise sRGB] → grain → R2 triangular dither; bloom lerped in before the curve → LDR)
  ↓
GridPass (optional, editor-only overlay — alpha-composited over the LDR output, never into the TAA history)
  ↓
SlimVizPass / ClusterVizPass (conditional — gated by ShadeMode; SlimViz for Slim*, ClusterViz for ClustersDensity (cluster_viz.frag samples SceneDepth → 3D cluster ID → heat-map); blit over LDR)
  ↓
OutlinePass (reads mask + depth, composites onto LDR)
  ↓
ImGuiPass (composites editor UI onto LDR → swapchain)
```

Pass invocations live in `RenderPipeline.cpp::BuildGraph` (chain visible at lines ~400–442). All passes go through the render graph for barrier insertion + dead-pass culling.

## Target RenderGraph Pass Order (post-`rt-renderer` arc)

End state targeted by the `rt-renderer` series (v3.0.0). RT-mandatory; the raster CSM path retires in Phase B.3.

```
DepthPrepass (depth-only, main view, indirect draw)
  ↓
CullComputePass (main scene) — populates per-draw indirect args
  ↓
SlimGBufferPass (normal RG16F + roughness R8 + motion vectors RG16F + material ID R16U; reads prepass depth)
  ↓
GTAO chain (PrefilterPass → MainPass → DenoisePass) — half-res AO; supplements RT GI's slow indirect convergence
  ↓
ClusterBuildPass (compute, async-compute eligible)
  ↓
LightAssignPass (compute, async-compute eligible)
  ↓
VolumetricInjectPass (compute) — voxel density + in-scattering from cluster lights + RT shadow rays per cell
  ↓
VolumetricIntegratePass (compute) — accumulate along view rays into froxel volume
  ↓
TlasBuildPass (per-frame for dynamic instances; static skipped)
  ↓
RtDirectLightingPass (ReSTIR DI — reservoir-sampled visibility handles both light selection and shadow)
  ↓
RtGiPass (ReSTIR GI — indirect bounce reservoirs)
  ↓
SvgfDenoisePass (spatial + temporal accumulation for RT outputs)
  ↓
GeometryPass (forward, clustered light loop, reads RT direct + GI, samples volumetric)
  ↓
SkyboxPass (depth = 1.0 trick, HDR; SceneEnvironment sky through SkyDir yaw + analytic sun disk)
  ↓
TransparentPass — SHIPPED as the transparency tier (v3.1.3): runs after the volumetric composite,
Sorted or PPLL-OIT (see the current-order listing above); shadow-ray-excluded via TLAS cull masks,
visible to GI/reflections/PT as a committed surface
  ↓
RtReflectionsPass (stochastic ray dispatch + dedicated denoise)
  ↓
GpuParticleSimPass (compute) → ParticleRenderPass (alpha-blended sprites)
  ↓
SelectionMaskPass (entity-ID → mask for outline)
  ↓
TaaResolvePass (Karis14 — reads motion vectors from slim G-buffer, reads history)
  ↓
Bloom pyramid (compute down/upsample, Karis/CoD; mip-chain additive accumulation)
  ↓
PostProcessPass (tonemap [ACES variant / AgX] + bloom compose + vignette + grain + CA → LDR)
  ↓
OutlinePass (reads mask + depth, composites onto LDR)
  ↓
GridPass (editor overlay)
  ↓
ImGuiPass (composites editor UI onto LDR → swapchain)
```

> Pass-order details may shift per phase landing. Phase B.3 may ship a standalone `RtSunShadowsPass` that consolidates into ReSTIR DI when Phase C.1 lands — both shapes are correct. Phase C.1/C.3 integration may merge `RtDirectLightingPass`/`RtGiPass` into a single resampling pass.

## Active modernization — `rt-renderer` arc (v3.0.0)

The arc layers new pass families onto the existing render graph; foundational systems (job system, render graph DAG, frame pipeline, memory primitives, queue topology) stay unchanged. Key data-structure additions by phase:

**Phase A — modern foundation**
- Set 1 (bindless) scales up; new bindless sampler array + bindless mesh access via `VK_KHR_buffer_device_address` (v3.0.0 — `bindless-migration`)
- Slim G-buffer attachments (normal RG16F oct + roughness R8 + motion RG16F NDC + matID R16U) — feeds TAA + RT denoising (v3.0.1 — `slim-gbuffer`). `GlobalUniforms` + `prevViewProjection`, `GPUObjectData` + `prevModel` + `prevBoneOffset`, `BoneMatrixBuffer` dual-region for prev-frame bones. Per-view `prevViewProj` storage on `ViewResources` (not `GlobalSubsystem` — single global cross-contaminated under multi-view rendering)
- Set 3 reshapes: fixed `LightUBO` → unbounded `Light SSBO` + `Cluster grid SSBO` + `Light index SSBO`, all from `GPUTaggedPageAllocator`
- Volumetric voxel volume (compute storage image, frustum-aligned)
- Image quality (v3.0.7 — `image-quality`): Halton(2,3) prefix-8 jitter on projection (per-view state on `ViewResources` matching the `prevViewProj` precedent — multi-view contamination hazard); per-view RGBA16F `taaHistoryA/B` ping-pong via `frameAbs` parity; `TaaResolvePass` runs HDR-domain between volumetric composite and bloom (Karis14 YCoCg-clip recipe lifted from playdead/temporal MIT); Tokuyoshi19 specular AA inline in `pbr.slang`; AgX tonemap operator gains two enum slots (`AgX`, `AgXPunchy`) — output contract is linear sRGB, tail gamma in `postprocess.frag` is load-bearing

**Phase B — RT foundation**
- New descriptor set for RT (TLAS binding + RT-output storage images + SBT)
- BLAS per mesh asset (built on import or geometry change); TLAS rebuilt per frame from scene instance list
- Raster shadow pipeline (ShadowPass + cascade selection in `LightingSubsystem`) retired in `volumetrics` (fog visibility moved to ray queries)

**Phase C — RT GI**
- ReSTIR reservoir buffers (per-pixel scratch + spatial/history, `GPUTaggedPageAllocator`; the original ping-pong retired by `rt-noise` E3's post-spatial history)
- SVGF history buffers (color + moments, ping-pong) behind an `IDenoiser` abstraction for later NRD swap

**Phase C.5 — PT reference mode**
- Parallel `PathTraceMode` toggle; reuses Phase B BLAS/TLAS + Phase C material BRDF sampling; persistent accumulation image; bypasses raster + ReSTIR

**Phase D — reflections + atmospheric polish**
- RT reflections (stochastic samples + denoise outputs)
- Volumetric voxel volume gains RT shadow-ray writes per cell
- GPU particle simulation/render passes added downstream of GeometryPass

Full per-phase work in `docs/development/epics/rt-renderer.md` (local spec, never committed).

### Render-graph hazards (documented from slim-gbuffer + forward-plus + rg-depth-handoff smoke)

Four RG patterns surfaced during recent renderer work — worth knowing before adding new passes:

- **Re-importing a VkImage that another pass in the same frame already imported aliases it onto two `ResourceNode`s**. Each `rg.ImportResource(...)` creates a new node with its own `currentState`/`lastWriter`. The barrier solver tracks state per-node, so two nodes wrapping the same VkImage diverge: one node thinks the resource is in state X (from the producer's `Write`), the other in state Y (from the consumer's `ImportResource(... initialState)`). The consumer-side barrier's `oldLayout` mismatches the actual GPU layout → VUID 01197. **Pattern:** when a downstream pass writes/reads a target that an upstream pass produced this frame, take the producer's returned handle as a parameter and use `builder.Read(handle)` / `builder.Write(handle)` — same node, consistent state tracking.
- **Per-view render state stored on a per-pipeline subsystem causes multi-view contamination.** A single `Mat4` on a subsystem (e.g., `GlobalSubsystem::m_CachedViewProj`) is fine when only one view renders per frame, but breaks the moment another view's `RecordView` runs in the same frame — the second view's read sees the first view's write, not its own previous value. **Pattern:** per-view state lives on `ViewResources` (or any per-view container). `m_CachedViewProj` still works for its existing role (frustum cull within one view's render) because write + read alternate per-view; cross-frame caching does not.
- **`BufferHandle` is for barrier tracking, not descriptor binding** (`forward-plus` smoke). `RG::BufferHandle` carries `index + version` of an internal `BufferNode`; the node stores only the backing `VkBuffer` pointer (not the sub-region offset within that backing). For tagged-heap-backed buffers, multiple `ImportBuffer` calls on the same `VkBuffer` at different offsets create multiple nodes that all map to the same physical buffer. Resolving a downstream pass's binding via `rg.GetBuffers()[handle.index - 1]` only gives you the `VkBuffer`; the offset must come from the producer's `GPUSubRegion`. **Pattern:** producer returns its `BufferHandle` *plus* `GPUSubRegion(s)` in the output struct; consumer's `VkDescriptorBufferInfo` uses `subRegion.buffer + subRegion.offset + subRegion.size`. Existing `GeometrySubsystem::BuildGPUObjectBuffer` already follows this — internal RG sites do `m_Buffers[handle.index - 1]` only for barrier-solve bookkeeping, never for binding offsets.
- **Image barriers must set `srcQueueFamilyIndex = dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED` explicitly, not rely on zero-init** (`rg-depth-handoff` smoke). A zero-initialized `VkImageMemoryBarrier2` leaves both fields at 0 (= the graphics family index on most hardware). For images created with `VK_SHARING_MODE_CONCURRENT` (the policy at `arch/multi-queue.md`), the spec requires both indices to be `VK_QUEUE_FAMILY_IGNORED` per `VUID-VkImageMemoryBarrier2-image-04071`. Passing 0/0 violates the spec; the observed symptom was `VUID-vkCmdDraw-None-09600` firing several passes downstream at a descriptor-sampling draw, with the solver trace confirming every prior barrier was decided and emitted as expected (so the issue is at emission, not state tracking). **Pattern:** every image-barrier emission site sets both indices to `VK_QUEUE_FAMILY_IGNORED` explicitly. Buffer barriers in `RenderGraph::Execute` already do this; image barriers must match.

> **Transparency tier (`transparency-tier` v3.1.3).** Transparent/Fade is its own pass slot after the
> volumetric composite — GeometryPass draws opaque + cutout only. Two runtime modes
> (`TransparencySettings::mode`): **Sorted** (per-view back-to-front over the shared bucket via a
> LinearAllocator index array — indirect slots are keyed by `gpuObjectIndex`, so sorted ITERATION alone
> reorders submission) and **PPLL OIT** (default): per-pixel linked list — R32_Uint heads image
> (per-view, `ViewResources`) + a Garlic `AllocateLargeTaggedDeviceLocal` node pool (16 B nodes
> `{colorRGB9E5, depth24|alpha8, entityID, next}`, reserved tags `0xFFFFC000+`, freed on
> resize/budget/release), cleared per frame, resolved by a fullscreen K-nearest insertion sort with
> order-independent tail merge, composited `src=ONE dst=SRC_ALPHA`. Transparent shading deliberately
> consumes NO opaque-depth-coupled screen-space input — sun shadow is a per-fragment alpha-tested
> rayQuery (the `material.slang` seam), point lights via the cluster loop,
> fog via `FogAlongRay` at the fragment's depth (`common/froxel.slang`). **RT visibility is
> per-ray-class via TLAS instance cull masks** (`GT_VIS_SOLID 0x01` / `GT_VIS_NONSHADOWING 0x02` /
> `GT_VIS_ALL 0x03` in material.slang, mirrored by TlasBuilder): instances that transmit or blend carry only
> NON-SHADOWING, so shadow-class rays (SOLID) never see them; world-class rays trace ALL. Blended instances are
> FORCE_NO_OPAQUE and pass a ray with probability = coverage (see "Single-path contracts"). Refractive RT transparency shipped in `dielectric-transmission`
> (v3.12.0, glass BSDF + Beer-Lambert); coloured shadows through glass landed in `glass-shadows` (see "Single-path
> contracts", Visibility).
> **New RG states:** `FragmentStorageRead/Write` (GENERAL + FRAGMENT stage; write carries
> SHADER_READ for RMW atomics) — the `Compute*` states emit COMPUTE-stage barriers and would
> under-synchronize fragment-stage storage producers/consumers. **Cross-frame import rule:** the
> heads image + node pool are reused across frames, so OITClear imports them in their END-of-frame
> state (`FragmentStorageRead`) — an `Undefined` import carries srcStage TOP and lets the clear race
> the previous frame's resolve reads (WAR); the heads image is bootstrap-transitioned to GENERAL at
> creation so the frame-0 claim holds.

### Single-path contracts

Normative since `single-path-contracts` (fidelity Phase 2). Every path (forward opaque and transparent, ReSTIR DI/GI,
RT reflections, fog, path tracer) evaluates the same surface, BSDF, lights and visibility through these modules.

- **BSDF** (`common/ggx.slang`, `common/brdf.slang`). One height-correlated Smith term everywhere; VNDF G2/G1 is its
  sampler weight. The albedo table (Set 0 b3, `brdf_lut.slang`) is baked from `ggx` by VNDF sampling: A, B with
  F0 * A + B the single-scatter albedo. Multiple scattering: Turquin `1 + F0 (1/E - 1)`, view-only. Layering by
  view-side albedo scaling: Lambert x `diffuseW = (1 - metallic)(1 - E_dielectric)(1 - transmission)`, base x
  `sheenScale`, everything under the coat x `coatScale`. `MakeSurfaceBRDF(..., V, ...)` computes these once; no
  consumer recomposes lobes. A view below the shading normal gets no microfacet lobe (the VNDF pdf is zero there).
  Supersedes the bit-identical fast-path invariants of `shading-models`.
- **Sampling** (`common/bsdf_sampling.slang`). Lobe probabilities from the same albedos; `BsdfPdfReflect` is the exact
  mixture `SampleBSDF` divides by. With subsurface the diffuse slot only enters the random walk.
- **Lights** (`common/lights.slang`, C++ mirror `LightTypes.h`, checked by `MaterialLayoutGuard` at boot). One 64 B
  `LocalLightData` for points, spots, rects and disks (radius > 0 = sampled by area; type in 3 bits, cast-shadow
  flag 0x8); stable slots per (entity, type) (`LightGatherer`, 3-frame quarantine). Rect and disk lights
  (`Component::AreaLight`) are one-sided Lambertian emitters with luminance in nits; their frame rides in the cone
  fields (tangent as oct snorm16x2 bits, half extents as f16x2 bits, `LoadPlanarLight`) and they are sampled
  uniformly by area through the sphere lights' uv, so reuse needs no Jacobian. Frostbite smooth range window (on the
  sampled point; clusters grow by the emitter radius). One power alias table over locals (4 pi I, or pi L A) and
  emissive triangles feeds every stochastic consumer (`DrawLight`). The raster light loop and transparents shade
  rects and disks by LTC (`common/ltc.slang`, Set 0 b9, fitted to the engine GGX by `fit_ltc.py`, scaled by the
  surface's directional albedos, lookups clamped to roughness 0.2) with one shadow ray to the centre.
- **Visibility** (`common/visibility.slang`). The only shadow-ray builder: `Visible` from G-buffer points (epsilon
  recipe, never below half the normal epsilon), `VisibleFromHit` from exact hits (RT Gems ch. 6 `offset_ray`). A hit's
  rays leave from `HitSurface.pos`, interpolated from the triangle's vertices: `origin + t dir` misses the surface by
  more than the offset at long t.
  Every shadow ray returns a colour (`Transmittance*`): 0 behind anything SOLID, else the product of the glass
  crossings on the way, from a second NON-SHADOWING query (`RAY_FLAG_FORCE_NON_OPAQUE`, crossings deduplicated in
  the shader) that runs only while the TLAS holds a `transmission > 0` instance (`rtShadowParams.w`). Per crossing: coverage,
  `transmission (1 - metallic)`, the dielectric Fresnel of the straight ray; a thin-walled sheet (`FLAG_THIN_WALLED`)
  is one absorbing slab (`ThinSlab`, internal reflections summed, tinted by the base colour); closed glass adds Beer
  over the chord, summed order-free over candidates (entering faces subtract t, leaving faces add it, each scaled by
  cos_i / cos_t, an unclosed span closed at tMax). Blended surfaces that do not transmit (decals) never block light.
  ReSTIR DI keeps binary visibility in reuse and history; the spatial pass stores the final sample's colour
  (`Reservoir.transmit`, RGB10) and only the shade pass multiplies it in. The sun mask is RGBA8. Raster passes that
  trace read the TLAS-ready render-graph token (`RtSubsystem::GetTlasToken`); the TLAS is always built. Crossings read
  the stock material record (graph-driven transmission and thickness maps are not seen by shadows), and a thin sheet
  reflects with the single-interface F in raster and the PT alike (its internal reflections are left out).
- **Thin-walled glass.** `Material::thinWalled` (default on, also for files that predate it: every pane authored
  before it is an open quad) makes a transmissive surface a two-sided sheet of `thickness`: shadow rays, the path
  tracer (straight crossing, never enters a medium) and the transparent pass (straight-through backdrop) share
  `ThinSlab`. Closed-volume glass opts out and refracts.
- **Glass routing and raster refraction.** `transmission > 0` takes the transparent path whatever the render mode
  (`DrawListBuilder`; the mode only decides coverage), matching the TLAS, which keys on transmission too: an
  opaque-mode glass would otherwise transmit nothing. Glass therefore leaves the G-buffer (no RT reflection channel or
  ReSTIR surface of its own; front-layer reflections belong to the radiance cache). Closed glass measures its chord
  with one ray query from the entering face to the next glass face: Beer over the chord, the exit point for the
  screen-space backdrop lookup, and the exit face's (1 - F); an open mesh keeps the authored thickness.
- **Ray coverage.** Blended (Transparent/Fade) instances pass world rays with probability = coverage, decoded like the
  raster fragment's alpha (`BlendCoverage`). Cutouts pass on their cutoff with vertex alpha; ray-side graph cutouts
  decode the graph. The path tracer gives an emitter reached through a glass refraction or a skipped blended surface
  weight 0 when the chain started at a reflection (an NEE vertex saw it), and NEE weight 1 when such a surface lies
  between. Light slots key on (entity, type).
- **Hit shading** (`common/hit_shading.slang`). GI and reflection hits: full BSDF toward the vertex that sees them,
  one light sample, the sun, and the sky only through one BSDF-sampled escape ray (`sky.slang`, Set 0 b7).
- **Surface authority.** `FinishShadingNormal` (material.slang) is the one normal finish (a non-finite tangent falls
  back to the vertex normal); the slim G-buffer runs the
  graph decode, vertex colour and `SpecularAA` (Tokuyoshi in alpha^2, 2x kernel, 0.18 cap) and writes `SurfaceF0`
  (RGBA8 sRGB) for DI.
- **DI resolve.** `restir_shade` writes the Fresnel-weighted specular (slim F0) divided by F0 * A + B; the forward pass
  multiplies by `specAlbedo` (adds the ms factor). Diffuse irradiance x `diffuseW * baseScale / pi`. DI denoisers carry
  no firefly clamp (the path's one control is `diSpecClamp`). Verified by the `contracts` harness suite.

### Units and exposure

Contract: `luth/renderer/PhotometricUnits.h`. Every emitter is photometric: directional light illuminance in
lux, point/spot luminous intensity in candela, material emission `factor x strength` in nits (graph emission is
a colour times the material strength), sky `HDRI texel x SceneEnvironment.sky.intensity` in nits. Colour
factors and pickers are linear (the pickers display sRGB). Colour-role textures decode from sRGB in the
sampler (`*_SRGB` formats); data roles stay UNORM.

- **Exposure.** `SceneEnvironment.exposure.ev100` (scene-owned, saved in the `.luth`) plus the project's
  `postProcess.exposureCompensation` in stops. `exposure = 1 / (1.2 * 2^EV100)` (Frostbite, ISO 100).
  Resolved per view into `ViewResources::exposure` by `GlobalSubsystem::UpdateUBO` before any pass records;
  published as `ubo.exposureParams` (x preExposure, y history rescale, z exposure, w EV100).
- **Pre-exposure at the emitters.** `preExposure = exposure(EV100)` (compensation excluded) scales every
  emitter on its way to the GPU: the per-view light SSBO copy (`LightingSubsystem::UploadLightSSBO`, incl.
  triangle `avgLe` and `totalLightPower`), the sky weight (`ubo.iblIntensity == ubo.skyboxIntensity`), and
  material emission at its three shading choke points (`pbr_shade`, `pbr_transparent_shading`,
  `material_bindings_rt`). Transport is linear in emission, so every radiance buffer and history holds
  exposed values, fp16 has headroom at any EV, and every clamp is exposure-relative. The composite applies
  only `exposure / preExposure` (the compensation).
- **History rescale.** Readers of a history multiply by `preExposure / prevPreExposure`: TAA (push
  constant), fog resolve (rgb only), SVGF reproject x4 (colour x s, moments x (s, s^2)), ReSTIR GI temporal
  (`sampleRadiance`). ReSTIR DI re-evaluates its target with current lights and needs none; the path tracer's
  accumulator restarts (hash includes preExposure).
- **Firefly controls.** One per path, in exposed units: DI specular (`restirDi.diSpecClamp`), GI
  (`restirGi.maxIndirect`, at generation for hit and sky samples alike), reflections
  (`reflections.fireflyClamp`), path tracer (`pathTrace.fireflyClamp`). Each reports seen and removed
  luminance to `common/clamp_stats.slang` (Set 0 binding 8, per-view reserved-tag slots read back a frame
  ring later); the editor and LuthShot show the clamped share.
- **Sky and sun.** `SceneEnvironment.sky` (HDRI asset of type Environment, intensity in nits, yaw, sun
  threshold) is resolved by `App::SyncSkyEnvironment` on the main thread before stages dispatch (harness
  `--env` > scene HDRI > editor default > engine HDRI) and re-baked when path or threshold change. The bake
  extracts the sun (`SkyExtraction`: brightest connected region above `threshold x median`, clamped to the
  threshold, energy conserved) before any map is built, so irradiance, prefilter and the full-res cube never
  contain it. The renderer's sun is the authored DirectionalLight, else the extracted one
  (`CaptureSnapshot`): the sun exists exactly once. Every sky lookup goes through `SkyDir` (yaw, no re-bake);
  camera rays add `SunDisk` (skybox, path-tracer primary ray only; capped below fp16 max).
- **Display.** One transform (`common/color.slang` `DisplayTransform`) for the composite and the
  frame-debugger preview: scene grade, AgX, encode. The look is a variation on AgX, not another curve.
- **Gates** (`reference.ps1 -Suites signal`): grey-patch decode, scale invariance (x128 / x100 / x1/100 with
  the matching EV shift, relMSE <= 1e-4), an EV step that must not transient, and the sun counted once
  against a closed form (with a PT negative control that counts it twice).

### Persistence: scene-global resources and history validity

Two lifetime classes beyond the per-frame tagged heap, both needed by the radiance cache (`world-space-lighting`).

**Scene-global resources** (`luth/renderer/SceneResources.h`, one per `RenderPipeline`). Named device-local buffers
that outlive views and frames and are shared by every view. Allocation is `AllocateLargeTaggedDeviceLocal` under a
`ReservedTagRange` (`0xFFFE0000+`); growing deferred-destroys the old buffer through `FreeTagAndDestroy`. Rules:

- **Setup window.** `RenderPipeline::BeginFrame` runs once per render frame before any view records; `Ensure`
  (allocate or grow) is legal only there, so every view of a frame sees the same buffer.
- **Scene change.** `Scene::ClearPreservingAssets` bumps the scene's content epoch (load, new scene, play stop);
  the render snapshot carries it. A new epoch marks every scene-global buffer for clearing; the first `Import` of
  the frame records a zero fill (`SceneClear:<name>`) ahead of any reader.
- **Queue.** Scene-global buffers are accessed from AsyncCompute passes only. That queue's per-view submits are
  ordered across views and frames (each view's compute waits its graphics-A, which completes after the previous
  view's graphics-B, which waits the previous view's compute); graphics-A reads would not be, because the
  inter-view wait sits at EARLY_FRAGMENT_TESTS.
- **Barriers.** `Import` claims `StorageBufferWrite`, so the first access in every graph gets its own barrier; the
  render graph has no buffer final state and needs none (buffers carry no layout, and semaphores carry memory
  dependencies across submits).
- **Frame scope.** `ClaimFrameUpdate` returns true once per render frame: a once-per-frame update (the cache's)
  runs in whichever view records first; per-view contributions reach it through the buffer itself.
- **Units.** Contents are absolute, never a view's pre-exposure (views differ in exposure).
- The harness tenant `harness.sceneProbe` stamps the frame number into a ring; the `history` suite reads it back.

**Per-view history** (`luth/renderer/ViewHistory.h`, `ViewResources::history`). One reset event per render of a
view, resolved by `RenderPipeline::BeginViewHistory` before the view's UBO write. Reasons: `Created` (new
`ViewResources`, which includes every resize), `Realloc` (history images recreated in place by a quality or
half-res toggle), `Scene` (content epoch), `Cut` (`CameraParams::historyReset`: the editor's programmatic camera
placement and frame-selected, harness jumps; and a change of `CameraParams::sourceId`, the camera entity that
resolved the view, within one scene content epoch, so the Game view and a standalone runtime cut when the active
camera switches; a new scene's camera reaches `CameraParams` a render before the snapshot's epoch and is left to
the `Scene` reset), `Settings`
(signature of history-shaping settings: render and shade
mode, feature and half-res toggles, denoiser toggles, fog quality; continuous tuning is excluded so a slider drag
never resets), `Request` (`Scene::RequestHistoryReset`, carried by the snapshot, for gameplay). There is no
automatic teleport detection: editor navigation moves the camera far and fast without being a cut, so cuts are
explicit, as in UE's `bCameraCut`.

- **Validity.** `Valid(channel)` is true when no reset happened this render and the channel wrote its history on the
  view's previous render; `Written(channel)` records this render's write. Both run while the graph is set up.
  Channels: TAA, fog, ReSTIR DI, ReSTIR GI, SVGF DI / DI specular / GI / reflections, path tracer. `End` reports a
  channel that wrote without asking (logged once): the contract is checked, not hoped for.
- **Ping-pong.** History pairs select by the view's render parity (`history.Parity()`), not the global frame index,
  so a view the frame debugger renders every sixth frame reads its own last render.
- **On reset.** `GlobalSubsystem::UpdateUBO` snaps the previous view-projection (jittered and not), camera position,
  near/far, jitter and pre-exposure to the current frame (zero camera motion, rescale 1). Consumers receive
  validity in their push constants: TAA returns the current frame, SVGF reprojects reject every tap, ReSTIR DI/GI
  skip temporal reuse, the fog resolve takes the fresh voxel, the path tracer restarts its accumulation.
- **Carriers.** A camera cut rides `CameraParams` (main thread, same render as the camera change); scene changes
  and `Request` ride the snapshot (same render as the content). An event and its reset share a carrier.
- **Light slots.** `LightSlotTable` resets on a new content epoch (entity ids recycle; every view resets with it).
- **Gates** (`reference.ps1 -Suites history`): a cut, relight, scene switch, in-place realloc or resize must produce,
  from the reset frame on, exactly the frames a reset at the destination produces (two-run equivalence on the
  post-TAA image); a control without the reset, and one per channel keeping its history, must fail; moves, light
  switches and EV steps must not reset; the scene-global probe survives cuts and resizes and restarts on a scene
  change. Results: `docs/development/quality/persistence-slice.md`.

### GPU-driven geometry

Normative since `geometry-scale` (fidelity Phase 7). Code: `subsystems/GeometryCulling.cpp`, `GPUScene.h`,
`cull_instances.slang`, `cull_compact.slang`, `hzb_build.slang`; memory side in [memory.md](memory.md).

- **Scene.** `GPUScene` gives every renderable entity a stable slot (reset on a new scene epoch). The per-frame
  `GPUObjectData` array stays a tagged-heap region rebuilt each frame (raster readers sit on graphics-A, which
  scene-global buffers cannot order across views); slot-indexed GPU state (visibility history) and LOD hysteresis
  persist through the slot. The 4096-object cap is gone: capacity follows the snapshot.
- **Geometry.** Model geometry lives in `GeometryPool` chunks. Draws carry absolute `firstIndex` and `vertexOffset`;
  a deformed draw keeps `vertexOffset = 0`, because its shaders read the per-mesh deformed buffer by vertex index.
- **Items and buckets.** `BuildCullBatches` turns the upload-gated draw list (opaque, then cutout) into cull items
  grouped in buckets: one bucket per forward pipeline key (cutout, deformed, cull mode, graph fragment, pool chunks),
  items contiguous and in draw-list order.
- **Two-pass occlusion** (graphics queue, per view): `CullEarly` flags opaque prepass items visible last frame and in
  the frustum; `DepthPrepassEarly` draws them into a cleared depth; `HzbBuild` reduces it to a max-depth pyramid
  (float buffer, ceil-halved levels, so texel t of level L covers pixels [t << (L+1), (t+1) << (L+1)): conservative
  for any size); `CullLate` tests every item against the frustum (8 clip-space corners) and the HZB (nearest corner
  depth vs the max over at most 2x2 texels of the finest level the rect fits, a few ulp toward visible; any corner
  on or behind the camera plane is visible), writes the visibility history, and flags late opaque draws and the
  main list; `DepthPrepassLate` draws the late list. Slim G-buffer and forward draw the main list. Last frame's
  visibility only chooses early or late, so stale or garbage history costs time, never correctness.
- **Compaction.** `cull_compact` runs one workgroup per bucket and compacts with a workgroup prefix sum in item
  order, so the k-th survivor is command k and draw order matches the CPU order: coplanar ties resolve the same way
  every run (an atomic append would not, and the history gates are bit-exact). Each bucket's count is written every
  dispatch (no clear). One `vkCmdDrawIndexedIndirectCount` per bucket per pass.
- **Buffers.** Per-view, persistent (`ViewResources::cull`), imported each frame: commands and counts in
  `IndirectRead` (last frame's draws), the rest in `StorageBufferWrite`, so the first writer waits on the previous
  frame's readers. Render-graph transient buffers are not used: the pool hands a buffer back at record end, which
  would race one view's graphics-B draws against the next view's cull.
- **Per-object path.** Transparents, selection, wireframe and the frame debugger keep the per-object
  indirect regions (frustum cull, `firstInstance` = object). A frame-debugger capture frame draws everything through
  it so individual draws stay replayable.
- **LOD.** `GPUScene::SelectLod`, once per frame for every instance: the coarsest LOD whose projected error
  (`error x maxScale x pixelsPerRadian / (distance to the bounding sphere)`) is at most `geometry.lodErrorPixels`
  (1 px) in every view of the frame (the finest any view needs), coarsening only under 0.75x the threshold
  (hysteresis). Emitters stay at LOD 0 (area-light triangles are LOD 0). The committed LOD falls back to a LOD whose
  BLAS is built. **Raster and the TLAS use the same LOD**: one static BLAS per LOD over the shared vertices, the TLAS
  instance and geometry-table index base follow `GPUScene`, and the LOD folds into the TLAS and path-tracer hashes.
- **Settings** (`geometry.*`): `gpuDriven`, `occlusion`, `lod`, `lodErrorPixels`, `forceLod`, and the negative controls
  `hzbDebugBias`, `tlasLodOverride`.
- **Gates** (`reference.ps1 -Suites geometry`): culling against frustum-only over a camera path (no instance dropped),
  raster==RT on a coarsest-LOD sphere, LOD error bound, VRAM in budget with an enforced texture budget, LOD 0 parity
  with a reference build; each with a control that must fail. Results: `docs/development/quality/geometry-scale.md`.
- **Forward+ vs deferred (decision 9).** Kept forward+: after culling and LOD the forward pass's raster and decode share is
  about 0.5 ms (3 % of the frame) and a deferred resolve would add G-buffer bandwidth back (quality doc).

### Cross-pass numerical contracts

Pass splits where one pass precomputes a value the next pass integrates must publish their numerical contract somewhere both shaders reference. RG state tracking only catches *layout* drift; it does nothing about *math* drift (units, missing factors, double-application). The pattern that bit us:

- **Volumetric inject/integrate contract**: inject writes `S = σ_s × J` (premultiplied, so averages over jitter, time and the trilinear history fetch stay exact at medium boundaries) with σ_t in .a, where `J = Σ_lights phase × L × visibility + sky`; the resolve filters the pair in time; integrate accumulates `T × S × (1 − exp(−σ_t · dt)) / σ_t` (Hillaire 2015), the energy-conserving step. The contract lives at the top of both shader files.

**Pattern for future split passes:** when shader A produces a value shader B integrates, write a one-paragraph contract at the top of *both* files, citing the source equation. If the producer's storage layout changes (e.g., packing tint into atlas .gba), update both contracts in lockstep. Reviewer's checklist for any inject/integrate-style split: "are the units in A and B documented as a matching pair?"

## Memory Budget

Indicative at 1920×1080, single view. The per-view RT / denoiser / transparency buffers below dominate
VRAM and multiply by active view count (Scene + Game panels).

| Buffer | Size |
|--------|------|
| Material SSBO | 16384 × 176B = 2.75 MB |
| Light SSBO + Cluster grid + Light index (Set 3) | per-view, dynamic from `GPUTaggedPageAllocator` (replaced the 64-light UBO in `forward-plus`) |
| Global UBO | view/proj + prevViewProj + IBL/GTAO/RT/restir params ≈ <1 KB |
| Slim G-buffer | normal RG16F + rough R8 + motion RG16F + matID R16U ≈ 23 MB |
| HDR sceneColor | RGBA16F ≈ 16.6 MB |
| Volumetric froxel volume | 160×90×128 RGBA16F, 14.7 MB per atlas × 3 (raw/integrated, history A/B) ≈ 44 MB, per view |
| TAA history | RGBA16F A/B ping-pong, per view ≈ 33 MB |
| Bloom pyramid | 6 RGBA16F mips from half-res (1 + ¼ + …) ≈ 5.5 MB, per view (< old bloomA/B 2-buffer) |
| OIT (PPLL) | heads R32U 8.3 MB + node pool ≈ 133 MB at `avgLayersBudget` 4, per view |
| ReSTIR DI/GI reservoirs | device-local Garlic scratch + spatial/history (GI reservoir 64 B/px), per view |
| SVGF history | color/moments/geom + à-trous ping-pong RGBA16F, ×2 channels (DI+GI), per view |
| BoneMatrixBuffer | dual-region (curr + prev-frame bones for skinned motion), per skinned entity |
| IBL | irradiance + prefiltered env (5 mips) + BRDF LUT 512² × 8B = 2 MB |
