# Multi-Queue Vulkan — Foundation

## Topology

```text
GPU engines (discrete hardware):
  Graphics engine  ─── raster + compute
  Compute engine   ─── async-compute (compute-only family)
  Copy/DMA engine  ─── transfer-only family

Queue handles (VulkanContext):
  m_GraphicsQueue   ── always present
  m_ComputeQueue    ── distinct family if found; else aliased to graphics
  m_TransferQueue   ── distinct family if found; else aliased to graphics
```

Single-family GPUs (Intel iGPU, some mobile) collapse all three queues to one `VkQueue`; the `SubmitGraphics2 / SubmitCompute2 / SubmitTransfer2` wrappers dispatch invariantly so call sites stay clean.

## Queue family discovery

Priority order in `VulkanContext::CreateLogicalDevice`:

```
graphicsFamily = first family with GRAPHICS_BIT (baseline; asserted)

computeFamily  = first with COMPUTE_BIT  AND NOT GRAPHICS_BIT
                 fallback: graphicsFamily

transferFamily = first with TRANSFER_BIT AND NOT GRAPHICS_BIT AND NOT COMPUTE_BIT  (true DMA engine)
                 then    : first with TRANSFER_BIT AND NOT GRAPHICS_BIT
                 fallback: graphicsFamily
```

Discovered layout logs at `LH_LOG(Renderer, info, "Queue layout - graphics={N}, compute={M} (async|aliased), transfer={K} (async|aliased)")`. `m_ComputeIsAsync` / `m_TransferIsAsync` flags drive `VkDeviceQueueCreateInfo` dedup, one entry per distinct family.

## Three timelines

| Semaphore | Owner | Signaled by | Increment |
|---|---|---|---|
| `m_FrameTimeline`   | `VulkanBackend` | every graphics submit (gA + gB per view)              | per submit |
| `m_ComputeTimeline` | `VulkanBackend` | every async-compute submit (per view with compute work) | per submit |
| `m_UploadTimeline`  | `UploadContext` | every transfer or graphics-blit submit                | per upload |

Per-submit monotonic — values rise as work is queued; the final value per frame is cached in `m_LastGraphicsValuePerFrame[]` / `m_LastComputeValuePerFrame[]` (sized `MAX_FRAMES_IN_FLIGHT`) so `AcquireImage` knows exactly which value gates GPU-N-2 retirement. `0` sentinel in the compute ring slot = no compute work that frame.

## Per-view 3-submit topology

```text
Frame F, N views queued (typical N = 1 or 2):

  view K ∈ [0..N):
    gA submit  (graphics queue):
      wait    = K == 0 ? prevFrame m_FrameTimeline @ lastGBSignal @ ALL_COMMANDS
                         (cross-frame WAR: gA overwrites depth, the slim G-buffer and the deformed vertices that the
                          previous frame's gB still reads; that gB waited its compute, so this covers it too)
                       : m_FrameTimeline @ prevViewGBSignal @ EARLY_FRAGMENT_TESTS
                         (replaces the legacy inline InsertInterViewBarrier — same stage relationship,
                          synchronises view K's fragment-shader reads → view K+1's depth-write)
      signal  = m_FrameTimeline @ (next monotonic value)

    compute submit  (compute queue, only if view's RG routed any pass to AsyncCompute):
      wait    = m_FrameTimeline @ thisViewGASignal @ ALL_COMMANDS
                  (ALL_COMMANDS, not COMPUTE_SHADER — gates the reader's cross-queue layout transition,
                   whose barrier src is the empty TOP_OF_PIPE scope; see the cross-queue rule below)
              + (K == 0) prevFrame m_ComputeTimeline @ lastComputeValue @ COMPUTE_SHADER | AS_BUILD (if any)
                  (frame F's in-place BLAS refit must not overlap frame F-1's traceRays reading it)
      signal  = m_ComputeTimeline @ (next monotonic value)

    gB submit  (graphics queue):
      wait    = hasCompute ? m_ComputeTimeline @ thisViewComputeSignal @ ALL_COMMANDS
                           : m_FrameTimeline   @ thisViewGASignal       @ ALL_GRAPHICS
              + (K == N-1) imageAvailable @ ALL_COMMANDS (acquire gates the swapchain's first transition)
      signal  = m_FrameTimeline @ (next monotonic value)
              + (K == N-1) renderFinished[imageIdx]

  After last view's gB:
    m_LastGraphicsValuePerFrame[F % N] = lastGBSignal
    m_LastComputeValuePerFrame [F % N] = lastComputeSignalOrZero   // 0 sentinel
    the present (waits on renderFinished[imageIdx]) is parked; vkQueuePresentKHR runs just before the next frame's
    first gA submit. see frame-pipeline.md "Present"
```

