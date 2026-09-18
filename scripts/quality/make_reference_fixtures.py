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


def write(path, obj):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, 'w', newline='\n') as f:
        f.write(json.dumps(obj, indent=4 if path.endswith('.meta') else 1))
        f.write('\n')


def uid(kind, n):
    # fb = reference fixtures; kind 8 = material, 9 = entity, a = scene asset.
    return f'fb000000-0000-4000-{kind:x}000-{n:012x}'


def material(name, n, albedo, metal, rough, emissive=0.0):
    write(os.path.join(ASSETS, 'materials', name + '.mat'), {
        "alpha_cutoff": 0.5, "alpha_from_diffuse": 0, "blend_dst": 3, "blend_src": 2,
        "color": [albedo, albedo, albedo, 1.0], "cull_mode": 0,
        "emissive": [emissive, emissive, emissive, 1.0],
        "metalness": metal, "render_mode": 0, "roughness": rough,
        "shader": SHADER, "textures": [], "uniforms": None,
    })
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
    write(os.path.join(ASSETS, 'scenes', name + '.luth'), {"version": 1, "entities": ents})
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
