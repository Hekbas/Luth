"""Regenerates the participating-media fixtures and their closed-form expected images (reference.ps1 'fog' suite).

Every scene carries the scene medium (environment.fog) and renders at unit exposure; LuthShot needs --fog on. The
expected images are computed here, independently of the engine's media code, per pixel centre for a 320 x 240
capture (4:3, the camera model of make_reference_fixtures.project), and written as float PFM: into
scripts/quality/fixtures/fog by default, or only them into DIR with --expected DIR (reference.ps1 does this).

  qa_fog_absorb       albedo-0 homogeneous medium in front of an emissive wall (Le = 1): L = exp(-sigma_t d).
  qa_fog_absorb_exp   the same through an exponential height medium (base at the camera, falloff 0.3).
  qa_fog_sun          sun-only single scattering in a homogeneous slab under a top height, no geometry, sky off
                      (sun above the frame):
                      L = albedo p(theta) E exp(-sigma h0 / mu_s) (1 - exp(-sigma m L)) / (sigma m), m = 1 - w_y / mu_s
                      (sun transmittance through the slab included). The PT runs with maxBounces 1.
  qa_fog_furnace      albedo-1 slab in a uniform sky (Le = 1), no geometry: every pixel reads 1 for the raster
                      (single scatter + unattenuated sky term). qa_fog_furnace_floor closes the slab from below with
                      an emissive black floor (Le = 1) so the path tracer, multiple scattering and all, also reads 1.
  qa_fog_shaft        a roof with an alpha-cutout hole pattern under a high sun, black floor and walls: shafts are
                      the cutouts' holes; qa_fog_shaft_solid is the same roof without the texture (the control).
  qa_fog_sealed       a closed box of black walls in a sunlit, sky-lit world: fog inside must stay black.
                      qa_fog_open is the same box without its roof (the lit reference).

Run:  python scripts/quality/make_fog_fixtures.py [--expected DIR]
"""
import json
import math
import os
import sys

import numpy as np
from PIL import Image


class ref:   # the shared conventions of make_reference_fixtures.py (not imported: importing it regenerates everything)
    REPO   = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
    ASSETS = os.path.join(REPO, 'samples', 'assets')
    FIXDIR = os.path.join(REPO, 'scripts', 'quality', 'fixtures')
    SHADER = 'dce001da-6901-4c29-bfd5-0ba5df122c23'   # stock Lit
    PLANE  = 'd9399440-9110-4ed9-af43-d9ea2f98fdd3'   # Plane.fbx: [-1,1]^2 in local XY, facing +Z
    CUBE   = 'fd7f6b5d-9d15-4112-9a9f-b682bf62ca40'   # Cube.fbx: [-1,1]^3
    FIXTURE_ENV = {"sky": {"hdri": "00000000-0000-0000-0000-000000000000", "intensity": 1.0, "rotation": 0.0,
                           "sunThreshold": 0.0},
                   "exposure": {"ev100": -math.log2(1.2)}}

    @staticmethod
    def write(path, obj):
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, 'w', newline='\n') as f:
            f.write(json.dumps(obj, indent=4 if path.endswith('.meta') else 1))
            f.write('\n')

    @staticmethod
    def project(cam_pos, pitch_deg, fov_deg, p, aspect=4.0 / 3.0):
        pr = math.radians(pitch_deg)
        f = (0.0, math.sin(pr), -math.cos(pr)); up = (0.0, math.cos(pr), math.sin(pr)); right = (1.0, 0.0, 0.0)
        d = [p[i] - cam_pos[i] for i in range(3)]
        z = sum(d[i] * f[i] for i in range(3))
        t = math.tan(math.radians(fov_deg) * 0.5)
        x = sum(d[i] * right[i] for i in range(3)) / z
        y = sum(d[i] * up[i] for i in range(3)) / z
        return [round(0.5 + x / (2.0 * t * aspect), 4), round(0.5 - y / (2.0 * t), 4)]


ASSETS, FIXDIR = ref.ASSETS, ref.FIXDIR
W, H = 320, 240
EXPECT_ONLY = '--expected' in sys.argv
EXPECT_DIR = sys.argv[sys.argv.index('--expected') + 1] if EXPECT_ONLY else os.path.join(FIXDIR, 'fog')


def fog_env(extinction, albedo, g, base=0.0, falloff=0.0, height=100.0, sky=1.0):
    env = json.loads(json.dumps(ref.FIXTURE_ENV))
    env['sky']['intensity'] = sky
    env['fog'] = {"enabled": True, "extinction": extinction, "baseHeight": base, "falloff": falloff, "height": height,
                  "albedo": [albedo, albedo, albedo], "anisotropy": g}
    return env