Empty gA / gB / compute primaries are valid no-op submits. Per-view 3-submit means 3·N submits per frame (typical N = 2 → 6 submits, ~60–300 µs/frame Windows submit overhead, dwarfed by intra-frame compute-overlap gains).

`AcquireImage` reclaim — block-wait the retiring frame (backpressure), then a **direct completion sweep**. The retiring slot uses `+1`: a per-frame UAB descriptor is read at `renderFrameIndex%N`, one frame ahead of the cmd-buffer slot, so the wait must cover the slot's prior *reader* (frame N-3), not just its cmd-buffer prior user (N-4) — else a game-stage slot rewrite races an older in-flight reader under GPU-behind load (skinned-pose ghost). The submit labeled `L` consumed all data tagged `L-1` (Bridge Lemma: `SubmitView` is driven with the *game* index, so `IsFrameComplete(L)` ⇒ tag `L-1` is GPU-done). Bound at `frameIndex-1` since frame `frameIndex` hasn't submitted (its cache slot is stale):

```cpp
const u32 retiringSlot = (frameIndex - MAX_FRAMES_IN_FLIGHT + 1) % MAX_FRAMES_IN_FLIGHT;  // +1 covers the descriptor prior reader
m_FrameTimeline.Wait(m_LastGraphicsValuePerFrame[retiringSlot]);
if (m_LastComputeValuePerFrame[retiringSlot] > 0)
    m_ComputeTimeline.Wait(m_LastComputeValuePerFrame[retiringSlot]);

// Free tag (label-1) for each consuming frame `label` that is GPU-complete. The block-wait guarantees
// label (frameIndex - MAX_FRAMES_IN_FLIGHT + 1) is done, so this never frees less than the legacy formula.
for (u64 label = m_LastReclaimedLabel + 1; label + 1 <= frameIndex; ++label) {
    if (!IsFrameComplete(label)) break;
    const u32 freeTag = (u32)(label - 1);
    Memory::TaggedPageAllocator   ::Get().FreeTag(freeTag);
    Memory::GPUTaggedPageAllocator::Get().FreeTag(freeTag);
    m_LastReclaimedLabel = label;
}
```

## RenderGraph queue routing

`PassNode::queueFamily ∈ { Graphics, AsyncCompute }`. Default Graphics — opt into async via the 4-arg `AddComputePass<Data>(name, QueueFamily::AsyncCompute, setup, execute)`. `RG::Execute(QueueRecorders, timers) → bool hasComputeWork`. `Compile` assigns each pass a `QueueStream` (`AssignStreams`) and phase 2 records it on that primary:

```
pastSplit = false
for each non-culled pass:
    if (AsyncCompute)                 { stream = Compute; pastSplit = true; continue; }
    if (writes an image whose finalState is Present)   pastSplit = true
    stream = pastSplit ? GraphicsB : GraphicsA
```

**Presenting pass.** Only gB waits `imageAvailable`, so every pass that writes the swapchain image must be in gB even when the graph has no async work: the minimal graph with no open view, and every frame while the frame debugger is frozen. In gA the transition races the acquire (sync-val `WRITE_AFTER_PRESENT`).

**Ordering invariant.** Passes keep registration order, and each view has one compute submit ordered gA → compute → gB. An AsyncCompute pass may therefore read only gA outputs and other compute outputs. It must not depend on a graphics pass registered after the first AsyncCompute pass: that pass records into gB, which runs after the view's compute submit. Not validated at graph build.

## Async-compute workload inventory

Every pass registered with `QueueFamily::AsyncCompute`:

| Pass(es) | Owner |
|---|---|
| `TlasBuild` (skinning dispatch, BLAS builds and refits, TLAS rebuild), `RtSunShadows` | `RtSubsystem` |
| `RestirInitial` / `Temporal` / `Spatial` / `Shade`, `DiUpscale` / `DiSpecUpscale` | `RtRestirSubsystem` |
| `GiInitial` / `Temporal` / `Spatial` / `Shade`, `GiUpscale` | `RtRestirGiSubsystem` |
| `RtReflections`, `ReflUpscale` | `ReflectionsSubsystem` |
| `PathTrace` | `PathTraceSubsystem` |
| `Svgf*Reproject` / `Moments` / `Atrous` / `Passthrough` (per signal) | `SvgfDenoiser` |
| `DenoiseGuides` (on demand) | `DenoiseGuidesSubsystem` |
| `GTAODepthPrefilter`, `GTAOMain`, `GTAODenoise`, `GTAOTemporal` | `GTAOSubsystem` |
| `ClusterBuild`, `LightAssign` | `LightingSubsystem` |
| `VolumetricInjectScatter`, `VolumetricIntegrate`, `VolumetricResolve` | `VolumetricSubsystem` |
| `SceneProbe` | `RenderPipeline` |
| `SceneClear:<name>` | `SceneResources` |

Each relies on the ordering invariant above: its graphics inputs must be produced in gA, and graphics consumers of its outputs land in gB. Two cross-frame waits exist because resources persist across frames and queues:

- First-view gA waits the previous frame's last graphics-B value (`ALL_COMMANDS`). Depth, the slim G-buffer and the deformed vertices are single-buffered (or read as PREV one frame later): gA writes them, and the previous frame's async compute and graphics-B read them. Their imports are `Undefined`, whose `TOP_OF_PIPE` source scope orders nothing on its own. Present used to hide the gap by draining the GPU (see frame-pipeline.md "Present").
- First-view compute waits the previous frame's last compute value (`COMPUTE_SHADER | ACCELERATION_STRUCTURE_BUILD`), so frame K's in-place BLAS refit cannot overlap frame K-1's ray tracing reading that BLAS.

## Cross-queue barrier rule (TOP_OF_PIPE substitution)

`SolveBarriers` tags each emitted `Barrier::crossQueueSrc` when `m_Passes[lastWriter].queueFamily != currentPass.queueFamily`. At emission, the barrier's src side is forced to `VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT` / `VK_ACCESS_2_NONE`:

```cpp
if (b.crossQueueSrc) {
    srcStage  = VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT;
    srcAccess = VK_ACCESS_2_NONE;
}
// dstStage / dstAccess / layout transition unchanged.
```

Rationale: a graphics-only src stage emitted on the compute primary violates VUID-vkCmdPipelineBarrier2-srcStageMask, so the src is dropped to the empty `TOP_OF_PIPE` / `NONE` scope and the cross-queue *semaphore* carries the dependency.

**Wait-stage pairing (this was a real bug).** An empty source scope forms an execution-dependency chain with the carrying semaphore *only* when the wait's dst stage covers it, i.e. the cross-queue wait must be `ALL_COMMANDS` (logically later than every stage). A narrower wait (`COMPUTE_SHADER` / `FRAGMENT_SHADER`) leaves the reader's layout-transition *write* ungated and races the cross-queue producer (sync-val `WRITE_AFTER_WRITE`). The per-view cross-queue waits above are therefore `ALL_COMMANDS`; cross-*frame* reuse of a persistent resource on two queues (written on graphics, read on async-compute) is closed by the first-view gA → previous-frame gB wait. Ref: Khronos cross-queue layout-transition example (its `srcStage=NONE` assumes `pWaitDstStageMask=TOP_OF_PIPE`). N-buffering those resources would let the cross-frame wait relax (deferred); `lastReader`/first-consumer sync placement (UE5 RDG) needs per-pass semaphores, also deferred.

Same logic for buffer barriers and external `finalState` post-barriers when the consumer is on a different queue (today only swapchain Present, which stays on graphics — no cross-queue case exercised yet).

## Resource sharing — CONCURRENT opt-in policy

`VulkanContext::ApplyConcurrentSharing(VkBufferCreateInfo&)` / `(VkImageCreateInfo&)` set `sharingMode = CONCURRENT` over the deduped `{graphics, compute, transfer}` family list. Size-1 deduped list (single-family GPU) silently falls back to EXCLUSIVE — CONCURRENT with one family is implementation-defined.

