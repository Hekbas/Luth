# Capture Harness (LuthShot)

LuthShot is the headless, reproducible way to render a scene and measure it: PNG and linear-HDR captures, image
metrics against a reference or a closed-form value, frame sequences for temporal gates, and the frame-time
benchmark. It is the cold-start gate of record; the editor control channel (see [editor.md](editor.md)) is for live
iteration against a warm editor.

| Piece | File | Role |
|---|---|---|
| Entry point | `tools/luthshot/LuthShotApp.cpp` | `App` subclass that installs no `EditorHooks` |
| Request | `luth/core/HarnessSpec.h` | argv parsed by `App::ParseCommandLineArgs` |
| Capture driver | `luth/tools/ScreenshotHarness.{h,cpp}` | camera, warmup, readback, outputs, sequences |
| Scoring | `luth/tools/ImageMetrics.{h,cpp}` | linear-HDR metrics, closed-form gates, error maps |
| Benchmark | `luth/tools/FrameBenchmark.{h,cpp}` | `--bench` / `--timing` (see [profiling.md](profiling.md)) |
| Harness-only render knobs | `luth/renderer/settings/HarnessRenderSettings.h` | `--set harness.<field>=<value>` |
| Suites | `scripts/quality/` | PowerShell runners, fixture generators, comparison scripts |

---

## Shape and entry

- `LuthShot.exe` links `Luth` only: no Luthien, no ImGui context, no editor hooks. The hook registry stays empty,
  so it is the one target that exercises the headless path `EditorHooks.h` documents; a link error here means an
  engine-to-editor dependency leaked back in.
- The project is picked positionally (the `.luthproj` argument), the same as Luthien; every other input is a
  `--name value` flag. Unknown tokens are ignored.

  ```
  LuthShot.exe <project>.luthproj --scene <scene>.luth --shot out.png --hdr out.pfm --log out.json
  ```

- `HarnessSpec::IsActive()` = a scene plus a capture or a benchmark request. Only then does App load the scene,
  size an offscreen window and create the harness objects. A request that could never become active (`--timing` without a
  capture output, or any output without `--scene`) is refused with exit 1: it would start the normal app, which never ends.
- The window is hidden and sized to `--width` x `--height` (default 1280 x 720). `--present` picks the present mode;
  a benchmark defaults to Immediate. `--present-sync` presents in the submitting frame instead of one frame late
  (an A/B control, see frame-pipeline.md "Present").
- `--log <path>` attaches a JSON log sink before any subsystem logs (it is parsed first in `App::App`) and flushes
  it after teardown.

### Exit codes

| Code | Meaning |
|---|---|
| 0 | Clean run |
| 1 | Capture, benchmark write or scene load failed, a bad `--set` key, or a request refused at startup |
| 2 | Errors were logged, with or without `--log` (a shader that does not compile, a failed import) |
| 3 | Vulkan validation errors (`VulkanContext::ValidationErrorCount`): the run's numbers are void |
| 4 | Crash: assert, abort or unhandled exception (`CrashHandler::FatalExitCode`). The log also gives the commit memory left: near zero means the machine ran out, not that the faulting code is wrong |
| 5 | The scene names assets that do not exist or cannot be loaded (see [scene-ecs.md](scene-ecs.md) "Asset links"): void, raster and path tracer miss the same surfaces |

Validation errors are counted after `Close`, so teardown errors count. Code 1 wins over 3, 3 over 5, and 5
over 2; a crash ends the process with 4.

### Read-only sources

A harness run never writes under `assets/` (`AssetDatabase::SetSourcesReadOnly`). Imports still cook artifacts into
`Library/`, but no `.mat`, sidecar, baked map or extracted clip is written, refreshed or deleted. When an import owes such a
write (a missing or refreshed `.mat`, an embedded texture, a clip that is missing or no longer matches the source) it
logs a warning and drops the model's saved artifact key, so every later load imports the model again until one that
may write has. A file without a sidecar gets an id derived from its path, the same on every run. `--import` lifts the restriction,
for a project whose models were never imported.

`--default-settings` skips `<project>/.luth/render.json`, the editor's saved and git-ignored render settings; `--set` still applies.
`reference.ps1` passes it for every fixture of its samples project, so a saved fog or denoiser setting cannot move a closed form. The
test project keeps its own settings: they are part of its baselines.

### Settings order

Least to most explicit, so the most specific thing the caller typed wins:

1. The project's saved render settings (`<project>/.luth/render.json`, loaded with the project).
2. Harness determinism defaults (wind off unless `--wind on`).
3. `--half di|gi|refl|all` (naming any channel switches the others off), `--shade <N>`.
4. `--reference` (path-tracer oracle, below).
5. `--set <section>.<field>=<value>` render overrides, in order.

