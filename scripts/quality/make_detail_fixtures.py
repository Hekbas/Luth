"""Texture-detail fixture (reference.ps1 'detail' suite): what survives of a fine weave, in sun and in shade.

A wall of three bands of cloth, 8 m wide, seen slightly from the side. Albedo and normal map hold the same weave of dyed
threads, about 5, 3 and 2 pixels thick at 1920 x 1080. A blocker keeps the sun off the right half, which the sky and the
sunlit ground light.

Run:  python scripts/quality/make_detail_fixtures.py
"""
import base64
import json
import math
import os
import struct
import zlib

import numpy as np

REPO   = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
ASSETS = os.path.join(REPO, 'samples', 'assets')
MODEL_DIR = os.path.join(ASSETS, 'models', 'qa_detail')
SHADER = 'dce001da-6901-4c29-bfd5-0ba5df122c23'   # stock Lit
PLANE  = 'd9399440-9110-4ed9-af43-d9ea2f98fdd3'   # Plane.fbx: [-1,1]^2 in local XY, facing +Z
SIZE, THREADS = 512, 64                           # 8 texels a thread
CAM, FOV, YAW, H = (0.0, 2.25, 4.2), 50.0, 8.0, 1080
BANDS = [(3.0, 4.5, 5.0), (1.5, 3.0, 3.0), (0.0, 1.5, 2.0)]   # y from, y to, pixels a thread


def write(path, obj):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, 'w', newline='\n') as f:
        f.write(json.dumps(obj, indent=4 if path.endswith('.meta') else 1) + '\n')


def uid(kind, n):   # 9b = detail fixtures; kind 7 texture, 8 material, 9 entity, a scene, b model
    return f'9b000000-0000-4000-{kind:x}000-{n:012x}'


def meta(path, uuid, settings):
    write(path + '.meta', {"dependencies": [], "type_settings": settings, "uuid": uuid, "version": 1})


def png(path, rgb):
    h, w, _ = rgb.shape

    def chunk(tag, data):
        body = tag + data
        return struct.pack('>I', len(data)) + body + struct.pack('>I', zlib.crc32(body))
    up = np.diff(rgb.astype(np.int16), axis=0, prepend=0).astype(np.uint8)   # PNG filter 2: the weave repeats down
    rows = b''.join(b'\2' + r.tobytes() for r in up)
    with open(path, 'wb') as f:
        f.write(b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, 2, 0, 0, 0))
                + chunk(b'IDAT', zlib.compress(rows, 9)) + chunk(b'IEND', b''))


def weave():
    """Plain weave: height of the thread on top, each thread with its own dye. Returns albedo and normal map, RGB8."""
    rng = np.random.default_rng(7)
    t = (np.arange(SIZE) + 0.5) / SIZE * THREADS
    x, y = np.meshgrid(t, t)
    ix, iy = x.astype(int), y.astype(int)
    fx, fy = x - ix, y - iy
    warp = (ix + iy) % 2 == 0                                         # which of the two threads lies on top
    across, along = np.where(warp, fx, fy), np.where(warp, fy, fx)
    height = np.sqrt(np.clip(1.0 - (1.9 * across - 0.95) ** 2, 0.0, 1.0)) * (0.55 + 0.45 * np.sin(math.pi * along))
    dye = rng.uniform(0.35, 1.0, (2, THREADS))
    tint = np.where(warp, dye[0][ix], dye[1][iy])
    albedo = (0.62 * tint * (0.45 + 0.55 * height))[..., None] * np.array([1.0, 0.62, 0.45])
    texel = THREADS / SIZE
    dx = (np.roll(height, -1, 1) - np.roll(height, 1, 1)) / (2 * texel) * 0.45
    dy = (np.roll(height, -1, 0) - np.roll(height, 1, 0)) / (2 * texel) * 0.45
    n = np.stack([-dx, dy, np.ones_like(dx)], -1)                      # rows run down, +Y up (OpenGL)
    n /= np.linalg.norm(n, axis=-1, keepdims=True)
    srgb = np.where(albedo <= 0.0031308, 12.92 * albedo, 1.055 * albedo ** (1 / 2.4) - 0.055)
    return (srgb * 255 + 0.5).astype(np.uint8), np.round((n * 0.5 + 0.5) * 255).astype(np.uint8)


os.makedirs(MODEL_DIR, exist_ok=True)
tex = {"generate_mipmaps": True, "compression": "auto", "compression_quality": 1}
for i, (name, img) in enumerate(zip(('qa_detail_albedo.png', 'qa_detail_normal.png'), weave())):
    png(os.path.join(MODEL_DIR, name), img)
    meta(os.path.join(MODEL_DIR, name), uid(7, i), dict(tex, role=i))   # 0 colour, 1 normal (OpenGL)

blob, views, accessors, meshes = b'', [], [], []


def add(values, fmt, component, kind, count, **extra):
    global blob
    data = struct.pack('<%d%s' % (len(values), fmt), *values)
    views.append({"buffer": 0, "byteOffset": len(blob), "byteLength": len(data)})
    blob += data + b'\0' * (-len(data) % 4)
    accessors.append(dict({"bufferView": len(views) - 1, "componentType": component, "count": count, "type": kind}, **extra))
    return len(accessors) - 1


