# Rendering Pipeline — Architecture Details

## Descriptor Set Allocation

| Set | Content | Updated |
|-----|---------|---------|
| 0 | GlobalUniforms + IBL irradiance + IBL prefiltered env + albedo (BRDF) table + GTAO sampler + GTAO settings UBO + TLAS + full-res environment cube + clamped-energy stats SSBO + area-light LTC table (10 bindings, b0-b9) | Per frame — cycled across `MAX_FRAMES_IN_FLIGHT` slots |
| 1 | b0: Bindless textures (16384 combined image-samplers) + b1: Canonical sampler array (32 slots, 4 reserved at the front: LinearRepeatAnisoMip / LinearClampAnisoMip / NearestRepeatNoMip / NearestClampNoMip) | b0 on upload-fence retire (UPDATE_AFTER_BIND, partially-bound; deferred via the `UploadContext` pending-bind pump). b1 fixed-allocated for canonical samplers at startup; `BindSampler`/`UnbindSampler` LIFO over the remaining slots (UPDATE_AFTER_BIND, partially-bound). |
| 2 | b0: Material SSBO (16384 × 176 B) + b1: `gMatParams` graph constants (16384 × `MAT_GRAPH_STRIDE` = 16 float4) + b2: `gMatTexParams` declared-texture bindless indices (16384 × `MAT_TEX_STRIDE` = 16 u32) | Per game stage — cycled across `MAX_FRAMES_IN_FLIGHT` slots |
| 3 | LightSSBO (`lights.slang` layout: header + `LocalLightData[]` stable slots, with addresses of the shared `TriLightData[]` and alias table; intensities pre-exposed per view) + ClusterGrid SSBO (uvec2 offset+count per cluster) + LightIndex SSBO (flat indices) + b4-b8 per-view images (RT sun mask, denoised DI / GI / reflections / DI specular; b3 unused) | Per frame: cycled across `MAX_FRAMES_IN_FLIGHT` slots; **per-view** (cluster grid + index differ between Scene + Game panel views) |
| 4 | `BoneMatrixBuffer` SSBO (per-entity skinning blocks) | Per game stage — cycled across `MAX_FRAMES_IN_FLIGHT` slots |
| 5 | `GPUObjectData` SSBO — per-draw transforms/IDs for indirect dispatch | Per render stage — cycled across `MAX_FRAMES_IN_FLIGHT` slots |
| 6 | Transparent pass-local (`TransparencySubsystem`): b0 fog atlas sampler3D + b1 OIT heads storage image + b2 OIT nodes SSBO + b3 refraction backdrop | b0 rewritten per frame to the integrated atlas (UAB); b1/b2 rewritten on view alloc/resize/budget change (UAB + partially-bound; the sorted pipeline never statically uses them) |

> Sets 2/4/5 and the cull descriptor are rebound per stage to fresh `GPUTaggedPageAllocator` regions. Set 1 bindless slots are written by `UploadContext::DrainPendingBinds` once the texture's upload fence retires; until then the slot is `INVALID_BINDLESS_SLOT` and `BindlessOrNull` keeps shaders on the reserved white slot 0 (`~VKTexture` cancels a pending bind). Set 1 b1 holds 32 samplers, 4 canonical at the front, the rest vended LIFO by `BindSampler` / `UnbindSampler`.

> **Per-frame descriptor cycling.** Every set whose binding is rewritten per stage to a fresh tagged-heap region (Sets 0, 2, 3, 4, 5, the cull descriptor, the bloom prefilter and composite sets, the GTAO main set, and the Grid set) is `std::array<VkDescriptorSet, MAX_FRAMES_IN_FLIGHT>`. Render-stage bind sites index by `Renderer::GetFrameData()->GetRenderFrameIndex() % MAX_FRAMES_IN_FLIGHT`; game-stage `Update()` writes the GAME-frame slot (`GetFrameIndex() % N`). Game frame K writes slot K%N while render stage of frame K-1 reads slot (K-1)%N: distinct slots, race-free, no UAB needed. Set 1 (bindless) keeps UAB because of its partial-bind / late-fence-retire pattern. The descriptor-array slot rotation is orthogonal to the heap-region tag (which stays absolute frame index, freed by `FreeTag(N-2)`). The two cross-set co-batched UBO writes (`Global b0 + Grid b0`, `Global b5 + GTAOMain b2`) keep their atomic-write invariant (both writes use the same cached `slot`); the composite UBO (b2) rides its own region against the same slot.

> **Buffer device address.** `bufferDeviceAddress` is enabled and VMA allocates with `VMA_ALLOCATOR_CREATE_BUFFER_DEVICE_ADDRESS_BIT`. Mesh vertex/index buffers, `GeometryPool` chunks and `GPUTaggedPageAllocator` backings carry `VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT`. Shaders reach geometry and per-frame buffers through raw Slang pointers: the RT geometry table (vertex/index BDAs per TLAS instance, `GtGeomEntry` in `common/material.slang`), the deform/skinning push constants, and the GPU cull push constants.

> **RT extensions.** Four extensions are enabled (`VK_KHR_acceleration_structure`, `VK_KHR_ray_tracing_pipeline`, `VK_KHR_ray_query`, `VK_KHR_deferred_host_operations`) and their feature structs are validated at device pick; a device without them fails selection (RT is mandatory). Every RT consumer is a rayQuery-in-compute (or fragment) pass; no ray-tracing pipeline or shader binding table is in use. `VulkanContext::RtFunctions` caches the 8 RT entry points (the pipeline ones included) and `GetRtPipelineProperties()` / `GetAsProperties()` cache the physical-device properties. BLAS/TLAS lifecycle: see "Acceleration structures".

> **Deformation seam + procedural wind.** One graphics-queue compute pass at frame start (`SkinningSubsystem::AddDeformPass`) writes each deformable mesh's **per-asset** double-buffered deformed buffer (interleaved `Vertex`, 72 B/vert × 2 curr/prev), consumed by BOTH the raster vertex shaders AND the RT BLAS refit + geometry table — so **raster==RT geometry is structural**. Two compute writers feed it: `skinning.slang` (bones, reads the `SkinnedVertex` VB) and `deform.slang` (procedural wind, reads the static `Vertex` VB); one global `VkMemoryBarrier2` covers both. A three-flag model routes draws: **`isSkinned`** (has bones; also drives the VS-LBS `selectionMask` pass, which hard-expects the 104 B skinned VB), **`isDeformable`** (static wind opt-in via the `MarkDeformable` import setting → `MeshData::IsDeformable`, model artifact V5 + asset self-heal), **`isDeformed = isSkinned ‖ isDeformable`** (reads the deformed buffer — the 6 deformed raster loops + `GPUObjectData` BDA populate + BLAS refit + geometry table gate on this; selectionMask stays on `isSkinned`). Wind splits a global **FIELD** (`WindSettings`: world-space direction, strength, height-scaled main bend + per-vertex detail per Crysis GPU Gems 3, gust amplitude envelope, in-shader 2-octave turbulence) from a per-entity **RESPONSE** (`Component::Wind`: strength/gust/detail multipliers, phase offset, direction override; absent component → full global response). The world-space dir is transformed into each mesh's object space per instance via `inverse(mat3(world))` (a contravariant flow vector — NOT the inverse-transpose normal matrix; length-guarded vs a singular matrix). All inputs ride a **72 B `DeformPC` push constant** + BDAs — the deform pipeline has **EMPTY descriptor-set layouts** (no Set 0, no texture; turbulence is in-shader hash noise), and wind animation is stateless (`Time::GetTime()` + phase, no history) so it composes with the frozen snapshot. The buffer is per-asset, so instances of one mesh deform in lockstep (per-entity params are last-writer-wins — meaningful for single-instance hero meshes). Normal/tangent pass through bind-pose (low-frequency bend; recompute-from-gradient deferred). Bounded RT-correct hero deformables only — cheap per-instance forest wind is a separate raster-only VS-wind path (RT-static), researched and deferred.

> **ReSTIR DI direct lighting.** Four compute passes on `QueueFamily::AsyncCompute`, between the TLAS build and `GeometryPass`: `RestirInitial` (RIS over `DrawLight` candidates from the shared alias table + one visibility ray on the winner; **AS-build→read barrier dst = `COMPUTE_SHADER_BIT`**) → `RestirTemporal` (motion-vector reprojection + linear-depth/normal validation + confidence-weighted combine, Bitterli relative M-cap `prev.M ≤ mCap·curr.M`) → `RestirSpatial` (k-neighbour disk merge into a separate output — neighbours read un-modified, never in-place; no Jacobian since punctual lights store a light index) → `RestirShade` (demodulated diffuse irradiance `E = Li·NdotL·W`). Pass-local **Set 2** (b0/b1 depth+normal samplers, b2/b4 curr/prev reservoir SSBOs UAB-swapped by `frameAbs&1`, b3 DI storage image, b5 motion sampler, b6 spatial output). The reservoir **ping-pong pair** + spatial-output buffer are **device-local Garlic** (`GPUTaggedPageAllocator::AllocateLargeTaggedDeviceLocal`, persistent per-view, reserved `0xFFFF0000+` tags freed only on resize — S0). The reservoir self-carries its pixel geometry in the struct's 3 `_pad` floats, so temporal validation needs no previous-frame G-buffer. `pbr.slang` Set 3 b5 samples the DI image and remodulates `albedo·(1-metallic)/π`, gated on `GlobalUniforms::restirParams.x`. With `restirParams.x` off, the forward pass runs the exhaustive shadowed cluster loop (`EvalClusteredLights`: one `Transmittance` ray per shadow-casting light), which is also the reference DI is scored against. Tuning via `RestirSettings` (RenderPanel). **SVGF** slots between `RestirShade` and `GeometryPass`, denoising the demodulated signal before remodulation.

