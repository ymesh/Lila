"""Turns the unpacked Bistro archive into bistro.lila. Lila runs it after the download with SOURCE (the unpacked folder)
and OUT (the .lila to write) set; to run it by hand, set both first."""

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


fbx = next((os.path.join(root, f) for root, _, files in os.walk(SOURCE) for f in files if f == "BistroExterior.fbx"), None)
if not fbx:
    raise RuntimeError("BistroExterior.fbx is not in the download")

ops.newScene()
ops.importFile(fbx)
mask_cutouts(fbx)
# The archive's sun is warm and 150 times the environment, tuned for another renderer; this one keeps the clay neutral.
sun = (ops.ls(type="light") or [None])[0]
if sun:
    ops.setAttr(sun + ".color", [1.0, 1.0, 1.0])
    ops.setAttr(sun + ".intensity", 8.0)
# Shown only where a map can't load, such as the archive's DDS textures: mid gray rather than white.
for m in ops.ls(type="material"):
    if ops.getAttr(m + ".baseColorMap") and ops.getAttr(m + ".baseColor") == [1.0, 1.0, 1.0]:
        ops.setAttr(m + ".baseColor", [0.5, 0.5, 0.5])
post = ops.postProcess(name="post")
ops.setAttr(post + ".exposure", -1.3)
ops.select(clear=True)
ops.saveScene(OUT)
