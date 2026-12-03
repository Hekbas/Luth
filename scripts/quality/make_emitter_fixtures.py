"""Textured-emitter fixtures and their closed-form floor radiance (reference.ps1 'area' suite).

A 2 x 2 m panel facing down, 1.5 m above a white diffuse floor, sky off. Its emissive map is black on one half and 1 nit
on the other, so the floor sees a 1 x 2 m emitter: E comes from the exact polygon form factor. Light sampling that
spreads the map's mean over the panel lights the floor under the black half too.

  qa_emitter_quad   two triangles, the map's edge cuts both: their means (0.25, 0.75) are not what a hit reads.
  qa_emitter_grid   8 x 8 quads, the map's edge runs along theirs: every triangle's mean is exact, so ReSTIR DI must match.
  qa_emitter_far    the grid 200 m up, where a hit's ray offset (4 mm) exceeds the shadow ray's back-off at the panel.

Run:  python scripts/quality/make_emitter_fixtures.py
"""
import base64
import json
import math
import os
import struct
import zlib

REPO   = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
ASSETS = os.path.join(REPO, 'samples', 'assets')
FIXDIR = os.path.join(REPO, 'scripts', 'quality', 'fixtures')
MODEL_DIR = os.path.join(ASSETS, 'models', 'qa_emitter')
SHADER = 'dce001da-6901-4c29-bfd5-0ba5df122c23'   # stock Lit
PLANE  = 'd9399440-9110-4ed9-af43-d9ea2f98fdd3'   # Plane.fbx: [-1,1]^2 in local XY, facing +Z
ALBEDO, H = 0.8, 1.5
CAM, PITCH, FOV, R = (0.0, 1.3, 2.6), -26.565, 50.0, 0.015


def write(path, obj):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, 'w', newline='\n') as f:
        f.write(json.dumps(obj, indent=4 if path.endswith('.meta') else 1) + '\n')


def uid(kind, n):   # 9c = textured-emitter fixtures; kind 7 texture, 8 material, 9 entity, a scene, b model
    return f'9c000000-0000-4000-{kind:x}000-{n:012x}'


def meta(path, uuid, settings):
    write(path + '.meta', {"dependencies": [], "type_settings": settings, "uuid": uuid, "version": 1})