def write_scene(name, n, env, ents):
    if EXPECT_ONLY: return
    ref.write(os.path.join(ASSETS, 'scenes', name + '.luth'), {"version": 2, "environment": env, "entities": ents})
    ref.write(os.path.join(ASSETS, 'scenes', name + '.luth.meta'), {
        "dependencies": [], "type_settings": {}, "uuid": uid(0xa, n), "version": 1})
    print('scene   ', name)


def uid(kind, n):
    # fc = fog fixtures; kind 7 texture, 8 material, 9 entity, a scene.
    return f'fc000000-0000-4000-{kind:x}000-{n:012x}'


def material(name, n, albedo, emissive=0.0, textures=(), render_mode=0, blend='Opaque'):
    if EXPECT_ONLY: return uid(8, n)
    mat = {"alpha_cutoff": 0.5, "alpha_from_diffuse": 0, "blend_dst": 3, "blend_src": 2,
           "color": [albedo, albedo, albedo, 1.0], "cull_mode": 0, "emissive": [emissive, emissive, emissive, 1.0],
           "metalness": 0.0, "render_mode": render_mode, "roughness": 1.0, "specular": 0.0,
           "version": 2, "shader": ref.SHADER, "textures": list(textures), "uniforms": None}
    ref.write(os.path.join(ASSETS, 'materials', name + '.mat'), mat)
    ref.write(os.path.join(ASSETS, 'materials', name + '.mat.meta'), {
        "dependencies": [], "type_settings": {"blend_mode": blend, "shader": "Lit"}, "uuid": uid(8, n), "version": 1})
    return uid(8, n)


def entity(n, tag, pos, rot, scale, comp=None, data=None):
    e = {"active": True, "parent": "", "tag": tag, "uuid": uid(9, n),
         "transform": {"position": pos, "rotation": rot, "scale": scale}}
    if comp: e[comp] = data
    return e


def mesh(n, tag, model, mat, pos, rot, scale):
    return entity(n, tag, pos, rot, scale, 'meshRenderer',
                  {"isSkinned": False, "materialUUID": mat, "meshIndex": 0, "modelUUID": model})


def camera(n, pos, pitch, fov):
    return entity(n, 'Camera', pos, [pitch, 0.0, 0.0], [1.0, 1.0, 1.0], 'camera',
                  {"farClip": 1000.0, "nearClip": 0.05, "orthographicFar": 1.0, "orthographicNear": -1.0,
                   "orthographicSize": 10.0, "projection": 0, "verticalFOV": fov})


def sun(n, toward, lux):
    # Entity forward (-Z after rotation) points along -toward: yaw then pitch (make_reference_fixtures convention).
    yaw = math.degrees(math.atan2(toward[0], toward[2]))
    pitch = -math.degrees(math.asin(toward[1]))
    return entity(n, 'Sun', [0.0, 50.0, 0.0], [pitch, yaw, 0.0], [1.0, 1.0, 1.0], 'directionalLight',
                  {"color": [1.0, 1.0, 1.0], "intensity": lux, "castShadows": True})


def toward_sun(elev_deg, az_deg):
    # az 0 = straight ahead of a camera looking down -Z, positive to the right (+X).
    e, a = math.radians(elev_deg), math.radians(az_deg)
    return (math.cos(e) * math.sin(a), math.sin(e), -math.cos(e) * math.cos(a))


def pixel_dirs(pitch_deg, fov_deg):
    """Unit view-ray directions at pixel centres (row 0 = top), the engine's pitch-only camera."""
    p = math.radians(pitch_deg)
    f = np.array([0.0, math.sin(p), -math.cos(p)]); up = np.array([0.0, math.cos(p), math.sin(p)])
    right = np.array([1.0, 0.0, 0.0])
    t = math.tan(math.radians(fov_deg) * 0.5)
    x = ((np.arange(W) + 0.5) / W * 2.0 - 1.0) * t * (W / H)
    y = (1.0 - (np.arange(H) + 0.5) / H * 2.0) * t
    d = f[None, None, :] + x[None, :, None] * right[None, None, :] + y[:, None, None] * up[None, None, :]
    return d / np.linalg.norm(d, axis=2, keepdims=True)


def phase_hg(cos_t, g):
    return (1.0 - g * g) / (4.0 * math.pi * (1.0 + g * g - 2.0 * g * cos_t) ** 1.5)


