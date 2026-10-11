"""Regenerates the area-light fixtures and their closed-form floor radiance (reference.ps1 'area' suite).

A one-sided Lambertian rect or disk light (luminance 1 nit, unit exposure) above a white diffuse floor, sky off, seen
by a camera looking straight down (the lights are not geometry, so they never block the view). The expected floor
radiance at each ROI is albedo / pi times the irradiance, from the exact polygon form factor (Lambert):
E = L / 2 sum_i theta_i (n . unit(u_i x u_{i+1})), u_i the corners seen from the floor point; the disk is a 256-gon.

  qa_area_rect          2 x 1 m rect at 1.5 m: ROIs under the centre, under a corner, beside it.
  qa_area_disk          disk r 0.8 m at 1.5 m: on axis (E = L pi r^2 / (r^2 + h^2)) and off axis.
  qa_area_rect_tilted   the rect tilted 50 degrees about X: the one-sided cosine, black behind the emitter.
  qa_area_horizon       a vertical rect sunk 0.3 m into the floor: the polygon clipped at the receivers' horizon.
  qa_area_glossy        the rect over a metal floor (roughness 0.35), oblique camera: LTC against the path tracer.

Run:  python scripts/quality/make_area_fixtures.py
"""
import json
import math
import os

import numpy as np

REPO   = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
ASSETS = os.path.join(REPO, 'samples', 'assets')
FIXDIR = os.path.join(REPO, 'scripts', 'quality', 'fixtures')
SHADER = 'dce001da-6901-4c29-bfd5-0ba5df122c23'   # stock Lit
PLANE  = 'd9399440-9110-4ed9-af43-d9ea2f98fdd3'   # Plane.fbx: [-1,1]^2 in local XY, facing +Z
ENV    = {"sky": {"hdri": "00000000-0000-0000-0000-000000000000", "intensity": 0.0, "rotation": 0.0,
                  "sunThreshold": 0.0},
          "exposure": {"ev100": -math.log2(1.2)}}
ALBEDO, H, LUM = 0.8, 1.5, 1.0
R = 0.025


def write(path, obj):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, 'w', newline='\n') as f:
        f.write(json.dumps(obj, indent=4 if path.endswith('.meta') else 1))
        f.write('\n')


def uid(kind, n):
    # 9b = area-light fixtures; kind 8 material, 9 entity, a scene.
    return f'9b000000-0000-4000-{kind:x}000-{n:012x}'


def material(name, n, color, metal=0.0, rough=1.0):
    mat = {"alpha_cutoff": 0.5, "alpha_from_diffuse": 0, "blend_dst": 3, "blend_src": 2,
           "color": color + [1.0], "cull_mode": 0, "emissive": [0.0, 0.0, 0.0, 1.0],
           "metalness": metal, "render_mode": 0, "roughness": rough, "specular": 0.0 if metal == 0.0 else 1.0,
           "version": 2, "shader": SHADER, "textures": [], "uniforms": None}
    write(os.path.join(ASSETS, 'materials', name + '.mat'), mat)
    write(os.path.join(ASSETS, 'materials', name + '.mat.meta'), {
        "dependencies": [], "type_settings": {"blend_mode": "Opaque", "shader": "Lit"}, "uuid": uid(8, n),
        "version": 1})
    return uid(8, n)


def entity(n, tag, pos, rot, comp=None, data=None):
    e = {"active": True, "parent": "", "tag": tag, "uuid": uid(9, n),
         "transform": {"position": pos, "rotation": rot, "scale": [1.0, 1.0, 1.0]}}
    if comp: e[comp] = data
    return e


def scene(name, n, ents):
    write(os.path.join(ASSETS, 'scenes', name + '.luth'), {"version": 2, "environment": ENV, "entities": ents})
    write(os.path.join(ASSETS, 'scenes', name + '.luth.meta'), {
        "dependencies": [], "type_settings": {}, "uuid": uid(0xa, n), "version": 1})
    print('scene   ', name)


def camera(n, pos, pitch, fov):
    return entity(n, 'Camera', pos, [pitch, 0.0, 0.0], 'camera',
                  {"farClip": 1000.0, "nearClip": 0.05, "orthographicFar": 1.0, "orthographicNear": -1.0,
                   "orthographicSize": 10.0, "projection": 0, "verticalFOV": fov})