> **SVGF denoiser.** Schied 2017 SVGF over the demodulated DI, between `RestirShade` and `GeometryPass`, all `AsyncCompute`: `svgf_reproject` (motion reproject + 2×2 bilinear disocclusion via relative linear-depth + normal dot — compute has no `fwidth` — + EMA color/luminance-moments) → `svgf_moments` (temporal variance, or 7×7 spatial bilateral for `histLen<4` ×`4/histLen`) → `svgf_atrous ×N` (5×5 B-spline edge-aware; depth-gradient/normal/luma edge-stops, the luma stop on the pair's smaller variance so highlights keep their energy (the paper's center-only sigma deletes it, #212); variance co-filtered with **squared** weights; the final level writes the consumed image). Per-view history is **RGBA16F images, not Garlic buffers** (à-trous + reprojection need bilinear taps): `colorHist`/`moments`/`geom` cross-frame ping-pong + `svgfAtrous` within-frame ping-pong + `svgfDenoised`, all kept **GENERAL** + bootstrap-cleared and threaded through the RG via the new **`ReadStorageImageGeneral`** (a storage read that stays GENERAL across passes — `ResourceState::ComputeReadStorage`; plain `ReadStorageImage` transitions to SHADER_READ_ONLY, which mismatches a storage `imageLoad`). `pbr.slang` Set 3 b5 binds `svgfDenoised` (the denoiser owns the slot whenever ReSTIR is on; disabled = raw passthrough). **feedbackTap = −1** (reproject's integrated color is the temporal feedback; à-trous is a pure post-filter) — the research-preferred feedbackTap = 1 + A-SVGF (Schied 2018) deferred. It sits behind `IDenoiser` (see "Denoiser contract"). f16 moment-overflow clamped (luminance ≤ 255) + finite-guarded. Tuning via `SvgfSettings` (RenderPanel).

> **ReSTIR GI indirect diffuse (`rt-renderer.C.3`).** Ouyang 2021 — 1-bounce indirect-diffuse via per-pixel *path* reservoirs, four `AsyncCompute` passes after the TLAS build, sibling to C.1: `GiInitial` (cosine-hemisphere bounce → rayQuery **commit-hit** → secondary-hit `L_o` → 64 B `GIReservoir`) → `GiTemporal` → `GiSpatial` → `GiShade` (demodulated `E = L_o·NdotL·W`). Reuse carries a **reconnection Jacobian** (Ouyang Eq. 11; crossed cos/dist² ratios, both cosines at the sample point, valid only inside [1/3,3], never clamped) — the piece C.1 skipped (light-index reservoirs → identity shift). Both reuse passes use pairwise MIS with traced visibility (see "ReSTIR GI reuse" below). Device-local Garlic reservoir ping-pong + spatial buffer, reserved tags from `0xFFFF8000` (disjoint from DI's `0xFFFF0000`); the reservoir self-carries receiver pos+packed-normal (the packed normal MUST be a `uint` SSBO field via `packHalf2x16` — a `float` round-trip canonicalizes denormals). **Cross-frame reservoir reads import `prev` as `StorageBufferWrite`, not `Undefined`** — else the read barrier carries `srcAccess=0`, no availability op, and temporal never accumulates (the async-compute queue is chained frame-to-frame). **Real secondary-hit material (S3):** `instanceCustomIndex` is repurposed (was the unused entity id) to index a per-frame **geometry table** built in `TlasBuilder` in lockstep with the packed instances (`{vertexBDA, indexBDA, materialSlot, vertexStride}`, 24 B); `restir_gi_initial.slang` deref's the hit triangle via `GL_EXT_buffer_reference2` → barycentric UV + world-space geometric normal → bindless Material SSBO (set 3) + textures (set 4). The table's BDA rides the `GiPC` push constant, read at preflight from the same `m_LastResult` that binds Set 0 b6, so the table can never desync from the bound TLAS; `materialUUID` is folded into the TLAS rebuild hash so a runtime material swap on a static mesh forces a rebuild. **Denoise (S4):** the SVGF chain of `DenoiseSignalId::IndirectDiffuse`, driving flat-parallel `svgfGi*` ViewResources history + a separate `SvgfGiSettings`; `pbr.slang` Set 3 **b6** binds `svgfGiDenoised` (the GI denoiser owns the slot, mirroring DI's b5) and adds `E·albedo·(1-metallic)/π` under `restirParams.y`. Tuning via `RestirGiSettings` + `SvgfGiSettings` (RenderPanel). GTAO modulates only the IBL ambient term, never the RT GI (no double-darken).

> **Path-traced reference mode (`rt-renderer.C.5`).** *BSDF, light-record and MIS details below are superseded by "Single-path contracts".* A top-level `RenderMode::PathTrace` toggle (distinct from the `ShadeMode` debug-blit enum) swaps the raster + ReSTIR chain for a single rayQuery-in-compute **megakernel** (`path_trace.slang`, `PathTraceSubsystem`, AsyncCompute after the TLAS build). It traces its OWN jittered primary camera rays (no G-buffer dependency → free progressive AA), walks a multi-bounce NEE path — full Cook-Torrance BRDF matching `pbr.slang` (D/G/F + kD), point+sun NEE, emission, IBL prefiltered-env on miss — with cosine-diffuse + GGX VNDF specular sampling under **one-sample lobe MIS**, and Russian-roulette termination. The reference accumulates an fp32 running mean (`ptAccum`, **in-place RMW**, cross-frame RAW via the `ComputeWrite` import + `ReadStorageImageGeneral`/`WriteStorageImage` — the GI-reservoir cross-frame pattern) reset on a per-view FNV hash of camera VP + scene instances + lights + exposure + settings + a manual salt. The fp16 display copy (`ptColor`) replaces `sceneColor` ahead of bloom/tonemap via the `UpdateBloomCompositeInput` PT branch; the raster chain dead-pass-culls. **TAA + scene overlays gated off** in PT (the projection jitter is held static so the accumulation doesn't restart every frame). `common/material.slang` shares the hit-surface deref — smooth `s.ns` (barycentric vertex normals, matches raster `v_Normal`) for shading, geometric `s.ng` for ray-origin offsets — with `restir_gi_initial.slang` (which keeps `s.ng`). MIS is degenerate across the engine's disjoint light pathways (punctual NEE / emissive-on-hit / env-on-miss) — the genuine MIS is the diffuse↔specular lobe pdf; the BRDF deliberately matches `pbr.slang`'s approximate Smith-G (A/B isolates light transport) while the VNDF pdf uses the analytic Smith G1 (unbiased). The RT path was opaque-only until `dielectric-transmission` (v3.12.0) gave the megakernel a glass BSDF (transmission refracts / absorbs / TIRs); cutout still commits as opaque (the `gl_RayFlagsOpaqueEXT` phrasing was always stale GLSL; opacity is C++-side FORCE_OPAQUE). Tuning + convergence readout via `PathTraceSettings` (RenderPanel).

> **GPU perf pass + PathTrace gating.** ReSTIR DI/GI and RT reflections each trace + denoise at **half resolution** behind a default-off `halfResolution` toggle, then a shared `bilateral_upscale.slang` (depth/normal joint-bilateral) resolves back to full. The SVGF chain is scale-aware — it detects half-res from the channel's history-texture extent vs the full denoised image and remaps G-buffer reads via a `gbufferScale` + `dispatchW/H` push constant; the trace shaders carry the matching `GbufCoord`/`SvgfGuide` remap (see "Working-resolution G-buffer reads"). DiSpecular rides the DI toggle. **Feature/mode gating happens at pass *registration*, not via dead-cull** — this corrects the PT note above ("the raster chain dead-pass-culls" is false): `CullDeadPasses` keeps any pass alive that has attachments **or writes an external (imported) resource**, and every ReSTIR/SVGF/GI/reflections/volumetric pass imports + writes its persistent reservoirs/history/atlases, so the cull can never drop them. So `Execute` skips *registering* the realtime chain when PT is active (`ptEnabled` folds a TLAS-ready check so it implies `ptActive`; a cold boot renders one realtime frame to warm the TLAS); only Deform, cluster build / light assign, TlasBuild, SceneProbe, PathTrace and the post chain run in PT. The same rule gates DiSpec SVGF (on `RestirSettings::specular`) and the GTAO + bloom chains when off — safe with no layout bootstrap because the `VKTexture` ctor leaves un-written color targets in `SHADER_READ_ONLY`, so the consumer binding stays valid and ignores the stale content via its flag (`gtao.enabled`, `bloomIntensity`); the bloom add is `bloomIntensity`-guarded in `postprocess.slang` for NaN-safety.

> **ReSTIR reuse visibility + post-spatial history.** Reverses C.1/C.3's pre-spatial history (a documented deviation; RTXDI/Bitterli pipeline shape): temporal now reads **last frame's SPATIAL output** as history, and the spatial pass ends with **one final-visibility rayQuery** on the selected sample — occluded ⇒ `W = 0`, `M` kept. **Superseded by single-path-contracts:** BASIC weights with unshadowed domain targets were biased (they darkened the lit side of shadow edges); temporal and spatial reuse now use RTXDI ray-traced bias correction (each domain's target times its visibility of the winner), see "Single-path contracts" below. Because visibility folds in *before* the reservoir becomes history, occluded samples stop persisting for `mCap` frames (the audited shadow lag/leak). Buffer topology per channel collapses from 3 to 2: a single **scratch** reservoir (initial → temporal in-place, Set 2 b2, same-frame lifetime) and the **spatial/history** buffer (temporal reads it at b4, spatial overwrites it at b6 — b4/b6 alias the same per-view Garlic buffer; shade reads b6). The curr/prev ping-pong pair, `frameAbs&1` parity swap, and per-frame `WriteReservoirBindings` rewrite are gone — all Set 2 bindings are stable per-view (UAB kept on b2/b4 only for resize-time rewrites). RG shape: the history buffer is imported ONCE per frame in its true state (`StorageBufferWrite`), `ReadBuffer` in temporal, and the SAME handle threads into spatial's `WriteBuffer` so the solver emits the temporal-read → spatial-write WAR barrier (re-importing would alias distinct nodes). Both spatial passes adopt the initial pass's 5-set layout (Material + Bindless for the cutout alpha test; TLAS already in Set 0 b6; the initial pass's AS-build → COMPUTE barrier covers the later same-queue trace) and carry `geomTableBDA` in their PCs (DI spatial 112 B, GI spatial 104 B; both DI and GI pipelines share fixed 128 B ranges). The DI geometry self-carry (`_pad0-2` = raw depth + oct normal) moved from the temporal tail to the spatial tail; GI spatial already wrote `visPos`/`visNormalPacked`. Saves one reservoir buffer per channel per view (36 B/px DI, 64 B/px GI).

> **Jitter-consistent ReSTIR reconstruction (`rt-noise` E6).** Every ReSTIR pass (DI/GI initial, temporal, spatial, shade) reconstructs the primary surface on the UN-jittered pixel centre: `DejitterReconUV(uv, jitterPx)` returns `uv - jitterPx / viewportSize` (`common/globals.slang`), applied before the `ClipToWorld` unprojection at all 11 recon sites. Rationale: the jittered depth stores whatever surface lands at the pixel centre under this frame's TAA jitter, a sub-pixel point that wobbles frame to frame; feeding that wobble into reservoir reuse, the DI/GI visibility-ray origins, and the GI bounce origin is what flickered heavily under TAA (stable with TAA off). Reconstructing on the fixed centre makes a static scene map to the same world point every frame, so temporal reuse accumulates. Current sites use `ubo.taaParams.zw`; the DI-temporal prev surface pairs `ubo.prevJitter.xy` with `PrevClipToWorld`. Both shade passes de-jitter too, or the demodulated `E = Li*NdotL*W` mismatches the domain its `W` was normalized on. Zero jitter (TAA off / PathTrace) is an exact passthrough. Deliberate deviation from RTXDI (which keeps the jittered recon and absorbs the wobble via de-jittered motion vectors + NRD + permutation sampling): Luth's motion vectors are already de-jittered and SVGF is weaker than NRD, so the wobble is removed at the source; this also aligns with NRD ReLAX, which requires non-jittered matrices.

> **Emissive area lights.** *BSDF, light-record and MIS details below are superseded by "Single-path contracts".* Emissive-material triangles become sampled area lights. A render-side CPU `EmissiveLightGatherer` (snapshot walk + `AssetManager` resolve, instance-set-hash cached) transforms each emissive instance's triangles to world space (`TriangleLightData` = v0/area/e1/e2/avgLe, two-sided power `Φ = 2π·A·Lum(avgLe)`) and builds a **flat power-weighted alias table** over the unified `[locals | triangles]` light list. Triangles live in a region shared by every view, addressed from the per-view light buffer's header (next to `localCount`, `triCount`, `totalPower`, `aliasCount`): **no new descriptor binding, no PC field**. `lights.slang` `ReSampleLight(lightIndex, uvPacked, receiver)` re-instantiates a local OR triangle sample: the reservoir stores `lightIndex` (**bit 31 = type**) + the triangle's barycentric `uv` (unorm16×2, quantized ONCE at draw) and re-instantiates it to the **same world point** at every reuse/shade site → **identity-shift reuse, no Jacobian** (triangle samples are born in *area* measure — `Li = avgLe·|cosθ_L|/d²`, area-measure `invSourcePdf = area/pmf` — so the shift is unit, unlike C.3's solid-angle path sample which needs the reconnection Jacobian). This amends C.1's "no Jacobian since punctual" and repacks the DI reservoir's 3 `_pad` floats to `{histDepth f32, histOctN uint, uvPacked uint}` (the oct normal packs to one `uint` per the C.3 denormal hazard). **MIS-free ownership partition** (preserves the disjoint-pathways philosophy the C.5 note states): ReSTIR **DI** owns emitter→primary (triangles enter its RIS candidate stream); ReSTIR **GI** drops its on-hit `Lo = emission` seed for a hit whose geometry-table **emitter bit** (`vertexStride` bit 31, set by `TlasBuilder` when the feature + DI are on, folded into the instance hash so an emissive edit re-masks) is set — DI already owns that transport — and instead adds emitters to its secondary-hit NEE (the 2nd-bounce emissive term; 1-bounce GI has no competing BSDF continuation at x_s, so no MIS). RT **reflections** keep on-hit emission (the delta/mirror case) and draw emitters into their NEE; because emissive triangles ARE geometry, `restir_shade` routes a triangle winner's specular **complementarily** to the reflection composite (`× smoothstep(reflParams.y, reflParams.z, rough)`, the complement of `reflWeight`) so DI-spec and reflections never double-count the emitter's glossy image on a low-roughness surface. `path_trace.slang` is unchanged (emissive-on-hit + lobe MIS) — the ground truth for the DI×GI toggle-matrix A/B. Gating is per-instance + data-driven: feature/DI off → no emitter bits, no triangles → legacy behavior exactly. Documented v1 scope-outs: skinned/deformable emitters (CPU bind-pose triangles would misplace light — a GPU deformed-buffer enumeration is the follow-up) keep self-glow only. Textured emitters: see `EmissiveMeans` under the light gatherers.

> **TAA resolve hardening.** The Karis14 YCoCg-clip resolve (`taa_resolve.slang`) gains: NaN/inf history sanitize before the clip (an inf history goes to NaN through `clip_aabb`, a NaN skips the `>1` test; either sticks in the EMA and spreads via the neighbourhood taps); a Karis `1/(1+luma)` tonemap-weighted blend of current vs clipped history (an unweighted linear EMA lets one bright HDR spike pulse and sit above the mean, reads as TAA over-brightening and bloom amplifies it); an optimized 5-tap Catmull-Rom history resample (Jimenez 2016; bilinear-only resampling low-passes the accumulated detail every frame) with the Blackman-Harris weights renormalized to sum 1 (the raw slide sums 0.9956, a 0.4% steady-state darkening); and a sky-reprojection push constant `skyReproj = un-jittered prevVP * inv(currVP)` for depth == 1 pixels, which rasterize no motion vector so a rotating camera otherwise smears the skybox (`TAA::CameraReprojection` of the per-view `prevViewProjRelNoJitter` on `ViewResources`, cached on `GlobalSubsystem` with the same per-view write/read-alternation guarantee as `m_CachedViewProj`). Output is clamped `max(rgb, 0)` (chroma-narrow + Catmull-Rom undershoot go slightly negative, and the image feeds bloom's Karis average + next frame's history). The push constant is 108 B (with the jitter and the harness controls).

> **Display chain + bloom energy.** The prefilter is a true Karis weighted MEAN (per-box weight from the box's own
> mean, divided by the weight sum) so a uniform field passes unchanged; the bright-pass threshold is off by default
> (`bloomThreshold <= 0`); each upsample averages `0.5 * (base + tent)` so mip0 is a normalised mix; the composite
> lerps toward bloom by `bloomIntensity` (default 0.04) instead of adding it. AgX is the one display curve (looks None /
> Punchy are variations on it), its inset matrix is no longer transposed and it is wrapped in Rec.709 <-> Rec.2020;
> the encode (`DisplayTransfer`: Gamma 2.2 by default, or piecewise sRGB) is followed by grain and a +/-1 LSB
> triangular R2 dither, identical across channels so a neutral input stays neutral per pixel. The harness injects
> synthetic HDR here (`harness.inject`) and scores the 8-bit output (`--ldr-metrics`).
>
> **Bloom pyramid.** Post bloom is a Jimenez/CoD-AW progressive down/upsample pyramid (`PostProcessSubsystem`,
> compute Slang on the graphics queue, between TAA and composite). A prefilter (`bloom_downsample.slang`,
> push-constant flag) writes mip0 at half-res as a Karis weighted mean, with an optional bright-pass when
> `bloomThreshold > 0`; 5 plain 13-tap downsamples build `bloomMip[1..5]`; 5 tent upsamples (`bloom_upsample.slang`,
> radius-scaled) average `0.5 * (base + tent)` back down into mip0. The composite lerps toward mip0 by
> `bloomIntensity` (adds it when a threshold is set). The chain registers only when `bloomIntensity > 0` and
> ShadeMode is Lit; skipped mips stay `SHADER_READ_ONLY` from the `VKTexture` ctor, so the composite binding stays
> valid. Mips are per-view RGBA16F STORAGE+SAMPLED (`ViewResources::bloomMip[6]`), each imported once and its RG
> handle threaded through the chain (re-importing would alias a node onto divergent state, see "Render-graph
> hazards"). The upsample is an in-place RMW, so it declares `ReadStorageImageGeneral` + `WriteStorageImage` on the
> destination (the PathTrace `ptAccum` barrier pattern); `WriteStorageImage` alone leaves the `imageLoad` of the
> downsample content un-synchronized.

> **Subsystem ownership.** Each Vulkan descriptor set's lifecycle (layout + pool + per-view set + binding writes + per-frame upload) and each pass family lives in one subsystem under `luth/source/luth/renderer/subsystems/`:
>
> | Set / domain | Subsystem |
> |---|---|
> | Set 0 (Global): UBO b0 + Grid b0 co-batched, TLAS b6, clamp stats b8, exposure resolve | `GlobalSubsystem` |
> | Set 3, IBL maps, LTC table, skybox, forward+ cluster build / assign / viz | `LightingSubsystem` |
> | Set 5, per-object cull, GPU-driven cull / HZB / compaction, `GPUScene`, depth / slim / forward pipelines | `GeometrySubsystem` |
> | GTAO compute (UpdateUBO writes Set 0 b5 + GTAOMain b2 together) | `GTAOSubsystem` |
> | Bloom, composite, TAA, slim viz | `PostProcessSubsystem` |
> | Auto-exposure meter and adaptation | `AutoExposureSubsystem` |
> | Set 6, sorted and OIT transparents | `TransparencySubsystem` |
> | Froxel fog | `VolumetricSubsystem` |
> | TLAS, sun shadows | `RtSubsystem` |
> | ReSTIR DI, ReSTIR GI, reflections, path tracer | `RtRestirSubsystem`, `RtRestirGiSubsystem`, `ReflectionsSubsystem`, `PathTraceSubsystem` |
> | Deform (skinning + wind) | `SkinningSubsystem` |
> | Selection mask, outline, grid | `EditorOverlaysSubsystem` |
> | Debug shapes | `DebugDrawSubsystem` |
> | Denoise | two `IDenoiser`s (`SvgfDenoiser`): direct = DI diffuse + specular, indirect = GI + reflections; `DenoiseGuidesSubsystem` packs their guides |
>
> Set 1 (bindless, on `VulkanContext`), Set 2 (`MaterialSystem`) and Set 4 (`BoneMatrixBuffer`) live outside the subsystem split. `RenderPipeline` orchestrates registration (`Init` / `Shutdown` / `Update` / `Add*Pass` in dependency order) and owns `ViewResources` per `FrameTargets`, `SceneResources`, frame-scratch state (`m_CurrentView`, `m_CurrentViewResources`), the ImGui pass, the named-texture registry and shader-reload dispatch.

> **Material node graph + bounded surface.** The material system is a
> **bounded surface** (Filament model): `common/material.slang` fixes the `MaterialInputs` contract (baseColor / normal /
> metallic / roughness / specular / occlusion / emissive) and one generic decode `EvalMaterialChannels<F : ITexFetch>`; the fetch
> policy is the **two-tier eval** — `RasterFetch` (auto-mip `Sample`) vs `RayFetch` (`SampleLevel 0`) vs the editor-only
> `PreviewFetch` (UBO). Authoring is a channel-routing node graph (`MaterialGraph` — `MatNode`/`MatLink` PODs on
> `Material`, persisted in the `.mat` `"graph"` key) whose **derivative-free vocabulary** makes the same generated body
> valid in both tiers. invariant: raster == RT by construction — any new node type must stay gradient-free (no ddx /
> screen-space ops), or it must split the tiers explicitly.
> **glTF channel contract.** The decode follows glTF: metallic/roughness factors multiply the metal-rough texel (G, B);
> `surfaceExt.z` scales the normal map's tangent XY (`normalTexture.scale`) before the basis; `surfaceExt.w` blends the
> occlusion texel toward 1 (`occlusionTexture.strength`). `.mat` v3: a v1/v2 file with a metal-rough map loads at factor 1,
> the value its texel-replaces-factor decode rendered. Gated by `reference.ps1 -Suites materials`.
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
> `mat_graph_registry.slang` switch; a NEW structure regenerates the registry and reloads its 12 consumers (8
> ray-query compute kernels, `volumetric_inject_scatter`, both transparent shaders and `slim_gbuffer`), **coalesced to
> one batch per `MainThreadPump` drain**. `kMaxGraphVariants = 64` bounds the switch arms (megakernel register
> pressure); beyond the cap a material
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
> **Effect layers.** The graph gains a second wire type, a `MaterialInputs`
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
> **Surface terminology.** Canonical names, defined by what the BRDF actually computes:
> - **Dielectric F0 / `specular`** — non-metal normal-incidence reflectance `((ior-1)/(ior+1))^2` scaled by the
>   `specular` weight (0 and up; F0 stops at 1) (glTF `KHR_materials_specular` / Filament `reflectance`), computed once in `MakeSurfaceBRDF`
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

> **Graph-declared inputs.** The node graph gains a first-class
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

> **Clear-coat + anisotropy.** *Fast-path invariants and BSDF details superseded by "Single-path contracts".*
> `MaterialInputs` + `brdf.slang` gain a clear-coat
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
> glass -- only the BSDF was missing, no TLAS change. *Superseded by "Single-path contracts" (glass energy, tint and
> weight): base colour now tints the transmission, and the half-vector BTDF helpers are gone.* **Documented deviation (Option A, screen-space raster refraction):**
> the realtime transparent pass samples a per-view pre-transparent scene snapshot (`RefractionBackdrop`, an RG
> copy after the fog composite, Set 6 b3) along the refracted view ray, roughness-blurred (Vogel disk) +
> Beer-Lambert tinted -- single-layer, parallax-approximate, no internal scatter, so PT is the oracle for
> heavily-frosted glass; rt-reflections gets a bounded Fresnel + env glass tap (no sub-ray; *superseded by "Glass in a reflection"*). **Deferred:**
> refracted NEE, anisotropic glass lobe, nested media. (Coloured shadows and the multiple-scattering energy shipped
> since: see "Single-path contracts".)

> **Production sheen.** *Fast-path invariants and BSDF details superseded by "Single-path contracts".*
> Estevez-Kulla 2017 cloth sheen (fabric / velvet /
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

> **Subsurface scattering.** *Fast-path invariants and BSDF details superseded by "Single-path contracts".*
> Skin / wax / marble SSS. `MaterialInputs` +
> `brdf.slang` gain `subsurfaceColor` (diffusion surface albedo A) + `subsurfaceRadius` (mean-free-path);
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

> **Correctness baseline.** Contracts that later notes in this file predate:
> - **TLAS binding order.** `RtSubsystem::PrepareTlas` builds the frame's instance list, geometry table and TLAS
>   handle on the CPU before any view writes Set 0 b6 or captures the geometry-table BDA; the `TlasBuild` pass only
>   records the build. A frame in which any BLAS deforms never hash-reuses the TLAS (its BLASes are refit in place),
>   and the refit batch lists each BLAS once. A settled wind pose deforms nothing (see "Settled wind pose").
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

### Participating media and froxel fog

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
Deform (compute, graphics queue: skinning + wind into the per-mesh deformed buffers)
FrustumCull.Cam (per-object frustum cull into the view's indirect regions: transparents, selection, wireframe,
  frame-debugger capture)
geometry.gpuDriven: CullEarly -> DepthPrepassEarly (clears) -> HzbBuild -> CullLate -> DepthPrepassLate
  (see "GPU-driven geometry"); otherwise, or on a frame-debugger capture frame: DepthPrepass
SlimGBufferPass (normal RG16F oct, roughness R8, motion RG16F, matID R16U, SurfaceF0 RGBA8 sRGB; opaque EQUAL
  against prepass depth, cutout alpha-tests and writes depth LESS_OR_EQUAL)
ClusterBuild -> LightAssign (AsyncCompute; the view's light buffer is uploaded first)
TlasBuild (AsyncCompute, always registered: deferred static BLAS builds, deformable refits, TLAS build;
  writes the TlasReady token)
SceneProbe (AsyncCompute; harness tenant of SceneResources)
VolumetricInjectScatter -> VolumetricResolve -> VolumetricIntegrate (AsyncCompute; the view renders fog and the
  scene medium or a FogVolume exists)
PathTrace (AsyncCompute megakernel, PathTrace mode only; ptColor feeds the post chain)
RtSunShadows (AsyncCompute; the sun casts shadows; RGBA8 mask -> Set 3 b4)
DenoiseGuides (only while a denoiser reads the packed guides)
ReSTIR DI: RestirInitial -> RestirTemporal -> RestirSpatial -> RestirShade -> SVGF DI -> SVGF DI specular
  (RestirSettings::specular) -> DiUpscale / DiSpecUpscale (halfResolution)
ReSTIR GI: GiInitial -> GiTemporal -> GiSpatial -> GiShade; RT reflections: RtReflections
  -> SVGF GI -> SVGF reflections -> GiUpscale / ReflUpscale (halfResolution)
GTAO: GTAODepthPrefilter -> GTAOMain -> GTAODenoise -> GTAOTemporal (AsyncCompute; gtao.enabled). The temporal pass
  reprojects a per-view (ao, view depth, n) history by surface motion, drops taps of another depth, and blends by
  sample count (1/n, floor 1/16); gtao.temporal off passes the spatial AO through. History channel Gtao. Depth does
  not see an occluder that moved beside an unchanged surface: there the mean AO change over 5x5 texels stands out from
  its spread, and the pixel's sample count drops to 2.
GeometryPass (forward+ opaque and cutout: GTAO, the sun mask and denoised DI / GI / reflections / DI specular at
  Set 3 b4-b8; with DI off, the shadowed cluster loop; rect and disk lights by LTC)
SelectionMaskPass (view.drawSelectionOutline)
SkyboxPass (depth = 1 trick; sky through SkyDir plus the analytic SunDisk)
VolumetricComposite (fog over sceneColor, when the fog chain ran)
RefractionBackdropCopy (transparent bucket non-empty)
Transparent tier: Sorted TransparentPass | OIT: OITClear -> OITStore -> OITResolve
HarnessNonFiniteInject (harness.injectNonFinite only)
TaaResolve (taaEnabled; internal in, output out; scrubs NaN/Inf per current tap, as do the bloom prefilter and the composite)
ExposureClear -> ExposureHistogram (ShadeMode Lit) -> ExposureAdapt (scene exposure mode Auto)
BloomPrefilter -> BloomDown x5 -> BloomUp x5 (bloomIntensity > 0 and ShadeMode Lit)
PostProcess (chromatic aberration, bloom lerp, exposure compensation, vignette, DisplayTransform, grain, dither)
GridPass (view.drawGrid; over the LDR output, never into the TAA history)
One debug viz by ShadeMode: SlimVizPass | ClusterVizPass | VolumetricVizPass | GiReservoirVizPass
OutlinePass (view.drawSelectionOutline) -> DebugDrawPass (view.drawDebugShapes) -> ImGuiPass (view.emitImGuiPass)
```

PathTrace mode registers only Deform, ClusterBuild / LightAssign, TlasBuild, SceneProbe, PathTrace, the exposure and bloom
chains, PostProcess and ImGuiPass (grid, viz, outline and debug draw are off).

Pass registration lives in `RenderPipeline::Execute` (`RenderPipeline.cpp`). Registration order is execution order
per queue; the render graph inserts barriers and culls dead passes (a pass with attachments, a side effect, or a
write to an imported resource always survives).

## Render-graph hazards

Four RG patterns surfaced during recent renderer work, worth knowing before adding new passes:

- **Re-importing a VkImage that another pass in the same frame already imported aliases it onto two `ResourceNode`s**. Each `rg.ImportResource(...)` creates a new node with its own `currentState`/`lastWriter`. The barrier solver tracks state per-node, so two nodes wrapping the same VkImage diverge: one node thinks the resource is in state X (from the producer's `Write`), the other in state Y (from the consumer's `ImportResource(... initialState)`). The consumer-side barrier's `oldLayout` mismatches the actual GPU layout → VUID 01197. **Pattern:** when a downstream pass writes/reads a target that an upstream pass produced this frame, take the producer's returned handle as a parameter and use `builder.Read(handle)` / `builder.Write(handle)` — same node, consistent state tracking.
- **Per-view render state stored on a per-pipeline subsystem causes multi-view contamination.** A single `Mat4` on a subsystem (e.g., `GlobalSubsystem::m_CachedViewProj`) is fine when only one view renders per frame, but breaks the moment another view's `RecordView` runs in the same frame — the second view's read sees the first view's write, not its own previous value. **Pattern:** per-view state lives on `ViewResources` (or any per-view container). `m_CachedViewProj` still works for its existing role (frustum cull within one view's render) because write + read alternate per-view; cross-frame caching does not.
- **`BufferHandle` is for barrier tracking, not descriptor binding**. `RG::BufferHandle` carries `index + version` of an internal `BufferNode`; the node stores only the backing `VkBuffer` pointer (not the sub-region offset within that backing). For tagged-heap-backed buffers, multiple `ImportBuffer` calls on the same `VkBuffer` at different offsets create multiple nodes that all map to the same physical buffer. Resolving a downstream pass's binding via `rg.GetBuffers()[handle.index - 1]` only gives you the `VkBuffer`; the offset must come from the producer's `GPUSubRegion`. **Pattern:** producer returns its `BufferHandle` *plus* `GPUSubRegion(s)` in the output struct; consumer's `VkDescriptorBufferInfo` uses `subRegion.buffer + subRegion.offset + subRegion.size`. Existing `GeometrySubsystem::BuildGPUObjectBuffer` already follows this — internal RG sites do `m_Buffers[handle.index - 1]` only for barrier-solve bookkeeping, never for binding offsets.
- **Image barriers must set `srcQueueFamilyIndex = dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED` explicitly, not rely on zero-init**. A zero-initialized `VkImageMemoryBarrier2` leaves both fields at 0 (= the graphics family index on most hardware). For images created with `VK_SHARING_MODE_CONCURRENT` (the policy at `arch/multi-queue.md`), the spec requires both indices to be `VK_QUEUE_FAMILY_IGNORED` per `VUID-VkImageMemoryBarrier2-image-04071`. Passing 0/0 violates the spec; the observed symptom was `VUID-vkCmdDraw-None-09600` firing several passes downstream at a descriptor-sampling draw, with the solver trace confirming every prior barrier was decided and emitted as expected (so the issue is at emission, not state tracking). **Pattern:** every image-barrier emission site sets both indices to `VK_QUEUE_FAMILY_IGNORED` explicitly. Buffer barriers in `RenderGraph::Execute` already do this; image barriers must match.

## Contracts and mechanisms

> **Transparency tier (`transparency-tier` v3.1.3).** Transparent/Fade is its own pass slot after the
> volumetric composite — GeometryPass draws opaque + cutout only. Two runtime modes
> (`TransparencySettings::mode`): **Sorted** (per-view back-to-front over the shared bucket via a
> LinearAllocator index array — indirect slots are keyed by `gpuObjectIndex`, so sorted ITERATION alone
> reorders submission) and **PPLL OIT** (default): per-pixel linked list — R32_Uint heads image
> (per-view, `ViewResources`) + a Garlic `AllocateLargeTaggedDeviceLocal` node pool (20 B nodes
> `{color x alpha RGB9E5, through R11G11B10, depth24|alpha8, entityID, next}`, `through` = the share of what lies behind
> that still shows, per channel; reserved tags `0xFFFFC000+`, freed on
> resize/budget/release), cleared per frame, resolved by a fullscreen K-nearest insertion sort with
> order-independent tail merge, composited `src=ONE dst=SRC_ALPHA` with the smallest channel of `through`; the resolve
> adds the coloured remainder from the pre-transparent scene copy. Store cost is fragments x full forward shading
> (Sponza's dirt decal: ~1.9M fragments over half the screen at 1440p), so the shared body skips work with no
> colour contribution: a radiance-cache ray whose lobe weight is 0 (the diffuse ray of a metal), and a fragment whose
> alpha rounds to 0 in the node's 8 bits. The skipped fragment writes no EntityID, so a fully transparent texel is not
> pickable and a click selects what is behind it. The sorted path skips only an exact 0, so the two modes differ for
> alpha in (0, 0.5/255). Transparent shading deliberately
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

### Working-resolution G-buffer reads

Normative. A pass that runs at the DI / GI / reflection resolution maps its pixel to a full-resolution G-buffer texel with
`GbufferTexel` (`common/gbuffer_texel.slang`), never with `int2(uv * float2(full))`.

- At half size a pixel centre maps exactly onto a texel boundary (`(p + 0.5) * 2 = 2p + 1`), so a float mapping picks the
  texel by the last bit of a division. Vulkan allows 2.5 ulp there, and the choice is not even stable within a run: one
  pipeline read row `2p` in 114 of 540 rows, and in none of them some frames later, with the same push constants
  (NVIDIA, frames overlapping on the GPU; presumably the driver swaps in a recompiled variant).
- Every reservoir pass must see the same surface at a pixel. When initial, temporal and spatial disagree, the stored
  `targetPdf` belongs to one texel and the re-evaluated target to another, so W is multiplied by their ratio each frame
  and the history compounds it (2.4e22 within 30 frames on Bistro).
- The DI merges do not rely on that alone. Like GI, they weigh the canonical sample with a target recomputed at this
  pass's surface (`RestirSampleTarget`), never with the stored `targetPdf`, so a mismatch biases one merge instead of
  compounding. `RestirBoundedW` keeps W finite and caps the
  stored irradiance `Li NoL W` at the fp16 maximum: never target x W, whose specular factor would darken highlights.
- `tests/renderer/GbufferTexel.cpp` scans the shaders for the float form; `reference.ps1 -Suites soak` is the runtime gate.

### Single-path contracts

Normative. Every path (forward opaque and transparent, ReSTIR DI/GI,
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
- **Visibility** (`common/visibility.slang`). The only shadow-ray builder: `SeesLight` and `Transmittance*` from
  rasterized points (see "Ray origins"), `VisibleFromHit` from exact hits (RT Gems ch. 6 `offset_ray`). Shadow rays from a
  point to a light sample (`*ToLight`, `*ToLightFromHit`) are aimed from the offset origin: a hit's offset grows with the
  distance to the world origin (0.5 mm at 25 m) and would pass the 0.1% back-off of a near emitter. A hit's
  rays leave from `HitSurface.pos`, interpolated from the triangle's vertices: `origin + t dir` misses the surface by
  more than the offset at long t.
  Every shadow ray returns a colour (`Transmittance*`): 0 behind anything SOLID, else the product of the glass
  crossings on the way, from a second NON-SHADOWING query (`RAY_FLAG_FORCE_NON_OPAQUE`, crossings deduplicated in
  the shader) that runs only while the TLAS holds a `transmission > 0` instance (`rtShadowParams.w`). Per crossing: coverage,
  `transmission (1 - metallic)`, the dielectric Fresnel of the straight ray; a thin-walled sheet (`FLAG_THIN_WALLED`)
  is one absorbing slab (`ThinSlab`, internal reflections summed, tinted by the base colour); closed glass takes
  the square root of the base colour per interface and adds Beer
  over the chord, summed order-free over candidates (entering faces subtract t, leaving faces add it, each scaled by
  cos_i / cos_t, an unclosed span closed at tMax). Blended surfaces that do not transmit (decals) never block light.
  ReSTIR DI keeps binary visibility in reuse and history; the spatial pass stores the final sample's colour
  (`Reservoir.transmit`, RGB10) and only the shade pass multiplies it in. The sun mask is RGBA8. Raster passes that
  trace read the TLAS-ready render-graph token (`RtSubsystem::GetTlasToken`); the TLAS is always built. Crossings read
  the stock material record (graph-driven transmission and thickness maps are not seen by shadows).
- **Thin-walled glass.** `Material::thinWalled` (default on, also for files that predate it: every pane authored
  before it is an open quad) makes a transmissive surface a two-sided sheet of `thickness`: shadow rays, the path
  tracer (straight crossing, never enters a medium) and the transparent pass share `ThinSlab`. Closed-volume glass opts
  out and refracts.
  In raster a sheet is a coloured multiply over whatever lies behind it, other glass included (`through` of
  `EvalTransparentSurfaceColor`), so stacked panes and bottles behind a window show. Closed glass samples the opaque
  backdrop, so it hides the transparent layers behind it. The sorted mode has one alpha: it passes the smallest channel and
  takes the rest of the tint from the opaque backdrop, exact for one sheet only. Gates: `qa_glass_stack`, and the
  `sorted` rows of `qa_glass_view_pane` and the white furnaces.
  A straight sheet that is not blended keeps a path's direction, so the path tracer pairs light and BSDF sampling
  across it (same pdf, distance from the vertex before the sheet). An emitter behind closed glass or a blended surface
  stays light sampling's alone; seen in a near-mirror that converges very slowly, use `pathTrace.nee=0` there.
- **Glass energy.** `SetGlass` (brdf.slang) fills the glass terms after `MakeSurfaceBRDF`; `HitSurfaceBRDF` is the one
  ray-side builder. A thin sheet reflects the slab's R (constant over the lobe, x 1 / E of the GGX table) and passes
  its T, both at the entering interface from either side, so clear glass returns R + T = 1. A closed interface scales
  reflection and refraction by 1 / E of the rough-dielectric table (Set 0 b10, 33^3 RG16F, `glass_energy_lut.slang`,
  over NoV, roughness and signed IOR amplitude: x reflected, y total). The path tracer weights a refraction by
  `GlassTransmitWeight`, which needs no half-vector, so IOR 1 passes straight. Gate: `qa_glass_furnace_*`.
- **Glass tint.** Base colour tints transmitted light once per passage. glTF asks for the tint but does not fix how a
  volume's two faces share it; once per passage is our convention (Cycles' too): in full on a thin sheet and the raster
  backdrop, by its square root per closed interface (`GlassInterfaceTint`) in the path tracer and shadow rays. It
  multiplies the volume absorption; reflections, internal ones included, stay untinted. Cycles also tints the light its
  multiple-scattering factor restores, so it renders rough coloured glass more saturated than Luth does.
- **Emitters inside glass.** At a vertex inside closed glass the path tracer reaches emissive triangles by BSDF sampling
  alone (full weight): a straight shadow ray is not the refracted path, and its lobe is too narrow to light-sample.
- **Glass routing and raster refraction.** `transmission > 0` takes the transparent path whatever the render mode
  (`DrawListBuilder`; the mode only decides coverage), matching the TLAS, which keys on transmission too: an
  opaque-mode glass would otherwise transmit nothing. Glass therefore leaves the G-buffer (no RT reflection channel or
  ReSTIR surface of its own; front-layer reflections belong to the radiance cache). Closed glass measures its chord
  with one ray query from the entering face to the next glass face: Beer over the chord, the exit point for the
  screen-space backdrop lookup, and the exit face's (1 - F); an open mesh keeps the authored thickness. What the exit
  face reflects back (all of it under total reflection) is followed for up to four legs (`GlassInternalRadiance`);
  each exit reads the radiance cache, the sky on a miss, or the backdrop colour at a surface without a trusted entry.
  The walk starts from the share the exit face reflects, so a near-normal pixel stops after one leg.
- **Glass in fog.** The backdrop is already fogged from the camera, so a glass fragment takes its own segment's
  in-scatter out of it before adding the fragment fog once. Cache and sky reads are not: `GlassInternalRadiance` fogs
  each exit leg in closed form (`FogSegment`, scene medium only, FogVolumes excluded). The straight view
  keeps the fog the backdrop put in the glass's own length (8% at 0.15 / m over 0.6 m). Gates: the `*_fog` rows.
- **Known glass limits.** An open mesh marked as closed glass, or an object inside coloured closed glass, takes the
  whole tint in raster and its square root in the path tracer. Rough closed glass at IOR 2.4 and above makes
  fireflies in the path tracer. Internal reflections can switch between backdrop, cache and sky as a surface's cache
  entry comes and goes in motion.
- **Ray coverage.** Blended (Transparent/Fade) instances pass world rays with probability = coverage, decoded like the
  raster fragment's alpha (`BlendCoverage`). Cutouts pass on their cutoff with vertex alpha; ray-side graph cutouts
  decode the graph. The path tracer gives an emitter reached through a glass refraction or a skipped blended surface
  weight 0 when the chain started at a reflection (an NEE vertex saw it), and NEE weight 1 when such a surface lies
  between. Light slots key on (entity, type).
- **Hit shading** (`common/hit_shading.slang`). GI and reflection hits: full BSDF toward the vertex that sees them,
  one light sample, the sun, and indirect light from the environment sample plus one BSDF ray that reads the sky
  on a miss and the radiance cache on a hit (see "World-space lighting").
- **Indirect light through glass** (`HitIndirectLighting`, ReSTIR GI only; the reflection pass traces its own leg). When
  the BSDF ray of a glass hit is a transmission, the path goes on: straight across a thin sheet, through closed glass by
  a refracted walk (`WalkClosedGlass`, up to 6 legs, one Fresnel choice per face, Beer over each leg, a leftover path
  leaves whole, other glass inside is passed untinted), then one cache ray behind the glass. A straight crossing of
  closed glass is wrong beside a block: it passes light that the side walls reflect totally. Faces are smooth on the way
  out. The GI sample stays at the glass hit, so reuse shifts light by about 5% next to a block. Emitters NEE samples are
  left out there, ReSTIR DI brings them through the glass. Gates: `qa_glass_gi_*`.
- **Surface authority.** `FinishShadingNormal` (material.slang) is the one normal finish (a non-finite tangent falls
  back to the vertex normal); the slim G-buffer runs the
  graph decode, vertex colour and `SpecularAA` (Tokuyoshi in alpha^2, 2x kernel, 0.18 cap) and writes `SurfaceF0`
  (RGBA8 sRGB) for DI.
- **DI resolve.** `restir_shade` writes the Fresnel-weighted specular (slim F0) divided by F0 * A + B; the forward pass
  multiplies by `specAlbedo` (adds the ms factor). Diffuse irradiance x `diffuseW * baseScale / pi`. DI denoisers carry
  no firefly clamp (the path's one control is `diSpecClamp`). Verified by the `contracts` harness suite.

### Denoiser contract

`subsystems/IDenoiser.h`. A denoiser takes a group of signals and returns one handle per signal: `m_DenoiseDirect`
gets DI diffuse and specular, `m_DenoiseIndirect` GI and reflections, traced before it runs. Extents are per signal: by
default GI is at half resolution and reflections are not, so a filter that needs both in one dispatch must unify them first.

- **Signal.** RGBA16F, rgb demodulated pre-exposed radiance, a hit distance: the world distance from the primary surface
  to the point that lit it (GI sample, reflection hit, sampled light point), 0 where the pixel has no sample, clamped to
  the half-float range. A miss holds a far distance: 1e5 m, so the clamp, for GI and `maxRayDistance` for reflections. DI specular carries the light distance too; a filter that wants
  the lobe's own distance must take it from the reflection trace, which then has to run before it.
- **Confidence.** Its own R16F image, `saturate(M / confidenceNorm)` of the reservoir: one for both DI signals, one for
  GI, none for reflections. SVGF shortens its history with it.
- **Guides.** SVGF reads the raw slim G-buffer. `DenoiseGuides` (`denoise_guides.slang`) adds linear view Z (R32F, 1e6 on
  sky, never INF) and normal + roughness in the RGB10A2 layout NRD decodes. The pass runs, and its images exist at full
  size, only if `UsesPackedGuides()` or `harness.denoiseGuides` asks: no denoiser does today.
- **Resets.** The implementation asks `ViewHistory` per signal. Nothing about validity travels in the inputs.
- **Gates** (`reference.ps1 -Suites denoise`): guides against the geometry of a closed box, hit
  distances against their closed form there.

### Units and exposure

Contract: `luth/renderer/PhotometricUnits.h`. Every emitter is photometric: directional light illuminance in
lux, point/spot luminous intensity in candela, rect and disk area-light luminance in nits, material emission
`factor x strength` in nits (graph emission is a colour times the material strength), sky `HDRI texel x SceneEnvironment.sky.intensity` in nits. Colour
factors and pickers are linear (the pickers display sRGB). Colour-role textures decode from sRGB in the
sampler (`*_SRGB` formats); data roles stay UNORM.

- **Exposure.** `SceneEnvironment.exposure.ev100` (scene-owned, saved in the `.luth`) plus the project's
  `postProcess.exposureCompensation` in stops. `exposure = 1 / (1.2 * 2^EV100)` (Frostbite, ISO 100).
  Resolved per view into `ViewResources::exposure` by `GlobalSubsystem::UpdateUBO` before any pass records;
  published as `ubo.exposureParams` (x preExposure, y history rescale, z exposure, w EV100). `exposure.mode` Auto
  replaces the fixed EV100 with a metered one: see "Auto exposure".
- **Pre-exposure at the emitters.** `preExposure = exposure(EV100)` (compensation excluded) scales every
  emitter on its way to the GPU: the per-view light SSBO copy (`LightingSubsystem::UploadLightSSBO`, incl.
  triangle `avgLe` and the header's `totalPower`), the sky weight (`ubo.iblIntensity == ubo.skyboxIntensity`), and
  material emission at its three shading choke points (`pbr_shade`, `pbr_transparent_shading`,
  `material_bindings_rt`). Transport is linear in emission, so every radiance buffer and history holds
  exposed values, fp16 has headroom at any EV, and every clamp is exposure-relative. The composite applies
  only `exposure / preExposure` (the compensation).
- **History rescale.** Readers of a history multiply by `preExposure / prevPreExposure`: TAA (push
  constant), fog resolve (rgb only), SVGF reproject x4 (colour x s, moments x (s, s^2)), ReSTIR GI temporal
  (`sampleRadiance`). ReSTIR DI re-evaluates its target with current lights and needs none; the path tracer's
  accumulator restarts (hash includes preExposure).
- **ReSTIR GI reuse.** Both passes weight every candidate with pairwise MIS before selection (`GiPairMis`, Lin 2022):
  temporal against the previous receiver, spatial each neighbour against the canonical pixel and the canonical pixel
  against the confidence-weighted mean of its neighbours. A domain claims a sample only where it can produce it
  (`GiDomainTarget`): positive target, reconnection Jacobian in [1/3, 3] (`GiShiftValid`; never clamped, and a
  neighbour whose own sample cannot shift still counts as a domain), and the sample in sight (`GiDomainSees`). Zeroing
  W on occlusion without the last test darkened diffuse next to occluders by about 20%. Dividing by the winner's
  domains after selection (RTXDI ray-traced bias correction) has the same mean but speckles: a near-field sample no
  other domain can take wins rarely and then carries the whole weight sum. Temporal tests its winner against its own
  receiver before it leaves, which is why spatial traces no ray for a neighbour's own domain: up to three rays in
  temporal, two per neighbour in spatial. The previous domain is priced by one test for the fresh and the history
  candidate, from the point its texel rasterized, lifted onto the current face plane if the surface advanced by less
  than the shadow epsilon (a longer lift joins two surfaces at a silhouette): testing only one of them multiplies
  energy every frame. A stored W is expressed at the de-jittered `visPos`, so the next shift starts there; starting
  from the rasterized point puts a Jacobian other than 1 on a static receiver, which compounds (8.7x on Sponza at half
  resolution, hidden by the boiling filter). Gate: `contracts`, "GI reuse energy", at full resolution and at half with
  TAA.
- **Ray origins.** Every ray that starts on a rasterized surface (sun, ReSTIR DI, GI bounce and visibility, forward and
  transparent shadow rays, reflections) leaves the point its texel or fragment rasterized (`TexelSurfacePoint`), which needs
  only a depth-step offset (`TexelRayOffset`, `common/visibility.slang`). The de-jittered point stays in the targets and
  the shift, where stability matters; it sits up to a texel footprint off the surface, and the fixed 5 cm that covered it
  let rays start beyond nearby occluders: contact shadows went missing and GI leaked. Rays to a light or GI sample aim at
  it from the offset origin: a parallel ray ends on the sample's own surface (an emitter facing the receiver read
  occluded past 60 degrees). A temporal domain's previous point is rebuilt from its stored texel depth and lifted onto the
  current face plane (`LiftToSurface`), or a surface that advanced would shadow itself. `rtNormalEpsilon` is only the upper
  bound of the offset and of the lift. Gate: `shadows`.
- **Camera-relative clip space.** The view-projections in the global UBO (`viewProjRel`, `prevViewProjRel` and their
  inverses, built in doubles) take positions relative to the camera; shaders convert only through `WorldToClip`,
  `ClipToWorld`, `CameraRayDir` and the `Prev` twins (`common/globals.slang`). With the translation inside a float32
  matrix, the rounding of `clip.z` and `clip.w` is proportional to the distance from the world origin and is divided by
  the near plane on the way back: 15 mm at 10 m for a camera 75 m out with a 1 cm near plane, against a ray offset of
  2 mm. Both the stored depth and the unprojection carried it, so every camera pass of the raster path shares
  `WorldToClip`. World positions themselves stay float32: `TexelRayOffset` adds a term for their step. Gate: `contracts`,
  "closed room moved by". The same form holds outside Set 0: `cull_instances.slang` projects its box corners
  like the depth prepass (an absolute matrix put them up to 1,700 ulp behind the raster at 250 m, against a tolerance of
  4), the resolve's camera reprojection is `TAA::CameraReprojection`, and the grid and debug lines subtract the camera
  first. The selection mask still applies `ubo.view` and then the projection: its depth only dims occluded outlines. Only
  the per-object sphere cull and change detection (path-tracer reset, frame debugger) read the absolute
  `GetCachedViewProj`: they never compare depth. Gates: `geometry`, "culling: decals on a wall 250 m out"; `contracts`, "camera moving
  1 km out".
- **Firefly controls.** One per path, in exposed units: DI specular (`restirDi.diSpecClamp`), GI
  (`restirGi.maxIndirect`, at generation for hit and sky samples alike), reflections
  (`reflections.fireflyClamp`), path tracer (`pathTrace.fireflyClamp`). Each reports seen and removed
  luminance to `common/clamp_stats.slang` (Set 0 binding 8, per-view reserved-tag slots read back a frame
  ring later); the editor and LuthShot show the clamped share. The SVGF neighbourhood clamp (`antiFireflySigma`)
  is a second one: off for DI, on for GI and for reflections. In a rough reflection the bright hits are rare and it removes
  5 to 9% of the energy (known limit, ends with the NRD denoiser); without it they sparkle on Bistro's window bars and
  Dimitrescu's floor, which neither the path tracer nor the clamped image shows.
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

### Extents, upscaling and view tiers

- **Two extents per view.** Output is the panel or capture size: LDR, selection targets, bloom, composite, overlays, the
  upscaler history, the path tracer. Internal is output x `UpscalerSettings::Scale()` (Native 1, Quality 2/3, Balanced
  0.58, Performance 0.5): SceneColor, depth, EntityID, the slim G-buffer, all ray tracing, GTAO, OIT, the refraction
  backdrop, the reactive mask. `ViewResources::width/height` and `ubo.viewportSize` are internal;
  `outputWidth/outputHeight` and `ubo.outputSize` are output. A pass over LDR that reads an internal image samples by UV.
- **Changes go through one door.** `RenderPipeline::PrepareExtents` runs per view at the top of `RenderingSystem::Update`,
  before anything records. A new tier or scale waits for the submitted frames, releases the view's resources and
  recreates the internal images, so every history starts over. The LDR image (what ImGui samples) survives. Path tracing
  and `--accumulate` force Native.
- **Output-domain CPU readers.** LOD pixels-per-radian (upscaling must not coarsen meshes), the composite viewport, the
  frame debugger's captured size, and `PickingSystem`, which maps output pixels to the internal EntityID.
- **TAAU** (`taa_resolve.slang`, `UpscalerKernel::Jittered`). Texel t holds the scene at `t + 0.5 + jitter`, so each of the
  3x3 internal samples is weighted by its distance to the output pixel. The weight sum is the frame's confidence: the
  history alpha accumulates it and the blend is per sample, capped at `0.785 / taaTemporalAlpha`. Pixels with little
  history are filled by a wider spatial kernel. The jitter cycle is `ceil(8 (out / in)^2)`, so an output pixel sees 8
  samples per cycle at every preset. The history is clamped to the 3x3 bounds per channel (a ray towards the box centre
  brightens a saturated highlight) and the blend is linear, so the resolve keeps the mean of its input. `Legacy` is the constant-alpha Blackman-Harris resolve; it exists for regression and
  only at Native.
- **Held highlights.** A light thinner than an internal texel is missing from most frames, and clamping to those frames
  erases it. `taaHighlight` (RG16F, output extent, ping-pong with the history) keeps the luma of an isolated bright sample
  and the longest recent run of frames that missed it; the clamp lets history up to that luma through for as long, at most
  one jitter cycle. Moving objects (motion the camera pair does not explain) and moving refractions never hold one.
- **Camera motion ends the holds.** A moving pixel meets new sub-pixel positions without help, while a held light spreads
  over what it uncovers. The hold fades out between 0 and 0.25 output pixels of motion a frame. The blend then also takes
  70 % of the `1 / (1 + luma)` weight, from one pixel a frame on: at rest it would darken every light edge, in motion it keeps
  the edge of a light from growing by a texel. The price is brightness: thin glints are dimmer while the camera moves.
  `harness.taaNoHold` (no holds) and `harness.taaHoldTrail` (motion changes nothing) are the negative controls.
- **Reactive mask.** The transparent tier accumulates `1 - prod(1 - r)` in an R8 target (third attachment of the sorted
  pass, the only one of the OIT store: the product does not depend on order). `r` is the share of the pixel that the
  motion vectors behind it do not describe: all of a coated or refracting surface, but of a flat glass sheet only its own
  coverage and emission, since the view straight through it moves as they say. The sheet's node holds no
  background, so the emission share is taken of its colour plus the opaque scene seen through it. Where the surface moves or the clip fires,
  TAAU drops that share of the history (cap 0.9).
- **Mip bias.** `RasterFetch.Sample` adds `ubo.upscaleParams.x = log2(in / out) + mipOffset`. The offset (-0.5) applies at
  every preset, Native included, but only while the view jitters: the sub-pixel samples then integrate the finer mip, and
  without them it would alias. `Material::stableMips` (flag bit 28) keeps a material at `log2(in / out)`
  (`upscaleParams.y`), for dense grids, screens and print. Ray-traced fetches pick their own LOD and are unaffected. Every
  stage that samples a material in raster takes its bias from `RasterMipBias(m)`, or the G-buffer normal and the shaded one
  differ. `SpecularAA` reads the finished normal, so it follows the sharper mip by itself. Measurements and the
  trade against flicker: [texture-detail.md](../quality/texture-detail.md).
- **One full-feature view.** `ViewTier::Full` goes to the scene view, or to the game view while it is on screen and either
  the game is playing or the scene panel is hidden. The others are `Reduced`: raster, IBL, cluster lights, sun shadows,
  fog and native TAA. Reduced allocates 1x1 placeholders for the ReSTIR, reflection, denoiser, AO-history and
  path-tracer images, so descriptor sets stay valid; the subsystems' `IsEnabled()` is false for it. The tier never
  follows panel focus, which would reallocate on every click.

### Auto exposure

`SceneEnvironment.exposure.mode` = Auto (Manual is the default and records no pass). Code: `AutoExposureSubsystem`,
`renderer/AutoExposure.h`, `exposure_histogram.slang`, `exposure_adapt.slang`. Everything is per view.

- **Meter.** After the upscaler, before bloom: 256 bins of log2 luminance in absolute nits (the pre-exposure is divided
  out, so moving it never moves the meter) over 2^-14 to 2^22 nits. A bin also sums where in it each sample fell, so its
  mean is exact. Black and non-finite pixels are not metered.
- **Target.** Mean log2 luminance between `lowPercent` and `highPercent` (10 and 90), placed on exposed 0.18
  (`Units::kMeterMidGrey`): `log2(L / (0.18 x 1.2)) - bias`, clamped to `minEV100..maxEV100`. A positive bias brightens,
  like `exposureCompensation`, which stays a separate project-wide grade.
- **Eye.** `ev += (target - ev)(1 - exp(-dt x speed))` with `speedUp` toward a brighter scene and `speedDown` toward a
  darker one; 90% of a change takes 2.3 / speed seconds at any frame rate. The state lives in a device-local buffer that
  this frame's composite reads, so what is shown has no readback lag. With nothing to meter the eye holds; debug shade
  modes hold it too.
- **Pre-exposure** follows on the CPU. The adapted EV comes back in the clamp-stats ring slot `MAX_FRAMES_IN_FLIGHT`
  renders later, and the pre-exposure's EV moves to it in half stops, once it is half a stop away. Each move is an
  ordinary pre-exposure change: histories rescale, nothing resets. The path tracer restarts on one, so its views
  tolerate four stops: the first noisy samples meter darker than the converged image.
- **Reset.** Channel `Exposure`. The eye snaps to its target on a reset render and on each one after it until a reading
  taken under the current pre-exposure agrees with that pre-exposure, because an image exposed for other content can clip
  before the meter reads it. A new view or scene starts from `ev100`; a cut keeps the running pre-exposure.
- **Frozen clock.** A capture with a fixed time step of 0 snaps every frame, so it shows the settled exposure.
- **Emitter floor.** `EmissiveLightGatherer` judges its power floor at `minEV100` in Auto: lights a dark-adapted eye would
  see stay in the list, and the list does not change as the eye moves.
- **Gates:** `reference.ps1 -Suites exposure`; numbers in `docs/development/quality/auto-exposure.md`.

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
- **Queue.** Scene-global buffers are written from AsyncCompute passes only. That queue's per-view submits are
  ordered across views and frames (each view's compute waits its graphics-A, which completes after the previous
  view's graphics-B, which waits the previous view's compute). Graphics-B may read them (it waits its view's compute,
  and a semaphore signal covers every earlier submission on its queue); graphics-A reads would not be ordered,
  because the inter-view wait sits at EARLY_FRAGMENT_TESTS.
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
  Channels: TAA, fog, ReSTIR DI, ReSTIR GI, SVGF DI / DI specular / GI / reflections, path tracer, GTAO, exposure. `End` reports a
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

Normative. Code: `subsystems/GeometryCulling.cpp`, `GPUScene.h`,
`cull_instances.slang`, `cull_compact.slang`, `hzb_build.slang`; memory side in [memory.md](memory.md).

- **Scene.** `GPUScene` gives every renderable entity a stable slot (reset on a new scene epoch). The per-frame
  `GPUObjectData` array stays a tagged-heap region rebuilt each frame (raster readers sit on graphics-A, which
  scene-global buffers cannot order across views); slot-indexed GPU state (visibility history) and LOD hysteresis
  persist through the slot. The 4096-object cap is gone: capacity follows the snapshot.
- **Geometry.** Model geometry lives in `GeometryPool` chunks. Draws carry absolute `firstIndex` and `vertexOffset`;
  a deformed draw keeps `vertexOffset = 0`, because its shaders read the per-mesh deformed buffer by vertex index.
- **Items and buckets.** `BuildCullBatches` turns the upload-gated draw list (opaque, then cutout) into cull items
  grouped in buckets: one bucket per draw state (cutout, deformed, cull mode, mirrored, graph fragment, pool
  chunks), items contiguous and in draw-list order.
- **Facing.** Cull mode and winding are dynamic state (`SetDrawFacing`, `draw/DrawFacing.h`), not pipeline variants. Every
  pass that draws an instance (prepass, slim G-buffer, forward, transparent, OIT store, debugger replay) sets the
  material's cull mode, and clockwise front faces when the world matrix has a negative determinant, so `SV_IsFrontFace`
  always means the side the vertex normals point to. invariant: the same facing in every pass, or the EQUAL depth test
  drops the pixels one pass kept. Rays never cull: the TLAS needs no facing flags, and a single-sided surface seen from
  behind is the one case where the path tracer shows what raster culls.
- **Mirrored bitangents.** `cross(N, T)` is a pseudovector, so `cross(N, T) * tangent.w` points the wrong way under a
  negative determinant. The four TBN vertex shaders multiply by `MirrorSign(model)` and `GatherHitGeometry` folds the same
  sign into `tSign`; no other code may rebuild a world bitangent from the raw `tangent.w`.
- **Two-pass occlusion** (graphics queue, per view): `CullEarly` flags opaque prepass items visible last frame and in
  the frustum; `DepthPrepassEarly` draws them into a cleared depth; `HzbBuild` reduces it to a max-depth pyramid
  (float buffer, ceil-halved levels, so texel t of level L covers pixels [t << (L+1), (t+1) << (L+1)): conservative
  for any size); `CullLate` tests every item against the frustum (8 clip-space corners) and the HZB (nearest corner
  depth vs the max over at most 2x2 texels of the finest level the rect fits, a few ulp toward visible after pulling the corner
  towards the camera by the float32 step of its world position; any corner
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

### Acceleration structures

Code: `subsystems/RtSubsystem.cpp`, `backend/vulkan/TlasBuilder.{h,cpp}`,
`backend/vulkan/VulkanAccelerationStructure.{h,cpp}`.

- **Static BLAS.** One per mesh LOD (`CreateStaticBLAS(mesh, lod)`, `PREFER_FAST_TRACE`, the LOD's index range over
  the shared vertices). Creation never blocks: the AS object exists at once and its build is queued;
  `DrainPendingStaticBuilds` records it in the `TlasBuild` pass once the VB/IB upload fence retires. Until then
  `IsBuildRecorded()` is false and the TLAS gather and the raster draw list skip the mesh.
- **Deformable BLAS** (skinned or wind). `CreateDeformableBLAS` also allocates the double-buffered deformed vertex
  buffer (curr/prev regions, 72 B `Vertex` layout) that the deform pass writes. The first `RefitSkinnedBLASes` builds
  it (`ALLOW_UPDATE | PREFER_FAST_TRACE`) over the current region; later frames refit it in place (`MODE_UPDATE`).
  All deformables go in one `vkCmdBuildAccelerationStructuresKHR` call with per-mesh scratch slices.
- **Settled wind pose.** `SkinningSubsystem::PlanDeform` runs once per render frame before any pass records. Each
  wind-deformable row whose BLAS and source VB are ready votes on its BLAS's `DeformPlan`: static when its effective
  strength (the value `deform.slang` receives) is 0, which writes the bind pose at any time. A BLAS is static only if
  every instance votes static. Once both deformed regions hold the static pose, the deform dispatch, the refit and
  the TLAS rebuild skip it until a vote changes or `deform.slang` reloads (an epoch resets the plan). A BLAS the plan
  did not reach this frame deforms, and any skinned, deforming or unplanned row sets `DeformChanging`, which blocks
  TLAS reuse. The plan keeps the resolved rows, so the dispatch does no second asset lookup.
- **CPU and GPU halves.** `RtSubsystem::PrepareTlas` runs `TlasBuilder::BuildTlas` once per render frame, in the first
  view's record before its Set 0 write: instance buffer, geometry table (one 24 B `GtGeomEntry` per instance: vertex
  and index BDAs, material slot, stride with the emitter flag in bit 31; `instanceCustomIndex` indexes it), storage
  and handle. Set 0 b6 and the geometry-table address (`ubo.geomTable`, RT push constants) therefore always name the
  frame's own TLAS. The `TlasBuild` pass (AsyncCompute, once per frame) records the deferred static builds, the
  deformable refits and first builds, a build-to-build barrier, then `TlasBuilder::RecordBuild`.
- **Reuse.** The instance hash folds each instance's entity, world matrix, mesh index, model UUID and generation,
  TLAS LOD, material UUID and slot, render mode, transmission flag and emitter bit. A matching hash with an unchanged
  BLAS-ready generation (bumped when a deferred BLAS first builds) reuses last frame's TLAS, storage and geometry
  table. A frame whose deform plan changes a BLAS never reuses (Vulkan requires a rebuild after a referenced BLAS
  changes). Replaced resources retire through `PushDeletion`.
- **Always built.** `NeedsTlas` is true: forward and transparent shadow rays trace with every RT feature off. A
  persistent empty TLAS keeps Set 0 b6 valid before the first build. Raster passes that trace read the `TlasReady`
  render-graph token (`RtSubsystem::GetTlasToken`).
- Instance masks and opaque flags follow the visibility policy in "Single-path contracts".

### Shadows

Code: `rt_sun_shadows.slang`, `subsystems/RtSubsystem.cpp`, `common/pbr_shade.slang`, `common/pbr_lighting.slang`,
`common/pbr_transparent_shading.slang`.

- No raster shadow maps: CSM and the cascade builder are gone, and Set 3 b3 is unused. Every shadow is a ray query
  against the TLAS through `common/visibility.slang` (see "Single-path contracts").
- **Sun.** `RtSunShadows` (AsyncCompute, per view, registered while the sun casts shadows and PathTrace is off) traces
  one ray per pixel toward the sun from the prepass depth and slim normal, and writes an RGBA8 mask
  (`ViewResources::sunShadowMask`) that the forward pass samples at Set 3 b4. Back-facing pixels write 0, sky
  pixels 1.
- **Local lights.** With ReSTIR DI on, its visibility rays shadow local lights. With DI off the forward pass runs
  `EvalClusteredLights`: one `TransmittanceToLight` ray per shadow-casting light in the cluster (rect and disk lights:
  one ray to the centre, no penumbra).
- **Transparents** trace their own per-fragment sun ray (`TraceSunShadow`): the screen-space mask follows opaque depth.
- **Cutouts** carve holes through the alpha-confirm policy: `RtAlphaConfirm` in compute (Set 3/4 material bindings)
  or `RasterAlphaConfirm` in fragment shaders.
- `ubo.rtShadowParams`: x = the sun casts shadows, y/z = ray origin and normal epsilons, w = the TLAS holds a
  transmissive instance.

### RT compute descriptor convention

Code: `common/material_bindings_rt.slang`, `rt_sun_shadows.slang`, `restir_initial.slang`, `path_trace.slang`,
`rt_reflections.slang`.

Ray-query compute passes bind hand-pinned sets:

- Set 0: the view's global set (UBO, IBL, TLAS b6, environment cube b7, clamp stats b8, LTC b9, glass energy b10).
- Set 1: the view's lighting set (raster Set 3, remapped per pipeline layout); shaders read b0 as a
  `ByteAddressBuffer` in the `lights.slang` layout.
- Set 2: pass-local images and reservoir buffers.
- Set 3: `gMaterials` b0, `gMatParams` b1, `gMatTexParams` b2, the same buffers raster binds at Set 2.
- Set 4: bindless textures (raster binds them at Set 1).
- The geometry-table address arrives as a `GtGeomEntry*` push constant or through `ubo.geomTable`.
  `volumetric_inject_scatter` keeps its own Set 1 (noise, in-scatter atlas, lights, cluster grid and light index,
  FogVolumes, depth).

### RT reflections

Code: `subsystems/ReflectionsSubsystem.cpp`, `rt_reflections.slang`, `svgf_spec_reproject.slang`,
`settings/ReflectionsSettings.h`.

- `RtReflections` (AsyncCompute, real-time path) traces one GGX-VNDF ray per opaque pixel from the slim G-buffer.
  Hits shade through `common/hit_shading.slang` with on-hit emission kept; misses read the full-resolution
  environment (Set 0 b7). Output: rgb radiance, a = hit distance.
- Roughness band `roughnessFadeStart` / `roughnessFadeEnd` (0.45 / 0.65): full RT below the start, a smoothstep to
  the prefiltered environment, pure split-sum IBL above the end (the trace skips those pixels).
- Its SVGF signal (`DenoiseSignalId::IndirectSpecular`) reprojects the virtual image `worldPos - V * hitDist`. The
  result binds at Set 3 b7, and the forward pass composites it in place of the split-sum specular.
- Settings: `halfResolution` (default off, the upscale softens mirrors; adds `ReflUpscale`), `minLobeAlpha` (GGX
  alpha floor against near-mirror fireflies), `fireflyClamp` (per-ray backstop), `maxRayDistance`. The
  denoiser switch is `svgfSpec.enabled`, as for the other signals.

### Light gathering and upload

Code: `lighting/LightGatherer.{h,cpp}`, `lighting/LightSlotTable.h`, `lighting/EmissiveLightGatherer.{h,cpp}`,
`lighting/FogVolumeGatherer.{h,cpp}`, `subsystems/LightingSubsystem.cpp`.

- `LightGatherer` turns the snapshot's light rows into `GatheredLights`: the sun plus one 64 B `LocalLightData` per
  point, spot, rect or disk light. Local lights keep stable slots (`LightSlotTable`, keyed by entity and type): a
  removed light's slot turns None (zero power) and is reused only after a 3-frame quarantine, so no reservoir still
  names it; the table resets on a new content epoch. The gather runs once per view and is idempotent within a frame.
- `EmissiveLightGatherer` (emissive area lights and ReSTIR DI both on) turns emissive instances that are neither
  skinned nor deformable into world-space `TriLightData`, skipping the rebuild while the instance-state hash is
  unchanged, and records `emitterEntities`, the sorted list the TLAS emitter bit follows. `triEpoch` bumps whenever
  `tris[]` is rebuilt; ReSTIR DI drops its history on a change.
- A textured emitter's `avgLe` is the mean of its map over that triangle's own UV footprint (`EmissiveTriangleMeans`:
  the material's UV set, the texture's wrap modes and transfer function, coarser mips for triangles above 128 texels).
  `EmissiveMeans::Get` computes the means of a (map, model mesh, UV set) once, in a background job; the source image is
  decoded once for all meshes that use it and dropped. Until they land the map's last known mean stands in (white before
  the first read). Graph materials keep the whole map's mean: a graph may move or ignore the map. Power, alias table and
  every raster consumer use this one value. invariant: it equals what a ray hit reads only on average, so a large
  triangle the map varies across (a two-triangle screen) lights its surroundings as if blurred.
- The path tracer does not settle for the mean: its light samples read the emission at the sampled point
  (`EmitterRadianceAt`, the same decode as a hit, graphs and cutouts included), and both MIS weights price a point by
  that emission. Light sampling on and off therefore converge to the same image.
- One Vose alias table over `[locals | tris]` (None slots have zero power) with `totalPower`, rebuilt when a triangle or a
  local light's power changed (`tableEpoch`);
  every stochastic consumer draws through `DrawLight` (`common/lights.slang`).
- `LightingSubsystem::UploadLightSSBO` copies `{LightBufferHeader 80 B; locals[]}` into a per-view tagged-heap region
  with pre-exposure applied (power and radiance scale together, so the alias pdf is unchanged).
- `UploadLightTables` owns `{tris[]; alias[]}`, one region for all views, written only when `tableEpoch` moves: a
  per-frame region while the emitters keep changing, a persistent one (reserved tags `0xFFFC0000+`) from the first
  frame they hold still. A static scene copies nothing, whatever its triangle count. `LoadTriLight` applies the
  header's `preExposure` on load. A flickering local light still rebuilds the table, so it costs O(triangles).
- invariant: mapped GPU memory is write-combined. Build a record on the stack and store it whole; a `*=` through the
  mapped pointer reads it back uncached (it cost 600 ms per frame on 180k triangles).
- An emissive map whose id no asset has emits nothing, on the surface (`Material::UploadData`) and as a light
  (`IsEmissiveLightMaterial`): its factor alone is usually white and would light a whole mesh. Both read a flag that
  `AssetManager::Update` refreshes between stages when the database or a material's maps changed, so the frame path
  never takes the database lock.
  The same region feeds LightAssign, Set 3 b0, the RT Set 1 and the fog inject.
- `FogVolumeGatherer` packs Box and Sphere `FogVolumeData` (112 B) into a per-frame SSBO for the inject pass.

### Environment bake

Code: `lighting/IBLPrecompute.cpp`, `lighting/SkyExtraction.{h,cpp}`, `lighting/LtcTable.inl`,
`subsystems/LightingSubsystem.{h,cpp}`.

- `IBL::Precompute` is a blocking main-thread bake (`ImmediateSubmit`): sun extraction on the equirect, a 1024²
  RGBA16F cube with a full mip chain (kept for Set 0 b7: skybox, mirror-ray misses, path tracer), irradiance 32²
  (b1), prefiltered 128² with 5 mips (b2, split-sum).
- The albedo table (512² RG16F, Set 0 b3, `brdf_lut.slang`) is baked from `ggx` by VNDF sampling, with or without an
  environment map; so is the rough glass interface's (33³ RG16F, Set 0 b10, `glass_energy_lut.slang`).
- The LTC table (64² RGBA32F, `LtcTable.inl`, fitted offline by `fit_ltc.py`) is immutable, uploaded at init and
  bound at Set 0 b9 for every view (bound directly, not bindless, so init waits for its upload).
- `SkyExtraction::Extract` runs before any map is built: the removed region returns as an `ExtractedSun`
  (direction, illuminance, angular radius), so the sky maps never contain the sun (see "Units and exposure").
- `LightingSubsystem::ReloadSkybox` re-bakes when the HDRI path or sun threshold changes, rebuilds the skybox
  pipeline, rewrites every cached view's Set 0, and bumps the sky generation that restarts the path-tracer
  accumulation.

### World-space lighting

Normative since `world-space-lighting` (fidelity Phase 4). Numbers: `docs/development/quality/world-space-lighting.md`.

- **Radiance cache** (`RadianceCacheSubsystem`, `common/radiance_cache.slang`): a SHaRC-style spatial hash in three
  scene-global buffers (64-bit keys claimed by 64-bit CAS, uint4 fixed-point accumulation, uint4 resolved entries;
  40 B per entry, 2^22 entries = 160 MiB). An entry is the radiance leaving one face of a voxel's surfaces, as fully
  rough surfaces: emission NEE does not sample plus `FullyRoughAlbedo x E / pi` (diffuse, specular with multiscatter
  and coat albedos): beyond the first ray-traced vertex surfaces are energy-exact and lobe-blind, so an entry carries
  no view-dependent glint. Key = position quantized at `2^level / sceneScale`, `level = log2(distance to anchor) +
  bias`, plus the dominant axis and sign of the geometric normal, so the two sides of a wall never share an entry. A
  query needs only the hit's position and geometric normal (no material decode). Absolute units; queries return the
  view's exposed units.
- **Update** (primary view only, once per frame, AsyncCompute): one camera path per 5x5 pixels, at most
  `maxUpdatePaths` (32k) per frame (the tile grows with resolution past it), through cache rays
  (SOLID mask: transmissive and blended surfaces pass, like shadow rays, so the cache never holds glass). What such a
  ray brings back, sky or bounce, takes the tint of the glass it passed (`CacheRayTint`). An on-the-spot
  estimate and a reflection hit's second bounce leave it out on a surface (1 to 2 ms on Bistro). Each vertex
  estimates its irradiance: direct (one light sample, sun, environment sample) plus pi x the radiance its
  cosine-sampled continuation returns, and records its outgoing radiance; from the second vertex a trusted entry ends
  the path (half the time at the first), which is the feedback that adds one bounce per update. One firefly clamp per sample (`radianceCache.fireflyClamp`, stats
  path `CLAMP_CACHE`); stochastic rounding into the fixed point.
- **Resolve:** running mean over sample counts, history capped at `accumulationFrames` updates (10), counted per
  update whether sampled or not, so a sparsely sampled entry ages (with feedback the converged value is reached with
  time constant about window / (1 - albedo)); a lighting change (hash of the gathered light records, area lights
  included, the emissive-triangle list's epoch, count and power, sky, harness isolation) restarts every entry for two
  updates (no path ends on an entry then, and unsampled entries turn untrusted; two because material emission reaches
  the GPU a frame after the light list), then runs a window of 2 for one window's worth of updates; entries without
  samples for `staleFrames` updates are evicted. An instance move or a model reload runs the window of 2 without the
  restart (an animated scene must still converge); an emission edit on an emitter NEE does not sample is not in the
  hash. Its trailing barrier orders later compute readers in the same command buffer (readers address the cache
  through `ubo.cacheTable`, not render-graph handles).
- **Anchor:** the primary view's camera at the previous update keys every view of a frame, so a second view (Game
  panel) neither owns the update nor re-keys the cache.
- **Emitter partition:** a ray returns emission only from emitters NEE does not sample (`UnsampledEmission`, the
  geometry-table emitter bit); NEE emitters reach hits through the light sample. The transparent pass samples no
  emitter triangles, so its rays return every emission, texture included, whether or not the hit has a cache entry
  (only the reflected part then falls back to IBL). Gate: `qa_glass_lamp`.
- **Consumers.** ReSTIR GI's secondary vertex and reflection hits keep full-BSDF direct light and replace the escape
  ray (`HitIndirectLighting`: environment sample + one BSDF ray, sky on a miss, the cache on a hit). A hit closer than
  its voxel or with no trusted entry estimates its irradiance on the spot (direct + one cosine bounce into the cache).
  The update and every query run from the primary view's anchor; queries in other views read the same keys.
  The reflection pass owns the base specular lobe at every roughness: past the traced band a hit is cache-shaded
  with probability `smoothstep(fadeStart, fadeEnd, rough)` (restir_shade's emitter-specular complement keeps an
  emitter's glossy image counted once), and the composite replaces IBL specular at weight 1. Coat and sheen env lobes
  keep IBL, occluded by traced radiance over the prefiltered sky along R. Transparents take diffuse ambient from one
  cosine ray and specular from one ray along R, both read from the cache. The four fragments of a 2x2 quad share their
  diffuse rays (mean by derivatives) and draw them from one R2 sequence that runs on over frames; a quad that loses a
  fragment to an alpha discard keeps its own rays, because `discard` ends the lane. Fog is not a consumer yet.
- **Glass in a reflection** (`rt_reflections.slang`, second leg of the trace loop): the hit's own shading plus a
  straight ray behind the glass, cache-shaded with the emission of what it hits; the sky only where that ray escapes.
  An unoccluded sky tap there lit window recesses by the whole sky. Gate: `qa_glass_mirror`. Closed glass is filtered
  by its far face too. Left out: further panes behind a thin one, absorption to an object inside closed glass.
- **Environment importance sampling** (`common/env_sampling.slang`): a Walker alias table over a <= 256 x 128
  equirect downsample of the baked sun-extracted sky (`IBLPrecompute` BuildEnvTable), weight = luminance x solid
  angle, uniform in (phi, sin latitude) inside a texel so `EnvPdf` is exact. Used with power-heuristic MIS at ray hits
  and in the cache paths; the primary GI bounce and the path tracer are unchanged.
- **Gates** (`reference.ps1 -Suites fixtures,cache,scenes`): sealed boxes against 1/(1-A) with a cache-off control
  that must fail and a DI-off partition case, lights-off/on decay bounds, a mirror floor in the lit box and a sealed
  hall over sunlit ground against the PT, cost on Sponza/Bistro. The history suite runs with the cache off: it is
  scene-global and warmed differently by the two runs by design.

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
| Global UBO | camera-relative view-projections + IBL/GTAO/RT/restir params ≈ <1 KB |
| Slim G-buffer | normal RG16F + rough R8 + motion RG16F + matID R16U + SurfaceF0 RGBA8 sRGB ≈ 31 MB |
| HDR sceneColor | RGBA16F ≈ 16.6 MB |
| Volumetric froxel volume | 160×90×128 RGBA16F, 14.7 MB per atlas × 3 (raw/integrated, history A/B) ≈ 44 MB, per view |
| TAA / TAAU history | RGBA16F A/B + held highlights RG16F A/B at the output extent, per view ≈ 50 MB |
| Bloom pyramid | 6 RGBA16F mips from half-res (1 + ¼ + …) ≈ 5.5 MB, per view (< old bloomA/B 2-buffer) |
| OIT (PPLL) | heads R32U 8.3 MB + node pool ≈ 166 MB at `avgLayersBudget` 4, per view |
| ReSTIR DI/GI reservoirs | device-local Garlic scratch + spatial/history (DI reservoir 36 B/px, GI reservoir 64 B/px), per view |
| Radiance cache | 40 B x 2^22 entries = 160 MiB, scene-global (shared by every view) |
| Reservoir confidence | R16F, DI + GI working resolution ≈ 8.3 MB at full, per view |
| SVGF history | color/moments/geom + à-trous ping-pong RGBA16F, ×4 channels (DI, DI specular, GI, reflections), per view |
| Path-tracer images | `ptAccum` RGBA32F 33 MB + `ptColor` RGBA16F 16.6 MB, per view (allocated in every mode) |
| RT sun mask | RGBA8 8.3 MB, per view |
| GPU cull | visibility / flags / commands / counts + HZB float pyramid, per view (reserved tags) |
| Model geometry | `GeometryPool` vertex (72 B `Vertex`) and index chunks, shared; skinned vertices (104 B) dedicated |
| BoneMatrixBuffer | dual-region (curr + prev-frame bones for skinned motion), per skinned entity |
| IBL | irradiance 32² + prefiltered 128² (5 mips) ≈ 1 MB, albedo table 512² RG16F = 1 MB, full-res environment cube 1024² × 6 RGBA16F with mips ≈ 67 MB |
| LTC table | 64² RGBA32F = 64 KB |
