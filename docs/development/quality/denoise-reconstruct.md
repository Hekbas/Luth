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
