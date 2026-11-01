# Frame Pipeline — Triple-Buffered Execution

## Pipelined Frame Model

```text
 Time ──────────────────────────────────────────────►

 Frame N:     [── Game Logic (CPU) ──────────────]
 Frame N-1:                [── Render Record (CPU) ──────]
 Frame N-2:                              [── GPU Execute ──]
                                                   ▲
                                              GPU completion
                                              frees tags +
                                              flushes deletion
                                              queue for slot
```

- `MAX_FRAMES_IN_FLIGHT = 3`
- `FrameData` owns one `FrameContext` per slot: the two stage counters (`GameReady`, `RenderReady`), `LogicMemory`
  (10 MB `LinearAllocator`) and the `RenderSnapshot` that spans into it. `Reset()` clears the snapshot before
  rewinding the allocator. The remaining members (`Params`, `RenderMemory`, `CmdPool`, `UsingOverflow`,
  `CommandBuffers` + its `SpinLock`) are written or reset but never read.
- Frame pacing uses timeline semaphores only: `AcquireImage` (main thread) block-waits the retiring slot's last
  graphics and compute values (CPU backpressure), then polls `IsFrameComplete` for the reclaim sweep.
  `VulkanContext::ImmediateSubmit` (fence wait, `vkWaitForFences`) is a documented deviation reserved for off-frame
  work: IBL/sky bakes, frame-debugger captures, one-time layout transitions of data-less textures (see
  multi-queue.md "Blocking submit paths").
- At acquire, every consumer frame the GPU has finished frees its tag on both tagged heaps, and the slot's deletion
  queue is flushed. see memory.md
- Random sequences (sampling seeds, TAA jitter, dither) use `FrameData::GetSeedFrameIndex()`, the render frame
  counted from the last `ResetSeedSequence()`; the harness restarts it at warmup so two captures draw the same
  samples. Never use it for ping-pong parity.

## Main-thread phase

Each `App::Run` iteration, in order:

1. `Time::Update`, OS pump, `EventBus::ProcessEvents`, `MainThreadPump::Drain`; quit request; pending project
   switch. A minimized window yields and skips the rest.
2. `Renderer::BeginFrame` → `VulkanBackend::AcquireImage`: timeline backpressure wait on the retiring slot, tag
   sweep, deletion-queue flush, command pool reset, swapchain image acquire. On a swapchain rebuild it returns false
   and the iteration retries with the same frame index.
3. `currentFrame.Reset()`.
4. Editor `BeginFrame`, `OnUpdate`; with a project loaded, `AssetManager::Update` (upload finalize, pending binds,
   reload publish), `AssetDatabase::ProcessPendingChanges`, `AssetManager::ImportDirty`.
5. Editor `Render` + `EndFrame`: panel gather is dispatched as `High` jobs (frame work, so it never queues behind
   imports) and the main thread spins on them, then draws ImGui.
6. `SyncSkyEnvironment`: a sky/IBL re-bake stalls the main thread, so a changed value must hold for 15 frames before
   it bakes (the first bake of a project is immediate).
7. `CameraParams` into `RenderingSystem`, `m_RunGameSystems`, `SimulationMode` into physics.
8. `DebugDraw::BeginGameFrame(frameIndex)`.
9. Stage dispatch and waits (below).
10. `PickingSystem` (reads back the EntityID target the render stage wrote), editor `OnFrameRendered`, harness
    capture, `Renderer::EndFrame` (no-op), `Advance`, profiling plots, benchmark sample, `ResetFrameStats`.

Acquire is the only CPU backpressure point, and it waits on the main thread, never on a worker. Anything that
mutates state the render stage reads (sky IBL, camera, settings) runs here, after the previous render stage was
waited on and before the next dispatch.

## Stage Dispatch: concurrent CPU pipelining

`App::Run` dispatches the two CPU stages onto worker fibers each iteration
and busy-spins on their counters from the main thread (V2 isolated).

**Frames 0/1 (sync warm-up).** Pipeline is cold; render targets `Current()`
synchronously after the GameReady wait. Seeds the timeline + descriptor
state so frame 2 can transition to steady. The first steady iteration
renders frame index 1 a second time (its snapshot is still intact);
consumers that count render frames must tolerate one repeat.

**Frame ≥2 (steady).** Render-stage of `Previous()` is dispatched
*before* the GameReady wait. The two stages overlap on separate worker
fibers; main thread waits on both counters before advancing.

```
main: Execute(GameStageFn,   &Current.GameReady)
main: Execute(RenderStageFn, &Previous.RenderReady)   // steady only
main: WaitForCounter(&Current.GameReady)
main: WaitForCounter(&Previous.RenderReady)
main: Advance
```

**Game stage** (`GameStageFn`): `SimulationOrder::Run` (see scene-ecs.md "Update order"), editor gizmos into the
DebugDraw game slot (`frameIndex % 2`), then `CaptureSnapshot`. **Render stage** (`RenderStageFn`):
`RenderingSystem::Update`, which records every view and calls `SubmitView` per view; the last view parks its
present (see "Present").

The frame boundary between stages is `RenderSnapshot` (a POD on
`FrameContext`, spans into `LogicMemory`), captured at end of game stage
once the ECS is coherent. The render stage walks the snapshot, never the
registry, so there is no shared mutable state to lock.

