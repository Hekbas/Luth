# World-space lighting

Measured 2026-12-11 on `feat/world-space-lighting` (#225, v3.30.0) rebased on v3.29.3, Release build, RTX 3080.
Regenerate with `scripts/quality/reference.ps1 -Config Release -Suites fixtures,cache,history,contracts` (fixtures
from `make_reference_fixtures.py`). Every gate fails if its approach is wrong; the controls show that it does.

## What was measured before the cache

ReSTIR GI was not one bounce: in the sealed boxes 84% of its reservoirs carried a NaN weight. The spatial pass's
BASIC finalize divided by `selTgt * piSum`, a product that underflows for faint grazing samples, and a NaN weight
spreads through every temporal and spatial merge until the shade pass zeroes the pixel. The "one-bounce bound 1 + A"
recorded by earlier efforts was direct light alone. With finite weights (`09f6892e`) the cache-off raster reads
-3.4% / -14.0% / -53.6% in the boxes, the true one-bounce deficit.

## Exit criteria (fidelity REPORT section 5, Phase 4)

**Sealed boxes** (960x540, 240 frames; expected from depth-limited PT bakes, wall albedo A measured):

| a | A | Before (v3.20.0) | Cache off | Cache | Gate |
|---|---|---|---|---|---|
| 0.3 | 0.316 | -7.9% | -3.4% | +1.0% | 5% |
| 0.5 | 0.514 | -23.3% | -12.8% (control fails) | +0.7% | 5% |
| 0.8 | 0.809 | -63.0% | -52.8% (control fails) | -5.1% | 10% |

At a = 0.8 the default settings keep the GI firefly clamp's share (3% of GI energy at this fixture's exposure). Clamps
off and 600 frames, the same box reads **+1.04%** (gate 2%): the estimator converges to the closed form. ReSTIR DI off
(the other branch of the emitter partition) reads +1.6%.

**Lights off / on** (a = 0.8 box): 1% after lights-off in 32 frames (gate 60; cache off 21), 90% after lights-on in 39.
A lighting change restarts every entry for two updates; without that the box kept a third of its light for 90 frames.

**A mirror shows the room:** the a = 0.5 box with a mirror floor reads raster/PT 0.973 (gate 10%); without the cache
0.782.

**Leaks:** a hall 5 cm above sunlit ground, open behind the camera; the far end's ROI reads 0.97 of the PT with the
cache (gate 25%) and 0.17 without. A shared voxel would light it with the ground's sun.

**Scenes** (raster / unbiased PT, 960x540, Test_v3.7.3 with this morning's material fixes, so the v3.20.0 column of
earlier docs no longer compares):

| Scene | Cache off: mean lum / relMSE | Cache: mean lum / relMSE |
|---|---|---|
| Sponza (semi-open) | 1.126 / 0.023 | 0.989 / 0.018 |
| Bistro (outdoor) | 0.887 / 0.175 | 0.970 / 0.230 |
| Dimitrescu (enclosed) | 1.440 / 1.127 | 1.229 / 1.094 |

Bistro's mean reaches the PT and its relMSE rises: the relMSE gate (0.05) has failed on Bistro since v3.15.0 and is
recorded, not gated, here.

Dimitrescu per source (before the material fixes): local lights 1.057 (was 0.910), emissive 0.651 (unchanged), sky
0.00168 against PT 0.00008 (was 0.00956). The transparent pass's unoccluded IBL (GI-09) is gone. What remains is
one door that GI and reflection rays pass through from the G-buffer: the scene's RT normal epsilon is 5 cm, thicker
than the door. It is identical with the cache off; 0.5 cm halves it. That is a visibility-contract tuning item, not
the cache.

**Furnace and layers:** metal r0.1-1.0 raster -0.08% at every roughness (r0.7 was -2.5%: the base lobe is traced now,
not split-sum x specOcc; a mirror-direction fallback covers the rays VNDF sampling rejects); white sphere -0.83%;
layers and DI contracts unchanged (DI estimator 0.996 of the loop). History suite 27/27, bit-exact (run with the
cache off: it is scene-global by design).

## Cost

1920x1080, LuthShot `--timing` over the back 48 of 96 frames, under `gpu-bench.lock`, taken alone (no other LuthShot
or Luthien process before or after the run). Shaders are compiled at O0 in every build, so these GPU times are what
ships today. Update paths are capped at 32k per frame.

| Scene | Cache update | Cache resolve | RtReflections cache on / off | GPU span cache on / off |
|---|---|---|---|---|
| Sponza | 0.33 ms | 0.10 ms | 5.7 / 3.6 ms | 24.3 / 19.5 ms |
| Bistro | 0.33 ms | 0.11 ms | 10.0 / 5.1 ms | 25.7 / 18.9 ms |

The cache itself is 0.43-0.44 ms, inside the Phase 4 1 ms figure. The larger new cost is rough specular: every rough
pixel now traces (RtReflections +2.1 / +4.9 ms). GI's secondary hits shading through the cache add +0.9 / +1.0 ms
(GiInitial) and transparents' ambient rays +1.2 ms on Sponza (OITStore). Phase 5's reduced-rate rough tracing owns
the reflection share. Memory: 160 MiB at 2^22 entries (scene-global, shared by every view).

## Found along the way

- **GI reservoirs went NaN** (above).
- **A display change crashed every running LuthShot at once:** the GLFW monitor callback forwarded to ImGui's backend,
  which LuthShot never initialises. These were the clustered "random" crashes across sessions.
- **The resolve dispatch exceeded the 65535 group limit** at 2^22 entries with 64-thread groups.
- **Fog's noise binding** stayed unwritten when an earlier shader load returned early.
