# Fidelity baseline

Measured 2026-12-09 on `fix/fidelity-baseline` (#205), Debug build, validation layers on. Regenerate with
`scripts/quality/reference.ps1` (default suites; `-Out <dir>` writes `reference.json` / `.csv` plus every
capture, error map and metrics file). Every capture exited 0 or 2 (Sponza logs pre-existing missing-UUID
errors); none exited 3, so no run is void.

The reference is the in-engine path tracer in `--reference` mode: no firefly clamp, 256 bounces. It is
unbiased with respect to the engine's BSDF, not to physics. Where the BSDF itself is wrong (G term,
multiscatter), the PT and the furnace gates fail together; those rows measure the BSDF, not the
integrator. Failures below are the targets for the following fidelity efforts.

## Closed-form fixtures

Furnace: sphere in a uniform white environment (Le = 1), metal F0 = 1 swept over roughness, plus a white
and a black dielectric. Gate: absolute mean within 2%.

| Roughness | 0.1 | 0.3 | 0.5 | 0.7 | 1.0 |
|---|---|---|---|---|---|
| Raster metal, mean rel. error | -0.9% | -7.5% | -22.1% | -37.8% | -63.6% |
| PT metal, mean rel. error | -16.0% | -21.9% | -31.3% | -43.5% | -62.8% |
| Black dielectric, raster / PT | 1.37 | 1.35 | 1.22 | 1.13 | 0.98 |

- White dielectric (r 0.5): raster +2.5% (fail), PT -0.8% (pass).
- Metal energy loss grows with roughness on both paths: no multiscatter compensation anywhere.
- The PT loses 16% at roughness 0.1, where single-scatter GGX loses almost nothing. Its isotropic lobe
  uses Schlick G with the `k = (r+1)^2/8` analytic-light remap while the VNDF pdf uses exact Smith G1;
  the remap over-shadows smooth lobes. One visibility function on every path is the BSDF-core fix.
- Raster dielectric specular is 13-37% too bright at low roughness against the PT.

Sealed box: six inward emissive walls (Le = 1), sky off. Expected radiance is the series 1 + A + A^2 + ...,
with A the walls' measured albedo (the stock wall is a rough dielectric, so A is not the albedo a).

| Wall albedo a | 0.3 | 0.5 | 0.8 |
|---|---|---|---|
| Measured A | 0.307 | 0.500 | 0.788 |
| Expected radiance | 1.399 | 1.903 | 4.366 |
| PT, rel. error (gate 2%) | -0.03% | -0.15% | -1.55% |
| Raster, rel. error (gate 5%) | -5.4% | -19.1% | -52.2% |

A comes from depth-limited traces: B_n = 1 + A + ... + A^(n-1) + c A^n, where c is the light-sample
share MIS assigns to the last reflection. So A = (B3 - B2) / (B2 - B1), and the expectation is B3 plus
the geometric tail. The PT passing every box validates it as the multi-bounce oracle. The raster deficit
is the single-bounce GI estimator; it grows with albedo exactly as the series predicts.

Decay (a = 0.8 box): lights off -> under 1% in 26 frames, settled 0.07%; lights on -> 90% in 8 frames.

## Display chain

Synthetic HDR injected at the composite (grey ramp of 16 stops around 0.18; six saturated hue bands).

| Tonemap | Neutral ramp R/G/B spread | Monotonic | 18% grey code | Hue bands reaching white |
|---|---|---|---|---|
| ACES fit | 0 codes | yes | 141 | 0 of 6 (fail) |
| AgX (default) | 0 codes | yes | 127 | 6 of 6 |

Bloom on a uniform field changes the image by 0 codes (threshold 0).

## Reference scenes

Lighting scenes from `Luth_PROJECTS/Test_v3.7.3`. Bhaal Temple reference cameras are pending content.

| Scene | Raster / PT mean lum | relMSE | Static per-pixel CoV (mean / p95) | GPU span ms | Top passes (ms) |
|---|---|---|---|---|---|
| Sponza (semi-open) | 1.30 | 0.147 | 0.23 / 0.92 | 13.0 | TlasBuild 2.42, Geometry 1.70, Deform 1.04 |
| Dimitrescu hall (enclosed) | 2.36 | 0.793 | 0.30 / 1.09 | 7.9 | Geometry 1.21, RtReflections 0.86, GiInitial 0.36 |
| Bistro (outdoor) | 0.98 | 0.567 | 0.24 / 1.02 | 38.9 | Geometry 7.20, SlimGBuffer 5.37, RtReflections 3.80 |

Gates: mean lum ratio 1 +/- 0.10, relMSE <= 0.05. Only Bistro's mean passes, and its relMSE fails.

Per-source isolation, Sponza (raster / PT mean luminance): sun only 1.38, sky only 1.25. Sponza has no
local or emissive lights, so those rows are not applicable.

## Reading the baseline

- The enclosed scene is the furthest off (raster 2.4x the PT); the semi-open scene is 30% bright with
  both sun and sky individually too bright.
- Temporal noise on a static camera is still high (mean per-pixel CoV 0.23-0.30).
- A full TLAS rebuild every frame (any wind or skinned mesh) costs 2.4 ms in Sponza.