| Resource | Site | Policy |
|---|---|---|
| `GPUTaggedPageAllocator` 64 MB backings + large-one-shot | `GrowBackingPoolLocked` / `AllocateLargeTagged` | CONCURRENT: universal CPU→GPU data path, read by async-compute passes |
| RG transient images + buffers | `RenderResourceCache::GetTexture` / `GetBuffer` | CONCURRENT |
| Persistent `VKTexture` | `VKTexture::CreateImage` | CONCURRENT iff `STORAGE_BIT` (compute outputs) **OR** (`DEPTH_STENCIL_ATTACHMENT_BIT` + `SAMPLED_BIT`) (depth sampled by compute — SceneDepth → GTAODepthPrefilter) **OR** uploaded data (written on transfer or graphics, sampled by raster and by RT shading on compute) **OR** the `crossQueue` constructor flag; else EXCLUSIVE |
| Slim G-buffer (normal, roughness, motion, material ID, specular F0) | `FrameTargets::Allocate` (and the black fallback sky cubes in `IBLPrecompute`) | CONCURRENT via `crossQueue`: written by raster, read by the async RT and denoise passes. A new color target that an AsyncCompute pass reads needs the same flag |
| Frame-debugger archives | `AllocateArchiveImage` | CONCURRENT: copied on the pass's own queue, sampled on graphics |
| `UploadContext` staging | `CreateResources` | EXCLUSIVE — transfer-queue-only |
| Other color RTs (RGBA16F SceneColor, RGBA8 LDR) | per-format VKTexture path | EXCLUSIVE — preserves AMD Delta Color Compression |
| Geometry vertex/index buffers | `GeometryPool::AddChunk` (pooled static) + `VulkanBuffer` (dedicated skinned) | CONCURRENT: read cross-queue by the AsyncCompute BLAS build (index on the skinned refit, vertex on the deferred static build) and the deform compute; NVIDIA ignores sharing, VBs carry no DCC |
| AS storage, deformed vertex buffers | `TlasBuilder`, `VKAccelerationStructure`, `RtSubsystem` | CONCURRENT: written on async compute (AS builds, deform compute), read across queues (RT trace, raster draws of deformed meshes) |
| Swapchain images | `VulkanSwapchain` | EXCLUSIVE — graphics presents |

**Why CONCURRENT, not EXCLUSIVE + QFOT.** NVIDIA driver guidance: `VkSharingMode` is ignored — CONCURRENT carries zero overhead. AMD's only documented concern is DCC on color render targets, which the per-resource opt-in preserves. EXCLUSIVE + QFOT (paired release/acquire `VkImageMemoryBarrier2` per cross-queue handoff) is a documented future-polish path — would require `SolveBarriers` to emit paired barriers on both queues' primaries. Not done because: (1) zero in-scope perf delta on the current hardware target, (2) the barrier solver complication isn't justified until forward-plus / gpu-particles surface a workload where DCC on a cross-queue color RT actually matters.

## UploadContext — dual ring (transfer + graphics-blit)

`UploadBuffer` + `UploadImage` (plain `vkCmdCopyBuffer` / `vkCmdCopyBufferToImage`) and `UploadImageLevels` (a whole pre-baked BCn mip chain in one submit, no blit) submit on the transfer queue via the transfer ring. `UploadImageMipped` submits on the graphics queue via a parallel graphics-blit ring: `vkCmdBlitImage` requires `VK_QUEUE_GRAPHICS_BIT` per spec (VUID-vkCmdBlitImage-commandBuffer-cmdpool).

Both rings signal the **same** `m_UploadTimeline`, and every "done?" check reads it as `GetValue() >= fence`. That only holds if the timeline advances in fence order, and a timeline signal must also exceed the value already reached. Nothing orders the two queues against each other, so `SubmitUpload` makes a submit that follows one on the **other** queue wait for `fence - 1` first (same-queue submits are ordered by the queue itself). Uploads therefore retire strictly in order, at the cost of transfer/blit overlap. Payloads over half the 64 MB staging ring get a dedicated staging buffer freed when its fence retires (`ReclaimDedicated`) instead of overrunning the ring. Failed staging returns `k_FailedUpload`, a fence value that never completes, so fence-gated consumers (pending binds, draw gates) keep the resource out. `CompletedUploadValue()` returns the latest retired value, so a hot loop (the draw list) samples once and compares fences against it.

