# Signal correctness

Measured 2026-12-09 on `feat/signal-correctness` (#206), Debug build, validation layers on, RTX 3080.
Regenerate with `scripts/quality/reference.ps1 -Suites signal` (fixtures from `make_reference_fixtures.py`).
Every gate below fails if its approach is wrong; the negative controls show that it can.

## Exit criteria (fidelity REPORT section 5, Phase 1)

**1. Colour textures decode to linear (gate 1%).** Five sRGB-coded stripes (codes 32/64/128/192/240) read
through the emissive slot, black albedo, F0 0, sky off. Expected `EOTF(code)`.

| Texture path | Raster max error | PT max error |
|---|---|---|
| BC7 (import-baked mips) | 0.27% | 0.27% |
| RGBA8 (runtime blit mips) | 0.27% | 0.27% |
| Negative control: same stripes, data role (must stay `code / 255`) | 0.03% | 0.00% |

Before this effort the BC7 stripe at code 128 read 0.500 against 0.216 expected (+132%).

**2. Scale invariance (gate relMSE <= 1e-4).** `qa_emitters` holds every emitter class (sun, sky, point, spot,
untextured and textured emissive, a glossy metal, a glass sphere). Every emitter x s with EV100 + log2(s),
compared in exposed units against x1. Seeds restart at warmup; the x1 rerun is the determinism control.

| Case | Raster relMSE | PT relMSE |
|---|---|---|
| x1 rerun (control) | 0 | 0 |
| x128, EV +7 | 1.1e-7 | 3.3e-14 |
| x100, EV +6.64 | 6.2e-10 | 2.6e-14 |
| x1/100, EV -6.64 | 1.1e-7 | 5.1e-14 |

Mutation check (not shipped): leaving the sky out of pre-exposure fails x128 at relMSE 3.2e3.

**3. The sun exists once (gates: raster 3%, PT 2%).** Synthetic HDRI: uniform sky plus a 1.5 degree disk at
60 degrees elevation. A Lambert plane must read `albedo / pi x E`, E integrated over the source map in closed form.

| Case | Raster | PT |
|---|---|---|
| Engine extracts the sun | -1.58% | -0.33% |
| Authored light equal to the extracted sun | -1.41% | -0.16% |
| Negative control: HDRI sun kept + light (double count, expected +61.9%) | n/a | +60.8% |

Raster cannot see the double count: an unextracted disk is lost to the GI firefly clamp and the irradiance
bake's sampling, which is the defect extraction removes.

## Supporting gates

- Exposure step (EV +3 mid-sequence, scene unchanged): frames 3-10 after the step match a steady EV +3 run
  within 0.002%. Mutation check: without history rescale the same frames are off by up to 5.2%.
- Display: the neutral ramp stays neutral (0.004 codes), 18% grey lands on code 127.1 (AgX) and 88.6 (Punchy),
  all six saturated hue bands reach white, bloom on a uniform field changes it by 0 codes.
- Closed-form fixtures (furnace, sealed box, decay) match the v3.15.0 baseline within noise: the mechanical
  unit conversion preserved the lighting.
- Clamped energy per firefly control is now logged per capture. In the Dimitrescu hall the raster's GI clamp
  removes 15.2% of its signal and the DI specular clamp 9.7%; the default (non-reference) path tracer clamps
  36.8% of its energy there.

## Reference scenes (new baseline)

Raster against the unbiased PT, both in exposed units (the harness now forces `renderMode=0` for the realtime
runs; a project can persist the path tracer as its render mode). This is the re-baseline REPORT decision 2
accepted: albedo is now decoded, so every scene is darker and the ratios move.

| Scene | Raster / PT mean lum (v3.15.0) | relMSE (v3.15.0) | Static CoV mean (v3.15.0) | Clamped energy (raster) |
|---|---|---|---|---|
| Sponza (semi-open) | 1.66 (1.30) | 0.055 (0.147) | 0.22 (0.23) | none |
| Dimitrescu hall (enclosed) | 2.60 (2.36) | 0.876 (0.793) | 0.36 (0.30) | DI spec 9.7%, GI 15.2% |
| Bistro (outdoor) | 1.01 (0.98) | 0.382 (0.567) | 0.27 (0.24) | none |

Sponza per source: sun only 1.59 (1.38), sky only 1.68 (1.25). Darker albedo shrinks the albedo-scaled
(diffuse, bounce) energy on both paths but leaves the raster's albedo-independent specular excess (the black
dielectric furnace: raster 13-37% hot against the PT, unchanged here) in place, so the ratio grows. That is a
reading, not yet a measurement: Phase 2's single BSDF is where it gets tested. Restoring the old GI post-reuse
cap leaves the Dimitrescu CoV unchanged (0.3607 vs 0.3606), so the noise change is the darker signal.