## Present

Present runs one render stage late. The last view's `SubmitView` parks the frame's image
(`VulkanSwapchain::QueuePresent`); the next render stage issues it from its first `SubmitView`, right before that
frame's first submit (`FlushPendingPresent`). On the NVIDIA/Windows path `vkQueuePresentKHR` usually blocks the
calling thread until every GPU submission queued ahead of it has finished, on any queue, a second present queue included.
Presented right after its own submit, it held the render stage for the frame's whole GPU time and the GPU sat idle
while the next frame recorded (wall = CPU record + GPU). Issued before the next submit, it blocks only until the
previous frame retires, so the recording has already overlapped that frame. Presenting after the next submit (from
`EndFrame`, or on another queue) would block on that frame too.

- Deferral holds two acquired images (the parked one and the next acquire), so the swapchain asks for
  `minImageCount + 2`; with fewer images, or `--present-sync`, present stays in the submitting frame.
- A swapchain rebuild (`Recreate`) and backend shutdown flush the parked present first, which consumes its
  renderFinished wait even when it returns OUT_OF_DATE.
- No new wait in the render stage: the flush blocks on frame N-1's GPU work, which the in-frame present already waited on, and
  acquire still block-waits only the retiring slot. `Recreate` runs on the main thread between render stages, so it
  never races the render stage's flush.
- Known limit: a popped-out editor window (ImGui viewport) has its own swapchain and presents on the same queue from
  `Editor::EndFrame`. That present blocks the main thread until the queued GPU work retires, which cancels the gain
  while such a window is open.
- **Present is not a synchronisation point.** Whether it blocks is up to the driver and the desktop: the same build on the
  same machine spent 33 ms in it in one hour and 0.2 ms in the next. When it returns at once, frame N is submitted while
  N-1 still runs and only the semaphores order the two, with `--present-sync` as well. Cross-frame ordering must come
  from the timelines (see multi-queue.md "Per-view 3-submit topology"), and a clean run under `--present-sync` does not
  prove that a missing dependency is the fault.
- Latency: when the CPU is the bottleneck, a finished frame waits for the next frame's recording before it is
  handed to the presentation engine.

## Stage isolation

`MaterialSystem` and `BoneMatrixBuffer` guard their short critical sections with `SpinLock`. Their mutators
`assert(GetCurrentStage() == Stage::Game)`; the stage tag propagates from the dispatching fiber to sub-jobs via
`Job::StageTag`.

## Reset carriers

What a view's history depends on reaches the render stage by one of two carriers, and an event and the reset it
causes must share one, or the reset lands a render early or late:

- `CameraParams` (main thread, before the stages dispatch): read by the render stage dispatched in the same
  iteration. Carries the camera and its `historyReset` cut flag.
- `RenderSnapshot` (end of the game stage): rendered one iteration later. Carries scene content, its content epoch
  (`Scene::ClearPreservingAssets`) and the `Scene::RequestHistoryReset` epoch.

`RenderPipeline::BeginFrame` runs once per render frame before any view (scene change, scene-global allocation);
`BeginViewHistory` runs per view before its UBO write. see rendering-pipeline.md "Persistence"

## RenderGraph Execution Model

Two-phase dispatch, single yield per frame. Graphics passes record in
parallel on worker fibers; only primary emission and submission are
ordered.

**Phase 1.** Each non-culled graphics pass dispatches a `RenderPassJob`
onto worker fibers against a single counter, recording into its own
secondary cmd buffer. One `WaitForCounter` collects them all. Compute
passes skip this phase and record inline in phase 2.

**Phase 2.** Walk the passes in order, each onto the primary chosen by
queue routing (gA / compute / gB, see multi-queue.md): batched
pre-barriers, then either compute exec inline or `BeginRendering` +
`vkCmdExecuteCommands(secondary)` + `EndRendering`. Pass-order semantics
and barrier correctness are preserved exactly.

```
Phase 1 (parallel):
  for each non-culled graphics pass:
    Execute(RenderPassJob, &recordCounter, "RGPassRecord")
  WaitForCounter(&recordCounter)            // single yield

Phase 2 (serial, primary chosen by queue routing):
  for each non-culled pass:
    vkCmdPipelineBarrier2
    if compute: pass.execute(primary)
    else:       BeginRendering + ExecuteCommands(secondary) + EndRendering
```

When `FrameDebugger` is in `CaptureRequested` state, `RenderPipeline`
flips `RG::SetSerialize(true)` for every view's RG; phase 1 falls back
to per-pass dispatch+wait so the FrameDebugger's shared
`capturedFrame.passes`/`drawCalls` vectors don't race.

## Deferred

- **Within-pass parallel recording** (Tier 2). The per-pass job still
  records its own secondary cmd buffer serially. Full intra-pass
  parallelism (multiple workers recording draws into one secondary)
  is future work.
- **Frame-0 render-stage skip.** Frames 0/1 run sync against
  `Current()`; skipping the frame-0 render stage needs the backend to
  seed the timeline at 1 (`TimelineSemaphore::Init(1)`) and skip the
  acquire.