def project(cam, pitch, fov, p, aspect=4.0 / 3.0):
    pr = math.radians(pitch)
    f = (0.0, math.sin(pr), -math.cos(pr)); up = (0.0, math.cos(pr), math.sin(pr)); right = (1.0, 0.0, 0.0)
    d = [p[i] - cam[i] for i in range(3)]
    z = sum(d[i] * f[i] for i in range(3))
    t = math.tan(math.radians(fov) * 0.5)
    x = sum(d[i] * right[i] for i in range(3)) / z
    y = sum(d[i] * up[i] for i in range(3)) / z
    return [round(0.5 + x / (2.0 * t * aspect), 4), round(0.5 - y / (2.0 * t), 4)]


def rot_x(deg):
    a = math.radians(deg)
    return np.array([[1, 0, 0], [0, math.cos(a), -math.sin(a)], [0, math.sin(a), math.cos(a)]])


def light_frame(rx_deg):
    """Entity rotation [rx, 0, 0]: X axis stays, -Z (the emitting side) and Y turn about X."""
    M = rot_x(rx_deg)
    return M @ np.array([1.0, 0, 0]), M @ np.array([0, 1.0, 0]), M @ np.array([0, 0, -1.0])


def clip_horizon(x, n, poly):
    """The part of the polygon above the receiver's tangent plane (Sutherland-Hodgman)."""
    out = []
    for i in range(len(poly)):
        a, b = poly[i], poly[(i + 1) % len(poly)]
        da, db = np.dot(a - x, n), np.dot(b - x, n)
        if da >= 0.0: out.append(a)
        if (da >= 0.0) != (db >= 0.0): out.append(a + (b - a) * (da / (da - db)))
    return out


def irradiance(x, n, poly, normal_l):
    """Lambert's polygon formula (exact) on the part above the horizon; 0 behind the one-sided emitter."""
    if np.dot(normal_l, x - np.mean(poly, axis=0)) <= 0.0: return 0.0
    poly = clip_horizon(x, n, poly)
    if len(poly) < 3: return 0.0
    u = [p - x for p in poly]
    s = 0.0
    for i in range(len(u)):
        a, b = u[i] / np.linalg.norm(u[i]), u[(i + 1) % len(u)] / np.linalg.norm(u[(i + 1) % len(u)])
        c = np.cross(a, b); cn = np.linalg.norm(c)
        if cn < 1e-12: continue
        s += math.acos(np.clip(np.dot(a, b), -1.0, 1.0)) * np.dot(n, c / cn)
    return LUM * abs(s) / 2.0


def rect_poly(c, T, B, hw, hh):
    return [c - hw * T - hh * B, c + hw * T - hh * B, c + hw * T + hh * B, c - hw * T + hh * B]


def disk_poly(c, T, B, r, k=256):
    return [c + r * (math.cos(2 * math.pi * i / k) * T + math.sin(2 * math.pi * i / k) * B) for i in range(k)]


floor = material('qa_area_floor', 1, [ALBEDO] * 3)
metal = material('qa_area_metal', 2, [0.9, 0.9, 0.9], metal=1.0, rough=0.35)
FLOOR = lambda n, m=floor: entity(n, 'Floor', [0.0, 0.0, 0.0], [-90.0, 0.0, 0.0], 'meshRenderer',
                                  {"isSkinned": False, "materialUUID": m, "meshIndex": 0, "modelUUID": PLANE})
FLOOR_SCALE = [10.0, 10.0, 1.0]
CAM_TOP, PITCH_TOP, FOV_TOP = [0.0, 6.0, 0.0001], -89.999, 60.0
up = np.array([0.0, 1.0, 0.0])

