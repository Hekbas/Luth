# Bistro baseline

Measured 2026-12-12 against v3.30.9, RTX 3080, Release, default camera, the project's saved settings (half-resolution DI
and GI). Every earlier Bistro number is void: most of its materials were missing. "Fixed" is this change: glass in
reflections and emitters through thin glass in the path tracer. The reference is the fixed path tracer, 512 samples or more.

## Image, raster / path tracer

| | v3.30.9 | Fixed |
|---|---|---|
| Mean luminance, 960x540 | 1.022 | 0.992 |
| relMSE, 960x540, before TAA | 0.392 | 0.227 |
| relMSE, 960x540, after TAA | 0.198 | 0.081 |
| Window bars at the right, luminance, 1920x1080 | 1.60 | 0.93 |
| Window bars, relMSE | 2.01 | 0.34 |
| Room behind that window, luminance | 1.21 | 1.11 |
| Windows across the street: left, cafe, far | 1.11, 1.18, 0.99 | 1.10, 1.18, 0.94 |

Repeated raster runs are bit-identical. Two path-traced runs with different seeds and sample counts differ by relMSE 0.004.
The scene gate (relMSE 0.05) compares the image before TAA: 73% of what is left sits in 1% of the pixels, aliased edges
and one-ray glass. Sponza does not change (relMSE 0.006), Dimitrescu by less than 1%.

## Causes

- **Bright bars: light.** At grazing angles the bars reflect the window. The reflection pass added an unoccluded sky
  sample behind any glass it hit, so a dark room reflected as bright sky.
- **Grain on the bars: denoiser.** One reflection ray per pixel through SVGF. Without the filter that side of the image averages 1.03
  of the reference; its firefly clamp takes 11%.
- **Speckles on the dark panes: one ray per pixel.** These panes transmit 66 to 80%; the rest is diffuse and lit by one
  cosine ray that only TAA filters. Without that ray the speckles are gone.
- **Path tracer.** An emitter behind glass was left to light sampling alone, which almost never hits a smooth lobe: a
  mirrored pane read 0.018 instead of 0.72, and one pixel at 1920x1080 raised the image mean by 42%. The means at the
  two resolutions now agree within 0.1%. Closed glass keeps the old rule, because it bends the path.

## Glass layers and emitters behind glass (after v3.30.11)

Panes multiply over the glass behind them, rays from glass keep an emitter's light, and a 2x2 quad shares its diffuse
rays. 1600x900, after TAA. Flicker is the temporal standard deviation over 24 frames divided by the mean; its "before" already
has the first two changes.

| | Before | After |
|---|---|---|
| Street lantern, luminance / path tracer | 1.20 | 1.00 |
| Room behind the right window | 1.36 | 1.24 |
| Whole image | 1.003 | 0.992 |
| Flicker: lantern glass, dark panes, facade windows | 1.08, 0.25, 0.20 | 0.51, 0.17, 0.10 |
| GPU frame at 1920x1080, 3 pairs: Bistro, Sponza | 44.9, 23.5 | 44.6, 23.1 |

The path tracer needs `pathTrace.nee=0` next to a textured emitter: light sampling takes the whole texture's mean as the
emission of every triangle, and the glass around a street lamp reads a quarter of its value (opaque parts about half).

### Shared quad rays under the upscaler (v3.31.0)

One ray per pixel against the shared quad, same build otherwise, 1600x900 output, 24 frames after the upscaler. Error is
the RMS relative luminance error of those frames against `--accumulate 256`; dots are samples 50 % above their pixel's mean.

| Pixel -> shared | Native | Quality | Performance |
|---|---|---|---|
| Lantern glass: flicker | 0.190 -> 0.135 | 0.120 -> 0.089 | 0.086 -> 0.058 |
| Lantern glass: error | 0.34 -> 0.21 | 0.34 -> 0.24 | 0.43 -> 0.34 |
| Dark pane: flicker | 0.088 -> 0.083 | 0.044 -> 0.044 | 0.031 -> 0.030 |
| Dark pane: error | 0.38 -> 0.25 | 0.33 -> 0.24 | 0.44 -> 0.35 |
| Dark pane: dots, % | 0.37 -> 0.59 | 0.13 -> 0.17 | 0.04 -> 0.09 |
| Facade window: flicker | 0.046 -> 0.035 | 0.027 -> 0.021 | 0.017 -> 0.015 |
| Facade window: error | 0.11 -> 0.10 | 0.24 -> 0.26 | 0.22 -> 0.28 |

The grain goes, the rare dots on the dark pane stay and cover more pixels. The facade's window bars, thinner than an internal
texel, come out fainter at Quality and Performance.

## GPU cost, ms (4 alternating pairs, spread under 0.7)

| | v3.30.9 | Fixed |
|---|---|---|
| 1920x1080 frame | 41.4 | 44.9 |
| of which RtReflections | 21.1 | 24.3 |
| 2560x1440 frame | 73.1 | 78.3 |
| of which RtReflections | 38.0 | 43.6 |

The second ray at glass hits is the extra cost. The radiance cache takes 0.73 ms (update 0.62, resolve 0.11). A Debug run
shows 2.4 to 2.6 ms because the CPU needs 1.3 s per frame there and the idle GPU clocks down: read that row in Release.
