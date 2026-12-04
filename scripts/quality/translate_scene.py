# Writes a copy of a scene with every root entity (the camera included) moved by the same offset. Rendered from the same
# relative view, the copy must match the original: whatever differs depends on the distance to the world origin.
#   python translate_scene.py in.luth out.luth X Y Z
import json
import sys

src, dst = sys.argv[1], sys.argv[2]
offset = [float(v) for v in sys.argv[3:6]]

with open(src, encoding="utf-8") as f:
    scene = json.load(f)
for entity in scene["entities"]:
    if not entity.get("parent"):
        position = entity["transform"]["position"]
        entity["transform"]["position"] = [p + o for p, o in zip(position, offset)]
with open(dst, "w", encoding="utf-8", newline="\n") as f:
    json.dump(scene, f, indent=1)