Scene overrides (`--set <entity>:<Component>.<field>=<value>` or `scene:environment.<field>`, resolved through the
component registry; see [scene-ecs.md](scene-ecs.md)) apply after the scene loads, before its assets stream. An
unknown key in either form is fatal, so a typo in a sweep cannot measure the default and report it as a result.

---

## ScreenshotHarness

- **Primary view.** The harness drives the primary view rather than queueing a second one: `RenderingSystem` runs
  per-frame lighting once against the primary camera, so a second view would render against state fit to another
  frustum. With no editor there is no competing viewport.
- **Camera.** `--camera ex,ey,ez,tx,ty,tz,fovDeg` wins, then the scene's active camera
  (`CameraSystem::ResolveView`, the same resolver the runtime and the editor Game panel use), then an auto-frame of
  the scene bounds. The capture aspect overrides the component's. `--near <m>` sets the near plane of
  `--camera` and of the `cut` / `move` events (default 0.05); a scene camera keeps its own. `--grid on` keeps the editor grid
  in the LDR output. If no camera and no geometry appear within
  600 frames with nothing loading the run fails (a first import may outlast 600 frames); a benchmark-only run falls back to a default camera (empty-scene benchmarks are valid).
- **Warmup.** `--frames N` (default 32) counts only frames rendered at the resolved camera, after streaming has
  settled: warmup holds at zero while any asset is loading, emissive map means are pending or bindless binds
  are in flight, plus three settle frames. Growing scene bounds restart it. At warmup start the frame seed sequence
  resets and the path tracer's accumulation epoch bumps, so A/B captures draw identical samples. `--spp N` holds the
  capture until the path-tracer accumulator reaches N samples instead.
- **Capture point.** `CaptureIfReady` runs on the main thread after the render stage, where
  `IEditorHooks::OnFrameRendered` and picking readback run. `Readback` copies through a one-shot staging buffer and
  hands the target back in the layout it ended the frame in, because the render graph's barrier solver does not see
  the copy.
- **Outputs.**

  | Flag | Output |
  |---|---|
  | `--shot <png>` | LDR display output, for human eyes |
  | `--hdr <pfm\|hdr>` | Linear scene colour in absolute nits; `--hdr-exposed` keeps the pre-exposed buffer the display transform receives. In path-trace mode the fp32 accumulator is read instead |
  | `--dump <NamedTexture>=<out>` | An engine texture (float, R8 or RGB10A2), with per-channel means logged. `.bin` keeps sign, alpha and precision (u32 w, u32 h, w*h*4 f32); `.hdr` is RGBE |
  | `--shade <N>` | Capture a debug `ShadeMode` (raw GI/DI/reflection channels) as linear HDR |
  | `--env <hdr>` | Environment HDR override (known sky for closed-form fixtures) |

- `ReadLdrTarget`, `ReadHdrTarget` and `WriteHdrFile` are static and shared with the control channel's `capture`
  method.

---

## Determinism

- Wind is off and volumetric fog is off by default (`--wind on` / `--fog on` opt back in; `--fog on` honours the
  saved setting rather than forcing it).
- `--time-step 0` (the default) freezes `Time`, so wind, gusts and film grain land identically. TAA jitter, ReSTIR
  and SVGF index on frame count, not seconds, so they still converge. A positive step advances time reproducibly;
  a negative one restores the wall clock.
- `--reference` switches to the path tracer with the firefly clamp off and a 256-bounce cap (far past where Russian
  roulette terminates), so nothing the realtime path clamps can cancel in a comparison. It applies before `--set`,
  so a depth-matched bake (`--set pathTrace.maxBounces=2`) still wins.
- Asset streaming during a sequence is an error.
- `HarnessRenderSettings` (`--set harness.<field>=<value>`) scales light sources one at a time (`sun`, `local`,
  `emissive`, `sky`), applies a global emitter `scale` with an `evOffset`, injects synthetic display-chain inputs
  (`inject`) and holds the light-slot and history-reset negative controls. It is never written to `render.json`.

---

## ImageMetrics

[`luth/source/luth/tools/ImageMetrics.h`](../../../luth/source/luth/tools/ImageMetrics.h)

- **Linear HDR only.** The tonemap clips a firefly to white in the test and the reference alike, so display-encoded
  images read near-zero error exactly where the noise is. PNGs are for looking at.
- **`Compare`** (`--compare <ref> --metrics <out.json>`): Rousselle relMSE, MSE, PSNR, p99 / p99.9 / max per-pixel
  relative error (the numbers that track sparkle), SSIM on Reinhard-tonemapped luminance (catches a denoiser that
  wins relMSE by smearing detail), and the mean-luminance pair as an exposure sanity check.
