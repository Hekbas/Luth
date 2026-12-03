"""A throwaway project for the asset-link gates (reference.ps1 -Suites links).

  python make_link_fixtures.py <project dir>           write the project
  python make_link_fixtures.py --refresh <project dir> ask the next import to rewrite the model's materials
  python make_link_fixtures.py --broken <project dir>  add the truncated .mat (every later run logs its import error)
  python make_link_fixtures.py --bad-shader <project dir>  add a shader that does not compile
  python make_link_fixtures.py --state <project dir>   one hash over every file under assets/ (path, time, bytes)

Scenes: glow (a 180k-triangle emissive ball, every link alive), dead_material, dead_model, dead_texture (an emissive
map no asset has: the ball must not light up), broken_material (a truncated .mat), imported (a material only the
model's first import makes).
"""
import hashlib
import json
import math
import os
import sys
import uuid

N = 300
MODEL = 'aaaaaaaa-0000-4000-9000-000000000001'
GLOW, DARK = 'aaaaaaaa-0000-4000-9000-000000000002', 'aaaaaaaa-0000-4000-9000-000000000003'
GONE = 'dddddddd-0000-4000-9000-00000000dead'
NONE = '00000000-0000-0000-0000-000000000000'
BROKEN = 'aaaaaaaa-0000-4000-9000-000000000004'
BAD_SHADER = 'aaaaaaaa-0000-4000-9000-000000000005'


def extracted_id(owner, name):
    """MetaFile::Derive: the id a model import gives an extracted asset."""
    def fnv(h):
        for c in f'{owner}/{name}'.encode():
            h = ((h ^ c) * 1099511628211) & 0xFFFFFFFFFFFFFFFF
        return h
    halves = [fnv(14695981039346656037), fnv(0x9E3779B97F4A7C15)]
    return str(uuid.UUID(bytes=b''.join(h.to_bytes(8, 'little') for h in halves)))


def write(path, obj):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, 'w', newline='\n') as f:
        json.dump(obj, f, indent=1)


def meta(root, rel, uuid, settings=None):
    write(f'{root}/assets/{rel}.meta', {'dependencies': [], 'type_settings': settings or {}, 'uuid': uuid, 'version': 1})


def ball(path):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, 'w', newline='\n') as f:
        f.write('mtllib ball.mtl\nusemtl Ball\n')
        for i in range(N + 1):
            for j in range(N):
                t, p = math.pi * i / N, 2 * math.pi * j / N
                f.write(f'v {math.sin(t) * math.cos(p):.6f} {math.cos(t):.6f} {math.sin(t) * math.sin(p):.6f}\n')
        for i in range(N):
            for j in range(N):
                a, b = i * N + j + 1, i * N + (j + 1) % N + 1
                f.write(f'f {a} {b} {b + N}\nf {a} {b + N} {a + N}\n')
    with open(os.path.dirname(path) + '/ball.mtl', 'w', newline='\n') as f:
        f.write('newmtl Ball\nKd 0.5 0.5 0.5\n')


def material(root, name, uuid, textures):
    write(f'{root}/assets/materials/{name}.mat', {
        'version': 3, 'shader': '', 'render_mode': 0, 'color': [0.5, 0.5, 0.5, 1.0], 'metalness': 0.0, 'roughness': 0.6,
        'emissive': [1.0, 1.0, 1.0, 2000.0], 'textures': textures})
    meta(root, f'materials/{name}.mat', uuid)


def scene(root, name, n, model, mat):
    def at(z):
        return {'position': [0.0, 0.0, z], 'rotation': [0.0, 0.0, 0.0], 'scale': [1.0, 1.0, 1.0]}
    write(f'{root}/assets/scenes/{name}.luth', {
        'version': 2,
        'environment': {'sky': {'hdri': NONE, 'intensity': 1.0, 'rotation': 0.0, 'sunThreshold': 0.0},
                        'exposure': {'ev100': 10.0}},
        'entities': [
            {'active': True, 'parent': '', 'tag': 'Camera', 'uuid': 'aaaaaaaa-0000-4000-9000-0000000000c1',
             'transform': at(5.0),
             'camera': {'farClip': 100.0, 'nearClip': 0.01, 'orthographicFar': 1.0, 'orthographicNear': -1.0,
                        'orthographicSize': 10.0, 'projection': 0, 'verticalFOV': 55.0}},
            {'active': True, 'parent': '', 'tag': 'Ball', 'uuid': 'aaaaaaaa-0000-4000-9000-0000000000b1',
             'transform': at(0.0),
             'meshRenderer': {'isSkinned': False, 'meshIndex': 0, 'modelUUID': model, 'materialUUID': mat}}]})
    meta(root, f'scenes/{name}.luth', f'aaaaaaaa-0000-4000-9000-0000000000a{n}')


def state(root):
    h = hashlib.sha256()
    for d, dirs, files in sorted(os.walk(f'{root}/assets')):
        dirs.sort()
        h.update(d.encode())
        for name in sorted(files):
            p = os.path.join(d, name)
            h.update(f'{p}|{os.stat(p).st_mtime_ns}|'.encode())
            h.update(open(p, 'rb').read())
    return h.hexdigest()


def main():
    if sys.argv[1] == '--state':
        print(state(sys.argv[2]))
        return
    if sys.argv[1] == '--refresh':
        p = f'{sys.argv[2]}/assets/models/ball.obj.meta'
        m = json.load(open(p))
        m['type_settings']['refresh_materials_on_reimport'] = True
        write(p, m)
        return
    if sys.argv[1] == '--broken':
        with open(f'{sys.argv[2]}/assets/materials/broken.mat', 'w') as f:
            f.write('{ "version": 3, "sha')
        meta(sys.argv[2], 'materials/broken.mat', BROKEN)
        return
    if sys.argv[1] == '--bad-shader':
        os.makedirs(f'{sys.argv[2]}/assets/shaders', exist_ok=True)
        with open(f'{sys.argv[2]}/assets/shaders/bad_frag.slang', 'w', newline='\n') as f:
            f.write('[shader("fragment")]\nfloat4 main() : SV_Target { return not_declared; }\n')
        meta(sys.argv[2], 'shaders/bad_frag.slang', BAD_SHADER)
        return
    root = sys.argv[1].replace('\\', '/')
    write(f'{root}/Links.luthproj', {'name': 'Links', 'version': '0'})
    ball(f'{root}/assets/models/ball.obj')
    meta(root, 'models/ball.obj', MODEL)
    material(root, 'glow', GLOW, [])
    material(root, 'dark', DARK, [{'type': 7, 'useTexture': True, 'uv': 0, 'uuid': GONE}])
    scene(root, 'broken_material', 5, MODEL, BROKEN)
    scene(root, 'imported', 6, MODEL, extracted_id(MODEL, 'material:Ball'))
    scene(root, 'glow', 1, MODEL, GLOW)
    scene(root, 'dead_material', 2, MODEL, GONE)
    scene(root, 'dead_model', 3, GONE, GLOW)
    scene(root, 'dead_texture', 4, MODEL, DARK)


main()
