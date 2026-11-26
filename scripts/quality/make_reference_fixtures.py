"""Regenerates the closed-form reference fixtures into the in-repo samples project.

These differ from make_furnace_fixtures.py in what they are scored against. The furnace planes check that
raster and the path tracer AGREE; these check both against a value physics dictates, so an error the two
paths share (the same BRDF, the same clamp, the same missing bounce) can no longer cancel out.

  qa_sphere_metal_rNN   F0 = 1 conductor under a uniform white sky. Energy conservation says every pixel
                        reads 1.0; the shortfall is the missing multiple scattering. Swept over roughness
                        because the loss grows with it and grazing angles are where split-sum errors live.
  qa_sphere_white_r50   albedo-1 dielectric, same sky, same expectation (diffuse + specular sum to 1).
  qa_sphere_black_rNN   albedo-0 dielectric: specular only, no diffuse to hide in. No closed form, so it is
                        scored per pixel against the unbiased path tracer instead.
  qa_box_aNN            six inward-facing walls of albedo a, each emitting 1, sky off. The radiance
                        everywhere inside converges to 1 / (1 - A): the multi-bounce series in closed form,
                        with A the wall's real hemispherical albedo (close to, not equal to, a: the wall is a
                        rough dielectric). reference.ps1 measures A from depth-limited path traces first.
                        Single-bounce GI reads about 1 + A, so this is where the interior deficit is sized.

All spheres use the same camera so one ROI (scripts/quality/reference.ps1) covers them. The uniform sky is
scripts/quality/fixtures/qa_uniform_env.hdr, passed to LuthShot with --env.

Run:  python scripts/quality/make_reference_fixtures.py
"""
import json
import math
import os
import struct

REPO   = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
ASSETS = os.path.join(REPO, 'samples', 'assets')
FIXDIR = os.path.join(REPO, 'scripts', 'quality', 'fixtures')

SHADER = 'dce001da-6901-4c29-bfd5-0ba5df122c23'   # stock Lit
PLANE  = 'd9399440-9110-4ed9-af43-d9ea2f98fdd3'   # Plane.fbx: [-1,1]^2 in local XY, facing +Z
CUBE   = 'fd7f6b5d-9d15-4112-9a9f-b682bf62ca40'   # Cube.fbx: [-1,1]^3
SPHERE = '4c5ad301-7125-475e-954d-80c64c38a552'   # Sphere.fbx: radius 1 at the origin

# Sphere camera: 30 degree vertical FOV, sphere filling 85% of the frame height.
SPHERE_FOV  = 30.0
SPHERE_FILL = 0.85
SPHERE_DIST = 1.0 / math.sin(math.atan(SPHERE_FILL * math.tan(math.radians(SPHERE_FOV) * 0.5)))

ROUGHNESS = [0.1, 0.3, 0.5, 0.7, 1.0]
BOX_ALBEDO = [0.3, 0.5, 0.8]


# Photometric fixtures at unit exposure: EV100 = -log2(1.2) makes exposure exactly 1, so the sky and emitters are
# authored in nits and every expected value reads the same in absolute and exposed terms. PhotometricUnits.h
FIXTURE_ENV = {"sky": {"hdri": "00000000-0000-0000-0000-000000000000", "intensity": 1.0, "rotation": 0.0,
                       "sunThreshold": 0.0},
               "exposure": {"ev100": -math.log2(1.2)}}


def write(path, obj):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, 'w', newline='\n') as f:
        f.write(json.dumps(obj, indent=4 if path.endswith('.meta') else 1))
        f.write('\n')


def uid(kind, n):
    # fb = reference fixtures; kind 8 = material, 9 = entity, a = scene asset.
    return f'fb000000-0000-4000-{kind:x}000-{n:012x}'


def material(name, n, albedo, metal, rough, emissive=0.0, textures=(), specular=None):
    mat = {
        "alpha_cutoff": 0.5, "alpha_from_diffuse": 0, "blend_dst": 3, "blend_src": 2,
        "color": [albedo, albedo, albedo, 1.0], "cull_mode": 0,
        "emissive": [emissive, emissive, emissive, 1.0],
        "metalness": metal, "render_mode": 0, "roughness": rough,
        "version": 2, "shader": SHADER, "textures": list(textures), "uniforms": None,
    }
    if specular is not None:
        mat["specular"] = specular
    write(os.path.join(ASSETS, 'materials', name + '.mat'), mat)
    write(os.path.join(ASSETS, 'materials', name + '.mat.meta'), {
        "dependencies": [], "type_settings": {"blend_mode": "Opaque", "shader": "Lit"},
        "uuid": uid(8, n), "version": 1,
    })
    return uid(8, n)


def mesh(n, tag, model, mat, pos, rot, scale):
    return {"active": True, "parent": "", "tag": tag, "uuid": uid(9, n),
            "transform": {"position": pos, "rotation": rot, "scale": scale},
            "meshRenderer": {"isSkinned": False, "materialUUID": mat, "meshIndex": 0, "modelUUID": model}}


def camera(n, pos, rot, fov):
    return {"active": True, "parent": "", "tag": "Camera", "uuid": uid(9, n),
            "transform": {"position": pos, "rotation": rot, "scale": [1.0, 1.0, 1.0]},
            "camera": {"farClip": 1000.0, "nearClip": 0.01, "orthographicFar": 1.0, "orthographicNear": -1.0,
                       "orthographicSize": 10.0, "projection": 0, "verticalFOV": fov}}


