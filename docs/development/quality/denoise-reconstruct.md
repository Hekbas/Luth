# Denoise and reconstruct

Measured 2026-12-11 on `feat/denoise-reconstruct` (#203), Debug build, validation layers on, RTX 3080. Regenerate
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
| GTAO temporal: AO CoV, spatial / temporal (AO view, TAA off) | 7.2x | >= 2x |
| GTAO temporal: 64-frame mean AO vs spatial only | 0.22 % | <= 1 % |

The TAA-on control differs least: the resolve's own `max(rgb, 0)` drops a NaN at its output, so only the 3x3
neighbourhood statistics carry it. A scene edit made after sequence frame N is scored at N + 2 (one render later
than a camera reset), so the switch and teleport references use the scene-carried reset. Post-TAA temporal CoV and the
reconstruct rows are unchanged from the baselines above.