- **`Absolute`** (`--expect <luminance>`): scores against a value physics dictates (a white furnace returns 1)
  rather than another render that may share the same mistake. Reports signed mean relative error (the energy
  verdict), mean absolute relative error (catches cancelling errors) and p99.
- `--roi cx,cy,r` restricts every metric to a disc in UV with its radius in image heights. `--error-map <png>`
  writes log-scaled false-colour relative error. The JSON shape is shared with `FrameBenchmark` so one reader
  parses both.
- `--ldr-metrics <out.json>` scores the 8-bit display chain (neutrality, monotonicity, end code values) on a
  synthetic ramp injected with `--set harness.inject=N`.

---

## Sequences (`--sequence`)

After warmup, `--seq-frames N` (default 60) consecutive linear-HDR frames are scored. Frames before the first event
form the static window (per-pixel temporal noise); per-frame mean luminance measures the response to scripted
events. `--seq-post-taa` scores the image after TAA instead of scene colour.

- **Events** (`--seq-event <frame>:<kind>`, applied between frames so the response includes pipelining latency):
  `lights-off` / `lights-on`, `sun-off` / `sun-on`, `ev-up` / `ev-down` (3 stops), `disable:<tag>` /
  `enable:<tag>`, `cut:<ex,ey,ez,tx,ty,tz[,fov]>` (camera jump with a history cut), `move:<...>` (jump without one),
  `reset` (cut in place), `reset-scene` (`Scene::RequestHistoryReset`), `resize:<W>x<H>`, `scene:<path>`,
  `set:<assignment>`.
- **Recorded per frame:** the primary view's `ViewHistory` reset reasons, the scene probe run (with
  `harness.sceneProbe`), path-tracer sample counts, `exposure` (EV100 arrays: adapted, target, and what the
  pre-exposure stands for; auto adaptation needs `--time-step`), and a light-slot audit (renames and early reuse inside the
  quarantine, which break the identity ReSTIR history keys on).
- `--seq-dump <dir>` writes each frame as `frame_NNN.pfm` (from `--seq-dump-from`); `--seq-dump-ids <dir>` writes
  each frame's EntityID and depth buffers (`ids_NNN.bin`, `depth_NNN.bin`) for the culling gate.

---

## Scripts (`scripts/quality/`)

| Script | Does |
|---|---|
| `reference.ps1` | Baseline suite: closed-form and `--reference` path-tracer gates, by suite (fixtures, display, signal, contracts, history, fog, glass, area, materials, links, exposure, detail, cache, soak, temporal, scenes, geometry) |
| `furnace.ps1` | White-furnace raster-vs-path-tracer agreement; unoccluded fixtures gate, the roofed one is reported only |
| `bench_ab.ps1` | Interleaved A/B frame benchmark of a reference build against this checkout, waiting for an idle GPU per run |
| `sweep.ps1` | Ranks one render knob's values against a path-traced reference of the same scene |
| `make_*_fixtures.py` | Regenerate the reference, furnace, area, fog, glass and blend fixtures and their closed-form expectations |
| `make_cull_fixture.py` | Writes the far-culling fixture of the `geometry` suite: decals 0.5 and 1 mm off a wall, 250 m out |
| `seq_compare.py` | Per-frame relMSE between two `--seq-dump` runs (history-reset gates) |
| `ids_compare.py` | Per-pixel EntityID diff between two `--seq-dump-ids` runs (culling gate); depth tells a lost tie from missing geometry |
| `parity_ab.ps1` | Raster image parity of two builds on float captures, against the base build's own run-to-run floor |
| `test_gates.py` | Tests the gate scripts without a GPU: depth ties, and every suite on a LuthShot that dies each run |
| `exposure_meter.py` | The EV100 the auto-exposure meter must report for a capture, from an exact sort of its pixels |
| `detail.py` | Share of two path-traced references' fine texture detail that an image keeps |
| `shimmer.py` | Flicker of surface points through a slow camera turn (`--seq-dump`) |
| `mirror_board.py` | Reflects a scene in x and scores the render against the reflected original (winding gate) |
| `hdr_stats.py` | ROI statistics, peak value or a comparison of `--hdr` captures |
| `fit_ltc.py` | Fits the LTC table area lights use to the engine's GGX lobe |

### GPU-bound soak (`-Suites soak -Config Release`)

Bistro at 1080p with the small emissive triangles cut (`emissiveLights.minPowerLum=0.02`), which makes it GPU-bound,
repeated `-SoakRuns` times (4). It fails when the ReSTIR DI specular clamp removes more than 90% of the energy or any pixel
exceeds 1e7 nits: an exploding reservoir weight puts 99.99% into the clamp, a healthy frame's lone fireflies at most about
60%. Repeats matter: the half-resolution texel fault hit about two runs in three, was never seen in the first run of a new
build, and passed every single-capture gate. Not in the default suite list: a Debug build is CPU-bound and
would pass without testing anything, so any other config reports VOID.

