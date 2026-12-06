"""Frames the AO view lags behind an occluder that moved.

  python ao_change.py <runDir> <refDir> <oldDir> <eventFrame>

All three are --seq-dump outputs of the AO shade mode (17) with TAA off. ref shows the occluder at its destination from the
start, old never moves it. Scored on the pixels whose AO differs by more than 0.05 between the two, averaged over time;
the pixels the occluder itself covers are few beside them and settle at once. The lag is the number of frames after the
event until the mean absolute AO error stays under 0.03, about the noise of one frame there. Prints JSON.
"""
import glob
import json
import os
import sys

import numpy as np

CHANGED, SETTLED = 0.05, 0.03


def frames(d):
    out = {}
    for p in sorted(glob.glob(os.path.join(d, 'frame_*.pfm'))):
        with open(p, 'rb') as f:
            f.readline()
            w, h = map(int, f.readline().split())
            f.readline()
            out[int(os.path.basename(p)[6:9])] = np.frombuffer(f.read(), dtype='<f4').reshape(h, w, 3)[..., 1].astype(float)
    return out


def main():
    run, ref, old = (frames(d) for d in sys.argv[1:4])
    event = int(sys.argv[4])
    if not (run and ref and old):   # a failed capture must not read as no lag
        print(json.dumps({'lagFrames': None, 'pixels': 0, 'error': []}))
        return
    target = np.mean([ref[i] for i in ref if i > event + 4], axis=0)
    before = np.mean([old[i] for i in old if i > event + 4], axis=0)
    moved = np.abs(target - before) > CHANGED
    err = [float(np.abs(run[i] - target)[moved].mean()) for i in sorted(run) if i > event]
    lag = next((k for k in range(len(err), 0, -1) if err[k - 1] > SETTLED), 0)
    print(json.dumps({'lagFrames': lag, 'pixels': int(moved.sum()), 'error': [round(e, 4) for e in err]}))


if __name__ == '__main__':
    main()