def write_pfm(path, img):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    rgb = np.repeat(img[:, :, None], 3, axis=2).astype('<f4') if img.ndim == 2 else img.astype('<f4')
    with open(path, 'wb') as f:
        f.write(f'PF\n{W} {H}\n-1.0\n'.encode('ascii'))
        f.write(rgb[::-1].tobytes())   # PFM rows run bottom to top


n_ent, n_mat, n_scene = 1, 1, 1
rois = {}

# ---- Transmittance: absorbing media in front of an emissive wall ----
wall_emit = material('qa_fog_wall_emit', n_mat, 0.0, emissive=1.0); n_mat += 1
cam = [0.0, 2.0, 0.0]; WALL_Z = -6.0
d = pixel_dirs(0.0, 60.0)
dist = (WALL_Z - cam[2]) / d[:, :, 2]          # ray length to the wall plane z = -6
for name, falloff, sigma in (('qa_fog_absorb', 0.0, 0.15), ('qa_fog_absorb_exp', 0.3, 0.15)):
    ents = [camera(n_ent, cam, 0.0, 60.0),
            mesh(n_ent + 1, 'Wall', ref.PLANE, wall_emit, [0.0, 2.0, WALL_Z], [0.0, 0.0, 0.0], [40.0, 40.0, 1.0])]
    n_ent += 2
    write_scene(name, n_scene, fog_env(sigma, 0.0, 0.0, base=cam[1], falloff=falloff, height=500.0), ents)
    n_scene += 1
    if falloff == 0.0:
        tau = sigma * dist
    else:
        a = falloff * d[:, :, 1] * dist   # exact integral of sigma exp(-k (y - y0)) along the ray from y0 = base
        tau = sigma * dist * np.where(np.abs(a) < 1e-6, 1.0 - 0.5 * a, (1.0 - np.exp(-a)) / np.where(a == 0, 1, a))
    write_pfm(os.path.join(EXPECT_DIR, name + '.pfm'), np.exp(-tau))

# ---- Sun-only single scattering in a homogeneous slab ----
SUN_TOWARD = toward_sun(55.0, 25.0)   # above the frame: the visible disk is not part of the closed form
E_SUN, SIG, ALB, G, TOP = 10.0, 0.04, 0.8, 0.6, 30.0
cam = [0.0, 2.0, 0.0]; pitch = 10.0
ents = [camera(n_ent, cam, pitch, 60.0), sun(n_ent + 1, SUN_TOWARD, E_SUN)]
n_ent += 2
write_scene('qa_fog_sun', n_scene, fog_env(SIG, ALB, G, base=0.0, falloff=0.0, height=TOP), ents); n_scene += 1
d = pixel_dirs(pitch, 60.0)
mu = SUN_TOWARD[1]; wy = d[:, :, 1]
cos_t = d[:, :, 0] * SUN_TOWARD[0] + d[:, :, 1] * SUN_TOWARD[1] + d[:, :, 2] * SUN_TOWARD[2]
h0 = TOP - cam[1]
L = np.where(wy > 1e-9, h0 / np.maximum(wy, 1e-9), np.inf)
m = 1.0 - wy / mu
sm = SIG * m
with np.errstate(over='ignore', invalid='ignore', divide='ignore'):
    seg = np.where(np.abs(sm) < 1e-9, L, (1.0 - np.exp(-sm * L)) / sm)
img = ALB * SIG * phase_hg(cos_t, G) * E_SUN * math.exp(-SIG * h0 / mu) * seg
write_pfm(os.path.join(EXPECT_DIR, 'qa_fog_sun.pfm'), img)
write_pfm(os.path.join(EXPECT_DIR, 'qa_fog_sun.negg.pfm'),   # the phase-sign control's prediction
          ALB * SIG * phase_hg(cos_t, -G) * E_SUN * math.exp(-SIG * h0 / mu) * seg)

# ---- Furnace: albedo 1 slab in a uniform sky ----
floor_emit = material('qa_fog_floor_emit', n_mat, 0.0, emissive=1.0); n_mat += 1
cam = [0.0, 5.0, 0.0]
for name, floor in (('qa_fog_furnace', False), ('qa_fog_furnace_floor', True)):
    ents = [camera(n_ent, cam, 0.0, 70.0)]
    if floor:
        ents.append(mesh(n_ent + 1, 'Floor', ref.PLANE, floor_emit, [0.0, 0.0, 0.0], [-90.0, 0.0, 0.0],
                         [2000.0, 2000.0, 1.0]))
    n_ent += 2
    write_scene(name, n_scene, fog_env(0.1, 1.0, 0.5, base=0.0, falloff=0.0, height=10.0), ents); n_scene += 1