The `cache` suite's cost rows read `n/a` in Debug for the same reason: the starved GPU clocks down and the passes measure
2.4 to 2.6 ms instead of 0.73 (Bistro, 1080p).

### Lost runs

A run that dies (device loss, crash) writes no image and no metrics. Its rows must read VOID: image statistics come back
as NaN, which passes no gate, and the exit code voids the row. A suite must neither stop at a lost run nor leave its rows
out. `test_gates.py` runs every suite against a stub that always dies; run it after editing `reference.ps1`.

### Repeatability

Warm-up start resets the seeds and every view history and clears the radiance cache, so two runs of one build normally
agree to a few pixels. (The cache kept what it traced while assets loaded: with sample models left to cook, captures of
`qa_history_a` differed by 7e-5 relMSE.) What is
left, measured on Bistro at 1280x720 (RTX 3080, driver 621.24):

- **Depth ties.** One to three pixels change owner between runs. The depth buffer is bit-identical.
- **Rounding.** After 120 frames 1 to 5% of the pixels differ by about one half-float step (relMSE up to 4e-7).
- **Ray results.** About 1 run in 20 starts from another state: scattered indirect samples differ in the first frame
  (2k to 79k pixels after the denoiser) and the image keeps that difference. The mean moves by 3e-6, but relMSE against a
  normal run reaches 0.025 through a few bright pixels. Over 98 runs the instances, materials, LODs, lights, alias table,
  seeds and TLAS contents were identical in normal and deviating runs, and the rate is the same with the radiance cache
  off, so the difference arises on the GPU. The exact cause is not known. Compare means over runs, or use
  `parity_ab.ps1`, before blaming a change.

The sealed-room fog row once flickered between 7e-5 and 1e-3. That was history from the load frames, traced before the
scene's acceleration structures existed; the warm-up reset removed it, and `harness.historyReset=0` brings it back.

### Measurement discipline

- A comparison is valid only if its control run does not move; if the control drifts, the run is void.
- Another LuthShot or Luthien on the machine competes for the GPU and voids a run; `bench_ab.ps1` waits for an idle
  GPU and discards runs that saw a foreign process start.
- Editor-contended numbers (control channel `gpu.timers`, the Profiler panel) are for iteration, not results.
- Exit codes 3, 4 and 5 void a run regardless of how the image looks.

### Asset-link gates (`-Suites links`)

A generated project (`make_link_fixtures.py`): a dead material, model and texture id and a truncated `.mat` each exit 5
with one error, a shader that does not compile exits 2 without `--log`, a first `--import` run waits for the materials it makes, a capture with a pending reimport leaves every
file under `assets/` untouched and the reimport pending, and 180k static emissive triangles add no
render-stage time.

### Material-import gates (`-Suites materials`)

Khronos sample models (`samples/assets/models/khronos`, CC-BY / CC0, `ATTRIBUTION.md`) scored on ROIs at 512x384:
factor x metal-rough map (a factor-0 probe zeroes the metallic debug view), tangent handedness (mirrored-UV tile
gradients), per-axis samplers, IOR and `KHR_materials_specular`, clearcoat, the emissive-strength ladder and the
alpha-cutoff edge in both tiers. `qa_blend_coverage` (make_blend_fixtures.py) is the closed form for blending: a black
panel of alpha a passes 1 - a of an emissive backdrop, raster and path tracer alike. `qa_uv_set` (make_uv_set_fixture.py)
reads one emissive map through UV0 and through UV1; both quads must glow alike.

Seven more boards run in both tiers under the uniform environment alone: mirrored instances (`NegativeScaleTest`),
vertex colour, texture encoding, `specularFactor` 0, a specular colour of 25 (F0 = 1), thin-walled and IOR 1 spheres, the base-colour tint of closed glass
and Beer-Lambert over block size and node scale. Each gate is a ratio on the board itself or the furnace bound (nothing
passive exceeds the sky), so none needs another renderer. Rows that fail document open engine bugs.

`mirror_board.py` reflects whole boards in x: cutout, blend and closed glass in raster, and the normal-map board under its
sun alone in both tiers. Raster and rays share the bitangent sign, so only the reflected original shows an error there.

The `glass` suite holds the one gate that needs another renderer. Its white furnace passes for any self-consistent
lobe, so the path tracer is also scored on rough closed spheres under an uneven sky against committed Cycles means
(`rough_glass_cycles.json`, `make_rough_glass_reference.py`). Cycles gains 5% (roughness 0.5) to 19% (roughness 1) in
its own furnace, so each mean is divided by that factor.
