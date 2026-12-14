# Glass refraction

Measured 2026-12-10 on `feat/glass-refraction` (#220), Debug build, validation layers on, RTX 3080. Regenerate with
`scripts/quality/reference.ps1 -Suites glass` (the `qa_glass_view_*` rows; fixtures from `make_glass_fixtures.py`).

## Closed forms (seen through glass)

The camera looks at a 1-nit emissive backdrop, black sky; ROI behind the glass over the backdrop beside it, per
channel. The block is authored in the OPAQUE render mode with a 5 cm thickness while it is 0.6 m deep, so the old
render-mode route (glass drawn opaque, the backdrop hidden) and the authored-thickness absorption both fail the gate.

| Fixture | Closed form | Raster worst channel | PT worst channel (gate 2%) |
|---|---|---|---|
| Thin pane, near normal view | c (1-F)^2 e / (1 - F^2 e^2) | 0.66% | 0.10% |
| Closed block, 0.6 m | (1-F)^2 C^(1/cos_t) | 0.19% | 0.13% |

Before this effort the block read 0 in raster (opaque route); with the route fixed but the authored thickness and a
single interface it read +4.4%. Whole image raster against the PT (rims included): relMSE 0.012 (pane), 0.021 (block).

`contracts` and `history` unchanged (DI estimator 1.0060 on rerun; one run under two parallel suites read 1.0122).

## Design

- `transmission > 0` takes the transparent path whatever the render mode (`DrawListBuilder`), as the TLAS mask does;
  the render mode only decides coverage (base-colour alpha blends only in a blended mode, the ray side's rule).
- Closed glass: one ray query from the entering face along the refracted direction commits the nearest face the ray
  leaves through (outward vertex normal, object space). Its distance is the chord (Beer, the exit point for the
  screen-space backdrop), its normal the exit Fresnel (zero under total internal reflection). Back faces of closed
  glass are discarded: the entering fragment carries the volume. An open mesh with no leaving face keeps the
  authored thickness.
- Thin sheets cross straight (glass-shadows): backdrop at the fragment, `ThinSlab` tint.

## Known limits

- Screen-space backdrop: content hidden behind other geometry or off screen cannot be refracted; the block's rim
  (internal reflection off its side faces, dark in the PT) is a smear in raster. The fixtures gate the interior.
- Glass leaves the G-buffer: no motion vectors (refracted content can ghost under TAA on moving glass), no RT
  reflection or ReSTIR surface of its own (front-layer reflections belong to the radiance cache).
- Routing keys on the stock transmission scalar, like the TLAS: graph-driven transmission is not routed.