# ---- Cutout shafts ----
img = Image.new('RGBA', (512, 512), (40, 40, 40, 255))
px = img.load()
HOLES = 4
for y in range(512):
    for x in range(512):
        cx, cy = (x % (512 // HOLES)) - 64, (y % (512 // HOLES)) - 64
        if cx * cx + cy * cy < 22 * 22: px[x, y] = (40, 40, 40, 0)
tex_path = os.path.join(ASSETS, 'textures', 'qa_fog_holes.png')
if not EXPECT_ONLY:
    os.makedirs(os.path.dirname(tex_path), exist_ok=True)
    img.save(tex_path)
    ref.write(tex_path + '.meta', {"dependencies": [], "type_settings": {
        "compression": "none", "compression_quality": 1, "filter_mag": 0, "filter_min": 0, "generate_mipmaps": True,
        "role": 0, "wrap_mode": 1}, "uuid": uid(7, 1), "version": 1})
holes = material('qa_fog_roof_cutout', n_mat, 0.0, textures=[{"type": 0, "useTexture": True, "uuid": uid(7, 1), "uv": 0}],
                 render_mode=1, blend='Cutout'); n_mat += 1
solid = material('qa_fog_roof_solid', n_mat, 0.0); n_mat += 1
black = material('qa_fog_black', n_mat, 0.0); n_mat += 1
SHAFT_SUN = toward_sun(70.0, 15.0)
cam = [0.0, 2.5, 7.0]; pitch = 8.0; fov = 60.0; ROOF_Y = 6.0
for name, roof in (('qa_fog_shaft', holes), ('qa_fog_shaft_solid', solid)):
    ents = [camera(n_ent, cam, pitch, fov), sun(n_ent + 1, SHAFT_SUN, 20.0),
            mesh(n_ent + 2, 'Floor', ref.PLANE, black, [0.0, 0.0, 0.0], [-90.0, 0.0, 0.0], [12.0, 12.0, 1.0]),
            mesh(n_ent + 3, 'Back', ref.PLANE, black, [0.0, 3.0, -6.0], [0.0, 0.0, 0.0], [12.0, 6.0, 1.0]),
            mesh(n_ent + 4, 'Roof', ref.PLANE, roof, [0.0, ROOF_Y, 0.0], [90.0, 0.0, 0.0], [6.0, 6.0, 1.0])]
    n_ent += 5
    write_scene(name, n_scene, fog_env(0.08, 0.8, 0.4, base=0.0, falloff=0.0, height=20.0, sky=0.0), ents)
    n_scene += 1
# Hole centres on the roof (12 m plane, 4 x 4 holes): ROI on the shaft halfway down, and between two shafts.
roof_hole = [-6.0 + 1.5 + 3.0 * 1, ROOF_Y, -6.0 + 1.5 + 3.0 * 2]
t_mid = (ROOF_Y - 3.0) / SHAFT_SUN[1]
shaft_mid = [roof_hole[i] - SHAFT_SUN[i] * t_mid for i in range(3)]
between = [shaft_mid[0] + 1.5, shaft_mid[1], shaft_mid[2]]
rois['shaft'] = {"lit": ref.project(cam, pitch, fov, shaft_mid) + [0.015],
                 "dark": ref.project(cam, pitch, fov, between) + [0.015]}

# ---- Sealed room vs open room ----
cam = [0.0, 1.5, 2.0]
for name, roofed in (('qa_fog_sealed', True), ('qa_fog_open', False)):
    ents = [camera(n_ent, cam, 0.0, 70.0), sun(n_ent + 1, toward_sun(60.0, 10.0), 50.0)]
    walls = [([0.0, -0.5, 0.0], [6.0, 0.5, 6.0]),   # floor slab
             ([0.0, 2.5, -5.5], [6.0, 3.0, 0.5]), ([0.0, 2.5, 5.5], [6.0, 3.0, 0.5]),
             ([-5.5, 2.5, 0.0], [0.5, 3.0, 6.0]), ([5.5, 2.5, 0.0], [0.5, 3.0, 6.0])]
    if roofed: walls.append(([0.0, 5.5, 0.0], [6.0, 0.5, 6.0]))
    for k, (pos, half) in enumerate(walls):
        ents.append(mesh(n_ent + 2 + k, 'Wall%d' % k, ref.CUBE, black, pos, [0.0, 0.0, 0.0], half))
    n_ent += 8
    write_scene(name, n_scene, fog_env(0.05, 0.9, 0.3, base=0.0, falloff=0.0, height=50.0), ents); n_scene += 1

if not EXPECT_ONLY:
    ref.write(os.path.join(FIXDIR, 'qa_fog_rois.json'), rois)
print('rois    ', rois)
