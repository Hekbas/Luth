# DI temporal drift (SVGF energy)

Measured 2026-12-10 on `fix/di-temporal-drift` (#192), Debug build, validation layers on, RTX 3080. Regenerate with
`scripts/quality/reference.ps1 -Suites contracts` (the long-horizon and energy rows) plus `fixtures, history,
temporal, scenes` for the unchanged checks.

## The drift was two things

On `qa_di_lights` the default direct-lighting pipeline read 1.006 of the exhaustive light loop at frame 48 and 0.938
at frame 160, while the raw ReSTIR DI estimator time-averages to 1.000.

- **A steady loss in SVGF.** The a-trous luminance edge-stop took its sigma from the center pixel's variance only.
  Variance grows with the signal, so a bright pixel's wide sigma averaged in its dim neighbours while their narrow
  sigma refused it back: the gather deleted energy at every highlight. Paired against the same run with the
  denoiser off (same seeds), SVGF kept 0.941 of the DI and 0.873 of the GI. Ablations: no luminance stop 0.989,
  no temporal accumulation still 0.962, anti-firefly and confidence knobs inert; the loss sat in the brightest 10%
  of pixels (top 1%: 0.88).
- **ReSTIR's image-wide swing.** The raw estimator's per-frame image mean wanders by several percent over ~100-frame
  periods (sd 0.7% full-res, 2.4% half-res), the same in every run because the seeds are deterministic. Frames 48
  and 160 were two points on that swing on top of the steady loss. It is correlation from temporal and spatial
  reuse, not bias: the time average is 1.000.

The spec clamp and boiling filter cost 0.3% at half resolution.

## Fix

The luminance edge-stop uses the smaller of the pair's variances (the center's 3x3-prefiltered, the neighbour's
raw). Both sides then accept or refuse each other at the same threshold.

| Variant (qa_di_lights, 300 frames, 64-frame average) | DI energy | GI energy | DI CoV | Sponza CoV | DI relMSE |
|---|---|---|---|---|---|
| Center only (before) | 0.942 | 0.873 | 0.0324 | 0.207 | 0.0081 |
| **min(prefiltered center, raw neighbour)** | **1.004** | **0.987** | 0.0374 | 0.231 | **0.0071** |
| min(raw, raw), exactly symmetric | 0.993 | 0.920 | 0.0372 | 0.244 | 0.0060 |
| min of prefiltered both sides | 0.994 | 0.922 | 0.0358 | 0.219 | 0.0067 |
| Geometric mean of the two | 1.001 | 0.952 | 0.0341 | 0.213 | 0.0090 |

Energy is the denoised image over the denoiser-off image on the same seeds (GI: the GI share only). Exact symmetry
is not exact conservation: each pixel still normalizes its own gather, so a peak with fewer similar neighbours
leaks a little; the prefiltered center side offsets that. The larger of the two variances lets a firefly's variance
open every neighbour to it and smears it into blotches (DI relMSE 0.0548). Per-frame error against the loop at
frames 100, 200 and 300: before 0.0081 / 0.0085 / 0.0100, after 0.0084 / 0.0085 / 0.0115.

The cost is firefly suppression: a lone hot pixel used to lose its energy to its neighbours and now keeps it, so
static per-pixel temporal CoV rises 6-12% on the reference scenes. Raising `phiColor` buys it back (20: DI CoV
0.0332) with more blur; the defaults are unchanged.

## Gates

| Row (contracts suite) | Before | After | Gate |
|---|---|---|---|
| DI default pipeline vs loop, 512-frame average after 64 warm-up | 0.930 | 0.998 | 1 +/- 0.03 |
| DI denoise energy, SVGF on / off, same seeds | 0.941 | 1.007 | 1 +/- 0.01 |
| GI denoise energy, GI share, SVGF on / off | 0.872 | 0.984 | 1 +/- 0.03 |
| DI estimator, time-averaged (unchanged) | 1.0060 | 1.0060 | 1 +/- 0.01 |

## Other suites against main

- Fixtures, from the restored GI energy: white sphere -2.06% -> -1.54% (now passes), metal r70 / r100 -2.46% ->
  -2.25%, sealed boxes -7.9% / -23.3% / -63.0% -> -3.4% (now passes) / -18.0% / -59.6%.
- History: every transition row unchanged; every negative control still caught.
- Temporal CoV (static, mean): Sponza 0.207 -> 0.231, Dimitrescu 0.359 -> 0.381, Bistro 0.308 -> 0.333.
- Scenes, raster / PT mean (old shader run the same day): Sponza 1.047 -> 1.067, Dimitrescu 1.817 -> 1.860, Bistro
  0.886 -> 0.877; relMSE 0.018 -> 0.019, 1.34 -> 1.37, 0.176 -> 0.193. Sponza and Dimitrescu already overshoot the
  PT from errors this does not touch (no multi-bounce cache, sky-only Sponza 1.06 -> 1.09), so restoring the GI
  energy moves them further off; the closed-form fixtures, where nothing compensates, all moved toward the truth.

## Found along the way

- A sharp specular highlight on the tall box in `qa_di_lights` reads 0.85 of the loop in its 60x60 cell in the raw
  estimator too (300-frame average), compensated elsewhere in the image. Not the denoiser; follow-up.
