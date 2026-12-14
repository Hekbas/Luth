# Volumetrics

Measured 2026-12-10 on `feat/volumetrics` (#211), Debug build, validation layers on, RTX 3080. Regenerate with
`scripts/quality/reference.ps1 -Suites fog` (fixtures and closed-form expected images from `make_fog_fixtures.py`).
Every gate can fail; the controls show that it does.

## Closed forms (fidelity REPORT section 5, Phase 6: fog furnace within 5%)

Expected images are computed per pixel in Python, independently of the engine's media code. The path tracer runs
with `maxBounces 1` where the closed form is single scattering (a medium collision counts as a bounce).

| Fixture | Raster (gate 5%) | Path tracer (gate 2%) |
|---|---|---|
| Absorbing homogeneous medium before an emissive wall, `exp(-tau)` | 1.0007 | 0.9996 |
| Absorbing exponential height medium | 1.0036 | 1.0000 |
| Sun-only single scatter in a slab, sun transmittance included (g 0.6) | 0.9964 | 0.9999 |
| Control: phase sign flipped | 0.1105 (fails) | |
| Furnace: albedo 1 in a uniform sky (mean error vs 1.0) | -0.05% | +0.19% (all orders, emissive floor) |

The raster furnace is exact by construction: the sky term is unattenuated by the medium (the multiple-scatter
stand-in). With an emissive floor under the slab the raster reads 0.73: light from surfaces does not reach fog until
the radiance cache (Phase 4) is queried from the froxels.

## Visibility: cutout shafts and the sealed room

A 12 m roof with an alpha-cutout hole pattern under a high sun, black floor and walls, sky off. Raster against the
single-scatter path tracer:

| Gate | Value |
|---|---|
| Whole image raster/PT | 0.964 (relMSE 0.012, gate 10%) |
| Lit shaft ROI raster/PT | 1.053 (gate 10%) |
| Between shafts / in shaft (raster; PT 0) | 0.0023 (gate 0.05) |
| Control, solid roof: shaft ROI / cutout shaft ROI | 0.0016 (gate 0.10) |
| Sealed black room, fog only (on minus off) / same room without roof | 0.0012 (gate 0.002) |

Found by these gates: jittered froxel samples behind a wall lit the wall's own slice, and in mixed-depth columns the
whole froxel (between-shaft leak 5%, sealed room 0.8%). Each sample is now tested against the depth at its own pixel;
hidden samples spend no rays and leave the history untouched.

## Unchanged with fog off

`fixtures, display, signal, contracts, history, temporal` against the same suites on unmodified main: every row equal
except records explained here.

- Fog relight control 5.3e-4 -> 1.9e-2: the history fixtures now carry a scene medium, so fog is in the image.
- DI default pipeline vs loop: equal to main (1.0061) on the final run; one run read 0.979, a warm-up transient
  (branch and main are bit-identical at 160 frames). At 160 frames both read 0.938 of the loop: the default DI
  pipeline drifts darker with time on main too (follow-up, not this effort).
- Bistro temporal crashed on the main baseline run and passed on the branch (0.308).

## Cost (REPORT exit: at most 1.5 ms and 50 MB per view)

Sponza at 2560x1440, `--bench` 200 frames under the shared GPU lock (no other capture running before or after),
Debug build, per-pass GPU timers:

| | Fog chain GPU ms | Frame GPU span, fog on minus off | Fog memory per view |
|---|---|---|---|
| Main (High 240x135x192 + CSM) | 2.31 + 2.66 CSM passes = 4.97 | +4.19 ms | 199 MB atlases + 64 MB cascades |
| Branch (High 160x90x128) | 1.05 (inject 0.82, composite 0.12, resolve 0.06, integrate 0.05) | +0.32 ms (async overlap) | 44 MB (3 atlases) |

## Scene and temporal

Sponza (Test_v3.7.3) with a homogeneous slab (extinction 0.02/m, 25 m deep, albedo 0.9, g 0.5), 480x270, raster
against the path tracer at 2048 spp:

| | raster / PT |
|---|---|
| Whole image, fog off | 1.042 (the known effort-3 residual) |
| Whole image, fog on | 1.133 |
| Fog-only (on minus off), sky only | 1.46 |
| Fog-only, sky only, sky ray attenuated by the medium (tested, not kept) | 0.65 |
| Sun only, fog on / off | 0.872 / 0.956 |

The scene gap is the sky term. The raster's sky ray is unattenuated by the medium, the stand-in for multiple
scattering: exact in the albedo-1 furnace, too bright in a deep courtyard where the scattered light ends on walls
(+46%). Attenuating it (exact single scattering) misses by the same log error the other way and breaks the furnace,
so the furnace-exact form stays. The fix is surface and multiple-scatter radiance in fog, the radiance cache's fog
probe volume (`world-space-lighting`). Sun-only: the raster has no sun multiple scattering in fog and keeps
unattenuated light paths at surfaces; both are recorded, not gated.

Static Sponza sequence (960x540, 60 frames), per-pixel temporal CoV: fog on 0.149 (p95 0.328), fog off 0.207 (p95
0.800). The stochastic inject (one ray per term per froxel per frame) is not visible as added noise after the temporal
filter; the CoV is relative, so the extra fog signal also lowers it. Main's fog (15x scatter, 0.1/m everywhere) read
0.003 because fog covered the image; it is not a like-for-like reference. History gates (fog relight) stay
bit-exact.