rois, expect = {}, {}
n_scene, n_ent = 1, 1
for name, shape, rx, pts in [
        ('qa_area_rect', 'Rect', 0.0, {"centre": [0.0, 0.0, 0.0], "corner": [1.0, 0.0, 0.5], "beside": [2.2, 0.0, 0.0]}),
        ('qa_area_disk', 'Disk', 0.0, {"axis": [0.0, 0.0, 0.0], "off": [1.4, 0.0, 0.6]}),
        ('qa_area_rect_tilted', 'Rect', 50.0, {"centre": [0.0, 0.0, 0.0], "front": [0.0, 0.0, -1.2],
                                               "back": [0.0, 0.0, 1.5]})]:
    # Entity rotation: -90 about X turns -Z (emitting) to -Y (down); the tilt adds on top.
    T, B, N = light_frame(-90.0 + rx)
    c = np.array([0.0, H, 0.0])
    data = {"shape": shape, "color": [1.0, 1.0, 1.0], "intensity": LUM, "width": 2.0, "height": 1.0, "radius": 0.8,
            "range": 1000.0, "castShadows": True, "volumetricScattering": 1.0}
    ents = [camera(n_ent, CAM_TOP, PITCH_TOP, FOV_TOP), FLOOR(n_ent + 1),
            entity(n_ent + 2, 'Area', [0.0, H, 0.0], [-90.0 + rx, 0.0, 0.0], 'areaLight', data)]
    ents[1]['transform']['scale'] = FLOOR_SCALE
    n_ent += 3
    scene(name, n_scene, ents); n_scene += 1
    poly = rect_poly(c, T, B, 1.0, 0.5) if shape == 'Rect' else disk_poly(c, T, B, 0.8)
    rois[name] = {k: project(CAM_TOP, PITCH_TOP, FOV_TOP, p) + [R] for k, p in pts.items()}
    expect[name] = {k: ALBEDO / math.pi * irradiance(np.array(p), up, poly, N) for k, p in pts.items()}

# A vertical rect facing +Z (yaw 180), centre 0.3 m up, 1.2 m tall: its lower 0.3 m is below the floor's horizon.
c = np.array([0.0, 0.3, -0.5]); T, B, N = np.array([-1.0, 0, 0]), np.array([0, 1.0, 0]), np.array([0, 0, 1.0])
data = {"shape": "Rect", "color": [1.0, 1.0, 1.0], "intensity": LUM, "width": 2.0, "height": 1.2, "radius": 0.8,
        "range": 1000.0, "castShadows": True, "volumetricScattering": 1.0}
ents = [camera(n_ent, CAM_TOP, PITCH_TOP, FOV_TOP), FLOOR(n_ent + 1),
        entity(n_ent + 2, 'Area', c.tolist(), [0.0, 180.0, 0.0], 'areaLight', data)]
ents[1]['transform']['scale'] = FLOOR_SCALE
n_ent += 3
scene('qa_area_horizon', n_scene, ents); n_scene += 1
pts = {"near": [0.0, 0.0, -0.2], "mid": [0.6, 0.0, 0.4], "far": [-1.0, 0.0, 1.2]}
poly = rect_poly(c, T, B, 1.0, 0.6)
rois['qa_area_horizon'] = {k: project(CAM_TOP, PITCH_TOP, FOV_TOP, p) + [R] for k, p in pts.items()}
expect['qa_area_horizon'] = {k: ALBEDO / math.pi * irradiance(np.array(p), up, poly, N) for k, p in pts.items()}

# Glossy metal floor, oblique camera: the LTC specular against the path tracer (no closed form).
T, B, N = light_frame(-90.0)
data = {"shape": "Rect", "color": [1.0, 1.0, 1.0], "intensity": LUM, "width": 2.0, "height": 1.0, "radius": 0.8,
        "range": 1000.0, "castShadows": True, "volumetricScattering": 1.0}
CAM_G, PITCH_G, FOV_G = [0.0, 2.5, 5.0], -25.0, 55.0
ents = [camera(n_ent, CAM_G, PITCH_G, FOV_G), FLOOR(n_ent + 1, metal),
        entity(n_ent + 2, 'Area', [0.0, H, 0.0], [-90.0, 0.0, 0.0], 'areaLight', data)]
ents[1]['transform']['scale'] = FLOOR_SCALE
n_ent += 3
scene('qa_area_glossy', n_scene, ents); n_scene += 1
rois['qa_area_glossy'] = {"highlight": project(CAM_G, PITCH_G, FOV_G, [0.0, 0.0, -0.9]) + [0.06]}

write(os.path.join(FIXDIR, 'qa_area_rois.json'), {"rois": rois, "expected": expect})
print('rois     qa_area_rois.json')
for k, v in expect.items():
    print('%-22s %s' % (k, ', '.join('%s %.5f' % (a, b) for a, b in v.items())))
