"""Ghost frames after a sequence event: how long a run's history keeps stale content in a region.

  python ghost.py <runDir> <refDir> <eventFrame> [cx,cy,r] [threshold]

Both directories are --seq-dump outputs of the same sequence; refDir is the frame-aligned run with a history reset
at the destination (the image the run should show). Per frame from the event on, relMSE on luminance inside the ROI
(cx, cy in UV, r in image heights, as --roi; omitted = whole frame), matching ImageMetrics: (a - b)^2 / (b^2 + 1e-2).
Ghost frames = frames after the event until relMSE stays below the threshold (default 0.01) for the rest of the run;
0 means the run matched the reference from the event frame on. Prints JSON.
"""
import json
import os
import sys

import numpy as np

EPS = 1.0e-2


def read_lum(path):
    with open(path, 'rb') as f:
        if f.readline().strip() != b'PF':
            raise ValueError(path + ': not a colour PFM')
        w, h = (int(v) for v in f.readline().split())
        scale = float(f.readline())
        data = np.frombuffer(f.read(4 * w * h * 3), dtype=('<f4' if scale < 0 else '>f4')).reshape(h, w, 3)
    # PFM rows run bottom to top; flip so the ROI uses the image's own orientation.
    return (data[::-1] @ np.array([0.2126, 0.7152, 0.0722], dtype=np.float64)), w, h


def roi_mask(w, h, roi):
    if roi is None:
        return np.ones((h, w), dtype=bool)
    cx, cy, r = roi
    ys, xs = np.mgrid[0:h, 0:w]
    return (xs + 0.5 - cx * w) ** 2 + (ys + 0.5 - cy * h) ** 2 <= (r * h) ** 2


def main():
    run, ref, event = sys.argv[1], sys.argv[2], int(sys.argv[3])
    roi = tuple(float(v) for v in sys.argv[4].split(',')) if len(sys.argv) > 4 and sys.argv[4] else None
    threshold = float(sys.argv[5]) if len(sys.argv) > 5 else 0.01
    frames, scores, mask = [], [], None
    i = event + 1   # events apply after their frame is scored: event + 1 is the first frame that shows them
    while True:
        name = 'frame_%03d.pfm' % i
        pa, pb = os.path.join(run, name), os.path.join(ref, name)
        if not (os.path.exists(pa) and os.path.exists(pb)):
            break
        (a, w, h), (b, _, _) = read_lum(pa), read_lum(pb)
        if a.shape != b.shape:
            raise ValueError(name + ': size differs')
        if mask is None:
            mask = roi_mask(w, h, roi)
        d = ((a - b) ** 2 / (b * b + EPS))[mask]
        # A non-finite pixel is a failure, not a value to average away.
        scores.append(float(d.mean()) if np.isfinite(d).all() else float('inf'))
        frames.append(i)
        i += 1
    ghost = 0
    for k, s in enumerate(scores):
        if s >= threshold:
            ghost = k + 1
    print(json.dumps({"event": event, "frames": frames, "relMSE": scores, "ghostFrames": ghost,
                      "threshold": threshold, "complete": bool(scores) and ghost < len(scores)}))


if __name__ == '__main__':
    main()
