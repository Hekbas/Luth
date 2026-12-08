"""Checks the denoiser's inputs against values the scene geometry dictates (LuthShot --dump <texture>=<file>.bin).

  python denoise_inputs.py packing <dir>   GuideNormalRoughness, SlimNormal, SlimRoughness, GuideViewZ (any scene)
  python denoise_inputs.py box <dir>       GuideViewZ, GuideNormalRoughness (qa_box_a50, harness.jitter=0)
  python denoise_inputs.py hitdist <dir>   RestirGiDI, RestirDI (qa_box_a50)

packing compares the packed guide with the slim G-buffer it came from; it is decoded here from NRD's published layout,
not with the shader's own helpers.

qa_box_a50 puts the camera at the centre of a closed 4 m cube, so every pixel's surface point, view depth and normal
follow from its ray alone: box scores the guides against those.

hitdist: the walls emit and reflect evenly, so every direction arrives with the same radiance and both resamplers keep
directions cosine-distributed. The expected hit distance of a pixel is then the cosine-weighted mean distance from its
surface point to the cube, integrated here. A distance taken from the camera, from another sample or in another unit
misses it. Pixels without a sample (0) are left out, and so are rays that slip out through a seam (counted). Prints JSON.
"""
import json
import os
import sys

import numpy as np

HALF = 2.0                       # the cube's half size
SKY_VIEW_Z = 1.0e6               # denoise_guides.slang
PITCH, YAW, FOV = -20.0, 45.0, 60.0   # qa_box_a50 camera


def read_bin(path):
    with open(path, 'rb') as f:
        w, h = np.frombuffer(f.read(8), dtype='<u4')
        return np.frombuffer(f.read(), dtype='<f4').reshape(h, w, 4).astype(np.float64)


def view_rays(w, h):
    """World directions with unit view depth, one per pixel centre."""
    t = np.tan(np.radians(FOV) * 0.5)
    x = ((np.arange(w) + 0.5) / w * 2 - 1) * t * w / h
    y = (1 - (np.arange(h) + 0.5) / h * 2) * t
    d = np.stack(np.broadcast_arrays(x[None, :], y[:, None], -1.0), axis=-1)
    p, a = np.radians(PITCH), np.radians(YAW)
    rx = np.array([[1, 0, 0], [0, np.cos(p), -np.sin(p)], [0, np.sin(p), np.cos(p)]])
    ry = np.array([[np.cos(a), 0, np.sin(a)], [0, 1, 0], [-np.sin(a), 0, np.cos(a)]])
    return d @ (ry @ rx).T


def cube_exit(o, d):
    """Distance along d (in its own length) from o inside the cube to the walls, and the axis of the wall hit."""
    with np.errstate(divide='ignore', invalid='ignore'):
        t = np.where(d != 0, (np.sign(d) * HALF - o) / d, np.inf)
    t = np.where(t > 1e-9, t, np.inf)
    return t.min(axis=-1), t.argmin(axis=-1)


def surface(w, h):
    d = view_rays(w, h)
    z, axis = cube_exit(np.zeros(3), d)
    n = np.zeros_like(d)
    np.put_along_axis(n, axis[..., None], -np.sign(np.take_along_axis(d, axis[..., None], -1)), -1)
    return d * z[..., None], z, n


def oct_decode(e):
    e = e * 2 - 1
    z = 1 - np.abs(e[..., 0]) - np.abs(e[..., 1])
    t = np.maximum(-z, 0)
    n = np.stack([e[..., 0] - np.where(e[..., 0] >= 0, t, -t), e[..., 1] - np.where(e[..., 1] >= 0, t, -t), z], -1)
    return n / np.linalg.norm(n, axis=-1, keepdims=True)


def nrd_decode(p):
    """NRD v4.18, R10G10B10A2 with linear roughness."""
    s = 2 * p[..., 2] - 1
    x, y = p[..., 0] - p[..., 1], p[..., 0] + p[..., 1] - 1
    n = np.stack([x, y, np.where(s < 0, -1.0, 1.0) * (1 - np.abs(x) - np.abs(y))], -1)
    return n / np.linalg.norm(n, axis=-1, keepdims=True), np.abs(s)


def degrees(a, b):
    return np.degrees(2 * np.arcsin(np.clip(np.linalg.norm(a - b, axis=-1) * 0.5, 0, 1)))