PX_PER_M = H / 2 / math.tan(math.radians(FOV) / 2) / CAM[2]   # at the middle of the wall
for y0, y1, px in BANDS:
    tiles = PX_PER_M / px / THREADS   # per metre
    pos = [-4.0, y0, 0.0, 4.0, y0, 0.0, 4.0, y1, 0.0, -4.0, y1, 0.0]
    uv = [c for i in range(4) for c in (pos[3 * i] * tiles, -pos[3 * i + 1] * tiles)]
    meshes.append({"primitives": [{"attributes": {
        "POSITION": add(pos, 'f', 5126, 'VEC3', 4, min=[-4.0, y0, 0.0], max=[4.0, y1, 0.0]),
        "NORMAL": add([0.0, 0.0, 1.0] * 4, 'f', 5126, 'VEC3', 4),
        "TANGENT": add([1.0, 0.0, 0.0, 1.0] * 4, 'f', 5126, 'VEC4', 4),
        "TEXCOORD_0": add(uv, 'f', 5126, 'VEC2', 4)}, "indices": add([0, 1, 2, 0, 2, 3], 'H', 5123, 'SCALAR', 6)}]})
gltf = os.path.join(MODEL_DIR, 'qa_detail.gltf')
write(gltf, {
    "asset": {"version": "2.0", "generator": "make_detail_fixtures.py"}, "scene": 0, "scenes": [{"nodes": [0, 1, 2]}],
    "nodes": [{"name": "Band%d" % i, "mesh": i} for i in range(3)], "meshes": meshes,
    "buffers": [{"byteLength": len(blob), "uri": "data:application/octet-stream;base64," + base64.b64encode(blob).decode()}],
    "bufferViews": views, "accessors": accessors})
meta(gltf, uid(0xb, 0), {"optimize_mesh": False})


def material(name, n, albedo, roughness, textures):
    path = os.path.join(ASSETS, 'materials', name + '.mat')
    write(path, {"alpha_cutoff": 0.5, "alpha_from_diffuse": 0, "blend_dst": 3, "blend_src": 2, "color": [albedo] * 3 + [1.0],
                 "cull_mode": 0, "emissive": [0.0, 0.0, 0.0, 1.0], "metalness": 0.0, "render_mode": 0, "roughness": roughness,
                 "version": 2, "shader": SHADER, "textures": textures, "uniforms": None})
    meta(path, uid(8, n), {"blend_mode": "Opaque", "shader": "Lit"})
    return uid(8, n)


cloth = material('qa_detail_cloth', 0, 1.0, 0.6, [{"type": 0, "useTexture": True, "uuid": uid(7, 0), "uv": 0},
                                                  {"type": 2, "useTexture": True, "uuid": uid(7, 1), "uv": 0}])
ground = material('qa_detail_ground', 1, 0.6, 1.0, [])


def entity(n, tag, pos, rot, scale, comp, data):
    return {"active": True, "parent": "", "tag": tag, "uuid": uid(9, n),
            "transform": {"position": list(pos), "rotation": rot, "scale": scale}, comp: data}


def mesh(n, tag, model, index, mat, pos, rot, scale):
    return entity(n, tag, pos, rot, scale, 'meshRenderer',
                  {"isSkinned": False, "materialUUID": mat, "meshIndex": index, "modelUUID": model})


# The sun comes from the upper right behind the camera, 40 degrees up; the blocker stands right of the view.
scene = os.path.join(ASSETS, 'scenes', 'qa_detail.luth')
write(scene, {"version": 2, "environment": {
    "sky": {"hdri": "00000000-0000-0000-0000-000000000000", "intensity": 0.15, "rotation": 0.0, "sunThreshold": 0.0},
    "exposure": {"ev100": -math.log2(1.2)}}, "entities": [
        entity(0, 'Camera', CAM, [0.0, YAW, 0.0], [1.0] * 3, 'camera',
               {"farClip": 1000.0, "nearClip": 0.05, "orthographicFar": 1.0, "orthographicNear": -1.0,
                "orthographicSize": 10.0, "projection": 0, "verticalFOV": FOV}),
        entity(1, 'Sun', (0.0, 50.0, 0.0), [-40.0, 35.0, 0.0], [1.0] * 3, 'directionalLight',
               {"color": [1.0] * 3, "intensity": 3.0, "castShadows": True}),
        *[mesh(2 + i, 'Band%d' % i, uid(0xb, 0), i, cloth, (0.0, 0.0, 0.0), [0.0] * 3, [1.0] * 3) for i in range(3)],
        mesh(5, 'Ground', PLANE, 0, ground, (0.0, 0.0, 0.0), [-90.0, 0.0, 0.0], [30.0, 30.0, 1.0]),
        mesh(6, 'Blocker', PLANE, 0, ground, (12.0, 8.0, 8.0), [0.0, 35.0, 0.0], [5.5, 16.0, 1.0])]})
meta(scene, uid(0xa, 0), {})
print('scene   qa_detail')
