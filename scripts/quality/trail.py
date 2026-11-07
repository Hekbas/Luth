"""Trail of a small moving light: the share of its energy left behind it, per frame, worst and mean.

  python trail.py <seqDir> <first> <last> <x0> <dx> <focalPx>

<seqDir> is a --seq-dump of qa_moving_light: the light sits at (x0, 1, 0) m until sequence event <first>, then moves dx
metres a frame until <last>; its camera looks straight at it from 4.5 m, so its column is w/2 + focalPx * x / 4.5. An event
after frame N shows at N + 2. Energy more than 6 px behind the light counts as trail. Prints JSON.
"""
import json
import os
import sys

import numpy as np

from ghost import read_lum


def main():
    d, first, last = sys.argv[1], int(sys.argv[2]), int(sys.argv[3])
    x0, dx, focal = (float(v) for v in sys.argv[4:7])
    share, total = [], []
    frames = {f: read_lum(os.path.join(d, 'frame_%03d.pfm' % f)) for f in range(first + 8, last + 3)}   # clear of its start
    background = np.median([v[0] for v in frames.values()], axis=0)   # the wall: the light is over any pixel for a few frames only
    for f, (lum, w, _) in frames.items():
        mid = lum.shape[0] // 2
        col = np.maximum(lum - background, 0.0)[mid - 8:mid + 8].sum(0)
        edge = int(w / 2 + focal * (x0 + dx * (f - 1 - first)) / 4.5) - 6
        total.append(float(col.sum()))
        share.append(float(col[:max(edge, 0)].sum() / max(col.sum(), 1e-9)))
    print(json.dumps({"frames": len(share), "worst": max(share), "mean": float(np.mean(share)), "energy": float(np.mean(total))}))


if __name__ == '__main__':
    main()
