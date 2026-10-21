# Profiling — Tracy (CPU) + GPUTimerPool (GPU)

## Strategy

| Concern | Tool |
|---------|------|
| CPU profiling (live + deep capture) | Tracy — CPU zones at peer density, per-frame plots, event messages |
| GPU per-pass timing | `GPUTimerPool` timestamps (Frame Debugger + Profiler panels) |
| GPU↔CPU correlation | Tracy GPU zones — `TracyVkContext`, per-queue (graphics + async-compute) |
| GPU pipeline statistics | `GPUTimerPool` pipeline-stats pool → Profiler panel per-pass overdraw |
| Render-graph barrier inspection | Solved-barrier capture → Profiler panel barrier table |
| Memory allocation profiling | Tracy memory zones (see [memory.md](memory.md)) |

**Tracy is the primary profiler.** Fully integrated via the `LH_PROFILE_*` macro layer in [`Profiler.h`](../../../luth/source/luth/core/diagnostics/Profiler.h). The macros are a thin abstraction — swapping profiler backends would touch one file. No in-engine CPU profiler is maintained in parallel; building one would duplicate Tracy's flame-graph UI, fiber visualization, and GPU-CPU correlation for marginal gain.

`GPUTimerPool` is **not** a Tracy duplicate. It captures per-pass GPU timestamps for the in-editor Frame Debugger panel (replay-and-scrub workflow), which Tracy doesn't replace.

---

## Build configuration

Tracy is enabled in **Debug** and **Release**, disabled in **Dist** and **DebugASan**.

Defines per build config, declared per project (`luth`, `luthien`, `runtime`, `tools/luthshot`, `tests`, `samples/physics_smoke`) and in `luth/extern/premake5-tracy.lua`; keep them in sync:

| Config | Defines | Tracy state |
|--------|---------|-------------|
| Debug     | `LUTH_BUILD_DEBUG`, `TRACY_ENABLE`, `TRACY_FIBERS`, `TRACY_ON_DEMAND`, `TRACY_ONLY_LOCALHOST` | Active: full instrumentation, fiber name tracking |
| Release   | `LUTH_BUILD_RELEASE`, same Tracy set, `NDEBUG` | Active: same as Debug |
| Dist      | `LUTH_BUILD_DIST`, `NDEBUG` (no Tracy defines) | Compiled out: `TracyClient.cpp` builds an empty lib; all `LH_PROFILE_*` macros expand to no-ops |
| DebugASan | `LUTH_BUILD_DEBUG` (no Tracy defines) | Compiled out: Tracy's static-init dbghelp thread trips an ASan false positive |

The `Tracy` library project itself (`premake5-tracy.lua`, which compiles `TracyClient.cpp`) defines `TRACY_ENABLE`,
`TRACY_FIBERS` and `TRACY_ON_DEMAND` but not `TRACY_ONLY_LOCALHOST`, and `samples/physics_smoke` omits it too.

When `TRACY_ENABLE` is undefined, every `LH_PROFILE_*` macro is `#define`d to nothing — zero runtime cost, zero binary footprint.

---

## Macro reference

Defined in [`luth/source/luth/core/diagnostics/Profiler.h`](../../../luth/source/luth/core/diagnostics/Profiler.h):

| Macro | Tracy primitive | Use |
|-------|-----------------|-----|
| `LH_PROFILE_FRAME(name)` | `FrameMarkNamed` | Mark frame boundaries (one per swapchain present) |
| `LH_PROFILE_FUNCTION()` | `ZoneScoped` | Auto-named scope from `__FUNCTION__` |
| `LH_PROFILE_SCOPE(name)` | `ZoneScopedN(name)` | Static-string named scope |
| `LH_PROFILE_SCOPE_DYNAMIC(name)` | `ZoneScoped` + `ZoneName` | Runtime-string scope (e.g. pass name) |
| `LH_PROFILE_SCOPE_DYNAMIC_CSTR(cstr)` | `ZoneScoped` + `ZoneName` | Runtime C-string scope (e.g. panel window ID) |
| `LH_PROFILE_TAG(key, val)` | `ZoneText` | Annotate current zone with a string |
| `LH_PROFILE_ALLOC(ptr, size)` | `TracyAlloc` | Memory allocation event (paired with `LH_NEW`/`LH_ALLOC`) |
| `LH_PROFILE_FREE(ptr)` | `TracyFree` | Memory free event |
| `LH_PROFILE_THREAD(name)` | `tracy::SetThreadName` | Name an OS thread in Tracy |
| `LH_PROFILE_FIBER_ENTER(name)` | `TracyFiberEnter` | Mark fiber resume (paired with leave) |
| `LH_PROFILE_FIBER_LEAVE` | `TracyFiberLeave` | Mark fiber yield |
| `LH_PROFILE_PLOT(name, val)` | `TracyPlot` | Numeric per-frame plot (scheduler / memory counters) |
| `LH_PROFILE_PLOT_CONFIG(name, fmt, …)` | `TracyPlotConfig` | Plot format (bytes / percentage) |
| `LH_PROFILE_MESSAGE(txt)` / `_COLOR` | `TracyMessage(C)` | Discrete event (hot-reload, swapchain recreate, device-lost) |
| `LH_PROFILE_GPU_*` (`GpuTracy.h`) | `TracyVk*` | GPU context (+ `_CONTEXT_NAME`, `_DESTROY`) / per-pass zone (+ `_ZONE_TRANSIENT`) / per-frame collect |