```text
UploadBuffer / UploadImage /
UploadImageLevels              ─► transfer family ─► SubmitTransfer2 ─► m_UploadTimeline ↑
UploadImageMipped              ─► graphics family ─► SubmitGraphics2 ─► m_UploadTimeline ↑
                                                                       │
                                                                       ↓
                                                      DrainPendingBinds polls GetValue() →
                                                      BindlessDescriptorSet::BindTexture
```

Stage masks on the transfer queue: only `TRANSFER_BIT`, `TOP_OF_PIPE_BIT`, `BOTTOM_OF_PIPE_BIT`, `ALL_COMMANDS_BIT` valid. `UploadImage`'s post-barrier uses `dstStage = BOTTOM_OF_PIPE_BIT` (the upload-fence wait chain supplies the dependency to the graphics-side fragment-shader read).

## Acceleration structure builds — compute-family operation

`vkCmdBuildAccelerationStructuresKHR` requires `VK_QUEUE_COMPUTE_BIT` on the command pool per the Vulkan 1.3 spec: eligible on the graphics queue family (which always advertises compute), the dedicated compute family, and any other family that exposes compute. Specifically NOT required: graphics. NVIDIA's "Best Practices for NVIDIA RTX Ray Tracing" explicitly recommends async-compute for AS building so it overlaps with rasterized G-buffer work.

The per-frame `TlasBuild` pass (which orchestrates skinning compute dispatch + skinned-BLAS refit + TLAS rebuild) routes to `QueueFamily::AsyncCompute` via the 4-arg `RenderGraph::AddComputePass` overload. RT consumers (sun shadows, ReSTIR, reflections, path tracer) run on the same AsyncCompute primary; a graphics consumer is covered by the per-submit timeline semaphore wait at the next graphics submit + the existing `TOP_OF_PIPE` substitution for cross-queue barriers. Per-mesh BLAS builds are DEFERRED off the load path onto this pass: `CreateStaticBLAS` / `CreateDeformableBLAS` only create the AS object + enqueue, and `DrainPendingStaticBuilds` (static) plus the first-build path in `RefitSkinnedBLASes` (deformable) record the MODE_BUILD once the source VB/IB upload retires (a non-blocking `UploadContext::IsComplete` poll; never `WaitForUpload` / `ImmediateSubmit`, which used to freeze the main thread on model load). Vertex + index buffers are `CONCURRENT` so the async-compute build reads them cross-queue without QFOT; scratch stays device-local + `PushDeletion`-retired. Consumers (raster draw list, skinning dispatch, TLAS gather) skip a mesh until its build is recorded, so a not-yet-resident buffer is never read and the scene loads progressively.

## Blocking submit paths

`VulkanContext::ImmediateSubmit` records into its own pool, submits on the graphics queue and blocks on `vkWaitForFences`. This is a documented deviation from the no-fence-wait rule, allowed only on the main thread, outside the stages. A call from a job-system worker is reported as a validation error (a harness run exits 3).

| Caller | When |
|---|---|
| `IBLPrecompute` | IBL / sky bake at init and from `SyncSkyEnvironment`, after the sky has settled |
| `PickingSystem` | a click, after the render stage |
| `ScreenshotHarness` | capture and path-tracer readback |
| `FrameDebuggerContext` | per-draw replay and previews while the frame is frozen |
| `ThumbnailPreviewScene` | one editor mesh or material bake |
| `VulkanDescriptors`, `RtSubsystem`, `VolumetricSubsystem` | init: bindless white pixel, empty TLAS seed, noise bakes |

**New images do not submit.** A `VKTexture` without data queues its initial clear (color 0, depth 1, so no reader ever sees undefined texels) and layout transition with `DeferImageInit`; `RecordImageInits` records the queue into the next graphics work: each view's gA when it opens, again in `RenderPipeline::Execute` (a view resized in the render stage creates its images after gA opened), or a submit ahead of an `ImmediateSubmit`. Work that reaches the graphics queue outside those (ImGui's detached windows, the inspector preview ring) calls `FlushImageInits` first, which blocks the main thread only when something is queued. Destroying the image first cancels its entry. The per-view history and reservoir clears are recorded the same way, at the head of the view's gA (`RecordBootstrapClear`), so a view resize submits nothing and blocks no worker.

