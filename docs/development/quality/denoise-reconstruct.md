# Denoise and reconstruct

Measured 2026-12-11 on `feat/denoise-reconstruct` (#226), Debug build, validation layers on, RTX 3080. Regenerate
with `scripts/quality/reference.ps1 -Suites reconstruct,temporal`. Every gate can fail; the controls show that it does.

## Harness metrics

| Gate | Value | Target |
|---|---|---|
| Motion vectors, static view, jitter on (max \|mv\|, px) | 7.2e-6 | < 1e-3 |
| Control: previous jitter left in the motion vector | 0.375 | > 0.05 |
| `--accumulate 64` (Halton 64, TAA off), two runs, relMSE | 9.9e-10 | <= 1e-6 |
| Ghost metric against itself (frames) | 0 | 0 |
| Ghost, camera move on `qa_history_a`, TAA (frames over relMSE 0.01) | 6 | record |
| Control: TAA history unclamped (`harness.taaNoClip=1`) | 11 | >= 8 |

Ghost frames count frames after the event whose ROI luminance relMSE against a hard-cut reference stays at or above
the threshold (`scripts/quality/ghost.py`).

## Temporal baselines

Per-pixel coefficient of variation over the captured sequence, mean (p95). `post` reads the image after the TAA
resolve (`--seq-post-taa`); `nojitter` reads pre-TAA scene color with projection jitter off, so it isolates the
shading noise the denoisers leave behind.

| Scene | post-TAA | pre-TAA, jitter off |
|---|---|---|
| Sponza | 0.109 (0.326) | 0.235 (0.669) |
| Dimitrescu | 0.245 (0.829) | 0.265 (1.116) |
| Bistro | 0.069 (0.228) | 0.180 (0.729) |

## History hygiene (`-Suites history`)

| Gate | Value | Target |
|---|---|---|
| Finite scrub, TAA on: NaN / +Inf block == zero block (LDR, post-TAA HDR) | 0 / 8.1e-8 | <= 1e-6 |
| Finite scrub, TAA off: NaN / +Inf block == zero block (LDR) | 2.3e-9 / 2.3e-9 | <= 1e-6 |
| Finite scrub, path tracer: NaN / +Inf block == zero block | 2.4e-8 / 0 | <= 1e-6 |
| Controls, scrub off: TAA on / TAA off / path tracer | 3.0e-4 / 0.98 / 2e10 | >= 1e-5 |
| Teleport: ghost frames on the moved object, marked / unmarked (control) | 0 / 7 | <= 1 / >= 3 |
| Teleport: jump-frame max motion, marked / unmarked (control), px | 4.8e-5 / 115 | < 1e-3 / > 0.1 |
| Camera switch == scene-carried reset at destination / control, no reset | 0 / 0.023 | <= 1e-6 / >= 1e-5 |
| Camera cut, AO view: transition == reset / control, GTAO keeps history | 0 / 3.3e-4 | <= 1e-6 / >= 1e-5 |
| GTAO temporal: AO CoV, spatial / temporal (AO view, TAA off) | 5.5x | >= 2x |
| GTAO temporal: 64-frame mean AO vs spatial only | 0.22 % | <= 1 % |
| GTAO temporal: lag behind a moved occluder / control, the move ignored, frames | 2 / 16 | <= 3 / >= 8 |

The TAA-on control differs least: the resolve's own `max(rgb, 0)` drops a NaN at its output, so only the 3x3
neighbourhood statistics carry it. A scene edit made after sequence frame N is scored at N + 2 (one render later
than a camera reset), so the switch and teleport references use the scene-carried reset. Post-TAA temporal CoV and the
reconstruct rows are unchanged from the baselines above.

The AO follows a moved occluder by dropping samples where its mean change over 5x5 texels stands out from the spread. That
costs some smoothing (the CoV ratio was 7.2) and 0.06 ms at 1080p on Sponza, Release (0.02 to 0.08).

## Denoiser inputs (`-Suites denoise`)

Measured 2026-12-13. The denoisers read what `denoise_inputs.py` scores: the packed guides against the slim G-buffer and
against the geometry of a closed 4 m box seen from its centre, the hit distances against the cosine-weighted mean distance
from each wall point to the box.

| Gate | Value | Target |
|---|---|---|
| Packed normal vs slim normal (helmet, 10 % of the normals face -z) | 0.13 degrees | < 0.5 |
| Packed roughness vs slim roughness (0.06 to 1) | 0.0010 | <= 1/255 |
| View Z in the box, relative | 4.5e-5 | < 1e-3 |
| GI hit distance / closed form (worst of 16 tiles) | 1.018 (0.10 off) | 1 +/- 0.05 (0.2) |
| DI hit distance / closed form (worst of 16 tiles) | 1.014 (0.13 off) | 1 +/- 0.05 (0.2) |
| For comparison: the distance from the camera instead | 0.877 (0.34 off) | fails both |

Moving the confidence out of the radiance alpha changed no bit of SVGF's output (AO change test off): 35 post-TAA frames and scene-colour
captures of `qa_history_a` and `qa_di_lights` (half and full resolution, denoisers off, and a run with a camera move, a
jump and a light switch) equal the build before it. With `confidenceScale` 0 none of them does. Sponza, Dimitrescu and the
helmet stay within the difference between two runs of one build (1e-11, 9e-5, 5e-6 relMSE).

## Upscaler (`-Suites reconstruct`)

Measured 2026-12-13, RTX 3080, 960x540 output, against `--accumulate 64` at the output extent (same scene, TAA off).
Energy is the mean of what the resolve puts out over the mean of what it was given, 48 frames.

| Scene | Native relMSE (Legacy) | Quality relMSE | Native CoV (Legacy) | Quality CoV / Native | Energy, Native | Energy, Quality |
|---|---|---|---|---|---|---|
| smoke_helmet | 1.6e-4 (1.3e-3) | 4.2e-4 | 0.0013 (0.0020) | 0.76 | 0.999 | 0.998 |
| Sponza | 2.3e-4 (5.6e-4) | 1.1e-3 | 0.070 (0.107) | 0.77 | 0.997 | 1.004 |
| Dimitrescu | 3.2e-3 (4.2e-3) | 1.4e-2 | 0.105 (0.235) | 0.81 | 0.981 | 0.976 |
| Bistro | 9.0e-3 (2.6e-2) | 1.9e-2 | 0.049 (0.088) | 0.70 | 0.997 | 0.992 |

Control without the highlight hold (`harness.taaNoHold=1`), Dimitrescu at Quality: 0.81.

- **Dimitrescu at Quality ends 10 % under the accumulated image.** 7 % of it is there before the upscaler runs: a few
  specular glints on the chandelier shade darker at a lower internal extent, also in a 64-phase accumulation at 640x360
  (0.909 of the 960x540 one). That belongs to the half-resolution specular path and its denoiser.
- **Mip offset 0 is the best of 0, -0.5 and -1** at Quality: relMSE 9.7e-4 / 1.1e-3 / 1.2e-3 on Sponza, 1.8e-2 / 1.9e-2 /
  2.0e-2 on Bistro, 1.6e-2 / 2.6e-2 / 8.5e-2 on Dimitrescu.
- A camera move without a reset ghosts for 8 frames (Legacy 6, history unclamped 14). With the reactive mask refracted
  content ghosts for 1 frame instead of 3.
- **relMSE hangs on few pixels.** On Bistro at Quality the 100 worst pixels, each one texel off the edge of a string light,
  carry 81 % of it.

A light 1.5 px wide crosses a wall at 1.5 px a frame (`qa_moving_light`). Energy more than 6 px behind it, worst frame, as a
share of its energy at rest:

| Preset | Left behind | Target |
|---|---|---|
| Native / Quality | 0.012 / 0.017 | <= 0.02 |
| Performance, from 20 frames after the start | 0.035 | <= 0.05 |
| Control: history unclamped | 2.0 | >= 0.2 |

The light keeps 0.76 (Native) and 0.91 (Quality) of its rest energy while it moves, Legacy 0.89.

At Performance that light is thinner than a texel: many frames miss it, so it blinks while it moves and keeps 4 % of its
energy. Where it rested it stays lit for as long as it used to go unsampled (about 10 frames).

### Moving camera

The camera travels sideways for 30 frames past bright, thin things: Dimitrescu at 2 cm a frame, Bistro at 1 cm and 0.2
degrees. relMSE inside the region against a 64-phase accumulation at the last pose, mean of three seeds (Release).

| Region | Legacy | Native | Quality | Limit, Native / Quality |
|---|---|---|---|---|
| Dimitrescu candles | 0.054 | 0.041 | 0.080 | Legacy / 2.25 x Legacy |
| Bistro bulb | 7.06 | 6.66 | 15.5 | Legacy / recorded |
| Bistro shop window, median pixel | 0.0079 | 0.0063 | 0.0089 | Legacy / 2.25 x Legacy |
| Dimitrescu, whole image | 0.0143 | 0.0076 | 0.0113 | recorded |
| Bistro, whole image | 0.285 | 0.404 | 0.422 | recorded |
| Control: motion ends no hold, candles | | 100 x Native | | >= 10 x Native |

- 2.25 is the pixel ratio at Quality: that many fewer samples per pixel and larger texels. Legacy runs at Native only.
- Bistro's whole image is worse than Legacy's because of a halo one texel wide around a few lamps: 400 pixels carry 97 % of it.
- **Thin glints dim while the camera moves.** Dimitrescu keeps 0.84 of the reference energy at Native and 0.67 at Quality
  (Legacy 0.94 in motion; at rest 0.99 and 0.90). Most of it is the chandelier, which is saturated on screen either way.
- At a tenth of the speed the candles read 0.036 (Legacy 0.047), three seeds each, one seed scattering by a factor of two.
- Against the path tracer at rest, Dimitrescu's raster mean is 0.918 of it with Native and 0.873 with Legacy (three seeds);
  relMSE is 0.27 against 0.22, carried by the glints Legacy loses.

## Cost and extents

Release, 2560x1440, present immediate, 200 frames, two runs each, no game running.

| | Sponza | Bistro |
|---|---|---|
| GPU span, Native | 36.4 / 36.7 ms | 69.6 / 72.2 ms |
| GPU span, Quality | 19.0 / 18.4 ms | 34.6 / 34.9 ms |
| TaaResolve, Jittered (Legacy) | 0.30 (0.18) ms | 0.29 (0.18) ms |
| Device-local memory, Native / Quality | 5266 / 4500 MB | 5270 / 4755 MB |

- LOD: with occlusion culling off, Native and Quality draw the same meshes (227 and 2315 draws; triangles equal on Sponza,
  4 of 2.49 M apart on Bistro).
- Picking returns the same entity at every preset. Changing preset, entering and leaving play, and switching between the
  Scene and Game panels log no validation errors.
