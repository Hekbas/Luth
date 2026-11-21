"""Emissive UV-set fixture: two quads share one emissive map, black on its left half and white on its right. The control
reads it through UV0, the probe through UV1, and each quad's other set points at the black half. Both must glow alike; a
decode that ignores the material's UV set leaves the probe black.

  python make_uv_set_fixture.py     writes samples/assets/models/qa_uv_set/ and samples/assets/scenes/qa_uv_set.luth

The model's .mat files are importer output: run LuthShot once with --import after a change here.
"""
import base64
import json
import os
import struct
import zlib

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
ASSETS = os.path.join(ROOT, 'samples', 'assets')
MODEL_DIR = os.path.join(ASSETS, 'models', 'qa_uv_set')
MASK = (1 << 64) - 1


def uid(n):
    return 'fb000000-0000-4000-a000-%012x' % (0x05e700 + n)


def derived(owner, name):   # MetaFile::Derive: the id the importer gives an extracted material
    halves = []
    for h in (14695981039346656037, 0x9E3779B97F4A7C15):
        for c in ('%s/%s' % (owner, name)).encode():
            h = ((h ^ c) * 1099511628211) & MASK
        halves.append(h.to_bytes(8, 'little').hex())
    s = ''.join(halves)
    return '-'.join((s[:8], s[8:12], s[12:16], s[16:20], s[20:]))


def write(path, obj):
    with open(path, 'w', newline='\n') as f:
        json.dump(obj, f, indent=1)


def meta(path, n, settings):
    write(path + '.meta', {"dependencies": [], "type_settings": settings, "uuid": uid(n), "version": 1})


def png(path, size=64):
    row = b'\0' + bytes(3 * (size // 2)) + b'\xff' * (3 * (size // 2))

    def chunk(tag, data):
        body = tag + data
        return struct.pack('>I', len(data)) + body + struct.pack('>I', zlib.crc32(body))
    with open(path, 'wb') as f:
        f.write(b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', size, size, 8, 2, 0, 0, 0))
                + chunk(b'IDAT', zlib.compress(row * size, 9)) + chunk(b'IEND', b''))


os.makedirs(MODEL_DIR, exist_ok=True)
blob, views, accessors = b'', [], []


def add(values, fmt, component, kind, count, **extra):
    global blob
    data = struct.pack('<%d%s' % (len(values), fmt), *values)
    views.append({"buffer": 0, "byteOffset": len(blob), "byteLength": len(data)})
    blob += data + b'\0' * (-len(data) % 4)
    accessors.append(dict({"bufferView": len(views) - 1, "componentType": component, "count": count, "type": kind}, **extra))
    return len(accessors) - 1


def uv_patch(u):
    return [u - 0.1, 0.6, u + 0.1, 0.6, u + 0.1, 0.4, u - 0.1, 0.4]


pos = add([-.5, -.5, 0, .5, -.5, 0, .5, .5, 0, -.5, .5, 0], 'f', 5126, 'VEC3', 4, min=[-.5, -.5, 0], max=[.5, .5, 0])
nrm = add([0, 0, 1] * 4, 'f', 5126, 'VEC3', 4)
black, white = (add(uv_patch(u), 'f', 5126, 'VEC2', 4) for u in (0.25, 0.75))
idx = add([0, 1, 2, 0, 2, 3], 'H', 5123, 'SCALAR', 6)


def quad(uv0, uv1, mat):
    return {"primitives": [{"attributes": {"POSITION": pos, "NORMAL": nrm, "TEXCOORD_0": uv0, "TEXCOORD_1": uv1},
                            "indices": idx, "material": mat}]}


def glow(name, tex_coord):
    return {"name": name, "emissiveFactor": [1, 1, 1], "emissiveTexture": {"index": 0, "texCoord": tex_coord},
            "pbrMetallicRoughness": {"baseColorFactor": [0, 0, 0, 1], "metallicFactor": 0, "roughnessFactor": 1},
            "extensions": {"KHR_materials_specular": {"specularFactor": 0}}}


gltf = os.path.join(MODEL_DIR, 'qa_uv_set.gltf')
write(gltf, {
    "asset": {"version": "2.0", "generator": "make_uv_set_fixture.py"}, "extensionsUsed": ["KHR_materials_specular"],
    "scene": 0, "scenes": [{"nodes": [0, 1]}],
    "nodes": [{"name": "Control", "mesh": 0, "translation": [-0.6, 0, 0]},
              {"name": "Probe", "mesh": 1, "translation": [0.6, 0, 0]}],
    "meshes": [quad(white, black, 0), quad(black, white, 1)],
    "materials": [glow('ControlUv0', 0), glow('ProbeUv1', 1)],
    "textures": [{"source": 0}], "images": [{"uri": "qa_uv_set_glow.png"}],
    "buffers": [{"byteLength": len(blob), "uri": "data:application/octet-stream;base64," + base64.b64encode(blob).decode()}],
    "bufferViews": views, "accessors": accessors})
meta(gltf, 0, {"refresh_materials_on_reimport": True, "optimize_mesh": False})
png(os.path.join(MODEL_DIR, 'qa_uv_set_glow.png'))
meta(os.path.join(MODEL_DIR, 'qa_uv_set_glow.png'), 1,
     {"generate_mipmaps": True, "compression": "auto", "compression_quality": 1, "role": 0})


def entity(n, tag, position, mesh, mat):
    return {"active": True, "parent": "", "tag": tag, "uuid": uid(100 + n),
            "transform": {"position": position, "rotation": [0.0, 0.0, 0.0], "scale": [1.0, 1.0, 1.0]},
            "meshRenderer": {"isSkinned": False, "materialUUID": derived(uid(0), 'material:' + mat), "meshIndex": mesh,
                             "modelUUID": uid(0)}}


scene = os.path.join(ASSETS, 'scenes', 'qa_uv_set.luth')
write(scene, {"version": 2, "environment": {"sky": {"hdri": "00000000-0000-0000-0000-000000000000", "intensity": 1.0,
                                                    "rotation": 0.0, "sunThreshold": 0.0}, "exposure": {"ev100": 14.0}},
              "entities": [{"active": True, "parent": "", "tag": "Camera", "uuid": uid(99),
                            "transform": {"position": [0.0, 0.0, 3.0], "rotation": [0.0, 0.0, 0.0], "scale": [1.0, 1.0, 1.0]},
                            "camera": {"farClip": 100.0, "nearClip": 0.01, "orthographicFar": 1.0, "orthographicNear": -1.0,
                                       "orthographicSize": 10.0, "projection": 0, "verticalFOV": 40.0}},
                           entity(0, 'Control', [-0.6, 0.0, 0.0], 0, 'ControlUv0'),
                           entity(1, 'Probe', [0.6, 0.0, 0.0], 1, 'ProbeUv1')]})
meta(scene, 98, None)
# ROIs at 512x384, camera 40 deg vfov at z = 3: quads at u = 0.5 -/+ 0.6 / (2 * 1.092 * 4/3), radius 0.1 heights.
print('rois  control 0.294,0.5,0.1  probe 0.706,0.5,0.1')
