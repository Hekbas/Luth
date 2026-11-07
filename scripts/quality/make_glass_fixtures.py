"""Regenerates the glass-transmittance fixtures and their closed-form expected ratios (reference.ps1 'glass' suite).

A sun (or a point light, or a large emissive panel) shines through glass onto a white floor; the camera sits below
the glass so every floor pixel it sees is lit through the glass or in the open, never viewed through it. Each fixture
is scored as floor luminance under the glass divided by the open floor (ROIs in qa_glass_rois.json):

  qa_glass_slab / _oblique  a closed 5 cm slab, ior 1.5, attenuation colour C at 5 cm, sun at normal / 45 degrees:
                            T = (1-F)^2 exp(-sigma d / cos_t), sigma d = -ln C (internal reflections < 0.2%, ignored).
  qa_glass_pane / _oblique  a thin-walled pane (one quad), base colour c, 5 mm, attenuation C at 5 mm:
                            T = c (1-F)^2 e / (1 - F^2 e^2), e = C^(1 / cos_t).
  qa_glass_pane_closed      the same quad without thin-walled: the negative control (must fail the pane gate).
  qa_glass_point            a point light under a pane above the floor (ReSTIR DI vs the exhaustive loop, both tinted).
  qa_glass_panel            a slab and a pane under a large emissive panel, black sky: the path tracer with next-event
                            estimation (the shadow-ray transmittance) against BSDF sampling alone (real refraction and
                            Fresnel), the estimator the transmittance model shares nothing with.

Seen through glass (the camera looks at a 1-nit emissive backdrop, black sky; ROI behind the glass over the backdrop
beside it, per channel):

  qa_glass_view_pane        the thin pane: T = c (1-F)^2 e / (1 - F^2 e^2) at the view angle.
  qa_glass_view_block       a closed 0.6 m block, attenuation C at 0.6 m, authored OPAQUE render mode with a 5 cm
                            thickness: T = (1-F)^2 C; an opaque-mode route or the authored thickness both fail.

Run:  python scripts/quality/make_glass_fixtures.py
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

IOR, D_SLAB, D_PANE = 1.5, 0.05, 0.005
C_SLAB = [0.55, 0.8, 0.95]          # attenuation colour reached at the slab thickness
C_PANE = [0.9, 0.95, 0.7]           # attenuation colour reached at the pane thickness
TINT   = [0.9, 0.45, 0.25]          # thin-walled base colour (glTF thin-walled tint)
CAM, PITCH, FOV = [0.0, 2.2, 4.5], -30.0, 60.0


def write(path, obj):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, 'w', newline='\n') as f:
        f.write(json.dumps(obj, indent=4 if path.endswith('.meta') else 1))
        f.write('\n')


def uid(kind, n):
    # 9a = glass fixtures; kind 8 material, 9 entity, a scene.
    return f'9a000000-0000-4000-{kind:x}000-{n:012x}'


def project(p, aspect=4.0 / 3.0):
    pr = math.radians(PITCH)
    f = (0.0, math.sin(pr), -math.cos(pr)); up = (0.0, math.cos(pr), math.sin(pr)); right = (1.0, 0.0, 0.0)
    d = [p[i] - CAM[i] for i in range(3)]
    z = sum(d[i] * f[i] for i in range(3))
    t = math.tan(math.radians(FOV) * 0.5)
    x = sum(d[i] * right[i] for i in range(3)) / z
    y = sum(d[i] * up[i] for i in range(3)) / z
    return [round(0.5 + x / (2.0 * t * aspect), 4), round(0.5 - y / (2.0 * t), 4)]


def material(name, n, color, emissive=0.0, glass=None):
    mat = {"alpha_cutoff": 0.5, "alpha_from_diffuse": 0, "blend_dst": 3, "blend_src": 2,
           "color": color + [1.0], "cull_mode": 0, "emissive": [1.0, 1.0, 1.0, emissive],
           "metalness": 0.0, "render_mode": 0, "roughness": 1.0, "specular": 0.0,
           "version": 2, "shader": SHADER, "textures": [], "uniforms": None}
    if glass:
        mat.update({"roughness": 0.05, "specular": 1.0, "transmission": 1.0, "ior": IOR,
                    "thickness": glass['thickness'], "attenuation": glass['attenuation'],
                    "thinWalled": glass['thin']})
    write(os.path.join(ASSETS, 'materials', name + '.mat'), mat)
    write(os.path.join(ASSETS, 'materials', name + '.mat.meta'), {
        "dependencies": [], "type_settings": {"blend_mode": "Opaque", "shader": "Lit"}, "uuid": uid(8, n),
        "version": 1})
    return uid(8, n)


def entity(n, tag, pos, rot, scale, comp=None, data=None):
    e = {"active": True, "parent": "", "tag": tag, "uuid": uid(9, n),
         "transform": {"position": pos, "rotation": rot, "scale": scale}}
    if comp: e[comp] = data
    return e


def mesh(n, tag, model, mat, pos, rot, scale):
    return entity(n, tag, pos, rot, scale, 'meshRenderer',
                  {"isSkinned": False, "materialUUID": mat, "meshIndex": 0, "modelUUID": model})


def camera(n):
    return entity(n, 'Camera', CAM, [PITCH, 0.0, 0.0], [1.0, 1.0, 1.0], 'camera',
                  {"farClip": 1000.0, "nearClip": 0.05, "orthographicFar": 1.0, "orthographicNear": -1.0,
                   "orthographicSize": 10.0, "projection": 0, "verticalFOV": FOV})


def sun(n, elev_deg, az_deg, lux=1.0):
    e, a = math.radians(elev_deg), math.radians(az_deg)
    toward = (math.cos(e) * math.sin(a), math.sin(e), -math.cos(e) * math.cos(a))
    yaw = math.degrees(math.atan2(toward[0], toward[2]))
    pitch = -math.degrees(math.asin(toward[1]))
    return entity(n, 'Sun', [0.0, 50.0, 0.0], [pitch, yaw, 0.0], [1.0, 1.0, 1.0], 'directionalLight',
                  {"color": [1.0, 1.0, 1.0], "intensity": lux, "castShadows": True})


def scene(name, n, ents):
    write(os.path.join(ASSETS, 'scenes', name + '.luth'), {"version": 2, "environment": ENV, "entities": ents})
    write(os.path.join(ASSETS, 'scenes', name + '.luth.meta'), {
        "dependencies": [], "type_settings": {}, "uuid": uid(0xa, n), "version": 1})
    print('scene   ', name)


def fresnel(cos_i, eta):   # eta = n_i / n_t, the engine's F_Dielectric
    s2 = eta * eta * (1.0 - cos_i * cos_i)
    if s2 >= 1.0: return 1.0
    cos_t = math.sqrt(1.0 - s2)
    rs = (eta * cos_i - cos_t) / (eta * cos_i + cos_t)
    rp = (cos_i - eta * cos_t) / (cos_i + eta * cos_t)
    return 0.5 * (rs * rs + rp * rp)


def cos_t(cos_i):
    return math.sqrt(1.0 - (1.0 - cos_i * cos_i) / (IOR * IOR))


def slab_T(cos_i):
    F = fresnel(cos_i, 1.0 / IOR)
    return [(1.0 - F) ** 2 * c ** (1.0 / cos_t(cos_i)) for c in C_SLAB]


def pane_T(cos_i):
    F = fresnel(cos_i, 1.0 / IOR)
    out = []
    for c, k in zip(C_PANE, TINT):
        e = c ** (1.0 / cos_t(cos_i))
        out.append(k * (1.0 - F) ** 2 * e / (1.0 - F * F * e * e))
    return out


mats = {
    'floor': material('qa_glass_floor', 1, [0.8, 0.8, 0.8]),
    'slab':  material('qa_glass_slab', 2, [1.0, 1.0, 1.0],
                      glass={"thickness": D_SLAB, "attenuation": C_SLAB + [D_SLAB], "thin": False}),
    'pane':  material('qa_glass_pane', 3, TINT,
                      glass={"thickness": D_PANE, "attenuation": C_PANE + [D_PANE], "thin": True}),
    'paneC': material('qa_glass_pane_closed', 4, TINT,
                      glass={"thickness": D_PANE, "attenuation": C_PANE + [D_PANE], "thin": False}),
    'panel': material('qa_glass_panel', 5, [0.0, 0.0, 0.0], emissive=1.0),
}

FLOOR = lambda n: mesh(n, 'Floor', PLANE, mats['floor'], [0.0, 0.0, 0.0], [-90.0, 0.0, 0.0], [12.0, 12.0, 1.0])
GLASS_Y = 3.0
# Under-glass ROI floor points: the sun from straight above lights (0, 0, 0) through the glass; at 45 degrees from
# behind the camera the glass's shadow moves away from it by its height. Each open ROI sits beside its under ROI at
# the same depth (outside every glass footprint), so the floor's view-dependent terms cancel in the ratio. The camera
# stays below the glass, so it never sees the floor through it.
UNDER, UNDER_OBL = [0.0, 0.0, 0.0], [0.0, 0.0, -GLASS_Y]
OPEN, OPEN_OBL   = [2.4, 0.0, 0.0], [2.6, 0.0, -GLASS_Y]
R = 0.03

rois, expect = {}, {}
n_scene, n_ent = 1, 1
for name, mat, model, scale, elev in [
        ('qa_glass_slab', 'slab', CUBE, [1.6, D_SLAB * 0.5, 1.6], 90.0),
        ('qa_glass_slab_oblique', 'slab', CUBE, [1.6, D_SLAB * 0.5, 1.6], 45.0),
        ('qa_glass_pane', 'pane', PLANE, [1.6, 1.6, 1.0], 90.0),
        ('qa_glass_pane_oblique', 'pane', PLANE, [1.6, 1.6, 1.0], 45.0),
        ('qa_glass_pane_closed', 'paneC', PLANE, [1.6, 1.6, 1.0], 90.0)]:
    rot = [-90.0, 0.0, 0.0] if model == PLANE else [0.0, 0.0, 0.0]
    ents = [camera(n_ent), FLOOR(n_ent + 1), sun(n_ent + 2, elev, 180.0),
            mesh(n_ent + 3, 'Glass', model, mats[mat], [0.0, GLASS_Y, 0.0], rot, scale)]
    n_ent += 4
    scene(name, n_scene, ents); n_scene += 1
    under, opn = (UNDER, OPEN) if elev == 90.0 else (UNDER_OBL, OPEN_OBL)
    rois[name] = {"under": project(under) + [R], "open": project(opn) + [R]}
    ci = math.sin(math.radians(elev))
    expect[name] = slab_T(ci) if mat == 'slab' else pane_T(ci)

# Point light over a pane: the light at 4.5 m, the pane at 3 m, the floor below. ReSTIR DI vs the loop.
ents = [camera(n_ent), FLOOR(n_ent + 1),
        mesh(n_ent + 2, 'Glass', PLANE, mats['pane'], [0.0, GLASS_Y, 0.0], [-90.0, 0.0, 0.0], [1.6, 1.6, 1.0]),
        entity(n_ent + 3, 'Point', [0.0, 4.5, 0.0], [0.0, 0.0, 0.0], [1.0, 1.0, 1.0], 'pointLight',
               {"color": [1.0, 1.0, 1.0], "intensity": 8.0, "range": 40.0, "castShadows": True})]
n_ent += 4
scene('qa_glass_point', n_scene, ents); n_scene += 1
rois['qa_glass_point'] = {"under": project(UNDER) + [R], "open": project([0.0, 0.0, 2.4]) + [R]}

# Emissive panel over a slab and a pane, sky black: NEE (shadow-ray transmittance) vs BSDF sampling alone.
ents = [camera(n_ent), FLOOR(n_ent + 1),
        mesh(n_ent + 2, 'Panel', PLANE, mats['panel'], [0.0, 5.0, 0.0], [90.0, 0.0, 0.0], [8.0, 8.0, 1.0]),
        mesh(n_ent + 3, 'Slab', CUBE, mats['slab'], [-1.4, GLASS_Y, 0.0], [0.0, 0.0, 0.0], [1.0, D_SLAB * 0.5, 1.2]),
        mesh(n_ent + 4, 'Pane', PLANE, mats['pane'], [1.4, GLASS_Y, 0.0], [-90.0, 0.0, 0.0], [1.0, 1.2, 1.0])]
n_ent += 5
scene('qa_glass_panel', n_scene, ents); n_scene += 1
rois['qa_glass_panel'] = {"slab": project([-1.4, 0.0, 0.0]) + [R], "pane": project([1.4, 0.0, 0.0]) + [R],
                          "open": project([0.0, 0.0, 2.4]) + [R]}

# Seen through glass: emissive backdrop at z = -2, camera level with it at z = 4.5, glass on the left half.
CAM_V, PITCH_V, FOV_V = [0.0, 1.0, 4.5], 0.0, 40.0
C_BLOCK = [0.5, 0.75, 0.95]
mats['block'] = material('qa_glass_block', 6, [1.0, 1.0, 1.0],
                         glass={"thickness": 0.05, "attenuation": C_BLOCK + [0.6], "thin": False})
backdrop = material('qa_glass_backdrop', 7, [0.0, 0.0, 0.0], emissive=1.0)


def view_project(p, aspect=4.0 / 3.0):
    t = math.tan(math.radians(FOV_V) * 0.5)
    d = [p[i] - CAM_V[i] for i in range(3)]
    return [round(0.5 + d[0] / (-d[2]) / (2.0 * t * aspect), 4), round(0.5 - d[1] / (-d[2]) / (2.0 * t), 4)]


def view_cos(p):
    d = [p[i] - CAM_V[i] for i in range(3)]
    return abs(d[2]) / math.sqrt(sum(x * x for x in d))


behind, beside = [-0.75, 1.0, -2.0], [0.75, 1.0, -2.0]
for name, glass in [('qa_glass_view_pane', mesh(0, 'Glass', PLANE, mats['pane'], [-0.75, 1.0, 0.0], [0.0, 0.0, 0.0],
                                                [0.7, 0.9, 1.0])),
                    ('qa_glass_view_block', mesh(0, 'Glass', CUBE, mats['block'], [-0.75, 1.0, 0.0], [0.0, 0.0, 0.0],
                                                 [0.7, 0.9, 0.3]))]:
    glass['uuid'] = uid(9, n_ent)
    cam = entity(n_ent + 1, 'Camera', CAM_V, [PITCH_V, 0.0, 0.0], [1.0, 1.0, 1.0], 'camera',
                 {"farClip": 1000.0, "nearClip": 0.05, "orthographicFar": 1.0, "orthographicNear": -1.0,
                  "orthographicSize": 10.0, "projection": 0, "verticalFOV": FOV_V})
    ents = [cam, glass, mesh(n_ent + 2, 'Backdrop', PLANE, backdrop, [0.0, 1.0, -2.0], [0.0, 0.0, 0.0], [3.0, 2.0, 1.0])]
    n_ent += 3
    scene(name, n_scene, ents); n_scene += 1
    rois[name] = {"under": view_project(behind) + [R], "open": view_project(beside) + [R]}
    ci = view_cos([-0.75, 1.0, 0.0])
    if name == 'qa_glass_view_pane':
        expect[name] = pane_T(ci)
    else:
        F = fresnel(ci, 1.0 / IOR)
        expect[name] = [(1.0 - F) ** 2 * c ** (1.0 / cos_t(ci)) for c in C_BLOCK]

# Closed glass whose shadow rays enter one face and leave another at a different angle: two identical absorbing
# cubes, one low and one high, sun at 30 degrees, camera straight down (so a floor ROI is the same size anywhere).
# Band A: in through the bottom (cos 0.5), out through the +z side (cos 0.866); band C: in through the -z side, out
# through the top. The transmittance must not depend on how far the glass is from the floor; expected values are the
# straight-ray model: (1-F)(1-F) exp(-sigma L r), r the mean of the two faces' cos_i / cos_t, averaged over the ROI.
C_CUBE = [0.5, 0.75, 0.95]                       # attenuation colour at 1 m
mats['cube'] = material('qa_glass_cube', 8, [1.0, 1.0, 1.0],
                        glass={"thickness": 0.05, "attenuation": C_CUBE + [1.0], "thin": False})
CAM_C, FOV_C, ELEV_C, CUBE_X = [0.0, 14.0, -6.0], 60.0, 30.0, 3.5
CUBES = {'near': (-CUBE_X, 2.0), 'far': (CUBE_X, 5.0)}   # (x, centre height); half-size 1
R_CUBE = 0.012                                            # ROI radius, image heights


def down_project(p, aspect=4.0 / 3.0):
    # Camera looking straight down (pitch -90): right = +x, up = -z.
    t = math.tan(math.radians(FOV_C) * 0.5)
    z = CAM_C[1] - p[1]
    return [round(0.5 + (p[0] - CAM_C[0]) / z / (2.0 * t * aspect), 4), round(0.5 - (CAM_C[2] - p[2]) / z / (2.0 * t), 4)]


def cube_T(cy, band, zf):
    # Straight sun ray from floor point (., 0, zf): slope dz/dy = cot(elev). Chord length L through the cube.
    k = 1.0 / math.tan(math.radians(ELEV_C))
    if band == 'A':                                       # bottom (y = cy-1) to the z = +1 side
        ze = zf + k * (cy - 1.0)
        L = (1.0 - ze) / math.cos(math.radians(ELEV_C))
        ci = (math.sin(math.radians(ELEV_C)), math.cos(math.radians(ELEV_C)))
    else:                                                 # the z = -1 side to the top (y = cy+1)
        ys = (-1.0 - zf) / k
        L = (cy + 1.0 - ys) / math.sin(math.radians(ELEV_C))
        ci = (math.cos(math.radians(ELEV_C)), math.sin(math.radians(ELEV_C)))
    ratio = 0.5 * sum(c / cos_t(c) for c in ci)
    surf = (1.0 - fresnel(ci[0], 1.0 / IOR)) * (1.0 - fresnel(ci[1], 1.0 / IOR))
    return [surf * math.exp(math.log(c) * L * ratio) for c in C_CUBE]


ents = [entity(n_ent, 'Camera', CAM_C, [-90.0, 0.0, 0.0], [1.0, 1.0, 1.0], 'camera',
               {"farClip": 1000.0, "nearClip": 0.05, "orthographicFar": 1.0, "orthographicNear": -1.0,
                "orthographicSize": 10.0, "projection": 0, "verticalFOV": FOV_C}),
        FLOOR(n_ent + 1), sun(n_ent + 2, ELEV_C, 180.0)]
n_ent += 3
for tag, (x, cy) in CUBES.items():
    ents.append(mesh(n_ent, 'Cube_' + tag, CUBE, mats['cube'], [x, cy, 0.0], [0.0, 0.0, 0.0], [1.0, 1.0, 1.0]))
    n_ent += 1
scene('qa_glass_cube', n_scene, ents); n_scene += 1
k = 1.0 / math.tan(math.radians(ELEV_C))
r_world = R_CUBE * 2.0 * CAM_C[1] * math.tan(math.radians(FOV_C) * 0.5)
rois['qa_glass_cube'] = {"open": down_project([0.0, 0.0, -3.0]) + [R_CUBE]}
for tag, (x, cy) in CUBES.items():
    centres = {'A': -k * (cy - 1.0),                      # enters the bottom at its middle
               'C': -1.0 - k * (cy + 0.42)}               # enters the -z side 0.42 m above the cube centre
    for band, zf in centres.items():
        key = '%s_%s' % (band, tag)
        rois['qa_glass_cube'][key] = down_project([x, 0.0, zf]) + [R_CUBE]
        # The disc average along z (the chord varies only with zf): weight 2 sqrt(r^2 - u^2).
        n, acc, wsum = 64, [0.0, 0.0, 0.0], 0.0
        for i in range(n):
            u = (i + 0.5) / n * 2.0 - 1.0
            w = math.sqrt(1.0 - u * u)
            t = cube_T(cy, band, zf + u * r_world)
            acc = [a + w * v for a, v in zip(acc, t)]; wsum += w
        expect['qa_glass_cube_' + key] = [a / wsum for a in acc]

# qa_glass_motion: the closed block over half of a row of emissive bars. The refracted bars move against the block's own
# motion vector when the camera moves, so history reprojected with it is stale (the reactive-mask ghost gate). Its ids sit
# in their own range: the uid counters above must not shift when fixtures are added.
bars = [material('qa_glass_bar%d' % i, 64 + i, [0.0, 0.0, 0.0], emissive=e) for i, e in enumerate([0.1, 1.0])]
glass = mesh(0, 'Glass', CUBE, mats['block'], [-0.75, 1.0, 0.0], [0.0, 0.0, 0.0], [0.7, 0.9, 0.3])
glass['uuid'] = uid(9, 0x400)
ents = [entity(0x401, 'Camera', CAM_V, [PITCH_V, 0.0, 0.0], [1.0, 1.0, 1.0], 'camera',
               {"farClip": 1000.0, "nearClip": 0.05, "orthographicFar": 1.0, "orthographicNear": -1.0,
                "orthographicSize": 10.0, "projection": 0, "verticalFOV": FOV_V}), glass]
for i in range(24):
    ents.append(mesh(0x410 + i, 'Bar', PLANE, bars[i % 2], [-2.875 + 0.25 * i, 1.0, -2.0], [0.0, 0.0, 0.0], [0.125, 2.0, 1.0]))
scene('qa_glass_motion', 0x40, ents)
rois['qa_glass_motion'] = {"glass": view_project([-0.75, 1.0, 0.0]) + [0.12]}

# qa_moving_light: an emissive cube about a pixel and a half wide in front of a black wall. The reconstruct suite walks it
# along +x (trail.py projects the same path): whatever it leaves behind is history that outlived the light.
scene('qa_moving_light', 0x41, [
    entity(0x440, 'Camera', CAM_V, [PITCH_V, 0.0, 0.0], [1.0, 1.0, 1.0], 'camera',
           {"farClip": 1000.0, "nearClip": 0.05, "orthographicFar": 1.0, "orthographicNear": -1.0,
            "orthographicSize": 10.0, "projection": 0, "verticalFOV": FOV_V}),
    mesh(0x441, 'Wall', PLANE, bars[0], [0.0, 1.0, -2.0], [0.0, 0.0, 0.0], [6.0, 4.0, 1.0]),
    mesh(0x442, 'Light', CUBE, bars[1], [-1.0, 1.0, 0.0], [0.0, 0.0, 0.0], [0.01, 0.01, 0.01])])

write(os.path.join(FIXDIR, 'qa_glass_rois.json'), {"rois": rois, "expected": expect})
print('rois     qa_glass_rois.json')
for k, v in expect.items():
    print('%-24s T = %s' % (k, ', '.join('%.4f' % x for x in v)))
