"""Cycles reference for rough glass (reference.ps1 -Suites glass): the closed white spheres of qa_glass_furnace_closed, IOR
1.5 and 2 by roughness 0.05 to 1, under an uneven sky instead of the furnace's uniform one.

A white furnace accepts any self-consistent lobe, so this is the independent check of its shape. Cycles itself gains
energy there (its spheres read 1.05 at roughness 0.5 and 1.19 at 1 under a uniform sky), so every region is divided by
Cycles' own furnace. White glass only: Cycles also tints the multiply scattered share, which Luth keeps neutral.

  python scripts/quality/make_rough_glass_reference.py env                       fixtures/qa_studio_env.hdr
  blender -b --factory-startup -P scripts/quality/make_rough_glass_reference.py -- <dir>          both skies (Cycles, GPU)
  python scripts/quality/make_rough_glass_reference.py rois <dir>                fixtures/rough_glass_cycles.json
"""
import json
import math
import os
import sys

HERE  = os.path.dirname(os.path.abspath(__file__))
ENV   = os.path.join(HERE, 'fixtures', 'qa_studio_env.hdr')
FURN  = os.path.join(HERE, 'fixtures', 'qa_uniform_env.hdr')
REF   = os.path.join(HERE, 'fixtures', 'rough_glass_cycles.json')
IORS, ROUGH = (1.5, 2.0), (0.05, 0.5, 1.0)               # make_glass_fixtures.py: columns x = 0, 1; rows y = 1, 0, -1
SPHERE_R, CAM_Z, FOV, W, H, SPP = 0.4, 9.0, 20.0, 320, 240, 8192


def write_env():
    """Grey sky gradient with a warm key, a cool fill and a top strip. u = atan2(z, x) / 2pi + 0.5."""
    import numpy as np
    w, h = 256, 128
    ph = ((np.arange(w) + .5) / w - .5) * 2 * np.pi
    el = (0.5 - (np.arange(h) + .5) / h) * np.pi
    ph, el = np.meshgrid(ph, el)
    d = np.stack([np.cos(el) * np.cos(ph), np.sin(el), np.cos(el) * np.sin(ph)], -1)

    def ss(a, b, x):
        t = np.clip((x - a) / (b - a), 0, 1)
        return t * t * (3 - 2 * t)

    img = (0.16 + 0.34 * ss(-.25, .6, d[..., 1]))[..., None] * np.ones(3)
    for c, hw, hh, col in [((-.8, .7, 1), .35, .35, (7, 6.2, 5.2)), ((1.2, .35, .5), .18, .55, (2.6, 3.2, 4.2)),
                           ((.15, 1, .1), .6, .2, (4, 4, 4)), ((.5, .3, -1), .25, .5, (2.5, 2.5, 2.5))]:
        c = np.array(c, float); c /= np.linalg.norm(c)
        r = np.cross([0, 1, 0], c); r /= np.linalg.norm(r); t = np.cross(c, r)
        z = d @ c
        x = np.where(z > 0, d @ r / np.maximum(z, 1e-4), 9); y = np.where(z > 0, d @ t / np.maximum(z, 1e-4), 9)
        k = ((1 - ss(hw - .08, hw + .08, abs(x))) * (1 - ss(hh - .08, hh + .08, abs(y))))[..., None]
        img = img * (1 - k) + k * np.array(col)
    e = np.frexp(img.max(-1))[1]
    out = np.zeros((h, w, 4), np.uint8)
    out[..., :3] = np.clip(img * np.ldexp(1., 8 - e)[..., None], 0, 255); out[..., 3] = e + 128
    with open(ENV, 'wb') as f:
        f.write(b'#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y %d +X %d\n' % (h, w) + out.tobytes())