The fiber macros compile to no-ops unless `TRACY_FIBERS` is defined, so call sites need no guard.

---

## CPU coverage

Comprehensive (peer density, `profiling-observability`). Every non-trivial per-frame / per-asset function is zoned across: render orchestration (`RenderPipeline` + all `subsystems/` + per-pass recording — the recording job is named per pass, so it reads cleanly in the fiber timeline), ECS systems, asset pipeline (importers, Slang compile/reflect), animation, material, shader, and the Vulkan backend. Per-frame `LH_PROFILE_PLOT` counters (scheduler health + memory categories + GPU memory) and `LH_PROFILE_MESSAGE` events emit from `App::Run` and their event sites.

The earlier "known gaps" (editor panels, per-pass record, async I/O, hot-reload, picking readback) are all filled.

### Style guidance

- Use `LH_PROFILE_FUNCTION()` at the top of any function whose runtime is non-trivial.
- Use `LH_PROFILE_SCOPE("ShortName")` for inner blocks worth distinguishing.
- For per-pass / per-asset zones with runtime-string names, use `LH_PROFILE_SCOPE_DYNAMIC(passNameString)`.
- Don't instrument leaf math helpers — Tracy zone overhead is small but non-zero, and noise crowds the flame graph.
- Always pair `LH_PROFILE_FIBER_ENTER` with `LH_PROFILE_FIBER_LEAVE` on the same fiber's resume/yield boundary.

---

## GPU profiling — `GPUTimerPool`

[`luth/source/luth/renderer/backend/vulkan/GPUTimerPool.h`](../../../luth/source/luth/renderer/backend/vulkan/GPUTimerPool.h) — per-frame `VkQueryPool` of timestamp queries.

```cpp
GPUTimerPool::Init(u32 maxPasses);
GPUTimerPool::ResetForFrame(VkCommandBuffer cmd);
GPUTimerPool::WriteTimestamp(VkCommandBuffer cmd, u32 passIndex, bool isBegin);
GPUTimerPool::ReadResults(u32 passCount, std::vector<float>& outTimesMs);
GPUTimerPool::LastSpanMs();
```

- Two timestamps per pass (begin / end).
- Results read with **2-frame latency** so the queries are guaranteed complete (matches `MAX_FRAMES_IN_FLIGHT = 3`).
- Written automatically by the render graph: `RenderGraph::Execute` takes the pool, resets it per frame and
  writes begin/end timestamps around every non-culled pass. `RenderPipeline` owns the pools (`Init(256)`, one per
  view) and reads results into `RenderGraphSnapshot`.
- `LastSpanMs()` is earliest begin to latest end across every pass on every queue, published as
  `RenderGraphSnapshot::gpuSpanMs`. The sum of pass times overstates elapsed GPU time (async compute overlaps
  graphics) and understates barrier bubbles; only the span compares against a CPU frame time.
- Consumers: Frame Debugger panel (per-pass timing column), Profiler panel GPU tab, control channel `gpu.timers`,
  LuthShot `--bench` / `--timing`.

### GPU Tracy zones

Per-pass GPU zones via `TracyVkContext` — one context per queue (graphics + async-compute; transfer skipped), created in `VulkanContext`, collected per frame in `Renderer::EndPrimaryCmdAndSubmit`. Macros live in `renderer/backend/vulkan/GpuTracy.h`. The whole RT/compute pipeline shows on Tracy's GPU timeline, CPU-correlated.

