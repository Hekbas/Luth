"""Per-pixel EntityID comparison of two LuthShot --seq-dump-ids runs (the culling gate).

  python ids_compare.py <dirA> <dirB> [--tolerance 1]

Each dir holds ids_NNN.bin (u32 width, u32 height, width*height u32 ids) and depth_NNN.bin (same header, f32). Prints
one JSON object: frames compared, total differing pixels, the worst frame, and the pixel count, so a gate can demand
exactly zero. A pixel whose
entity differs between a culled run and its no-occlusion reference is either a false occlusion (geometry missing)
or a draw-order change; both runs draw in item order, so the gate expects none of either.

Each differing pixel is also classed by the instance A drew there. Culling keeps or drops a whole draw item and the
id is per draw item, so a pixel whose A instance appears nowhere in B's frame is geometry B dropped (droppedPixels,
the false-occlusion count) unless it lost a tie (below); one whose A instance B still drew elsewhere is a seam trade
between two drawn instances (tradedPixels), an exact-depth tie whose owner can follow draw order, and tradedFar counts
the trades that do not find B's id within one pixel and, when depth was dumped, changed depth too.

An instance a few pixels large can vanish by losing such a tie. Its depth tells the two apart: geometry that went missing
uncovers whatever lay behind it, a tie leaves the same depth under another owner. An absent instance counts as tied
(tiedPixels) only when every pixel it owned in A holds the bit-identical depth in B; one differing pixel, or no depth
dump, and all of them are dropped. Only opaque and cutout draws are culled, and those own the depth they are seen at.

--tolerance 1 counts a pixel as matching when B's id appears anywhere in A's 3x3 neighbourhood: the LOD gate, where
a projected error of at most one pixel may move a silhouette by one pixel but no further.
"""
import json
import os
import sys

import numpy as np


def load(path):
    raw = open(path, 'rb').read()
    w, h = np.frombuffer(raw, '<u4', 2)
    return np.frombuffer(raw, '<u4', int(w) * int(h), 8).reshape(int(h), int(w))


def load_depths(a, b, name):
    # Raw bits: a tie is exact, and the comparison must not depend on float rules.
    paths = [os.path.join(d, name.replace('ids_', 'depth_')) for d in (a, b)]
    return [load(p) for p in paths] if all(os.path.exists(p) for p in paths) else None


def differing(ia, ib, tol):
    if tol == 0:
        return int(np.count_nonzero(ia != ib))
    ok = np.zeros(ia.shape, bool)
    p = np.pad(ia, tol, mode='edge')
    for y in range(2 * tol + 1):
        for x in range(2 * tol + 1):
            ok |= p[y:y + ia.shape[0], x:x + ia.shape[1]] == ib
    return int(np.count_nonzero(~ok))


def classify(ia, ib, depths):
    diff = ia != ib
    if not diff.any():
        return 0, 0, 0, 0
    present = np.isin(ia[diff], np.unique(ib))
    lost = ia[diff][~present & (ia[diff] != 0)]   # an absent instance differs at every pixel it owned
    tied = 0
    if lost.size and depths is not None and depths[0].shape == depths[1].shape == ia.shape:
        moved = np.unique(ia[diff & (depths[0] != depths[1])])
        tied = int(np.count_nonzero(~np.isin(lost, moved)))
    dropped = int(lost.size) - tied
    traded = int(np.count_nonzero(present))
    near = np.zeros(ia.shape, bool)
    p = np.pad(ia, 1, mode='edge')
    for y in range(3):
        for x in range(3):
            near |= p[y:y + ia.shape[0], x:x + ia.shape[1]] == ib
    far = diff & ~near & np.isin(ia, np.unique(ib))
    if depths is not None and depths[0].shape == depths[1].shape == ia.shape:
        far &= depths[0] != depths[1]   # the same depth under another owner is a tie wherever the owner's other pixels are
    far = int(np.count_nonzero(far))
    return dropped, tied, traded, far


def main():
    a, b = sys.argv[1], sys.argv[2]
    tol = int(sys.argv[sys.argv.index('--tolerance') + 1]) if '--tolerance' in sys.argv else 0
    names = sorted(n for n in os.listdir(a) if n.startswith('ids_') and n.endswith('.bin'))
    total, worst, worstFrame, pixels, frames = 0, 0, None, 0, 0
    dropped, tied, traded, far = 0, 0, 0, 0
    for n in names:
        pb = os.path.join(b, n)
        if not os.path.exists(pb):
            continue
        ia, ib = load(os.path.join(a, n)), load(pb)
        if ia.shape != ib.shape:
            print(json.dumps({'error': 'size mismatch', 'frame': n}))
            sys.exit(1)
        d = differing(ia, ib, tol)
        dr, ti, tr, fa = classify(ia, ib, load_depths(a, b, n))
        dropped, tied, traded, far = dropped + dr, tied + ti, traded + tr, far + fa
        total += d
        pixels += ia.size
        frames += 1
        if d > worst:
            worst, worstFrame = d, n
    print(json.dumps({'frames': frames, 'differingPixels': total, 'pixels': pixels,
                      'worstFramePixels': worst, 'worstFrame': worstFrame,
                      'droppedPixels': dropped, 'tiedPixels': tied, 'tradedPixels': traded, 'tradedFar': far}))


if __name__ == '__main__':
    main()
