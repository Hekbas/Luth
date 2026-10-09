# Glass shadows

Measured 2026-12-10 on `feat/glass-shadows` (#194), Debug build, validation layers on, RTX 3080. Regenerate with
`scripts/quality/reference.ps1 -Suites glass` (fixtures from `make_glass_fixtures.py`). Every gate can fail; the
negative control shows that the pane gate does.

## Closed forms (floor under the glass / floor beside it, per channel)

A sun shines through glass onto a white floor; the camera sits below the glass, so it never sees the floor through
it. Closed slab (5 cm, ior 1.5, attenuation colour C at 5 cm): `T = (1-F)^2 C^(1/cos_t)`. Thin-walled pane (one quad,
5 mm, base colour c): `T = c (1-F)^2 e / (1 - F^2 e^2)`, `e = C^(1/cos_t)`.

| Fixture | Raster worst channel | PT worst channel (gate 2%) |
|---|---|---|
| Slab, sun overhead | 0.12% | 0.10% |
| Slab, sun at 45 degrees | 0.28% | 0.07% |
| Pane, sun overhead | 0.50% | 0.10% |
| Pane, sun at 45 degrees | 1.02% (RGBA8 sun mask, T = 0.15 channel) | 0.07% |
| Control: the pane marked closed glass | 100% (black: an entry with no exit) | |

The PT rows share the shadow-ray model with raster, so they check the plumbing, not the model. The model is checked
independently: a large emissive panel over a slab and a pane, black sky, path tracer with next-event estimation (the
shadow-ray transmittance) against BSDF sampling alone (real refraction, Fresnel and Beer through the glass), per ROI
and channel: slab 0.16%, pane 0.30%, open floor 0.13% (gate 2%).

ReSTIR DI through a pane (raw estimator, time-averaged) against the exhaustive loop: 1.0041 (gate 1%, relMSE 9e-6).

## Model

Per crossing of a transmissive surface: coverage, `transmission (1 - metallic)`, dielectric Fresnel of the straight
ray at the outside angle. Thin sheets are one absorbing slab tinted by the base colour (glTF thin-walled); closed glass
adds Beer over the chord, summed order-free over the ray query's candidates and scaled by cos_i / cos_t per face
(exact for slabs and spheres). Straight-line shadow rays ignore refraction displacement and caustics; for a large
emitter (radiance invariance) the panel check shows the error is below 0.3%.

## Unchanged

`contracts, history, temporal` against the previous runs: contracts within run noise (DI long horizon 0.997, DI and
GI denoise energy 1.005 / 0.985), history all pass, temporal CoV Sponza 0.231, Dimitrescu 0.380, Bistro 0.335. The fog
suite's sealed-room row (0.0049, gate 0.002) fails identically on the unmodified base: pre-existing, not this effort.

Content change: transmissive materials saved before this effort load as thin-walled, so `Test_v3.7.3` Glass.mat
(Dimitrescu) now casts an 8% shadow and its PT path crosses it straight; `face.mat` (transmission 0.32) casts a tinted
shadow.

## Cost

`--bench` 200 frames at 2560x1440 under the shared GPU lock, Debug build (CPU-bound, so frame-to-frame and
run-to-run spread is wide: one branch run of Sponza read 58.0 ms, the next 39.1 ms).

| Scene | Base GPU span (mean) | Branch GPU span (mean) |
|---|---|---|
| Dimitrescu (transmissive glass: the second query runs) | 50.3 ms | 50.2 ms |
| Sponza (no glass: one solid query per shadow ray, as before) | 41.1 ms | 39.1 ms |

No cost resolves above that noise. The glass query runs only while the TLAS holds a transmissive instance; duplicate
candidates are filtered in the shader rather than by a BLAS-wide `NO_DUPLICATE_ANY_HIT`, which would apply to every ray.

## Known limits

- Shadow crossings read the stock material record: graph-driven transmission and thickness maps are not seen.
- A thin sheet reflects with the single-interface F in raster and the PT (internal reflections left out, up to ~4%
  of its reflectance at normal incidence, ~7% at 60 degrees).
- The RGBA8 sun mask quantises dark tints to ~1%.
