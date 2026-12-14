# Auto exposure

Histogram meter and eye adaptation per view (`exposure.mode` Auto). How it works: `arch/rendering-pipeline.md`, "Auto
exposure". Gates: `reference.ps1 -Suites exposure`; fixtures from `make_exposure_fixtures.py`.

## Meter

A uniform card must put the eye at log2(L / 0.216) and show as AgX(0.18), code 127.

| Case | Result | Limit |
|---|---|---|
| Card of 1, 10, 100 nit, EV error | -0.002, -0.001, -0.001 | 0.05 |
| The same cards, display code | 126.7, 126.6, 126.6 | 127 +/- 2 |
| Pre-exposure four times higher or lower, EV error | -0.002 | 0.05 |
| A block of NaN or Inf in the image, EV error | -0.002 | 0.05 |

On real images the target is compared with an exact sort of the same pixels (`exposure_meter.py`).

| Scene | 10 to 90 %, EV | Error | 80 to 98 %, EV | Error |
|---|---|---|---|---|
| smoke_helmet | 14.91 | 0.003 | 15.03 | -0.027 |
| Sponza | 10.20 | 0.000 | 12.51 | 0.000 |
| Dimitrescu | 7.07 | 0.000 | 10.76 | -0.001 |
| Bistro | 12.82 | 0.000 | 15.49 | -0.001 |

The helmet's narrow sky puts a percentile inside one crowded bin, which is the histogram's resolution (0.14 stops).

## Adaptation

| Case | Result | Expected |
|---|---|---|
| Six stops darker, speed 1, frames to 90 % at 60 and 30 fps | 138.2, 69.1 | 138.2, 69.1 |
| Six stops brighter, speed 3, frames to 90 % at 60 and 30 fps | 46.1, 23.0 | 46.1, 23.0 |
| Camera cut, distance to the target on its first frame | 0.00 | <= 0.01 |
| The same jump without a cut (control) | 5.71 | >= 3 |
| Cut to a black view, change of the eye | 0.00 | <= 0.01 |
| Resize, first pre-exposure against the eye before | 0.21 | <= 0.5 |
| Path traced, restarts in 120 frames, adapting and with a frozen clock | 0, 0 | <= 1 |
| Scene radiance while the eye moves 4 stops (fog on), worst change | 0.9 % | <= 1 % |

In the editor the Game view adapted from EV 8.2 to 2.2 while the Scene view stayed at 8.2; 0 validation errors.

Manual is unchanged: against the build before this change the emitter fixture is bit-equal and Sponza differs by a relMSE of
1e-11. The helmet (4e-6) and Bistro (one of two states 3e-3 apart) differ as much between two runs of the old build.

## Known limits

- **Indirect light depends on the exposure.** The ReSTIR GI firefly clamp acts on exposed values, so an eye adapted to a
  dark view clips more indirect light. On Sponza the clamp takes 39 % of the energy it sees at EV 10 and 1 % at EV 12.5;
  the mean image is 0.74 of what it is at EV 12.5. A Manual scene at those values shows the same. Auto exposure makes it
  move: while the eye closes three stops, Sponza's mean radiance rises 35 %, about 4 % per half-stop step.
- A path traced view follows the eye with up to two stops of slack, so its firefly clamp can sit that far from what is
  shown. `--reference` runs without the clamp.
- The meter has no mask and no centre weighting.
