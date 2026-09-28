# Persistence slice

Measured 2026-12-10 on `feat/persistence-slice` (#186), Debug build, validation layers on, RTX 3080.
Regenerate with `scripts/quality/reference.ps1 -Suites history,contracts` (fixtures from `make_reference_fixtures.py`).
Every gate fails if its approach is wrong; the controls show that it does.

## How the history gates work

A transition must produce, from the reset frame on, exactly the frames a reset at the destination produces. Run A
warms up in state X and transitions at sequence frame 10; run B sits in the destination state and requests a reset
at frame 10 through the same carrier (camera cut flag for cuts, the scene's reset epoch for edits, a reload for a
scene switch). After the reset both runs share scene, seeds and frames since reset, so a history that survived the
reset carries X into run A and not into run B. Scored per pixel (relMSE) on the image the post chain reads, after
TAA. The renderer is bit-deterministic run to run (floor relMSE 0), so the equivalence gate is 1e-6 and every
control must exceed 1e-5.

## Exit criterion (fidelity REPORT section 5, Phase 3a): a camera cut resets every history within one frame

| Transition | A vs B after reset (gate 1e-6) | Control, no reset (must fail) |
|---|---|---|
| Camera cut | 0 (reset on the first frame after the cut) | 1.8e-2 |
| Relight (same geometry, new lights) | 0 | 5.8e-2 |
| Scene switch (same assets) | 0 | 1.8e-4 |
| GI half-res toggle (in-place realloc) | 0 | 1.1e-3 |
| Fog relight (`--fog on`) | 0 | 5.3e-4 (fog keeps history) |
| Resize | 0 | none: a resize recreates the whole view, so nothing can leak |

**Every channel obeys the reset.** On the relight, keeping one channel's history through the reset (harness
`historyIgnore`) is caught in each case: TAA 6.9e-4, ReSTIR DI 1.5e-3, ReSTIR GI 9.7e-3, SVGF DI 3.1e-2, SVGF DI
specular 4.6e-3, SVGF GI 5.6e-3, SVGF reflections 2.2e-4, fog 5.3e-4. The path tracer restarts its accumulation on
a reset in place (42 -> 1 samples); with its channel ignored it keeps accumulating (42 -> 43).

A scene switch first used for the per-channel controls showed nothing for SVGF: reloading the scene renumbers the
material slots, and SVGF's material-ID test rejected history by coincidence. The relight keeps every reprojection
test passing, so only the reset can drop history.

## What must not reset

- Six small camera moves, lights off and on, and an EV +3 step: 0 renders with a reset.
- Static view: 0 resets, temporal CoV 0.0122; resetting every render (control) raises it to 0.0353.
- No automatic teleport detection: editor navigation (a wheel step moves the camera by more than its distance to
  the focus at 60 fps) would trip any distance or angle threshold. Cuts are explicit.

## Scene-global resources

The harness probe stamps the frame number into a scene-global buffer once per frame. Its run of consecutive stamps
grows by exactly one every frame across a camera cut (43..56) and a resize (43..56), and restarts once after a
scene switch (46 -> 1..10): contents survive views, cuts and resizes, take one update per frame, and are zeroed on
a new scene. Validation-clean with the zero fill and stamp on the async-compute queue.

## Effort-3 leftovers

- **DI-off layout error.** With ReSTIR DI off LuthShot exited 3: SVGF's a-trous binds slim roughness for every
  channel but never declared the read, so the GI denoiser sampled it in COLOR_ATTACHMENT layout; DI's passes had
  been transitioning it first by luck. The a-trous pass now declares the read. Exit 0 with DI on and off.
- **Push constants "never set".** The DI, GI, reflection and path-tracer pipelines reserve a fixed 128 B range but
  pushed only their struct; `PushFixedRange` pushes the whole range zero-padded.
- **Light-slot gate.** The old gate compared PointB's light pool (0.052 vs static 0.042, control 0.083). It cannot
  discriminate by image: ReSTIR's bias-corrected reuse treats a renamed slot as an identity shift on the light
  index, which is unbiased; a rename only drops the pool's history. The gate now audits the engine's real slot
  assignment every frame on a 16-light grid with a light removed, re-added and a spare added a frame later:
  0 renames and 0 early reuses; a dense re-index control shows 15 renames, a no-quarantine control 1 early reuse.
  `LightSlotTable` is also unit-tested.
- **Inspector smoke (MCP).** Spot light Cast Shadows toggled through the ImGui checkbox: mean luminance 0.363 ->
  0.446 (shadow gone), validation 0. Radius 0.01 -> 1.5: 0.364 -> 0.426 (the sphere light outgrows the blocker).

## Unchanged

- Contracts: furnace layers, DI estimator 1.0060, spot shadows 0.000, all as before.
- Fixtures, display, signal: identical to v3.19.0 (raster furnace -2.46% at r 0.7-1.0 and sealed boxes are the
  known `world-space-lighting` / `denoise-reconstruct` targets).
