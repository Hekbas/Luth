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


def scene(name, n, ents):
    write(os.path.join(ASSETS, 'scenes', name + '.luth'), {"version": 2, "environment": FIXTURE_ENV, "entities": ents})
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
              {"color": [1.0, 0.95, 0.85], "intensity": 3.0, "castShadows": True, "shadowing": 1}),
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
                          {"color": [1.0, 1.0, 1.0], "intensity": e_sun, "castShadows": True, "shadowing": 1}))
    n_ent += 3
    env = dict(FIXTURE_ENV); env['sky'] = dict(env['sky']); env['sky']['sunThreshold'] = threshold
    write(os.path.join(ASSETS, 'scenes', name + '.luth'), {"version": 2, "environment": env, "entities": ents})
    write(os.path.join(ASSETS, 'scenes', name + '.luth.meta'), {
        "dependencies": [], "type_settings": {}, "uuid": uid(0xa, n_scene), "version": 1})
    n_scene += 1
    print('scene   ', name)
