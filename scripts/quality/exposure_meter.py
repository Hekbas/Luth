"""What the auto-exposure meter must report for a linear capture (.pfm, absolute nits): the mean log2 luminance of the
pixels between two percentiles, sorted exactly instead of binned, turned into the EV100 that puts it on 18% grey.

  python exposure_meter.py <capture.pfm> <lowPercent> <highPercent>

Prints one JSON object: {"targetEV100", "untrimmedEV100", "metered"}. Black pixels are not metered.
"""
import json
import math
import sys

import numpy as np

from hdr_stats import read_hdr

img = read_hdr(sys.argv[1])
low, high = float(sys.argv[2]) / 100.0, float(sys.argv[3]) / 100.0
lum = (img * (0.2126, 0.7152, 0.0722)).sum(axis=2).ravel()
logs = np.sort(np.log2(lum[np.isfinite(lum) & (lum > 0.0)]))
kept = logs[int(low * logs.size):max(int(high * logs.size), int(low * logs.size) + 1)]
grey = math.log2(0.18 * 1.2)
print(json.dumps({"targetEV100": float(kept.mean() - grey), "untrimmedEV100": float(logs.mean() - grey),
                  "metered": int(logs.size)}))
