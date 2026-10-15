"""Blend-coverage fixture: black, non-reflective blended panels (alpha 0.3 and 0.7) in front of a uniform emissive
backdrop, no other light. Both tiers must pass (1 - alpha) of the backdrop through each panel: raster by blending,
the path tracer by stochastic coverage. Closed form, so a tier that renders a blended surface opaque reads 0.

  python make_blend_fixtures.py     writes samples/assets/{materials,scenes}/qa_blend_coverage*
"""
import json
import os

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
ASSETS = os.path.join(ROOT, 'samples', 'assets')
PLANE = 'd9399440-9110-4ed9-af43-d9ea2f98fdd3'   # engine unit plane (facing +Z), as in make_reference_fixtures.py
SHADER = 'dce001da-6901-4c29-bfd5-0ba5df122c23'
ALPHAS = (0.3, 0.7)


def uid(n):
    return 'fb000000-0000-4000-a000-%012x' % (0xb1e0d0 + n)


def write(path, obj):
    with open(path, 'w', newline='\n') as f:
        json.dump(obj, f, indent=1)


def material(name, n, color, render_mode, emissive):
    write(os.path.join(ASSETS, 'materials', name + '.mat'), {
        "version": 3, "shader": SHADER, "render_mode": render_mode, "alpha_cutoff": 0.5, "blend_src": 2,
        "blend_dst": 3, "alpha_from_diffuse": 0, "cull_mode": 2, "color": color, "emissive": emissive,
        "metalness": 0.0, "roughness": 1.0, "specular": 0.0, "textures": []})
    write(os.path.join(ASSETS, 'materials', name + '.mat.meta'),
          {"dependencies": [], "type_settings": {}, "uuid": uid(n), "version": 1})
    return uid(n)


def mesh(n, tag, mat, pos, scale):
    return {"active": True, "parent": "", "tag": tag, "uuid": uid(100 + n),
            "transform": {"position": pos, "rotation": [0.0, 0.0, 0.0], "scale": scale},
            "meshRenderer": {"isSkinned": False, "materialUUID": mat, "meshIndex": 0, "modelUUID": PLANE}}


backdrop = material('qa_blend_backdrop', 1, [0.0, 0.0, 0.0, 1.0], 0, [1.0, 1.0, 1.0, 1.0])
ents = [{"active": True, "parent": "", "tag": "Camera", "uuid": uid(100),
         "transform": {"position": [0.0, 0.0, 3.0], "rotation": [0.0, 0.0, 0.0], "scale": [1.0, 1.0, 1.0]},
         "camera": {"farClip": 100.0, "nearClip": 0.01, "orthographicFar": 1.0, "orthographicNear": -1.0,
                    "orthographicSize": 10.0, "projection": 0, "verticalFOV": 40.0}},
        mesh(1, 'Backdrop', backdrop, [0.0, 0.0, -1.0], [4.0, 3.0, 1.0])]
for i, a in enumerate(ALPHAS):
    m = material('qa_blend_a%02d' % round(a * 100), 2 + i, [0.0, 0.0, 0.0, a], 2, [0.0, 0.0, 0.0, 1.0])
    ents.append(mesh(2 + i, 'Blend%02d' % round(a * 100), m, [-0.6 + 1.2 * i, 0.0, 0.0], [0.5, 0.5, 1.0]))
write(os.path.join(ASSETS, 'scenes', 'qa_blend_coverage.luth'),
      {"version": 2, "environment": {"sky": {"hdri": "00000000-0000-0000-0000-000000000000", "intensity": 1.0,
                                             "rotation": 0.0, "sunThreshold": 0.0}, "exposure": {"ev100": -0.263}},
       "entities": ents})
write(os.path.join(ASSETS, 'scenes', 'qa_blend_coverage.luth.meta'),
      {"dependencies": [], "type_settings": None, "uuid": uid(99), "version": 1})
# ROIs at 512x384, camera 40 deg vfov at z=3: panels at u = 0.5 -/+ 0.6 / (2 * 1.092 * 4/3), radius 0.1 heights.
print('rois  a30 0.294,0.5,0.1  a70 0.706,0.5,0.1  backdrop 0.5,0.15,0.08  expected', [round(1 - a, 2) for a in ALPHAS])
