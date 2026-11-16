# Geometry scale

Measured 2026-12-10 on `feat/geometry-scale` (#189) rebased on v3.21.0 (gates re-run on v3.25.0), RTX 3080. Gates:
`scripts/quality/reference.ps1 -Suites geometry` (Release; add `-RefExe/-RefRoot/-RefProject` for the parity rows),
contracts / history / fog in Debug with validation layers on; benchmarks `scripts/quality/bench_ab.ps1`. Every gate
has a control that must fail, and each control does. Test content: a private copy of `Test_v3.7.3` per build (the
model artifact bump to V8 makes two builds re-import each other's library).

## Culling correctness: zero false occlusion

A 48-frame camera path per scene (out through occluders, then back with the view swung round, so the early pass draws
last frame's set from a different place), 960x540, the EntityID buffer of every frame compared run against run.
Culling keeps or drops a whole draw item and the EntityID is per item, so a pixel whose frustum-run instance is absent
from the occlusion frame is a false occlusion (gate: 0). A pixel traded between two instances that are both still drawn
is an exact-depth seam tie; those are counted apart (gate: at most 1e-6 of pixels, all within one pixel of the owner).
An instance a pixel or so large can lose its every pixel to such a tie; it counts as one, under the same cap, when the
depth there is bit-identical in both runs.

| Scene | False occlusion (seam trades) | Control: HZB biased 25 % nearer | GPU path (frustum) vs per-object path | Main-list draws, occlusion / frustum / items |
|---|---|---|---|---|
| Sponza | 0 px (0) | 5.38 M px | 5 px (worst frame 1) | 197 / 265 / 444 |
| Bistro | 0 px (0-2) | 8.70 M px | 163 px (worst frame 17) | 1,005 / 2,699 / 2,906 |

- The GPU-vs-per-object comparison runs different code (box frustum test, compaction, bucket draws against the
  per-object sphere test and loop), so a bug both culled runs share cannot cancel. Its residue is exact-depth ties that
  bucket order resolves differently (gate: at most 5e-5 of pixels and 64 in any frame).
- Two bugs this gate caught on the way: a `WaveActiveCountBits` called from a lane-0 branch (most draws lost), and a
  screen rect one pixel short of what the rasterizer covers at silhouettes (single false-culled pixels on Bistro; the
  rect is now padded by a pixel). The compaction then moved to a shared-memory scan with no subgroup assumption.
- Seam trades: Bistro shows 0 or 2 depending on the run: single pixels on the shared edge of two adjacent instances
  (each loses one pixel to the other, in frames 1-3 of the path), only under auto LOD (0 with `forceLod=0`), while two
  frustum-only runs in one session are bit-identical. The early/late prepass split reorders exact-depth ties; the
  precise tie mechanism at that edge is not pinned down. The sequences warm up 48 frames.

## LOD error and raster == RT

| Scene | Auto vs LOD 0: px beyond 1 px | Control: forced LOD 2 | Main triangles, auto / LOD 0 | Lit relMSE (recorded) |
|---|---|---|---|---|
| Sponza | 0.0008 % | 0.37 % | 0.717 (2.28 M / 3.18 M) | 0.0005 |
| Dimitrescu | 0.0013 % | 7.6 % | 0.841 (1.15 M / 1.37 M) | 0.0003 |
| Bistro | 0.014 % | 0.63 % | 0.626 (1.67 M / 2.66 M) | 0.010 |

Scored on the EntityID buffer with a 3x3 tolerance: a projected error of at most one pixel may move a silhouette by a
pixel, no further (gate 0.05 %). The lit image is recorded, not gated: any geometry change reshuffles the ReSTIR/TAA
noise realization, and on Bistro the relMSE sits entirely on 1-px silhouettes of bollards, grilles and foliage.

Raster == RT under LOD: a sun-lit sphere forced to its coarsest LOD keeps 0.957 of the LOD 0 lit luminance when the TLAS
follows raster; pinning the TLAS to LOD 0 (the smooth sphere lies outside the facets, so every sun ray from the lit side
hits it) drops it to 0.186 (gate 1 +/- 0.10, control <= 0.5).

## Parity with v3.20.0 / v3.21.0 at LOD 0

| Scene | LOD 0 vs reference relMSE | lum ratio | Control forced LOD 2 | Reference +1 frame (floor, recorded) |
|---|---|---|---|---|
| Sponza | 0.00019 | 1.0047 | 0.0049 | 0.0097 |
| Dimitrescu | 0.00036 | 1.0022 | 0.19 | 0.59 |
| Bistro | 0.00008 | 1.0026 | 0.28 | 0.53 |

Against v3.21.0 (the merge base); the same gate passed against v3.20.0 before the rebase (0.00014-0.00042). The cook
reorders triangles (BVH and per-primitive coverage hash), so some noise realizations move; the one-frame floor is
dominated by sparse specular sparkles, so the gate is fixed: relMSE <= 1e-3 and luminance within 1 %.

## VRAM

| Case | Result |
|---|---|
| Bistro device-local usage (ledger, `VK_EXT_memory_budget`) | 2760 MB of a 9216 MB budget (OS budget 9283 MB): textures 830 MB, BLAS 211 MB, geometry pool 384 MB (153 MB used) |
| 256 MB texture budget | 256.0 MB, 62 textures capped, 474 mips skipped |

## Benchmarks: v3.21.0 against this branch

`bench_ab.ps1`, Release, 1920x1080, wind off, 200 frames, 3 interleaved repeats per configuration (medians), each run
on an idle GPU under the shared bench lock (contaminated runs retried), 0 pipeline-cache restarts. "Raster geometry" is
prepass + slim G-buffer + forward + cull + HZB passes.

| Scene | Config | GPU span ms | Raster geometry ms | Forward ms | Slim ms | TLAS build ms |
|---|---|---|---|---|---|---|
| Sponza | v3.21.0 | 16.73 | 2.29 | 1.24 | 0.78 | 1.55 |
| Sponza | this branch | 16.16 | 1.78 | 1.02 | 0.53 | 1.28 |
| Sponza | LOD off | 16.28 | 2.00 | 1.12 | 0.60 | 1.28 |
| Sponza | occlusion off | 16.03 | 1.78 | 1.03 | 0.54 | 1.29 |
| Bistro | v3.21.0 | 16.14 | 2.16 | 1.06 | 0.74 | 0 |
| Bistro | this branch | 15.58 | 1.54 | 0.84 | 0.45 | 0 |
| Bistro | LOD off | 16.79 | 1.79 | 0.98 | 0.50 | 0 |
| Bistro | occlusion off | 16.75 | 1.68 | 0.91 | 0.51 | 0 |

Raster geometry -22 % (Sponza) and -29 % (Bistro); GPU frame -3.4 % and -3.5 % (RT and denoising dominate the frame).
Sponza's TLAS build drops 0.27 ms (the BVH over coarser LODs). GPU frame spans of the ablations vary by about 1 ms run to
run on Bistro; the raster-geometry column is the stable comparison.

| Scene | Primitives submitted (all graphics passes), per-object path / this branch | Instances drawn by slim + forward (of items) | Main-list triangles, LOD off / on |
|---|---|---|---|
| Sponza | 10.9 M / 7.43 M | 180 of 444 | 3.19 M / 2.47 M |
| Bistro | 11.1 M / 5.74 M | 901 of 2,906 | 2.63 M / 1.91 M |

Memory (ledger): Sponza 4.3 GB device-local with 753 MB of BLAS (LOD BLASes add up to ~0.9x of LOD 0's triangles; the
Sponza curtains alone are 2 M wind triangles), Bistro 2.8 GB with 211 MB. BLAS compaction is the first follow-up.

## Forward+ vs deferred (decision 9)

Measured: the forward pass costs 1.02 ms (Sponza) and 0.84 ms (Bistro) after culling and LOD; with an unlit fragment
(material decode only, `--shade 1`) 0.58 and 0.47 ms. A deferred resolve would remove that raster-and-decode share
(about 0.5 ms, 3 % of the frame) but add albedo, metalness and emissive targets to the slim G-buffer write (the slim
pass already costs 0.45-0.53 ms and would grow by its bandwidth) and a full-screen resolve for the 0.37-0.44 ms of
lighting that remains. The net is at most a few tenths of a millisecond, against rewriting the forward composite,
graph-material permutations and the transparent path. **Decision: keep forward+ over the slim G-buffer.** Revisit when
effort 6 (NRD, temporal upscaler) needs more G-buffer channels, or when geometry density makes the second opaque raster
pass a measurable share again.


## Unchanged

Contracts (furnace layers, DI estimator 1.006, spot shadows, light slots), history (every transition bit-exact, every
control fails) and the v3.21.0 fog suite pass in Debug with validation on. The editor (MCP smoke): Bistro in the scene
view, occlusion toggled live from the new Render > Geometry tab, Game panel open as a second view, 0 validation errors.

Two of these gates flake on `main` itself, so a single failure is not a regression: the DI estimator lands on
1.006-1.012 run to run (the gate is 1 +/- 0.01), and "fog relight: transition == reset" failed once on v3.24.0's own
build (0.00507) and once on this branch (0.00506), then passed on the final run.