def render(env, path):
    import bpy
    import mathutils
    bpy.ops.wm.read_factory_settings(use_empty=True)
    to_blender = lambda x, y, z: mathutils.Vector((x, -z, y))
    sc = bpy.context.scene
    for i, ior in enumerate(IORS):
        for j, rough in enumerate(ROUGH):
            bpy.ops.mesh.primitive_uv_sphere_add(segments=256, ring_count=128, radius=SPHERE_R,
                                                 location=to_blender(i, 1 - j, 0.0))
            bpy.ops.object.shade_smooth()
            mat = bpy.data.materials.new('glass'); mat.use_nodes = True
            bsdf = next(n for n in mat.node_tree.nodes if n.type == 'BSDF_PRINCIPLED')
            bsdf.distribution = 'MULTI_GGX'
            for k, v in {'Base Color': (1, 1, 1, 1), 'Roughness': rough, 'IOR': ior, 'Transmission Weight': 1.0}.items():
                bsdf.inputs[k].default_value = v
            bpy.context.object.data.materials.append(mat)
    world = bpy.data.worlds.new('env'); world.use_nodes = True; sc.world = world
    tex = world.node_tree.nodes.new('ShaderNodeTexEnvironment')
    tex.image = bpy.data.images.load(env); tex.image.colorspace_settings.name = 'Linear Rec.709'
    world.node_tree.links.new(tex.outputs['Color'], world.node_tree.nodes['Background'].inputs['Color'])
    sc.render.engine = 'CYCLES'
    prefs = bpy.context.preferences.addons['cycles'].preferences
    prefs.compute_device_type = 'OPTIX'; prefs.get_devices()
    for d in prefs.devices: d.use = d.type == 'OPTIX'
    cy = sc.cycles
    cy.device = 'GPU'; cy.samples = SPP; cy.use_adaptive_sampling = False; cy.use_denoising = False
    cy.max_bounces = cy.diffuse_bounces = cy.glossy_bounces = cy.transmission_bounces = 48
    cy.sample_clamp_direct = cy.sample_clamp_indirect = 0.0; cy.blur_glossy = 0.0
    sc.render.resolution_x, sc.render.resolution_y, sc.render.resolution_percentage = W, H, 100
    sc.view_settings.view_transform = 'Standard'
    cd = bpy.data.cameras.new('cam'); cam = bpy.data.objects.new('cam', cd); sc.collection.objects.link(cam)
    sc.camera = cam; cd.sensor_fit = 'VERTICAL'; cd.clip_start = 0.001; cd.angle_y = math.radians(FOV)
    cam.location = to_blender(0.0, 0.0, CAM_Z)
    cam.rotation_euler = (-cam.location).to_track_quat('-Z', 'Y').to_euler()
    sc.render.image_settings.file_format = 'HDR'; sc.render.filepath = os.path.abspath(path)
    bpy.ops.render.render(write_still=True)


def write_rois(path):
    """Per sphere: its whole disc, and four spots half a radius off centre, where a wrong lobe width shows."""
    sys.path.insert(0, HERE)
    from hdr_stats import read_hdr, roi_stats
    img, furnace, out = read_hdr(os.path.join(path, 'studio.hdr')), read_hdr(os.path.join(path, 'furnace.hdr')), {}
    v = 1.0 / (CAM_Z * 2.0 * math.tan(math.radians(FOV) * 0.5))      # image heights per metre at the spheres
    for i, ior in enumerate(IORS):
        for j, rough in enumerate(ROUGH):
            for tag, dx, dy, r in (('disc', 0, 0, 0.95), ('left', -.5, 0, .25), ('right', .5, 0, .25),
                                   ('top', 0, .5, .25), ('bottom', 0, -.5, .25)):
                roi = '%.4f,%.4f,%.4f' % (0.5 + (i + dx * SPHERE_R) * v * H / W, 0.5 - (1 - j + dy * SPHERE_R) * v, r * SPHERE_R * v)
                out['i%03d_r%03d_%s' % (round(ior * 100), round(rough * 100), tag)] = {
                    "roi": roi, "rgb": [round(c / f, 4) for c, f in zip(roi_stats(img, roi)['meanRgb'],
                                                                        roi_stats(furnace, roi)['meanRgb'])]}
    with open(REF, 'w', newline='\n') as f:
        f.write(json.dumps(out, indent=1) + '\n')


if __name__ == '__main__':
    if '--' in sys.argv:
        for sky, name in ((ENV, 'studio.hdr'), (FURN, 'furnace.hdr')):
            render(sky, os.path.join(sys.argv[sys.argv.index('--') + 1], name))
    elif sys.argv[1] == 'env':   write_env()
    elif sys.argv[1] == 'rois':  write_rois(sys.argv[2])
