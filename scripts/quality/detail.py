"""Share of a reference's fine detail that an image keeps, in two bands: 1 to 2 and 2 to 6 pixels.

  python detail.py <refA.pfm> <refB.pfm> <image.pfm>... [--roi x0,y0,x1,y1]...

refA and refB are the same view from the path tracer with different sample counts: their noise is independent, so the
covariance of their bands is the variance of the detail alone, and covariance(image, refA) / covariance(refA, refB) is the
amplitude the image keeps. Noise, ringing and wrong detail in the image do not count. Bands are differences of box means of
a display-like curve of luminance, so capture with --hdr-exposed; pixels at strong edges are left out. An roi is a rectangle in UV; none = whole image.
Prints JSON: one entry per image with "fine" and "mid" lists, one value per roi, plus the reference's own "rms" (0 to 255).
"""
import json
import sys

import numpy as np

from ghost import read_lum

EDGE, CLIP = 12.0, 25.0   # code values: an edge's step over 9 px, the largest texture detail kept


def box(a, r):
    if r == 0:
        return a
    k = 2 * r + 1
    c = np.pad(np.pad(a, r, mode='edge').cumsum(0).cumsum(1), ((1, 0), (1, 0)))
    return (c[k:, k:] - c[:-k, k:] - c[k:, :-k] + c[:-k, :-k]) / k ** 2


def main():
    files, rois, args = [], [], sys.argv[1:]
    while args:
        a = args.pop(0)
        if a == '--roi':
            rois.append([float(v) for v in args.pop(0).split(',')])
        else:
            files.append(a)
    lum = [read_lum(f)[0].astype(np.float64) for f in files]
    if any(l.shape != lum[0].shape for l in lum):
        raise ValueError('size differs')
    h, w = lum[0].shape
    img = [255.0 * (np.maximum(l, 0.0) / (np.maximum(l, 0.0) + 1.0)) ** (1 / 2.2) for l in lum]
    mean = 0.5 * (img[0] + img[1])
    flat = np.abs(box(mean, 1) - box(mean, 4)) <= EDGE

    out = {f: {"fine": [], "mid": []} for f in files[2:]}
    rms = {"fine": [], "mid": []}
    for name, (lo, hi) in (("fine", (0, 1)), ("mid", (1, 3))):
        band = [np.clip(box(i, lo) - box(i, hi), -CLIP, CLIP) for i in img]
        for x0, y0, x1, y1 in rois or [(0, 0, 1, 1)]:
            s = np.s_[round(y0 * h):round(y1 * h), round(x0 * w):round(x1 * w)]
            v = [b[s][flat[s]] for b in band]
            cov = lambda a, b: float(((a - a.mean()) * (b - b.mean())).mean())
            ref = cov(v[0], v[1])
            rms[name].append(max(ref, 0.0) ** 0.5)
            for f, b in zip(files[2:], v[2:]):
                out[f][name].append(cov(b, v[0]) / ref if ref > 0 and np.isfinite(b).all() else None)
    print(json.dumps({"rms": rms, "images": [dict(out[f], file=f) for f in files[2:]]}))


if __name__ == '__main__':
    main()
