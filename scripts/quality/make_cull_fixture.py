"""Writes the far-culling fixture: a closed room whose back wall carries quads 0.5 and 1 mm in front of it, turned by 57 degrees
and moved away from the world origin. An occlusion test that projects boxes with other rounding than the depth prepass puts such
a quad behind its wall. The turn matters: along the world axes most products are exact and nothing rounds.

  python make_cull_fixture.py <qa_box_a80.luth> <out.luth> X Y Z
"""
import copy
import json
import math
import sys

YAW = 57.0   # degrees; reference.ps1 places the camera with the same turn

src, dst = sys.argv[1], sys.argv[2]
offset = [float(v) for v in sys.argv[3:6]]

with open(src, encoding="utf-8") as f:
    scene = json.load(f)
wall = next(e for e in scene["entities"] if e["tag"] == "Wall" and e["transform"]["position"] == [0.0, 0.0, -2.0])
for i in range(36):
    quad = copy.deepcopy(wall)
    quad["tag"] = "Decal"
    quad["uuid"] = "fb000000-0000-4000-9100-%012x" % i
    quad["transform"]["position"] = [-1.25 + 0.5 * (i % 6), -0.75 + 0.3 * (i // 6), -2.0 + 0.0005 * (1 + i % 2)]
    quad["transform"]["scale"] = [0.1, 0.1, 1.0]
    scene["entities"].append(quad)
for entity in scene["entities"]:
    t = entity["transform"]
    x, y, z = t["position"]
    c, s = math.cos(math.radians(YAW)), math.sin(math.radians(YAW))
    t["position"] = [p + o for p, o in zip((c * x + s * z, y, c * z - s * x), offset)]
    t["rotation"] = [t["rotation"][0], t["rotation"][1] + YAW, t["rotation"][2]]
with open(dst, "w", encoding="utf-8", newline="\n") as f:
    json.dump(scene, f, indent=1)
