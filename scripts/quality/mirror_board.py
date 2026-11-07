"""Mirror test: a scene whose root entities are reflected in x must render as the reflected image of the original.

  python mirror_board.py make <scene.luth> <out.luth>       reflect every root entity in the x = 0 plane
  python mirror_board.py compare <original.pfm> <mirror.pfm> mean relative difference over 8x8 blocks, as JSON

Holds for a camera in the x = 0 plane and an environment symmetric in x (the uniform one); the sun is reflected with the
board. Every mirrored instance has a negative determinant, so a pass that ignores the winding flip or the bitangent sign fails.
"""
import json
import sys

import numpy as np

from hdr_stats import read_pfm


def make(src, dst):
    with open(src, encoding='utf-8') as f:
        scene = json.load(f)
    for e in scene['entities']:
        if e.get('parent') or 'transform' not in e:
            continue
        t = e['transform']
        # diag(-1,1,1) T R S = T' R' S': the reflection conjugates the rotation, which negates its y and z angles.
        t['rotation'][1] = -t['rotation'][1]
        t['rotation'][2] = -t['rotation'][2]
        if 'directionalLight' in e:   # a light is a direction: the rotation alone reflects it
            continue
        t['position'][0] = -t['position'][0]
        t['scale'][0] = -t['scale'][0]
    with open(dst, 'w', encoding='utf-8') as f:
        json.dump(scene, f, indent=1)


def blocks(img, n=8):
    h, w = img.shape[0] // n * n, img.shape[1] // n * n
    return img[:h, :w].reshape(h // n, n, w // n, n, 3).mean((1, 3))


def compare(original, mirror):
    a, b = read_pfm(original), read_pfm(mirror)[:, ::-1]
    rel = np.abs(blocks(b) - blocks(a)) / (blocks(a) + 0.05 * a.mean())
    print(json.dumps({'meanBlockDiff': float(rel.mean()), 'meanRatio': float(b.mean() / a.mean())}))


if __name__ == '__main__':
    if len(sys.argv) != 4 or sys.argv[1] not in ('make', 'compare'):
        raise SystemExit(__doc__)
    (make if sys.argv[1] == 'make' else compare)(sys.argv[2], sys.argv[3])
