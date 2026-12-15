"""Turns the unpacked Bistro archive's interior into bistro_interior.lila. Lila runs it after the download with SOURCE
(the unpacked folder) and OUT (the .lila to write) set; to run it by hand, set both first."""

import os
import struct

from lila import ops


def has_cutout(path, max_width=256):
    """Whether a DXT5 DDS has clear texels in its alpha, read from a mip no wider than max_width. The archive keeps
    leaf and grille cutouts there without flagging them in the FBX; its other DXT5 maps are fully opaque."""
    try:
        with open(path, "rb") as f:
            data = f.read()
    except OSError:
        return False
    if data[84:88] != b"DXT5":
        return False
    height, width = struct.unpack("<II", data[12:20])
    offset = 128
    while width > max_width and height > 4:
        offset += ((width + 3) // 4) * ((height + 3) // 4) * 16
        width, height = width // 2, height // 2
    clear = total = 0
    for block in range(((width + 3) // 4) * ((height + 3) // 4)):
        at = offset + block * 16
        a0, a1 = data[at], data[at + 1]
        if a0 > a1:
            palette = [a0, a1] + [((7 - i) * a0 + i * a1) // 7 for i in range(1, 7)]
        else:
            palette = [a0, a1] + [((5 - i) * a0 + i * a1) // 5 for i in range(1, 5)] + [0, 255]
        bits = int.from_bytes(data[at + 2 : at + 8], "little")
        clear += sum(palette[(bits >> (3 * i)) & 7] < 64 for i in range(16))
        total += 16
    return total > 0 and clear > total * 0.01


def mask_cutouts(fbx):
    for m in ops.ls(type="material"):
        path = ops.getAttr(m + ".baseColorMap")
        if path and not os.path.isabs(path):
            path = os.path.join(os.path.dirname(fbx), path)
        if path and ops.getAttr(m + ".blendMode") in (0, "opaque") and has_cutout(path):
            ops.setAttr(m + ".blendMode", "masked")
            ops.setAttr(m + ".twoSided", True)


fbx = next((os.path.join(root, f) for root, _, files in os.walk(SOURCE) for f in files if f == "BistroInterior_Wine.fbx"), None)
if not fbx:
    raise RuntimeError("BistroInterior_Wine.fbx is not in the download")

ops.newScene()
ops.importFile(fbx)
mask_cutouts(fbx)

# The archive leaves its glass and drinks to a path tracer's transmission; here they blend: (base colour, opacity).
SEE_THROUGH = {
    "TransparentGlass": ((0.9, 0.95, 0.95), 0.12),
    "TransparentGlassWine": ((0.08, 0.18, 0.08), 0.55),
    "Water": ((0.85, 0.92, 1.0), 0.15),
    "White_Wine": ((0.85, 0.7, 0.3), 0.45),
    "Red_Wine": ((0.1, 0.004, 0.012), 0.93),
    "Beer": ((0.8, 0.5, 0.1), 0.75),
}
for name, (color, opacity) in SEE_THROUGH.items():
    if not ops.objExists(name):
        continue
    ops.setAttr(name + ".blendMode", "translucent")
    ops.setAttr(name + ".baseColor", list(color))
    ops.setAttr(name + ".opacity", opacity)
    ops.setAttr(name + ".roughness", 0.05)
    ops.setAttr(name + ".twoSided", True)

ops.select(clear=True)
ops.saveScene(OUT)
