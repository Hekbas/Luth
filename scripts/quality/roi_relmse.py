"""relMSE of one image against a reference, on luminance inside one or more regions.

  python roi_relmse.py <image.pfm> <reference.pfm> [cx,cy,r] ...

cx, cy in UV, r in image heights, as --roi; no region = the whole image. Same error as ghost.py and ImageMetrics. Prints a
JSON list, one value per region; a non-finite pixel gives null.
"""
import json
import sys

import numpy as np

from ghost import EPS, read_lum, roi_mask


def main():
    (a, w, h), (b, _, _) = read_lum(sys.argv[1]), read_lum(sys.argv[2])
    if a.shape != b.shape:
        raise ValueError('size differs')
    e = (a - b) ** 2 / (b * b + EPS)
    out = []
    for roi in [tuple(float(v) for v in s.split(',')) for s in sys.argv[3:]] or [None]:
        d = e[roi_mask(w, h, roi)]
        out.append(float(d.mean()) if np.isfinite(d).all() else None)
    print(json.dumps(out))


if __name__ == '__main__':
    main()
