"""Regenerates the shadow-ray fixtures (reference.ps1 'shadows' suite): where a raster shadow ray starts and ends.

  qa_shadow_contact   a 3 cm curb on a floor, lit at 45 degrees by the sun or by a point light (reference.ps1 mutes the
                      other). Its 3 cm shadow must be black: a ray that starts centimetres off the floor clears the curb.
  qa_shadow_ceiling   a 1 m emissive quad facing down, 1 m over the floor, seen from above: floor points at 45, 68 and 76
                      degrees. A ray that runs parallel to the segment it stands for ends on the emitter itself past 60.
  qa_shadow_acne      a floor and a far wall under a sun 5 degrees high, near plane 1 cm: nothing occludes, so every pixel
                      must be lit. A ray that starts too close to its surface hits it.

Run:  python scripts/quality/make_shadow_fixtures.py
"""
import json
import math
import os

REPO   = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
ASSETS = os.path.join(REPO, 'samples', 'assets')
FIXDIR = os.path.join(REPO, 'scripts', 'quality', 'fixtures')
SHADER = 'dce001da-6901-4c29-bfd5-0ba5df122c23'   # stock Lit
PLANE  = 'd9399440-9110-4ed9-af43-d9ea2f98fdd3'   # Plane.fbx: [-1,1]^2 in local XY, facing +Z
CUBE   = 'fd7f6b5d-9d15-4112-9a9f-b682bf62ca40'   # Cube.fbx: [-1,1]^3
ENV    = {"sky": {"hdri": "00000000-0000-0000-0000-000000000000", "intensity": 0.0, "rotation": 0.0,
                  "sunThreshold": 0.0},
          "exposure": {"ev100": -math.log2(1.2)}}
ASPECT = 4.0 / 3.0


def write(path, obj):
    with open(path, 'w', newline='\n') as f:
        f.write(json.dumps(obj, indent=4 if path.endswith('.meta') else 1))
        f.write('\n')


def uid(kind, n):
    # 9e = shadow-ray fixtures; kind 8 material, 9 entity, a scene.
    return f'9e000000-0000-4000-{kind:x}000-{n:012x}'


def material(name, n, albedo, emissive=0.0):
    write(os.path.join(ASSETS, 'materials', name + '.mat'), {
        "alpha_cutoff": 0.5, "alpha_from_diffuse": 0, "blend_dst": 3, "blend_src": 2,
        "color": [albedo, albedo, albedo, 1.0], "cull_mode": 0, "emissive": [emissive, emissive, emissive, 1.0],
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


def mesh(tag, model, mat, pos, rot, scale):
    return entity(tag, pos, rot, scale, 'meshRenderer',
                  {"isSkinned": False, "materialUUID": mat, "meshIndex": 0, "modelUUID": model})


def camera(pos, pitch, fov, near):
    return entity('Camera', pos, [pitch, 0.0, 0.0], [1.0] * 3, 'camera',
                  {"farClip": 1000.0, "nearClip": near, "orthographicFar": 1.0, "orthographicNear": -1.0,
                   "orthographicSize": 10.0, "projection": 0, "verticalFOV": fov})


def sun(rot):
    return entity('Sun', [0.0, 50.0, 0.0], rot, [1.0] * 3, 'directionalLight',
                  {"color": [1.0] * 3, "intensity": 10.0, "castShadows": True})


def scene(name, n, ents):
    write(os.path.join(ASSETS, 'scenes', name + '.luth'), {"version": 2, "environment": ENV, "entities": ents})
    write(os.path.join(ASSETS, 'scenes', name + '.luth.meta'), {
        "dependencies": [], "type_settings": {}, "uuid": uid(0xa, n), "version": 1})
    print('scene   ', name)


def top_roi(cam, fov, x, z, r):
    """ROI of a floor point for a camera looking straight down, r in metres."""
    t = cam[1] * math.tan(math.radians(fov) * 0.5)
    return [round(0.5 + (x - cam[0]) / (2.0 * t * ASPECT), 4), round(0.5 + (z - cam[2]) / (2.0 * t), 4),
            round(r / (2.0 * t), 4)]


white   = material('qa_shadow_white', 1, 0.8)
emitter = material('qa_shadow_emitter', 2, 0.0, 4.0)
rois = {}

# Lights travel along (+1, -1, 0), so the 3 cm curb at x = 0 shades the floor from its foot (1.5 cm) to 4.5 cm.
cam, fov = [0.0, 0.5, 0.0], 30.0
scene('qa_shadow_contact', 1, [
    camera(cam, -90.0, fov, 0.01), sun([-45.0, -90.0, 0.0]),
    mesh('Floor', PLANE, white, [0.0] * 3, [-90.0, 0.0, 0.0], [10.0, 10.0, 1.0]),
    mesh('Curb', CUBE, white, [0.0, 0.015, 0.0], [0.0] * 3, [0.015, 0.015, 1.0]),
    entity('Point', [-2.0, 2.0, 0.0], [0.0] * 3, [1.0] * 3, 'pointLight',
           {"color": [1.0] * 3, "intensity": 80.0, "range": 1000.0})])
rois['contact'] = {"shadow": top_roi(cam, fov, 0.030, 0.0, 0.009), "open": top_roi(cam, fov, -0.09, 0.0, 0.02)}

cam, fov = [2.5, 6.0, 0.0], 60.0
scene('qa_shadow_ceiling', 2, [
    camera(cam, -90.0, fov, 0.05),
    mesh('Floor', PLANE, white, [0.0] * 3, [-90.0, 0.0, 0.0], [10.0, 10.0, 1.0]),
    mesh('Emitter', PLANE, emitter, [0.0, 1.0, 0.0], [90.0, 0.0, 0.0], [0.5, 0.5, 1.0])])
rois['ceiling'] = {k: top_roi(cam, fov, x, 0.0, 0.2) for k, x in (('deg45', 1.0), ('deg68', 2.5), ('deg76', 4.0))}

# The floor ROI spans 5 to 20 m, the one under the wall 25 to 40 m; the wall (60 m away) faces the camera and the sun.
scene('qa_shadow_acne', 3, [
    camera([0.0, 2.0, 0.0], -10.0, 60.0, 0.01), sun([-5.0, 0.0, 0.0]),
    mesh('Floor', PLANE, white, [0.0] * 3, [-90.0, 0.0, 0.0], [200.0, 200.0, 1.0]),
    mesh('Wall', PLANE, white, [0.0, 10.0, -60.0], [0.0] * 3, [60.0, 10.0, 1.0])])
rois['acne'] = {"floor": [0.5, 0.75, 0.2], "far_floor": [0.5, 0.42, 0.02], "wall": [0.5, 0.25, 0.08]}

write(os.path.join(FIXDIR, 'qa_shadow_rois.json'), rois)
print('rois     qa_shadow_rois.json')
