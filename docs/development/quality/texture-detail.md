# Texture detail

Measured 2026-12-14, Release, 1920x1080, RTX 3080, SVGF, after TAA. Regenerate with `scripts/quality/reference.ps1 -Suites detail`.

## What is scored

- **Detail** (`detail.py`): the share of the path tracer's 1 to 2 and 2 to 6 pixel texture detail that the image keeps. Two
  references with different sample counts have independent noise, so their covariance is the detail alone. Noise and ringing
  in the image do not count as detail; strong edges are left out.
- **Crawl** (`shimmer.py`): the camera turns by 0.4 pixels a frame, every frame is resampled to one view, and the standard
  deviation over 24 frames is taken per surface point after a 0.8 pixel blur, in code values (0 to 255).

## Mip bias

| `upscaler.mipOffset` | 0 | -0.3 | **-0.5** | -0.75 | -1 |
|---|---|---|---|---|---|
| Sponza, 1 to 2 px | 0.30 | 0.36 | **0.40** | 0.44 | 0.47 |
| Sponza, 2 to 6 px | 0.74 | 0.77 | **0.79** | 0.80 | 0.81 |
| Sponza, crawl | 0.476 | 0.484 | **0.495** | 0.514 | 0.532 |
| Weave fixture in sun / shade, 1 to 2 px | 0.34 / 0.34 | | **0.58 / 0.51** | | 0.73 / 0.65 |
| Weave fixture, crawl | 0.118 | | **0.198** | | 0.282 |

There is no free detail here: each step buys sharpness with flicker. -0.5 recovers a third of what Sponza had, for 4% more
crawl. Most of Sponza's crawl is denoiser noise that a sharper albedo modulates, so measure the larger steps again when the
denoiser changes. The fixture has almost no noise; its crawl stays well under one code value.

## What was tried and left out

- **A sharper mip filter.** Mips go through stb's Mitchell filter. A Kaiser filter with renormalised normals scores 0.44 at
  bias 0 on the fixture with a crawl of 0.163, and 0.64 / 0.259 at -0.5: the same trade as about 0.25 more bias (Sponza agrees).
  It would recook every texture for what one setting does.
- **A narrower TAA kernel** (`TAAU_K_OUTPUT` 6 instead of 4): 0.44 with a crawl of 0.511 at -0.5, the same trade as a bias of
  -0.75. The resolve's share of the loss is its kernel width, not a fault.
- **Normal map variance baked into roughness.** `SpecularAA` estimates it at run time from the screen derivatives of the
  finished normal. Worst case, the weave as a metal of roughness 0.3, mean radiance against the path tracer:

  | sun, threads of 5 / 3 / 2 px | bias 0 | bias -0.5 |
  |---|---|---|
  | with specular AA | 1.00 / 0.74 / 1.06 | 1.18 / 1.08 / 1.05 |
  | without | 0.59 / 0.67 / 1.09 | 0.70 / 0.73 / 1.07 |

  It holds with the sharper mips: the mean error over sun and shade is 12% either way.

## Opt-out

`stableMips` in a `.mat` (Stable Mips in the material editor) renders bit for bit as bias 0 does at Native.