# The scene medium of the fixtures that also run with fog (--fog on): the spot-shadow and history-reset gates.
FIXTURE_FOG = {"enabled": True, "extinction": 0.08, "baseHeight": 0.0, "falloff": 0.0, "height": 20.0,
               "albedo": [0.9, 0.9, 0.9], "anisotropy": 0.3}


def scene(name, n, ents, fog=False):
    env = dict(FIXTURE_ENV, fog=FIXTURE_FOG) if fog else FIXTURE_ENV
    write(os.path.join(ASSETS, 'scenes', name + '.luth'), {"version": 2, "environment": env, "entities": ents})
    write(os.path.join(ASSETS, 'scenes', name + '.luth.meta'), {
        "dependencies": [], "type_settings": {}, "uuid": uid(0xa, n), "version": 1})


def uniform_hdr(path, w=64, h=32):
    # Radiance RGBE, flat (non-RLE) scanlines; (128,128,128,129) encodes exactly 1.0.
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, 'wb') as f:
        f.write(f'#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y {h} +X {w}\n'.encode('ascii'))
        f.write(struct.pack('4B', 128, 128, 128, 129) * (w * h))


uniform_hdr(os.path.join(FIXDIR, 'qa_uniform_env.hdr'))
print('env      qa_uniform_env.hdr')

n_mat = 1
n_ent = 1
n_scene = 1
sphere_scenes = []
for kind, albedo, metal in (('metal', 1.0, 1.0), ('black', 0.0, 0.0)):
    for r in ROUGHNESS:
        sphere_scenes.append((f'qa_sphere_{kind}_r{int(round(r * 100)):02d}', albedo, metal, r))
sphere_scenes.append(('qa_sphere_white_r50', 1.0, 0.0, 0.5))

for name, albedo, metal, r in sphere_scenes:
    mat = material(name, n_mat, albedo, metal, r); n_mat += 1
    ents = [camera(n_ent, [0.0, 0.0, SPHERE_DIST], [0.0, 0.0, 0.0], SPHERE_FOV),
            mesh(n_ent + 1, 'Sphere', SPHERE, mat, [0.0, 0.0, 0.0], [0.0, 0.0, 0.0], [1.0, 1.0, 1.0])]
    n_ent += 2
    scene(name, n_scene, ents); n_scene += 1
    print('scene   ', name)

# Inward-facing walls of a 4 m box. Planes overhang their edges slightly so the corners have no seam; the
# overhang is outside the box and never seen from the camera at the centre.
WALLS = [([0.0, -2.0, 0.0], [-90.0, 0.0, 0.0]),   # floor, faces +Y
         ([0.0,  2.0, 0.0], [ 90.0, 0.0, 0.0]),   # ceiling, faces -Y
         ([0.0, 0.0, -2.0], [0.0,   0.0, 0.0]),   # faces +Z
         ([0.0, 0.0,  2.0], [0.0, 180.0, 0.0]),   # faces -Z
         ([-2.0, 0.0, 0.0], [0.0,  90.0, 0.0]),   # faces +X
         ([ 2.0, 0.0, 0.0], [0.0, -90.0, 0.0])]   # faces -X
for a in BOX_ALBEDO:
    name = f'qa_box_a{int(round(a * 100)):02d}'
    mat = material(name, n_mat, a, 0.0, 1.0, emissive=1.0); n_mat += 1
    ents = [camera(n_ent, [0.0, 0.0, 0.0], [-20.0, 45.0, 0.0], 60.0)]
    n_ent += 1
    for pos, rot in WALLS:
        ents.append(mesh(n_ent, 'Wall', PLANE, mat, pos, rot, [2.05, 2.05, 1.0])); n_ent += 1
    scene(name, n_scene, ents); n_scene += 1
    print('scene   ', name, f'(expected {1.0 / (1.0 - a):.4f})')

# Mirror floor with a block on it, static camera: traced reflections of a still scene must accumulate
# history. The SVGF reflection moments' history length (.z) has to climb above 1; it sat at 1 while the
# reprojection fetched the wrong pixel.
mirror = material('qa_mirror_floor', n_mat, 0.95, 1.0, 0.05); n_mat += 1
block  = material('qa_mirror_block', n_mat, 0.5, 0.0, 0.6); n_mat += 1
ents = [camera(n_ent, [0.0, 2.5, 6.0], [-20.0, 0.0, 0.0], 50.0),
        mesh(n_ent + 1, 'Floor', PLANE, mirror, [0.0, 0.0, 0.0], [-90.0, 0.0, 0.0], [10.0, 10.0, 1.0]),
        mesh(n_ent + 2, 'Block', CUBE, block, [0.0, 1.0, 0.0], [0.0, 30.0, 0.0], [1.0, 1.0, 1.0])]
n_ent += 3
scene('qa_mirror_floor', n_scene, ents); n_scene += 1
print('scene    qa_mirror_floor')

print(f'sphere camera distance {SPHERE_DIST:.4f}, ROI radius {0.5 * SPHERE_FILL:.4f} of image height')

# Grey patches: five sRGB-encoded stripes. A colour texture must reach the shader decoded to linear, so the
# expected radiance of stripe i is EOTF(code_i) x strength. Read as emission (black albedo, F0 0) the value
# is exact on every path; read as albedo under the uniform sky it is EOTF(code) up to the split-sum.
# Two copies exercise both texture paths: BC7 with import-baked mips, and RGBA8 with runtime blit mips.
from PIL import Image