def png(path, size=256):
    row = b'\0' + bytes(3 * (size // 2)) + b'\xff' * (3 * (size // 2))

    def chunk(tag, data):
        body = tag + data
        return struct.pack('>I', len(data)) + body + struct.pack('>I', zlib.crc32(body))
    with open(path, 'wb') as f:
        f.write(b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', size, size, 8, 2, 0, 0, 0))
                + chunk(b'IDAT', zlib.compress(row * size, 9)) + chunk(b'IEND', b''))


blob, views, accessors = b'', [], []


def add(values, fmt, component, kind, count, **extra):
    global blob
    data = struct.pack('<%d%s' % (len(values), fmt), *values)
    views.append({"buffer": 0, "byteOffset": len(blob), "byteLength": len(data)})
    blob += data + b'\0' * (-len(data) % 4)
    accessors.append(dict({"bufferView": len(views) - 1, "componentType": component, "count": count, "type": kind}, **extra))
    return len(accessors) - 1


def panel(n):   # n x n quads over [-1,1]^2 in XY, facing +Z, u along X
    pos, uv, idx = [], [], []
    for j in range(n + 1):
        for i in range(n + 1):
            pos += [2.0 * i / n - 1.0, 2.0 * j / n - 1.0, 0.0]
            uv  += [i / n, 1.0 - j / n]
    for j in range(n):
        for i in range(n):
            a = j * (n + 1) + i
            idx += [a, a + 1, a + n + 2, a, a + n + 2, a + n + 1]
    v = (n + 1) * (n + 1)
    attrs = {"POSITION": add(pos, 'f', 5126, 'VEC3', v, min=[-1, -1, 0], max=[1, 1, 0]),
             "NORMAL": add([0, 0, 1] * v, 'f', 5126, 'VEC3', v), "TEXCOORD_0": add(uv, 'f', 5126, 'VEC2', v)}
    return {"primitives": [{"attributes": attrs, "indices": add(idx, 'H', 5123, 'SCALAR', len(idx))}]}


os.makedirs(MODEL_DIR, exist_ok=True)
gltf = os.path.join(MODEL_DIR, 'qa_emitter.gltf')
meshes = [panel(1), panel(8)]
write(gltf, {
    "asset": {"version": "2.0", "generator": "make_emitter_fixtures.py"}, "scene": 0, "scenes": [{"nodes": [0, 1]}],
    "nodes": [{"name": "Quad", "mesh": 0}, {"name": "Grid", "mesh": 1}], "meshes": meshes,
    "buffers": [{"byteLength": len(blob), "uri": "data:application/octet-stream;base64," + base64.b64encode(blob).decode()}],
    "bufferViews": views, "accessors": accessors})
meta(gltf, uid(0xb, 0), {"optimize_mesh": False})
tex = os.path.join(MODEL_DIR, 'qa_emitter_half.png')
png(tex)
meta(tex, uid(7, 0), {"generate_mipmaps": True, "compression": "auto", "compression_quality": 1, "role": 0})


def material(name, n, albedo, emissive, textures):
    path = os.path.join(ASSETS, 'materials', name + '.mat')
    write(path, {"alpha_cutoff": 0.5, "alpha_from_diffuse": 0, "blend_dst": 3, "blend_src": 2,
                 "color": [albedo] * 3 + [1.0], "cull_mode": 0, "emissive": [emissive] * 3 + [1.0], "metalness": 0.0,
                 "render_mode": 0, "roughness": 1.0, "specular": 0.0, "version": 2, "shader": SHADER,
                 "textures": textures, "uniforms": None})
    meta(path, uid(8, n), {"blend_mode": "Opaque", "shader": "Lit"})
    return uid(8, n)


floor = material('qa_emitter_floor', 0, ALBEDO, 0.0, [])
glow = material('qa_emitter_half', 1, 0.0, 1.0, [{"type": 7, "useTexture": True, "uuid": uid(7, 0), "uv": 0}])


def entity(n, tag, pos, rot, scale, comp, data):
    return {"active": True, "parent": "", "tag": tag, "uuid": uid(9, n),
            "transform": {"position": list(pos), "rotation": rot, "scale": scale}, comp: data}


def mesh(model, index, mat):
    return {"isSkinned": False, "materialUUID": mat, "meshIndex": index, "modelUUID": model}


def irradiance(x, poly):
    """Lambert's polygon formula at a floor point (normal +Y), unit radiance."""
    u = []
    for p in poly:
        d = [p[i] - x[i] for i in range(3)]
        l = math.sqrt(sum(c * c for c in d))
        u.append([c / l for c in d])
    s = 0.0
    for a, b in zip(u, u[1:] + u[:1]):
        c = (a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0])
        s += math.acos(max(-1.0, min(1.0, sum(p * q for p, q in zip(a, b))))) * c[1] / math.sqrt(sum(v * v for v in c))
    return abs(s) / 2.0


def project(p, aspect=4.0 / 3.0):
    pr = math.radians(PITCH)
    d = [p[i] - CAM[i] for i in range(3)]
    z = d[1] * math.sin(pr) - d[2] * math.cos(pr)
    t = math.tan(math.radians(FOV) * 0.5)
    return [round(0.5 + d[0] / z / (2.0 * t * aspect), 4),
            round(0.5 - (d[1] * math.cos(pr) + d[2] * math.sin(pr)) / z / (2.0 * t), 4), R]


LIT = [(0, H, -1), (1, H, -1), (1, H, 1), (0, H, 1)]   # the 1 nit half
POINTS = {"under_lit": (0.6, 0.0, 0.0), "under_edge": (0.0, 0.0, 0.0), "under_black": (-0.6, 0.0, 0.0)}
rois, expected = {}, {}
for i, (name, panel_mesh, up) in enumerate((('qa_emitter_quad', 0, 0.0), ('qa_emitter_grid', 1, 0.0), ('qa_emitter_far', 1, 200.0))):
    path = os.path.join(ASSETS, 'scenes', name + '.luth')
    write(path, {"version": 2, "environment": {
        "sky": {"hdri": "00000000-0000-0000-0000-000000000000", "intensity": 0.0, "rotation": 0.0, "sunThreshold": 0.0},
        "exposure": {"ev100": -math.log2(1.2)}}, "entities": [
            entity(i * 10, 'Camera', (CAM[0], CAM[1] + up, CAM[2]), [PITCH, 0.0, 0.0], [1.0] * 3, 'camera',
                   {"farClip": 1000.0, "nearClip": 0.05, "orthographicFar": 1.0, "orthographicNear": -1.0,
                    "orthographicSize": 10.0, "projection": 0, "verticalFOV": FOV}),
            entity(i * 10 + 1, 'Floor', (0.0, up, 0.0), [-90.0, 0.0, 0.0], [6.0, 6.0, 1.0], 'meshRenderer', mesh(PLANE, 0, floor)),
            entity(i * 10 + 2, 'Panel', (0.0, H + up, 0.0), [90.0, 0.0, 0.0], [1.0] * 3, 'meshRenderer', mesh(uid(0xb, 0), panel_mesh, glow))]})
    meta(path, uid(0xa, i), {})
    rois[name] = {k: project(p) for k, p in POINTS.items()}
    expected[name] = {k: round(ALBEDO / math.pi * irradiance(p, LIT), 6) for k, p in POINTS.items()}
    print('scene', name, expected[name])
write(os.path.join(FIXDIR, 'qa_emitter_rois.json'), {"rois": rois, "expected": expected})