def edge_free(axis):
    """Pixels whose 3x3 neighbourhood sees one wall: at a cube edge the rasteriser may pick either."""
    ok = np.ones_like(axis, dtype=bool)
    for dy in (-1, 0, 1):
        for dx in (-1, 0, 1):
            ok &= np.roll(axis, (dy, dx), (0, 1)) == axis
    ok[[0, -1], :] = ok[:, [0, -1]] = False
    return ok


def packing(d):
    n, rough = nrd_decode(read_bin(os.path.join(d, 'GuideNormalRoughness.bin')))
    slim_n = oct_decode(read_bin(os.path.join(d, 'SlimNormal.bin'))[..., :2])
    slim_r = read_bin(os.path.join(d, 'SlimRoughness.bin'))[..., 0]
    z = read_bin(os.path.join(d, 'GuideViewZ.bin'))[..., 0]
    s = z < SKY_VIEW_Z
    return {'normal_deg': float(degrees(n, slim_n)[s].max()), 'roughness_abs': float(np.abs(rough - slim_r)[s].max()),
            'roughness_range': [float(slim_r[s].min()), float(slim_r[s].max())],
            'lower_hemisphere': float((slim_n[..., 2][s] < 0).mean()), 'sky': float(1 - s.mean()),
            'finite': bool(np.isfinite(z).all()), 'sky_min_z': float(z[~s].min()) if (~s).any() else None}


def box(d):
    z = read_bin(os.path.join(d, 'GuideViewZ.bin'))[..., 0]
    n, _ = nrd_decode(read_bin(os.path.join(d, 'GuideNormalRoughness.bin')))
    h, w = z.shape
    _, z_ref, n_ref = surface(w, h)
    ok = edge_free(np.abs(n_ref).argmax(-1) * 2 + (n_ref.sum(-1) > 0))
    return {'viewZ_rel': float((np.abs(z - z_ref) / z_ref)[ok].max()),
            'normal_deg': float(degrees(n, n_ref)[ok].max()), 'pixels': int(ok.sum())}


def expected_distance(points, normals, count=4096):
    """Cosine-weighted mean distance to the cube from each wall point (stratified, deterministic)."""
    m = int(np.sqrt(count))
    u, v = np.meshgrid((np.arange(m) + 0.5) / m, (np.arange(m) + 0.5) / m)
    r, phi = np.sqrt(u.ravel()), 2 * np.pi * v.ravel()
    local = np.stack([r * np.cos(phi), r * np.sin(phi), np.sqrt(1 - u.ravel())], -1)
    out = np.empty(len(points))
    for k in range(6):
        axis, sign = k // 2, 1.0 if k % 2 else -1.0
        sel = normals[:, axis] * sign > 0.5
        if not sel.any():
            continue
        basis = np.zeros((3, 3))
        basis[2, axis], basis[0, (axis + 1) % 3], basis[1, (axis + 2) % 3] = sign, 1.0, 1.0
        dirs = local @ basis
        idx = np.flatnonzero(sel)
        for chunk in np.array_split(idx, max(1, len(idx) // 512)):
            t, _ = cube_exit(points[chunk][:, None, :], dirs[None, :, :])
            out[chunk] = t.mean(-1)
    return out


def hitdist(d):
    res = {}
    for name, key in (('RestirGiDI', 'gi'), ('RestirDI', 'di')):
        a = read_bin(os.path.join(d, name + '.bin'))[..., 3]
        h, w = a.shape
        p, _, n = surface(w, h)
        ref = expected_distance(p.reshape(-1, 3), n.reshape(-1, 3)).reshape(h, w)
        escaped = a > 2 * HALF * 3 ** 0.5 * 1.01
        hit = (a > 0) & ~escaped
        # Tiles show an error that the image mean would average away (a distance from the camera is larger at the
        # corners, this one at the wall centres).
        tiles = []
        for ty in np.array_split(np.arange(h), 4):
            for tx in np.array_split(np.arange(w), 4):
                s = np.ix_(ty, tx)
                if hit[s].any():
                    tiles.append(a[s][hit[s]].mean() / ref[s][hit[s]].mean() - 1)
        res[key] = {'ratio': float(a[hit].mean() / ref[hit].mean()), 'worst_tile': float(np.abs(tiles).max()),
                    'sampled': float(hit.mean()), 'escaped': float(escaped.mean()), 'expected': float(ref.mean())}
    return res


if __name__ == '__main__':
    print(json.dumps({'packing': packing, 'box': box, 'hitdist': hitdist}[sys.argv[1]](sys.argv[2]), indent=1))
