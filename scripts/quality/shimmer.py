"""Flicker of a surface point while the camera turns slowly about the vertical axis.

  python shimmer.py <seqDir> <degPerFrame> <fx,fy,fz> <fovDeg> [--keep-last]

<seqDir> is a --seq-dump of a --sequence whose camera turns degPerFrame a frame, starting from the view direction (fx, fy, fz).
A pure turn has no parallax, so every frame is resampled (Catmull-Rom) to the middle frame's view and the standard
deviation over time is taken per pixel, in code values of a display-like curve (capture with --hdr-exposed). "std" holds
resampling error too, which grows with sharpness: compare runs, not absolute values. "crawl" is taken after a 0.8 pixel blur
of each frame, which resampling error does not survive: moire and crawling texture do. The dump is deleted unless --keep-last.
Prints JSON.
"""
import glob
import json
import math
import os
import sys

import numpy as np

from ghost import read_lum


def tone(lum):
    lum = np.maximum(lum, 0.0)
    return 255.0 * (lum / (lum + 1.0)) ** (1 / 2.2)


def turned(f, deg):
    a = math.radians(deg)
    return np.array([f[0] * math.cos(a) + f[2] * math.sin(a), f[1], -f[0] * math.sin(a) + f[2] * math.cos(a)])


def basis(f):
    f = f / np.linalg.norm(f)
    r = np.cross(f, [0.0, 1.0, 0.0])
    r /= np.linalg.norm(r)
    return np.stack([r, np.cross(r, f), -f])   # rows: world to view


def resample(img, src, dst, fov):
    h, w = img.shape
    focal = h / 2 / math.tan(math.radians(fov) / 2)
    ys, xs = np.mgrid[0:h, 0:w]
    d = np.stack([(xs + 0.5 - w / 2) / focal, -(ys + 0.5 - h / 2) / focal, -np.ones((h, w))], -1)
    v = d @ (basis(dst) @ basis(src).T)
    x = -v[..., 0] / v[..., 2] * focal + w / 2 - 0.5
    y = v[..., 1] / v[..., 2] * focal + h / 2 - 0.5
    x0, y0 = np.floor(x).astype(int), np.floor(y).astype(int)

    def weights(t):
        return (-0.5 * t + t * t - 0.5 * t ** 3, 1 - 2.5 * t * t + 1.5 * t ** 3, 0.5 * t + 2 * t * t - 1.5 * t ** 3, 0.5 * (t ** 3 - t * t))
    kx, ky = weights(x - x0), weights(y - y0)
    return sum(ky[j] * kx[i] * img[np.clip(y0 + j - 1, 0, h - 1), np.clip(x0 + i - 1, 0, w - 1)] for j in range(4) for i in range(4))


def blur(a, sigma=0.8):
    g = np.exp(-np.arange(-3, 4) ** 2 / (2 * sigma * sigma))
    g /= g.sum()
    for axis in (0, 1):
        a = sum(k * np.roll(a, i - 3, axis) for i, k in enumerate(g))
    return a


def main():
    argv = [a for a in sys.argv[1:] if a != '--keep-last']
    files = sorted(glob.glob(os.path.join(argv[0], 'frame_*.pfm')))
    step, f, fov = float(argv[1]), np.array([float(v) for v in argv[2].split(',')]), float(argv[3])
    index = [int(os.path.basename(p)[6:-4]) for p in files]
    mid = index[len(index) // 2]
    frames = [resample(tone(read_lum(p)[0]), turned(f, step * i), turned(f, step * mid), fov) for p, i in zip(files, index)]
    inner = np.s_[8:-8, 40:-40]   # what every frame sees
    std = np.std(frames, 0)[inner]
    crawl = np.std([blur(v) for v in frames], 0)[inner]
    print(json.dumps({"frames": len(files), "std": float(std.mean()), "crawl": float(crawl.mean()), "crawlP95": float(np.percentile(crawl, 95))}))
    for p in files if '--keep-last' not in sys.argv else files[:-1]:
        os.remove(p)


if __name__ == '__main__':
    main()
