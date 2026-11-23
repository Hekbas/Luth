"""Trail of a small moving light: the energy left behind it per frame, as a share of the light's energy at rest.

  python trail.py <seqDir> <first> <last> <x0> <dx> <focalPx> [skip]

<seqDir> is a --seq-dump of qa_moving_light: the light sits at (x0, 1, 0) m until sequence event <first>, then moves dx
metres a frame until <last>; its camera looks straight at it from 4.5 m, so its column is w/2 + focalPx * x / 4.5. An event
after frame N shows at N + 2. Energy more than 6 px behind the light counts as trail, scored from <skip> frames (default 8)
after the start: where the light rested, the upscaler may hold it as long as it used to miss it. Prints JSON.
"""
import json
import os
import sys

import numpy as np

from ghost import read_lum


def main():
    d, first, last = sys.argv[1], int(sys.argv[2]), int(sys.argv[3])
    x0, dx, focal = (float(v) for v in sys.argv[4:7])
    skip = int(sys.argv[7]) if len(sys.argv) > 7 else 8
    frames = {f: read_lum(os.path.join(d, 'frame_%03d.pfm' % f)) for f in [first] + list(range(first + 8, last + 3))}
    background = np.median([v[0] for v in frames.values()], axis=0)   # the wall: the light covers any pixel only briefly

    def columns(f):
        lum = frames[f][0]
        mid = lum.shape[0] // 2
        return np.maximum(lum - background, 0.0)[mid - 8:mid + 8].sum(0)

    rest, w = float(columns(first).sum()), frames[first][1]
    behind, total = [], []
    for f in range(first + skip, last + 3):
        col = columns(f)
        edge = int(w / 2 + focal * (x0 + dx * (f - 1 - first)) / 4.5) - 6
        behind.append(float(col[:max(edge, 0)].sum()) / max(rest, 1e-9))
        total.append(float(col.sum()) / max(rest, 1e-9))
    print(json.dumps({"frames": len(behind), "worst": max(behind), "mean": float(np.mean(behind)), "rest": rest,
                      "moving": float(np.mean(total))}))


if __name__ == '__main__':
    main()