PATCH_CODES = [32, 64, 128, 192, 240]


def srgb_eotf(c):
    c = c / 255.0
    return c / 12.92 if c <= 0.04045 else ((c + 0.055) / 1.055) ** 2.4


def patch_texture(name, n, compression, role=0):
    w, h = 1280, 256
    img = Image.new('RGB', (w, h))
    px = img.load()
    for x in range(w):
        code = PATCH_CODES[x * len(PATCH_CODES) // w]
        for y in range(h):
            px[x, y] = (code, code, code)
    path = os.path.join(ASSETS, 'textures', name + '.png')
    os.makedirs(os.path.dirname(path), exist_ok=True)
    img.save(path)
    write(path + '.meta', {
        "dependencies": [], "type_settings": {
            "compression": compression, "compression_quality": 1, "filter_mag": 0, "filter_min": 0,
            "generate_mipmaps": True, "role": role, "wrap_mode": 1},
        "uuid": uid(7, n), "version": 1})
    return uid(7, n)


# Plane scaled 5:1 to the texture, camera framing it edge to edge at 30 degrees vertical FOV.
PATCH_FOV = 30.0
PATCH_DIST = 0.5 / math.tan(math.radians(PATCH_FOV) * 0.5) * 1.15
for i, (comp, tag) in enumerate((('auto', 'bc7'), ('none', 'rgba8'))):
    tex = patch_texture(f'qa_grey_patches_{tag}', i + 1, comp)
    for kind in ('emissive', 'albedo'):
        name = f'qa_patches_{kind}_{tag}'
        if kind == 'emissive':
            slot = {"type": 7, "useTexture": True, "uuid": tex, "uv": 0}
            mat = material(name, n_mat, 0.0, 0.0, 1.0, emissive=1.0, textures=[slot], specular=0.0)
        else:
            slot = {"type": 0, "useTexture": True, "uuid": tex, "uv": 0}
            mat = material(name, n_mat, 1.0, 0.0, 1.0, textures=[slot], specular=0.0)
        n_mat += 1
        ents = [camera(n_ent, [0.0, 0.0, PATCH_DIST], [0.0, 0.0, 0.0], PATCH_FOV),
                mesh(n_ent + 1, 'Patches', PLANE, mat, [0.0, 0.0, 0.0], [0.0, 0.0, 0.0], [2.5, 0.5, 1.0])]
        n_ent += 2
        scene(name, n_scene, ents); n_scene += 1
        print('scene   ', name, 'expected', [round(srgb_eotf(c), 4) for c in PATCH_CODES])

# Negative control: the same stripes tagged as linear data (role 3) must NOT be decoded, so the emissive read
# returns code / 255. If this matched the sRGB expectation, the decode would not be following the role.
tex = patch_texture('qa_grey_patches_data', 3, 'auto', role=3)
slot = {"type": 7, "useTexture": True, "uuid": tex, "uv": 0}
mat = material('qa_patches_emissive_data', n_mat, 0.0, 0.0, 1.0, emissive=1.0, textures=[slot], specular=0.0)
n_mat += 1
ents = [camera(n_ent, [0.0, 0.0, PATCH_DIST], [0.0, 0.0, 0.0], PATCH_FOV),
        mesh(n_ent + 1, 'Patches', PLANE, mat, [0.0, 0.0, 0.0], [0.0, 0.0, 0.0], [2.5, 0.5, 1.0])]
n_ent += 2
scene('qa_patches_emissive_data', n_scene, ents); n_scene += 1
print('scene    qa_patches_emissive_data expected', [round(c / 255.0, 4) for c in PATCH_CODES])

# Every emitter class in one view, for the scale-invariance gate (reference.ps1 signal suite): sun, sky, point,
# spot, an untextured and a textured emissive panel, a glossy metal for reflections and a glass sphere for the
# transparent path. Scaling every emitter by s and the EV by log2(s) must leave the exposed image unchanged.
def light(n, tag, pos, rot, comp, data):
    return {"active": True, "parent": "", "tag": tag, "uuid": uid(9, n),
            "transform": {"position": pos, "rotation": rot, "scale": [1.0, 1.0, 1.0]}, comp: data}


floor_mat = material('qa_emitters_floor', n_mat, 0.5, 0.0, 0.6); n_mat += 1
metal_mat = material('qa_emitters_metal', n_mat, 0.9, 1.0, 0.15); n_mat += 1
panel_mat = material('qa_emitters_panel', n_mat, 0.0, 0.0, 1.0, emissive=4.0); n_mat += 1
patch_slot = {"type": 7, "useTexture": True, "uuid": uid(7, 1), "uv": 0}
tpanel_mat = material('qa_emitters_tpanel', n_mat, 0.0, 0.0, 1.0, emissive=3.0, textures=[patch_slot]); n_mat += 1
glass = json.load(open(os.path.join(ASSETS, 'materials', 'qa_emitters_metal.mat')))
glass.update({"color": [0.9, 0.95, 1.0, 0.3], "metalness": 0.0, "roughness": 0.05, "render_mode": 2})
write(os.path.join(ASSETS, 'materials', 'qa_emitters_glass.mat'), glass)
write(os.path.join(ASSETS, 'materials', 'qa_emitters_glass.mat.meta'), {
    "dependencies": [], "type_settings": {"blend_mode": "Transparent", "shader": "Lit"},
    "uuid": uid(8, n_mat), "version": 1})
glass_mat = uid(8, n_mat); n_mat += 1

ents = [camera(n_ent, [0.0, 2.2, 6.5], [-14.0, 0.0, 0.0], 55.0),
        mesh(n_ent + 1, 'Floor', PLANE, floor_mat, [0.0, 0.0, 0.0], [-90.0, 0.0, 0.0], [6.0, 6.0, 1.0]),
        mesh(n_ent + 2, 'Wall', PLANE, floor_mat, [0.0, 2.0, -3.0], [0.0, 0.0, 0.0], [6.0, 2.0, 1.0]),
        mesh(n_ent + 3, 'Metal', SPHERE, metal_mat, [-1.6, 0.8, 0.0], [0.0, 0.0, 0.0], [0.8, 0.8, 0.8]),
        mesh(n_ent + 4, 'Glass', SPHERE, glass_mat, [1.6, 0.8, 0.5], [0.0, 0.0, 0.0], [0.8, 0.8, 0.8]),
        mesh(n_ent + 5, 'Panel', PLANE, panel_mat, [-1.0, 2.6, -2.95], [0.0, 0.0, 0.0], [0.8, 0.4, 1.0]),
        mesh(n_ent + 6, 'TexPanel', PLANE, tpanel_mat, [1.2, 2.6, -2.95], [0.0, 0.0, 0.0], [1.0, 0.2, 1.0]),
        light(n_ent + 7, 'Sun', [0.0, 5.0, 0.0], [-50.0, 30.0, 0.0], 'directionalLight',
              {"color": [1.0, 0.95, 0.85], "intensity": 3.0, "castShadows": True}),
        light(n_ent + 8, 'Point', [0.0, 1.2, 1.5], [0.0, 0.0, 0.0], 'pointLight',
              {"color": [1.0, 0.6, 0.3], "intensity": 6.0, "range": 20.0}),
        light(n_ent + 9, 'Spot', [2.5, 3.0, 1.0], [-60.0, 40.0, 0.0], 'spotLight',
              {"color": [0.4, 0.6, 1.0], "intensity": 12.0, "range": 20.0, "innerCone": 20.0, "outerCone": 35.0})]
n_ent += 10
scene('qa_emitters', n_scene, ents); n_scene += 1
print('scene    qa_emitters')

# Sun in exactly one representation. A synthetic HDRI: uniform sky 1 plus a 1.5 degree disk at 60 degrees
# elevation. A Lambert plane (albedo 0.5, F0 0) facing up reads L = albedo / pi * E, E the cosine-weighted
# integral of the SOURCE map over the upper hemisphere, computed here in closed form from the texels as written
# (not from the engine's IBL). Three scenes: the engine extracts the sun (no light authored); an authored light
# equal to what extraction removes (the light wins, the map keeps only the clamped residual); and the negative
# control, extraction off plus the same light, which counts the sun twice and must fail.
SUN_W, SUN_H = 1024, 512
SUN_ELEV, SUN_AZ, SUN_RADIUS, SUN_L = math.radians(60.0), math.radians(30.0), math.radians(1.5), 2918.0
SUN_THRESHOLD = 64.0   # x median (the sky, 1)


def sun_env():
    sd = (math.cos(SUN_ELEV) * math.cos(SUN_AZ), math.sin(SUN_ELEV), math.cos(SUN_ELEV) * math.sin(SUN_AZ))
    cos_r = math.cos(SUN_RADIUS)
    rows = []
    e_up, e_sun_removed = 0.0, 0.0
    for r in range(SUN_H):   # file row 0 = north (the bake flips rows; see SkyExtraction::TexelDirection)
        theta = ((SUN_H - 1 - r) + 0.5) / SUN_H * math.pi - math.pi / 2
        d_omega = (2 * math.pi / SUN_W) * (math.pi / SUN_H) * math.cos(theta)
        row = bytearray()
        for x in range(SUN_W):
            phi = ((x + 0.5) / SUN_W - 0.5) * 2 * math.pi
            d = (math.cos(theta) * math.cos(phi), math.sin(theta), math.cos(theta) * math.sin(phi))
            in_sun = d[0] * sd[0] + d[1] * sd[1] + d[2] * sd[2] >= cos_r
            row += bytes((128, 128, 128, 129)) if not in_sun else rgbe(SUN_L)
            v = rgbe_decode(row[-4:])
            if d[1] > 0: e_up += v * d[1] * d_omega
            if in_sun: e_sun_removed += (v - SUN_THRESHOLD) * d_omega
        rows.append(bytes(row))
    path = os.path.join(FIXDIR, 'qa_sun_env.hdr')
    with open(path, 'wb') as f:
        f.write(f'#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y {SUN_H} +X {SUN_W}\n'.encode('ascii'))
        for row in rows: f.write(row)
    return sd, e_up, e_sun_removed


def rgbe(v):
    m, e = math.frexp(v)
    return bytes((int(m * 256),) * 3 + (e + 128,))


def rgbe_decode(b):
    return (b[0] + 0.5) * math.ldexp(1.0, b[3] - 136) if b[3] else 0.0


sun_dir, e_up, e_sun = sun_env()
plane_albedo = 0.5
expected = plane_albedo / math.pi * e_up
print(f'env      qa_sun_env.hdr  E_up {e_up:.5f}  E_sun(extracted) {e_sun:.5f}  expected L {expected:.5f}  '
      f'double-count L {plane_albedo / math.pi * (e_up + e_sun * sun_dir[1]):.5f}')
write(os.path.join(FIXDIR, 'qa_sun_expected.json'), {"expected": expected, "eUp": e_up, "eSunExtracted": e_sun,
      "doubleCounted": plane_albedo / math.pi * (e_up + e_sun * sun_dir[1])})

sun_plane = material('qa_sun_plane', n_mat, plane_albedo, 0.0, 1.0, specular=0.0); n_mat += 1
light_rot = [-math.degrees(SUN_ELEV), 0.0, 0.0]   # placeholder; the light direction is set from sun_dir below
for name, threshold, with_light in (('qa_sun_extract', SUN_THRESHOLD, False), ('qa_sun_light', SUN_THRESHOLD, True),
                                     ('qa_sun_double', 0.0, True)):
    ents = [camera(n_ent, [0.0, 4.0, 0.0], [-90.0, 0.0, 0.0], 40.0),
            mesh(n_ent + 1, 'Plane', PLANE, sun_plane, [0.0, 0.0, 0.0], [-90.0, 0.0, 0.0], [8.0, 8.0, 1.0])]
    if with_light:
        # Entity forward (-Z after rotation) must point along -sun_dir: yaw then pitch, in degrees.
        yaw = math.degrees(math.atan2(sun_dir[0], sun_dir[2]))
        pitch = -math.degrees(math.asin(sun_dir[1]))
        ents.append(light(n_ent + 2, 'Sun', [0.0, 5.0, 0.0], [pitch, yaw, 0.0], 'directionalLight',
                          {"color": [1.0, 1.0, 1.0], "intensity": e_sun, "castShadows": True}))
    n_ent += 3
    env = dict(FIXTURE_ENV); env['sky'] = dict(env['sky']); env['sky']['sunThreshold'] = threshold
    write(os.path.join(ASSETS, 'scenes', name + '.luth'), {"version": 2, "environment": env, "entities": ents})
    write(os.path.join(ASSETS, 'scenes', name + '.luth.meta'), {
        "dependencies": [], "type_settings": {}, "uuid": uid(0xa, n_scene), "version": 1})
    n_scene += 1
    print('scene   ', name)

# ---- Single-path contract fixtures (reference.ps1 'contracts' suite) ----
# ROIs are projected here from the same camera model the engine uses (pitch about X, then yaw; vertical FOV; 4:3
# captures), so reference.ps1 reads them from qa_contract_rois.json instead of hand-tuned numbers.
def project(cam_pos, pitch_deg, fov_deg, p, aspect=4.0 / 3.0):
    pr = math.radians(pitch_deg)
    f = (0.0, math.sin(pr), -math.cos(pr)); up = (0.0, math.cos(pr), math.sin(pr)); right = (1.0, 0.0, 0.0)
    d = [p[i] - cam_pos[i] for i in range(3)]
    z = sum(d[i] * f[i] for i in range(3))
    t = math.tan(math.radians(fov_deg) * 0.5)
    x = sum(d[i] * right[i] for i in range(3)) / z
    y = sum(d[i] * up[i] for i in range(3)) / z
    return [round(0.5 + x / (2.0 * t * aspect), 4), round(0.5 - y / (2.0 * t), 4)]

rois = {}

# Furnace spheres beyond F0 = 1, scored per pixel against the path tracer: a half-reflective metal (the F0-linear
# multiple-scattering term), a coat over a black base (coat albedo and its scaling of the base) and sheen over a
# white base. The raster F0 = 1 and white cases are exact by construction, these are not.
extra = [('qa_sphere_metal50_r50', material('qa_sphere_metal50_r50', n_mat, 0.5, 1.0, 0.5))]; n_mat += 1
coat = material('qa_sphere_coat_r50', n_mat, 0.0, 0.0, 0.5, specular=1.0); n_mat += 1
m = json.load(open(os.path.join(ASSETS, 'materials', 'qa_sphere_coat_r50.mat')))
m.update({"clearcoat": 1.0, "clearcoat_roughness": 0.15})
write(os.path.join(ASSETS, 'materials', 'qa_sphere_coat_r50.mat'), m)
extra.append(('qa_sphere_coat_r50', coat))
sheen = material('qa_sphere_sheen_r50', n_mat, 0.8, 0.0, 0.5); n_mat += 1
m = json.load(open(os.path.join(ASSETS, 'materials', 'qa_sphere_sheen_r50.mat')))
m.update({"sheenColor": [1.0, 1.0, 1.0], "sheenRoughness": 0.5})
write(os.path.join(ASSETS, 'materials', 'qa_sphere_sheen_r50.mat'), m)
extra.append(('qa_sphere_sheen_r50', sheen))
for name, mat in extra:
    scene(name, n_scene, [camera(n_ent, [0.0, 0.0, SPHERE_DIST], [0.0, 0.0, 0.0], SPHERE_FOV),
                          mesh(n_ent + 1, 'Sphere', SPHERE, mat, [0.0, 0.0, 0.0], [0.0, 0.0, 0.0], [1.0, 1.0, 1.0])])
    n_ent += 2; n_scene += 1
    print('scene   ', name)

# DI estimator gate: points and spots of several colours around occluders, opaque surfaces of three lobes, no sky,
# no sun, no emissive. ReSTIR DI time-averaged must equal the exhaustive shadowed cluster loop on the same pixels.
di_floor = material('qa_di_floor', n_mat, 0.5, 0.0, 0.6); n_mat += 1
di_gloss = material('qa_di_gloss', n_mat, 0.4, 0.0, 0.25); n_mat += 1
di_metal = material('qa_di_metal', n_mat, 0.8, 1.0, 0.35); n_mat += 1
cam = [0.0, 3.0, 7.0]
ents = [camera(n_ent, cam, [-22.0, 0.0, 0.0], 55.0),
        mesh(n_ent + 1, 'Floor', PLANE, di_floor, [0.0, 0.0, 0.0], [-90.0, 0.0, 0.0], [6.0, 6.0, 1.0]),
        mesh(n_ent + 2, 'Wall', PLANE, di_gloss, [0.0, 2.5, -3.0], [0.0, 0.0, 0.0], [6.0, 2.5, 1.0]),
        mesh(n_ent + 3, 'Box1', CUBE, di_metal, [-1.5, 0.6, -0.5], [0.0, 30.0, 0.0], [0.5, 0.6, 0.5]),
        mesh(n_ent + 4, 'Box2', CUBE, di_gloss, [1.2, 1.0, 0.5], [0.0, -20.0, 0.0], [0.4, 1.0, 0.4]),
        mesh(n_ent + 5, 'Box3', CUBE, di_floor, [0.0, 0.3, 1.8], [0.0, 10.0, 0.0], [1.2, 0.3, 0.3])]
k = 6
for i, (pos, col, inten) in enumerate([([-2.5, 1.0, 1.0], [1.0, 0.5, 0.2], 6.0), ([2.6, 0.8, -1.5], [0.3, 0.6, 1.0], 5.0),
                                       ([0.0, 2.2, -1.0], [1.0, 1.0, 0.9], 8.0), ([-0.8, 0.5, 2.6], [0.4, 1.0, 0.4], 3.0),
                                       ([3.0, 2.5, 2.0], [1.0, 0.3, 0.6], 6.0), ([-3.0, 3.0, -2.0], [0.8, 0.8, 1.0], 7.0)]):
    ents.append(light(n_ent + k, 'Point%d' % i, pos, [0.0, 0.0, 0.0], 'pointLight',
                      {"color": col, "intensity": inten, "range": 12.0})); k += 1
for i, (pos, rot, col) in enumerate([([1.5, 3.5, 2.5], [-70.0, 20.0, 0.0], [1.0, 0.9, 0.7]),
                                     ([-2.0, 3.0, 2.0], [-55.0, -30.0, 0.0], [0.6, 0.8, 1.0]),
                                     ([0.5, 4.0, -0.5], [-90.0, 0.0, 0.0], [1.0, 1.0, 1.0])]):
    ents.append(light(n_ent + k, 'Spot%d' % i, pos, rot, 'spotLight',
                      {"color": col, "intensity": 20.0, "range": 15.0, "innerCone": 18.0, "outerCone": 32.0})); k += 1
n_ent += k
scene('qa_di_lights', n_scene, ents); n_scene += 1
print('scene    qa_di_lights')

# Spot shadows reach every receiver class: a slab fully covering the spot's cone shadows the opaque floor, a
# transparent quad below it and the fog between them. The castShadows = false twin is the lit reference each
# shadowed ROI is divided by (so a light that stopped reaching the receiver at all could not pass).
sp_floor = material('qa_spot_floor', n_mat, 0.6, 0.0, 0.8); n_mat += 1
sp_glass = json.load(open(os.path.join(ASSETS, 'materials', 'qa_spot_floor.mat')))
sp_glass.update({"color": [0.9, 0.9, 0.9, 0.5], "render_mode": 2, "roughness": 0.6})
write(os.path.join(ASSETS, 'materials', 'qa_spot_quad.mat'), sp_glass)
write(os.path.join(ASSETS, 'materials', 'qa_spot_quad.mat.meta'), {
    "dependencies": [], "type_settings": {"blend_mode": "Transparent", "shader": "Lit"},
    "uuid": uid(8, n_mat), "version": 1})
sp_quad = uid(8, n_mat); n_mat += 1
cam = [0.0, 2.0, 6.0]; pitch = -12.0; fov = 50.0
for name, casts in (('qa_spot_shadow', True), ('qa_spot_noshadow', False)):
    ents = [camera(n_ent, cam, [pitch, 0.0, 0.0], fov),
            mesh(n_ent + 1, 'Floor', PLANE, sp_floor, [0.0, 0.0, 0.0], [-90.0, 0.0, 0.0], [6.0, 6.0, 1.0]),
            mesh(n_ent + 2, 'Slab', CUBE, sp_floor, [0.0, 3.2, 0.0], [0.0, 0.0, 0.0], [1.2, 0.05, 1.2]),
            mesh(n_ent + 3, 'Quad', PLANE, sp_quad, [-1.2, 1.2, 0.0], [-90.0, 0.0, 0.0], [0.6, 0.6, 1.0]),
            mesh(n_ent + 5, 'Wall', PLANE, sp_floor, [0.0, 3.0, -4.0], [0.0, 0.0, 0.0], [6.0, 3.0, 1.0]),
            light(n_ent + 4, 'Spot', [0.0, 4.2, 0.0], [-90.0, 0.0, 0.0], 'spotLight',
                  {"color": [1.0, 1.0, 1.0], "intensity": 60.0, "range": 20.0, "innerCone": 25.0, "outerCone": 35.0,
                   "castShadows": casts})]
    n_ent += 6
    scene(name, n_scene, ents, fog=True); n_scene += 1
    print('scene   ', name)
rois['spot'] = {"floor": project(cam, pitch, fov, [0.9, 0.0, 0.6]) + [0.04],
                "quad": project(cam, pitch, fov, [-1.2, 1.2, 0.0]) + [0.03],
                "fog": project(cam, pitch, fov, [0.6, 1.8, 0.0]) + [0.04]}

# Light-slot stability: a 4x4 grid of short-range points, each lighting only its own patch of floor. Grid00 is removed
# and re-added mid-sequence; Spare (inactive at load) is enabled the frame after Grid00 leaves and must not inherit
# its quarantined slot. reference.ps1 audits the slot assignment; the far corner (Grid15) is the recorded image ROI.
cam = [0.0, 7.0, 4.5]; pitch = -58.0; fov = 55.0
ents = [camera(n_ent, cam, [pitch, 0.0, 0.0], fov),
        mesh(n_ent + 1, 'Floor', PLANE, di_floor, [0.0, 0.0, 0.0], [-90.0, 0.0, 0.0], [6.0, 6.0, 1.0])]
k = 2
grid = [-2.25, -0.75, 0.75, 2.25]
for i in range(16):
    ents.append(light(n_ent + k, 'Grid%02d' % i, [grid[i % 4], 0.4, grid[i // 4]], [0.0, 0.0, 0.0], 'pointLight',
                      {"color": [1.0, 1.0, 1.0], "intensity": 1.0, "range": 0.9})); k += 1
spare = light(n_ent + k, 'Spare', [0.0, 0.4, 0.0], [0.0, 0.0, 0.0], 'pointLight',
              {"color": [1.0, 0.8, 0.6], "intensity": 1.0, "range": 0.9}); k += 1
spare["active"] = False
ents.append(spare)
n_ent += k
scene('qa_light_slots', n_scene, ents); n_scene += 1
rois['slots'] = {"b": project(cam, pitch, fov, [grid[3], 0.0, grid[3]]) + [0.035]}
print('scene    qa_light_slots')
# History reset gates: two scenes with identical geometry and camera but different lighting. Reprojection, depth
# and normal tests all pass between them, so only the view's reset can stop one scene's history leaking into the
# other. Shared assets: switching between them streams nothing. qa_history_a also serves the cut and resize gates.
cam = [0.0, 2.2, 6.5]; pitch = -15.0; fov = 55.0
history_geo = [
    ('Floor', PLANE, di_gloss, [0.0, 0.0, 0.0], [-90.0, 0.0, 0.0], [6.0, 6.0, 1.0]),
    ('Back', PLANE, di_floor, [0.0, 3.0, -3.0], [0.0, 0.0, 0.0], [6.0, 3.0, 1.0]),
    ('Left', PLANE, di_floor, [-3.0, 3.0, 0.0], [0.0, 90.0, 0.0], [3.0, 3.0, 1.0]),
    ('Metal', CUBE, di_metal, [-1.2, 0.7, -0.8], [0.0, 25.0, 0.0], [0.6, 0.7, 0.6]),
    ('Gloss', CUBE, di_gloss, [1.4, 0.5, 0.4], [0.0, -15.0, 0.0], [0.5, 0.5, 0.5]),
]
history_lights = {
    'qa_history_a': [('Key', [-1.8, 1.6, 1.5], [1.0, 0.55, 0.25], 10.0), ('Fill', [2.0, 2.5, -1.5], [1.0, 0.9, 0.8], 4.0)],
    'qa_history_b': [('Key', [1.9, 1.2, 1.2], [0.25, 0.5, 1.0], 10.0), ('Fill', [-2.0, 2.6, -2.0], [0.6, 1.0, 0.6], 4.0)],
}
for name, lights in history_lights.items():
    ents = [camera(n_ent, cam, [pitch, 0.0, 0.0], fov)]
    k = 1
    for tag, model, mat, pos, rot, scl in history_geo:
        ents.append(mesh(n_ent + k, tag, model, mat, pos, rot, scl)); k += 1
    for tag, pos, col, inten in lights:
        ents.append(light(n_ent + k, tag, pos, [0.0, 0.0, 0.0], 'pointLight',
                          {"color": col, "intensity": inten, "range": 12.0})); k += 1
    n_ent += k
    if name == 'qa_history_a':
        # Inactive second camera for the active-camera switch gate (--seq-event N:camera:Camera2). Its own UUID
        # range keeps every later fixture's entity UUIDs unchanged.
        cam2 = camera(0xF00001, [2.6, 1.4, 3.2], [-7.7, 37.4, 0.0], fov)
        cam2["tag"] = "Camera2"
        cam2["active"] = False
        ents.append(cam2)
    scene(name, n_scene, ents, fog=True); n_scene += 1
    print('scene   ', name)

write(os.path.join(FIXDIR, 'qa_contract_rois.json'), rois)
print('rois    ', rois)

# Radiance-cache gates (reference.ps1 fixtures suite).
# qa_box_a50_mirror: the a = 0.5 sealed box with a mirror floor (non-emissive F0 0.95 conductor, roughness 0.05).
# The floor shows the room only through traced reflections, so the image scores reflection hits against the PT.
mirror_box = material('qa_box_a50_mirror_floor', n_mat, 0.95, 1.0, 0.05); n_mat += 1
wall50 = uid(8, [i for i, a in enumerate(BOX_ALBEDO) if abs(a - 0.5) < 1e-6][0] + 1 + len(sphere_scenes))
ents = [camera(n_ent, [0.0, 0.0, 0.0], [-20.0, 45.0, 0.0], 60.0)]
n_ent += 1
for i, (pos, rot) in enumerate(WALLS):
    ents.append(mesh(n_ent, 'Wall', PLANE, mirror_box if i == 0 else wall50, pos, rot, [2.05, 2.05, 1.0])); n_ent += 1
scene('qa_box_a50_mirror', n_scene, ents); n_scene += 1
print('scene    qa_box_a50_mirror')

# qa_leak_hall: a 4 x 4 x 40 m hall lit by one point light near the camera, standing 5 cm above a sunlit ground
# plane, open at the near end behind the camera so cache paths also reach (and enter) the sunlit ground. Far down the
# hall the cache's voxels grow past 5 cm and can hold the hall floor and the ground in one entry (same position cell,
# same facing): a leak lights the far end, which the PT sees lit only by the lamp and faint bounce.
hall = material('qa_leak_hall_wall', n_mat, 0.5, 0.0, 1.0); n_mat += 1
ground = material('qa_leak_hall_ground', n_mat, 0.8, 0.0, 1.0); n_mat += 1
HALL = [([0.0, 0.0, 0.0],   [-90.0, 0.0, 0.0],  [2.05, 20.05, 1.0]),   # floor, faces +Y
        ([0.0, 4.0, 0.0],   [ 90.0, 0.0, 0.0],  [2.05, 20.05, 1.0]),   # ceiling
        ([-2.0, 2.0, 0.0],  [0.0,  90.0, 0.0],  [20.05, 2.05, 1.0]),   # faces +X
        ([ 2.0, 2.0, 0.0],  [0.0, -90.0, 0.0],  [20.05, 2.05, 1.0]),   # faces -X
        ([0.0, 2.0, -20.0], [0.0,   0.0, 0.0],  [2.05, 2.05, 1.0])]    # far end, faces +Z (near end open)
ents = [camera(n_ent, [0.0, 2.0, 18.0], [-4.0, 0.0, 0.0], 60.0)]
n_ent += 1
for pos, rot, scl in HALL:
    ents.append(mesh(n_ent, 'Hall', PLANE, hall, pos, rot, scl)); n_ent += 1
ents.append(mesh(n_ent, 'Ground', PLANE, ground, [0.0, -0.05, 0.0], [-90.0, 0.0, 0.0], [60.0, 60.0, 1.0])); n_ent += 1
ents.append(light(n_ent, 'Sun', [0.0, 10.0, 0.0], [-45.0, 30.0, 0.0], 'directionalLight',
                  {"color": [1.0, 1.0, 1.0], "intensity": 30.0, "castShadows": True, "shadowing": 1})); n_ent += 1
ents.append(light(n_ent, 'Lamp', [0.0, 3.0, 14.0], [0.0, 0.0, 0.0], 'pointLight',
                  {"color": [1.0, 0.9, 0.8], "intensity": 4.0, "range": 60.0})); n_ent += 1
scene('qa_leak_hall', n_scene, ents); n_scene += 1
print('scene    qa_leak_hall')

# qa_di_shallow (contracts suite): one point light mirrored about the camera over a glossy floor, 11 degrees above it.
# ReSTIR DI's target carries the GGX factor, ~1e4 at that highlight; its stored irradiance E = I NoL / d^2 must not.
# Anything that limits target x W dims E there. Closed form: the mean of E over the ROI's pixels.
SH_I, SH_H, SH_Z, SH_FOV = 5000.0, 0.6, 3.0, 50.0
sh_pitch = -math.degrees(math.atan2(SH_H, SH_Z))
shallow = material('qa_di_shallow_floor', n_mat, 0.5, 0.0, 0.15); n_mat += 1
ents = [camera(n_ent, [0.0, SH_H, SH_Z], [sh_pitch, 0.0, 0.0], SH_FOV),
        mesh(n_ent + 1, 'Floor', PLANE, shallow, [0.0, 0.0, 0.0], [-90.0, 0.0, 0.0], [12.0, 12.0, 1.0]),
        light(n_ent + 2, 'Point', [0.0, SH_H, -SH_Z], [0.0, 0.0, 0.0], 'pointLight',
              {"color": [1.0, 1.0, 1.0], "intensity": SH_I, "range": 1000.0})]
n_ent += 3
scene('qa_di_shallow', n_scene, ents); n_scene += 1
print('scene    qa_di_shallow')


def floor_irradiance(roi, w=480, h=360):
    pr = math.radians(sh_pitch); t = math.tan(math.radians(SH_FOV) * 0.5); total = 0.0; count = 0
    for y in range(h):
        for x in range(w):
            u, v = (x + 0.5) / w, (y + 0.5) / h
            if ((u - roi[0]) * w / h) ** 2 + (v - roi[1]) ** 2 > roi[2] ** 2:
                continue
            sx, sy = (2.0 * u - 1.0) * t * w / h, (1.0 - 2.0 * v) * t
            d = [sx, math.sin(pr) + sy * math.cos(pr), -math.cos(pr) + sy * math.sin(pr)]
            k = -SH_H / d[1]
            to = [-k * d[0], SH_H, -SH_Z - (SH_Z + k * d[2])]
            total += SH_I * SH_H / sum(c * c for c in to) ** 1.5; count += 1
    return round(total / count, 4)


rois['shallow'] = {}
for key, roi in (('highlight', [0.5, 0.5, 0.02]), ('beside', [0.2, 0.5, 0.02])):
    rois['shallow'][key] = {"roi": roi, "irradiance": floor_irradiance(roi)}
write(os.path.join(FIXDIR, 'qa_contract_rois.json'), rois)
print('rois     shallow', rois['shallow'])
