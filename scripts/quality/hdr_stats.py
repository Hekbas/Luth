"""Region statistics on a LuthShot --hdr capture: .pfm (float, exact) or Radiance RGBE (flat or RLE).

  python hdr_stats.py <file.hdr> <roi> [<roi> ...]      roi = cx,cy,r (uv centre, radius in image heights,
                                                        the same convention as LuthShot --roi)
  python hdr_stats.py --compare <test> <ref>           relMSE / max rel err / mean-lum ratio (.png too), same
                                                        definitions as LuthShot's ImageMetrics (k_RelEps),
                                                        and diffPct, the share of pixels not bit-equal
  python hdr_stats.py --peak <file> <limit>            brightest channel value, and pixels above the limit (or
                                                        not finite)
  python hdr_stats.py --negative <dump.bin>            share of pixels whose second channel is negative (a --dump of
                                                        TaaHighlightA / B: where the resolve saw an object move)

Prints one JSON object: {"width", "height", "rois": [{"roi", "meanLum", "minLum", "meanRgb", "pixels"}]}. Luminance is
Rec.709. Used by reference.ps1 where one capture is scored over several regions (grey-patch stripes).
"""
import json
import sys

import numpy as np

EPS = 1.0e-2   # ImageMetrics k_RelEps (Rousselle denominator floor)


def read_pfm(path):
    data = open(path, 'rb').read()
    lines, pos = [], 0
    while len(lines) < 3:
        end = data.index(b'\n', pos); lines.append(data[pos:end]); pos = end + 1
    w, h = (int(v) for v in lines[1].split())
    dtype = '<f4' if float(lines[2]) < 0 else '>f4'
    img = np.frombuffer(data, dtype, w * h * 3, pos).reshape(h, w, 3)
    return img[::-1].astype(np.float64)


def read_hdr(path):
    if path.endswith('.pfm'):
        return read_pfm(path)
    if path.endswith('.png'):   # display-encoded 8-bit, compared as stored (an equality test, not radiometry)
        from PIL import Image
        return np.asarray(Image.open(path).convert('RGB'), np.float64) / 255.0
    data = open(path, 'rb').read()
    pos = 0
    while True:   # header lines until the blank line
        end = data.index(b'\n', pos)
        line = data[pos:end]
        pos = end + 1
        if line == b'':
            break
    end = data.index(b'\n', pos)
    dims = data[pos:end].split()
    pos = end + 1
    h, w = int(dims[1]), int(dims[3])
    rgbe = np.zeros((h, w, 4), np.uint8)
    for y in range(h):
        if w >= 8 and w < 32768 and data[pos] == 2 and data[pos + 1] == 2 and (data[pos + 2] & 0x80) == 0:
            pos += 4
            for c in range(4):
                x = 0
                while x < w:
                    n = data[pos]; pos += 1
                    if n > 128:
                        n -= 128
                        rgbe[y, x:x + n, c] = data[pos]; pos += 1
                    else:
                        rgbe[y, x:x + n, c] = np.frombuffer(data, np.uint8, n, pos); pos += n
                    x += n
        else:
            rgbe[y] = np.frombuffer(data, np.uint8, w * 4, pos).reshape(w, 4); pos += w * 4
    e = rgbe[..., 3].astype(np.int32)
    scale = np.where(e > 0, np.ldexp(1.0, e - 136), 0.0)
    return (rgbe[..., :3].astype(np.float64) + 0.5) * scale[..., None]


def roi_stats(img, roi):
    h, w, _ = img.shape
    cx, cy, r = (float(v) for v in roi.split(','))
    ys, xs = np.mgrid[0:h, 0:w]
    u = (xs + 0.5) / w
    v = (ys + 0.5) / h
    mask = ((u - cx) * w / h) ** 2 + (v - cy) ** 2 <= r * r
    px = img[mask]
    lum = px @ np.array([0.2126, 0.7152, 0.0722])
    return {"roi": roi, "meanLum": float(lum.mean()), "minLum": float(lum.min()), "meanRgb": [float(c) for c in px.mean(0)],
            "pixels": int(mask.sum())}


def compare(test, ref, eps):
    # A NaN or Inf texel counts as a large error rather than poisoning the means (the finite-scrub controls).
    non_finite = int(np.count_nonzero(~np.isfinite(test)) + np.count_nonzero(~np.isfinite(ref)))
    test = np.nan_to_num(test, nan=1.0e6, posinf=1.0e6, neginf=-1.0e6)
    ref  = np.nan_to_num(ref,  nan=1.0e6, posinf=1.0e6, neginf=-1.0e6)
    d = test - ref
    rel_mse = float(np.mean(d * d / (ref * ref + eps)))
    w = np.array([0.2126, 0.7152, 0.0722])
    lt, lr = test @ w, ref @ w
    return {"relMSE": rel_mse, "maxRelErr": float(np.max(np.abs(lt - lr) / (lr + eps))),
            "lumRatio": float(lt.mean() / max(lr.mean(), 1e-30)), "refMeanLum": float(lr.mean()),
            "nonFinite": non_finite, "diffPct": float(100.0 * np.mean((test != ref).any(axis=2)))}


if __name__ == '__main__':
    if sys.argv[1] == '--compare':
        print(json.dumps(compare(read_hdr(sys.argv[2]), read_hdr(sys.argv[3]), EPS)))
        sys.exit(0)
    if sys.argv[1] == '--peak':
        img = read_hdr(sys.argv[2])
        finite = np.isfinite(img)
        print(json.dumps({"max": float(img[finite].max()),
                          "over": int(((img > float(sys.argv[3])) | ~finite).any(axis=2).sum())}))
        sys.exit(0)
    if sys.argv[1] == '--negative':
        raw = open(sys.argv[2], 'rb').read()
        w, h = np.frombuffer(raw, '<u4', 2)
        px = np.frombuffer(raw, '<f4', int(w) * int(h) * 4, 8).reshape(-1, 4)
        print(json.dumps({"share": float((px[:, 1] < 0).mean())}))
        sys.exit(0)
    img = read_hdr(sys.argv[1])
    print(json.dumps({"width": img.shape[1], "height": img.shape[0],
                      "rois": [roi_stats(img, r) for r in sys.argv[2:]]}))