### GPU pipeline statistics

`GPUTimerPool` also owns a `VK_QUERY_TYPE_PIPELINE_STATISTICS` pool — **graphics passes only** (async-compute queues can't run graphics stat queries). The per-pass query spans the secondary command buffer via `inheritedQueries` (enabled at device creation when supported; degrades to timing-only otherwise). Surfaced in the Profiler panel as per-pass **overdraw** (FS invocations ÷ target pixels), color-coded. Runtime-toggled (`GPUTimerPool::SetStatsEnabled`), off by default. `Init(maxPasses)` must exceed the compiled pass count — `ReadResults` warns once if exceeded.

### Barrier inspector

`RenderGraph::CaptureBarrierRecords` reads the solver's per-pass barriers straight from the compiled graph — no command-stream interception, since Luth's RG solves barriers as data (`before`/`after`/`reason` per pass). Surfaced in the Profiler panel: resource, before→after, reason (RAW/WAW/FINAL), redundant (`before==after`) filter. Runtime-toggled (`RG::RenderGraph::SetBarrierCapture`), off by default.

### Scheduler advisor — deferred

A fiber-scheduler advisor (per-worker timeline, fiber grid, contention/affinity/starvation verdict) is the natural next step, but it instruments the V1–V6 job-system hot paths — deferred to its own researched effort ([#163](https://github.com/Hekbas/Luth/issues/163)). See [fiber-system.md](fiber-system.md).

---

## Headless benchmark (`--bench`, `--timing`)

`FrameBenchmark` ([`luth/source/luth/tools/FrameBenchmark.h`](../../../luth/source/luth/tools/FrameBenchmark.h)) is
the measurement of record. It runs inside LuthShot (see [capture-harness.md](capture-harness.md)), samples the same
accessors the Profiler panel reads with no editor attached, and writes one JSON report at shutdown.

- **Per frame:** wall ms, game and render stage ms, acquire and present ms, GPU sum and GPU span, pass count, draw
  calls, jobs executed. `--bench-stats` adds summed graphics pipeline statistics and the scene view's GPU cull
  counters (queries cost GPU time, so timing runs leave it off). Per-pass GPU totals and maxima are accumulated
  alongside.
- **Window:** sampling opens only after warmup, once the camera resolved and asset streaming is idle, so it
  measures steady state rather than the load ramp. A PSO compile inside the window restarts warmup; the count is
  reported as `psoRestarts`.
- **invariant:** `Sample` runs on the main thread at the tail of `App::Run`, after `Renderer::EndFrame` and before
  `JobSystem::ResetFrameStats` clears the per-frame counters.
- **Report:** config (engine version, build, present mode, `--half` flags, `validationErrors`), per-column
  mean/min/max, a CPU-/GPU-bound verdict (wall vs GPU span, the Profiler panel's 1.15x rule), geometry counters,
  and a VRAM ledger captured before teardown.
- **A/B controls:** `--present` (a benchmark defaults to Immediate so pacing does not show up as acquire stall),
  `--present-sync` (present in the submitting frame, the pre-deferral behaviour) and
  `--half di|gi|refl|all` (half-resolution RT channels; naming any channel switches the others off).
- `--timing <out.json>` records per-pass GPU ms and CPU stage times over the second half of a capture's warmup,
  so a quality run reports its own cost without turning into a `--bench` run.

### Live GPU timers over the control channel

The editor control channel's `gpu.timers` method returns the non-culled passes (`name`, `gpuMs`, `drawCalls`),
`gpuSumMs`, `gpuSpanMs` and the ImGui frame ms. It reads `RenderGraphSnapshot`, so values carry the pool's 2-frame
latency. Editor numbers are contended (editor UI, other views); use them for iteration, and LuthShot `--bench` for
results.

---

## Connecting to Tracy

Run `Luthien.exe` (Debug or Release build) and connect the Tracy profiler, built from its CMake sources in `luth/extern/source/tracy/profiler/` (no prebuilt binary is in the tree). Builds define `TRACY_ON_DEMAND`, so nothing is collected until a profiler connects; collection starts at connect time, not at launch. Frame markers, zones, and memory allocations then populate live.

For deep memory analysis (STL allocations, third-party libs), Tracy's Memory tab catches everything via the global `operator new`/`delete` hooks (see [memory.md](memory.md)).