`UploadContext::WaitForUpload` and a full staging ring also block the caller on the upload timeline.

## Bindless registration

Unchanged from the single-queue path. `UploadContext::PushPendingBind(outIndex, view, sampler, fenceValue)` records the pending registration with the upload fence value. `DrainPendingBinds` (called from `AssetManager::Update`) polls `m_UploadTimeline.GetValue()` and writes the bindless descriptor (CPU-side `vkUpdateDescriptorSets`, queue-agnostic) once the fence retires. The transfer queue's submit signals `m_UploadTimeline` — same as the graphics queue would — so the pump is invariant.

## FrameDebugger archive sink — queue-aware

`IArchiveSink::OnPassExecuted(passIndex, RG&, VkCommandBuffer, QueueFamily)` — queue family added for stage-mask compatibility. `vkCmdCopyImage` itself is queue-agnostic (`VK_QUEUE_TRANSFER_BIT` is implicit on graphics + compute families per spec). The post-copy "make available to next consumer" barrier substitutes `dstStageMask = COMPUTE_SHADER_BIT` when on the compute primary (instead of the graphics-default `FRAGMENT_SHADER_BIT`). The cross-queue semaphore at the next submit boundary supplies graphics-visible memory ordering.

## GPUTimerPool — single-period assumption

`GPUTimerPool` uses one shared `VkQueryPool` per frame and one device-level `timestampPeriod`. `vkCmdWriteTimestamp2` accepts cmd buffers from any queue family per spec — timestamps from different queues land in the same pool. Single period is correct as long as in-use queue families share `timestampValidBits`.

`VulkanContext::CreateLogicalDevice` checks compatibility post-discovery (compute + transfer `timestampValidBits` must match graphics where non-zero). Divergence logs a critical error at device creation and continues; GPU timer values on that queue are then wrong. Per-family-period support is deferred; it would require either per-queue query pools or per-timestamp queue metadata.

## V1–V6 hazard composition

| Hazard | Multi-queue composition |
|---|---|
| **V1** SpinLock <100 cycles, no yield under lock | Per-queue mutexes (`m_QueueMutex` + siblings) wrap `vkQueueSubmit2`: kernel syscalls, so `std::mutex` is correct (see memory.md "Sanctioned `std::mutex`"). Hot-path allocator code stays on `SpinLock`. |
| **V2** Main thread isolated | Per-view submits and Present run in the render stage on a worker. The main thread acquires (with the backpressure wait), submits uploads for assets it finalizes (`AssetManager::Update`), and runs rare blocking bakes (`ImmediateSubmit` from `SyncSkyEnvironment`). |
| **V3** `VkCommandBuffer` thread affinity | Per-queue-family `CommandAllocatorPool` per frame slot (graphics + compute), allocators handed out under a `SpinLock`. A recording fiber is pinned to its worker, so a pool's allocator never changes thread mid-record (`RecordingScope` has no production call site; see fiber-system.md). |
| **V4** `WaitOnAddress` lost wakeup | No new condvar waits. Per-frame timeline values cached at submit; non-blocking completion via `IsFrameComplete`. |
| **V5** Sub-job context switch | RG `Execute` single yield (Phase 1 parallel record + WaitForCounter); per-view 3-submit runs serially in the render stage fiber, no extra fiber switches. |
| **V6** GPU stall ↔ allocator deadlock | Block-wait the retiring frame on **both** timelines (backpressure), then the direct `IsFrameComplete` reclaim sweep. The tagged heaps grow their pools under pressure, so frame N still gets pages even when the GPU stalls. |

## Validation expectations

