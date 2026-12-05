# Area lights

Measured 2026-12-10 on `feat/area-lights` (#196), Debug build, validation layers on, RTX 3080. Regenerate with
`scripts/quality/reference.ps1 -Suites area` (fixtures from `make_area_fixtures.py`, LTC table from `fit_ltc.py`).

## Closed forms

A one-sided rect or disk light (1 nit) above a white diffuse floor, sky off, camera straight down (the lights are not
geometry). Expected floor radiance: albedo / pi times the exact polygon form factor (Lambert; the disk as a 256-gon,
clipped at the receiver's horizon). The path tracer is scored against it; ReSTIR DI (raw estimator, time-averaged) and
the LTC light loop against the path tracer, which carries the floor's own BSDF terms the form factor leaves out.

| Fixture, ROI | PT / closed form (2.5%) | LTC loop / PT (2%) | ReSTIR, no spatial reuse / PT (2%) | ReSTIR, default reuse / PT (5%) |
|---|---|---|---|---|
| qa_area_rect.centre | 0.9912 | 1.0010 | 1.0003 | 0.9950 |
| qa_area_rect.corner | 0.9978 | 0.9977 | 0.9991 | 0.9843 |
| qa_area_rect.beside | 1.0083 | 0.9977 | 0.9993 | 0.9942 |
| qa_area_disk.axis | 0.9913 | 0.9998 | 0.9999 | 0.9959 |
| qa_area_disk.off | 1.0030 | 0.9966 | 0.9979 | 0.9840 |
| qa_area_rect_tilted.centre | 0.9880 | 1.0019 | 1.0041 | 1.0098 |
| qa_area_rect_tilted.front | 0.9960 | 0.9997 | 0.9995 | 0.9917 |
| qa_area_rect_tilted.back | behind the emitter: all modes 0.0 | | | |
| qa_area_horizon.near | 1.0093 | 0.9946 | 0.9873 | 0.9701 |
| qa_area_horizon.mid | 1.0019 | 1.0027 | 1.0142 | 0.9801 |
| qa_area_horizon.far | 1.0099 | 0.9939 | 0.9930 | 0.9801 |

Glossy metal floor (roughness 0.35) under the rect, whole image against the PT: LTC loop 1.0107 (relMSE 0.00091), ReSTIR 1.0266 (relMSE 0.00151).

Behind the tilted rect every mode reads 0 (one-sided). The horizon fixture sinks a vertical rect 0.3 m into the floor,
so the polygon is clipped at the receivers' horizon.

## Design

- Rect and disk are types in the one 64 B light record: the emitting normal in `direction`, the tangent as oct
  snorm16x2 bits in `cosOuter`, half extents as f16x2 bits in `cosInner`, the bounding radius in `radius`. Type takes
  3 bits; the cast-shadow flag moved to 0x8.
- Sampled uniformly by area through the uv the sphere lights already carry (concentric map for the disk), so ReSTIR
  reuse needs no Jacobian and every stochastic consumer (ReSTIR DI, GI and reflection hit shading, fog, PT) gets them
  for free. Alias power pi L A.
- The raster loop and transparents use LTC (Heitz 2016) fitted to the engine's own GGX without magnitude; the
  integral is scaled by the surface's directional albedos (base, coat), so Fresnel, multiple scattering and layering
  stay the BSDF's. One shadow ray to the centre.
- `Component::AreaLight` (shape, colour, luminance in nits, width/height or radius, range, shadows, fog scale)
  through the registry, with the create menu, hierarchy icon, viewport icon and gizmo.

## Known limits

- The LTC fit leaks energy off the mirror lobe below roughness 0.2; lookups clamp to that row (sharper surfaces get
  a slightly broader highlight, energy kept). At grazing views the fitted lobe is too long along the view direction:
  the glossy fixture's highlight ROI reads about 2.5x the PT locally while the whole image matches. A frame-aligned
  refit (Heitz's average-direction parametrisation) is the follow-up.
- The LTC loop shadows with one ray to the centre (no penumbra in that fallback path); ReSTIR DI and the PT are exact.
- Chained temporal and spatial ReSTIR reuse reads 1-1.5% off the PT under a large close area light; spatial reuse
  alone is unbiased. Sphere lights show the same order, so it predates this effort.
- Pre-existing, found here: the path tracer reads sphere lights about 8% low against the closed form (ReSTIR matches
  it); rect lights in the PT are exact.

## Textured emitters

A 2 x 2 m panel, half of its emissive map black, 1.5 m over a white floor (`make_emitter_fixtures.py`, 4096 spp).
Light sampling over BSDF sampling in the path tracer, and ReSTIR DI without spatial reuse over the closed form:

| ROI | PT before | PT now | DI before | DI now |
|---|---|---|---|---|
| grid, under the lit half | 0.707 | 1.000 | 0.751 | 0.995 |
| grid, under the edge | 0.908 | 0.998 | 0.997 | 0.993 |
| grid, under the black half | 1.324 | 0.999 | 1.475 | 0.990 |
| quad (two triangles), lit / edge / black | 0.707 / 0.909 / 1.326 | 1.002 / 0.996 / 1.001 | 0.745 / 0.990 / 1.470 | 0.832 / 0.990 / 1.306 |
| grid 200 m from the world origin, lit / edge / black | 0.045 / 0.037 / 0.016 | 0.997 / 0.996 / 0.998 | 0.750 / 0.996 / 1.474 | 0.993 / 0.992 / 0.990 |

- ReSTIR DI emits one mean per triangle, so the two-triangle quad stays off in raster; splitting such triangles in the
  light list would close it.
- The far row is a second fault: a hit's ray offset grows with the distance to the world origin, and the shadow ray kept
  its length, so an emitter close by hid its own samples. Bistro's street lantern (25 m out, emitters only): its glass read
  0.28 and 0.33 of the BSDF-only value, now 0.98.
