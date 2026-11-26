"""Per-frame relMSE between two LuthShot sequence dumps (--seq-dump), for the history-reset gates.

  python seq_compare.py <dirA> <dirB> [first] [count]

Frames frame_NNN.pfm present in both directories are compared from `first` on. relMSE matches ImageMetrics:
mean over pixels of (a - b)^2 / (b^2 + 1e-2), on luminance. Prints JSON: {"frames": [...], "relMSE": [...]}.
"""
import json
import math
import os
import struct
import sys

EPS = 1.0e-2


def read_pfm(path):
    with open(path, 'rb') as f:
        if f.readline().strip() != b'PF':
            raise ValueError(path + ': not a colour PFM')
        w, h = (int(v) for v in f.readline().split())
        scale = float(f.readline())
        n = w * h * 3
        fmt = ('<' if scale < 0 else '>') + 'f' * n
        data = struct.unpack(fmt, f.read(4 * n))
    lum = [0.2126 * data[i] + 0.7152 * data[i + 1] + 0.0722 * data[i + 2] for i in range(0, n, 3)]
    return [v if math.isfinite(v) else 1.0e6 for v in lum]   # NaN / Inf: a large error, not a poisoned mean


def rel_mse(a, b):
    return sum((x - y) ** 2 / (y * y + EPS) for x, y in zip(a, b)) / len(a)


def main():
    da, db = sys.argv[1], sys.argv[2]
    first = int(sys.argv[3]) if len(sys.argv) > 3 else 0
    count = int(sys.argv[4]) if len(sys.argv) > 4 else 1 << 30
    frames, scores = [], []
    for i in range(first, first + count):
        name = 'frame_%03d.pfm' % i
        pa, pb = os.path.join(da, name), os.path.join(db, name)
        if not (os.path.exists(pa) and os.path.exists(pb)):
            break
        a, b = read_pfm(pa), read_pfm(pb)
        if len(a) != len(b):
            raise ValueError(name + ': size differs')
        frames.append(i)
        scores.append(rel_mse(a, b))
    print(json.dumps({"frames": frames, "relMSE": scores}))


if __name__ == '__main__':
    main()
