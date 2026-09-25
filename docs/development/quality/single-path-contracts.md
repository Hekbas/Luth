# Single-path contracts

Measured 2026-12-10 on `refactor/single-path-contracts` (#183), Debug build, validation layers on, RTX 3080.
Regenerate with `scripts/quality/reference.ps1` (the `contracts` suite is new; fixtures from
`make_reference_fixtures.py`). Every gate fails if its approach is wrong; the controls show that it can.

## Why the raster and the path tracer disagreed

The signal-correctness reading (raster carries extra specular that does not scale with albedo) did not hold.
Per-source isolation and term toggles found these causes instead:

| Scene | Before | Cause | After |
|---|---|---|---|
| Sponza | 1.66 | The PT shaded alpha-blended decals (force-opaque in the TLAS) as opaque metal | 1.05, relMSE 0.018 |
| Dimitrescu | 2.60 | Sky in a sealed hall: unoccluded IBL at reflection hits and in the transparent pass; ReSTIR DI returned 0.37 of the local direct light | 1.78 (see below) |
| Bistro | 1.01 | Unoccluded IBL at GI hits stood in for multi-bounce sky | 0.89 (see below) |

**Dimitrescu, per source (raster / PT, 128 spp):** local lights 0.94, emissive 0.87, sun absent. Sky: raster
0.0093 against PT 0.0001. The transparent pass's unoccluded IBL is 0.0078 of that 0.0093 (measured by removing
the term); without it the scene sits near 1.10. That term is GI-09, fixed by `world-space-lighting` (Phase 4).

**Bistro:** raster sky-only (0.2736) now equals a two-bounce PT (0.2720); the 8-bounce PT is 0.3015. The old raster
matched only because unoccluded irradiance at GI hits faked the deeper bounces, the same term that leaked light
into Dimitrescu. The deeper bounces are the radiance cache's (Phase 4). The PT itself matches v3.18.0's within
0.1% (0.3877 vs 0.3872).

## Exit criteria (fidelity REPORT section 5, Phase 2)

**1. Energy-conserving BSDF on every path.** Furnace: sphere in a uniform white environment (Le = 1).

| Roughness | 0.1 | 0.3 | 0.5 | 0.7 | 1.0 |
|---|---|---|---|---|---|
| PT metal, before | -16.0% | -21.9% | -31.3% | -43.5% | -62.8% |
| PT metal, after (gate 2%) | +0.03% | -0.03% | -0.10% | -0.10% | -0.39% |
| Raster metal, before | -0.9% | -7.5% | -22.1% | -37.8% | -63.6% |
| Raster metal, after | -0.07% | -0.07% | -0.46% | -2.46% | -2.46% |
| Black dielectric raster / PT, before | 1.37 | 1.35 | 1.22 | 1.13 | 0.98 |
| Black dielectric raster / PT, after | 0.995 | 1.002 | 1.001 | 0.978 | 0.981 |

The raster's remaining -2.5% at high roughness (and -2.1% on the white dielectric) is ReSTIR GI's half-resolution
upscale and SVGF: with GI off the same sphere reads -0.13%. That belongs to `denoise-reconstruct` (Phase 5).

**2. Layers match the PT** (raster / PT, gate 2%, and the worst NoV ring, gate 3%):

| Sphere | Mean | Worst ring |
|---|---|---|
| Metal F0 0.5, r 0.5 | 1.0024 | 0.06% |
| Clear coat over base | 0.9977 | 0.77% |
| Sheen | 1.0014 | 0.90% |
| Metal r 0.1 / r 1.0 | 1.0018 / 1.0055 | 0.14% / 0.42% |

**3. DI through the G-buffer route is unbiased.** `qa_di_lights`, point and spot lights, time-averaged over a
static window against the exhaustive shadowed cluster loop: estimator 1.0082 (gate 1%, relMSE 0.0065); default
pipeline with denoisers 1.0061 (recorded). Before: SVGF's firefly clamp removed 46% of Dimitrescu's DI, spatial
visibility reuse 12%. Five spatial neighbours biased the chained estimate by -1.3%; two are unbiased.

**4. One visibility entry, one light record.** A spot light behind a blocker leaves the floor, a quad and the fog
at 0.000 of their unshadowed value (gate 5%); `castShadows` off lights all three.

**5. Light-slot stability.** Removing and re-adding a light next to a static one: the static light's worst
per-frame deviation is 0.052 against 0.042 for a static scene (gate 2x static). The negative control (dense
indices, history keeps naming the slot) reads 0.083, so the gate discriminates only narrowly.

## Unchanged and regression gates

- Signal: grey patches 0.27%, scale invariance relMSE 1e-7 (raster) / 3e-14 (PT), sun once -1.7% / -0.3%.
- Display: neutral ramp, 18% grey 127.1, six hue bands to white.
- Sealed boxes: PT -0.02% / -0.13% / -1.5%. Raster -7.9% / -23.3% / -63.0% sits 1.5-2.4% above the one-bounce
  bound 1 + A (the old -5.2% / -18.1% / -57.9% exceeded it by 4-8%, light leaking through ray-origin error).
  Multi-bounce is `world-space-lighting`.
- Temporal CoV (static, mean): Sponza 0.207, Dimitrescu 0.359, Bistro 0.308.

## Found along the way

- Exact-hit rays offset by a few ulps (RT Gems `offset_ray`) self-intersected when the hit point was
  `origin + t dir`: Bistro's PT carried 0.1% of pixels with 67% of the energy. Hit points now come from the triangle.
- Degenerate mesh tangents made the normal-mapped shading normal NaN (307 Bistro pixels); v3.18.0 hid it inside
  `max()` clamps.
- The TLAS was not built with every RT feature off, so forward shadow rays traced an empty scene.
- Reflection rays below the horizon wrote black instead of being redrawn (-2.5% on a F0 0.5 metal).