- No `VUID-vkCmdPipelineBarrier2-srcStageMask-*` for cross-queue barriers — TOP_OF_PIPE substitution **plus** the `ALL_COMMANDS` cross-queue waits cover it (the substitution alone does *not* — see the cross-queue rule above).
- No cross-queue `SYNC-HAZARD-WRITE_AFTER_WRITE`: the `ALL_COMMANDS` cross-queue waits gate the reader's empty-source-scope layout transition; the first-view gA → previous-frame gB wait closes the cross-frame persistent-resource case.
- No `VUID-vkCmdBlitImage-commandBuffer-cmdpool` — `UploadImageMipped` stays on graphics queue.
- No `VK_QUEUE_FAMILY_IGNORED` complaints on cross-queue resources — CONCURRENT applied per the opt-in policy. The layer only tracks queue-family use through copies and dispatches, so a wrong EXCLUSIVE color target stays silent until something copies it (the frame debugger did).
- No `WRITE_AFTER_PRESENT` / `WRITE_AFTER_READ` against a swapchain image: every acquire wait is `ALL_COMMANDS` and gates the submit holding the image's first transition. Popped-out editor windows get the same rule from `Editor.cpp` (see editor.md).
- No `VUID-vkCmdDraw-None-09600` from descriptor layout-mismatch — per-frame descriptor cycling preserved (game frame K writes slot K%3; render reads (K-1)%3 — distinct), and UAB on BoneMatrix + GTAOMain handles the pipeline-depth race that per-view 3-submit overhead exposes.

## Single-family fallback

On a GPU with only one queue family (Intel iGPU, some mobile), the priority-order discovery resolves all three families to graphics. The submit wrappers all dispatch through `VulkanContext::Submit{Graphics,Compute,Transfer}2` to the same `VkQueue` handle. CONCURRENT opt-in via `ApplyConcurrentSharing` silently falls back to EXCLUSIVE (size-1 deduped list). RG queue routing still works — `AsyncCompute` passes route to `recorders.compute`, which is the same cmd buffer-allocation-family as graphics but recorded into a distinct primary. The 3-submit topology still fires (`gA → compute → gB` per view), with all three submits hitting the same queue serially. Per-view ordering is preserved through the same timeline-semaphore chain; performance regresses to "single-queue but with more submit overhead". This is the spec-correct degenerate path — explicit testing recommended on iGPU.

## Smoke-test checklist

1. Boot editor; startup log prints `Queue layout - graphics=N, compute=M (async|aliased), transfer=K (async|aliased)`.
2. Load scene; visual parity with single-queue baseline.
3. Multi-view (Scene + Game panels): per-view 3-submit visible in RenderDoc (`3 × num_views` submits/frame); no validation above INFO.
4. Tracy GPU view: async-compute zones (TlasBuild, GTAO, ReSTIR) on the compute stream, ideally overlapping graphics work.
5. With every async pass disabled (no RT, GTAO, clustering, volumetrics), `m_LastComputeValuePerFrame[]` stays 0 and no compute submit is issued.
6. Run 5+ min; steady FPS; no validation errors; no `MemoryTracker` growth.
7. Frame Debugger capture with GTAO routed; click into GTAO passes; archives non-empty + not corrupted.
8. Window resize + minimize/restore loop; swapchain rebuild clean.
9. If iGPU accessible: graceful degenerate-path behavior (one queue, serial submits).

## Future extension points

- **Multiple async-compute queues.** Discovery + cmd-pool array would extend trivially; pass routing would need a `QueueFamily::AsyncCompute2 / N` enum or a queue-index parameter.
- **Present-from-compute.** DOOM-style latency optimization for present on the compute queue. Niche; orthogonal to the current foundation.
- **Queue priority inversion.** Khronos sample pattern — late-frame work high-priority, early-next-frame low-priority. Single `VkDeviceQueueCreateInfo::pQueuePriorities` edit; needs profiling data to tune.
- **EXCLUSIVE + QFOT** for color RTs crossing queues. `SolveBarriers` would emit paired release/acquire barriers on the two queues' primaries; would let AMD DCC stay enabled on cross-queue color RTs (when forward-plus or particles introduce one).
- **Per-pass timeline signals.** Replace per-submit signals with per-pass for finer-grained sync (UE5 RDG "dependency level" pattern). Foundation supports it — just signal more often.
- **Transfer-queue route for `UploadImageMipped`.** Mip generation via compute shader instead of `vkCmdBlitImage` would move the remaining uncompressed mipped uploads off the graphics queue (BCn chains already upload on transfer via `UploadImageLevels`).
