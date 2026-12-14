"""Regenerates the auto-exposure fixtures (reference.ps1 'exposure' suite). Every surface has a known luminance, so the
EV100 the meter must report is known too: log2(L / (0.18 x 1.2)).

  qa_exposure_card    the view filled by a uniform emissive plane of 1 nit (harness.emissive scales it)
  qa_exposure_step    a floor of 1 nit emission under a sun that adds 63 nits, seen from above, and a 64 nit wall behind
                      the camera: sun-off / sun-on is a step of exactly six stops, a cut to the wall finds another one

Run:  python scripts/quality/make_exposure_fixtures.py
"""
import json
import math
import os

REPO   = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
ASSETS = os.path.join(REPO, 'samples', 'assets')
SHADER = 'dce001da-6901-4c29-bfd5-0ba5df122c23'   # stock Lit
PLANE  = 'd9399440-9110-4ed9-af43-d9ea2f98fdd3'   # Plane.fbx: [-1,1]^2 in local XY, facing +Z
ENV    = {"sky": {"hdri": "00000000-0000-0000-0000-000000000000", "intensity": 0.0, "rotation": 0.0,
                  "sunThreshold": 0.0},
          "exposure": {"ev100": -math.log2(1.2), "mode": "Auto", "minEV100": -6.0, "maxEV100": 18.0, "lowPercent": 10.0,
                       "highPercent": 90.0, "speedUp": 3.0, "speedDown": 1.0, "bias": 0.0}}


def write(path, obj):
    with open(path, 'w', newline='\n') as f:
        f.write(json.dumps(obj, indent=4 if path.endswith('.meta') else 1))
        f.write('\n')


def uid(kind, n):
    # 9f = auto-exposure fixtures; kind 8 material, 9 entity, a scene.
    return f'9f000000-0000-4000-{kind:x}000-{n:012x}'


def material(name, n, albedo, emissive):
    write(os.path.join(ASSETS, 'materials', name + '.mat'), {
        "alpha_cutoff": 0.5, "alpha_from_diffuse": 0, "blend_dst": 3, "blend_src": 2,
        "color": [albedo, albedo, albedo, 1.0], "cull_mode": 0, "emissive": [1.0, 1.0, 1.0, emissive],
        "metalness": 0.0, "render_mode": 0, "roughness": 1.0, "specular": 0.0, "version": 2, "shader": SHADER,
        "textures": [], "uniforms": None})
    write(os.path.join(ASSETS, 'materials', name + '.mat.meta'), {
        "dependencies": [], "type_settings": {"blend_mode": "Opaque", "shader": "Lit"}, "uuid": uid(8, n),
        "version": 1})
    return uid(8, n)


n_ent = 0


def entity(tag, pos, rot, scale, comp, data):
    global n_ent
    n_ent += 1
    return {"active": True, "parent": "", "tag": tag, "uuid": uid(9, n_ent),
            "transform": {"position": pos, "rotation": rot, "scale": scale}, comp: data}


def plane(tag, mat, pos, rot, size):
    return entity(tag, pos, rot, [size, size, 1.0], 'meshRenderer',
                  {"isSkinned": False, "materialUUID": mat, "meshIndex": 0, "modelUUID": PLANE})


def camera(pos, rot):
    return entity('Camera', pos, rot, [1.0] * 3, 'camera',
                  {"farClip": 1000.0, "nearClip": 0.05, "orthographicFar": 1.0, "orthographicNear": -1.0,
                   "orthographicSize": 10.0, "projection": 0, "verticalFOV": 45.0})


def scene(name, n, ents):
    write(os.path.join(ASSETS, 'scenes', name + '.luth'), {"version": 2, "environment": ENV, "entities": ents})
    write(os.path.join(ASSETS, 'scenes', name + '.luth.meta'), {
        "dependencies": [], "type_settings": {}, "uuid": uid(0xa, n), "version": 1})
    print('scene   ', name)


card  = material('qa_exposure_card', 1, 0.0, 1.0)
floor = material('qa_exposure_floor', 2, 0.5, 1.0)
wall  = material('qa_exposure_wall', 3, 0.0, 64.0)

scene('qa_exposure_card', 1, [camera([0.0] * 3, [0.0] * 3), plane('Card', card, [0.0, 0.0, -2.0], [0.0] * 3, 10.0)])

# A Lambertian floor under a sun straight above returns albedo / pi x E. The wall is out of the sun's and the floor view's way.
scene('qa_exposure_step', 2, [
    camera([0.0, 4.0, 0.0], [-90.0, 0.0, 0.0]),
    entity('Sun', [0.0, 50.0, 0.0], [-90.0, 0.0, 0.0], [1.0] * 3, 'directionalLight',
           {"color": [1.0] * 3, "intensity": 63.0 * math.pi / 0.5, "castShadows": False}),
    plane('Floor', floor, [0.0] * 3, [-90.0, 0.0, 0.0], 10.0),
    plane('Wall', wall, [0.0, 4.0, 40.0], [0.0, 180.0, 0.0], 10.0)])
