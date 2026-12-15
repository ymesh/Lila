"""Builds the Image Sequence motion demo: a 16-frame looping sequence played at an eighth of its speed on a plane.

The frames are a tileable pattern drifting right 16 texels a frame, with a bright spot circling over it, written as 8-bit
PNGs in frames/. The scene plays them with Speed 0.125, so each frame is held for eight scene frames, and Interpolation
on motion fills the gaps. Switch Interpolation to blend or hold on the Seq node to compare.

Run with `lilabatch --batch build_image_sequence_motion.py`, or from the script editor. Writes frames/ and
ImageSequenceMotion.lila next to this file, or into the folder in the LILA_EXAMPLE_OUT environment variable.
"""

import math
import os
import struct
import zlib

from lila import ops

SIZE, FRAMES, DRIFT = 256, 16, 16

here = os.path.dirname(os.path.abspath(__file__)) if "__file__" in globals() else os.getcwd()
out_dir = os.environ.get("LILA_EXAMPLE_OUT") or here
frames_dir = os.path.join(out_dir, "frames")


def texel(x, y, frame):
    """Grey ground pattern (tiles every SIZE texels, so the drift loops) and a warm spot circling the middle."""
    u = (x - DRIFT * frame) * 2.0 * math.pi / SIZE
    v = y * 2.0 * math.pi / SIZE
    g = 0.45 + 0.2 * math.sin(3 * u + 1.0) * math.cos(2 * v) + 0.12 * math.sin(7 * u - 5 * v) + 0.08 * math.cos(11 * u + 4 * v + 0.5)
    a = 2.0 * math.pi * frame / FRAMES
    cx, cy = SIZE / 2 + 32 * math.cos(a), SIZE / 2 + 32 * math.sin(a)
    spot = math.exp(-((x - cx) ** 2 + (y - cy) ** 2) / (2 * 14.0**2))
    return min(1.0, g + 0.6 * spot), min(1.0, g + 0.35 * spot), min(1.0, g * (1.0 - 0.5 * spot))


def write_png(path, rows):
    def chunk(kind, data):
        body = kind + data
        return struct.pack(">I", len(data)) + body + struct.pack(">I", zlib.crc32(body) & 0xFFFFFFFF)

    raw = b"".join(b"\x00" + bytes(row) for row in rows)
    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n")
        f.write(chunk(b"IHDR", struct.pack(">IIBBBBB", SIZE, SIZE, 8, 2, 0, 0, 0)))
        f.write(chunk(b"IDAT", zlib.compress(raw, 9)))
        f.write(chunk(b"IEND", b""))


os.makedirs(frames_dir, exist_ok=True)
for frame in range(FRAMES):
    rows = []
    for y in range(SIZE):
        row = []
        for x in range(SIZE):
            row.extend(int(round(255 * c)) for c in texel(x, y, frame))
        rows.append(row)
    write_png(os.path.join(frames_dir, f"drift_{frame:04}.png"), rows)

ops.newScene()
ops.polyPlane(name="Screen", width=200, depth=200, generator=False)
ops.texCreateSet("Drift", resolution=SIZE, materials=["M_Drift"])
ops.assignMaterial("M_Drift", "Screen")
ops.texAddNode("Drift", "imageSequence", name="Seq")
# Relative to the scene file, so the demo opens wherever it is copied.
ops.texSetValue("Drift", "Seq.file", "frames/drift_0000.png")
for param, value in {"colorSpace": "srgb", "speed": 0.125, "interpolation": "motion", "loop": "loop"}.items():
    ops.texSetValue("Drift", f"Seq.{param}", value)
ops.texConnect("Drift", "Seq.out", "Output.baseColor")
ops.playbackOptions(minTime=1, maxTime=FRAMES * 8)
ops.saveScene(os.path.join(out_dir, "ImageSequenceMotion.lila"))
print("wrote", os.path.join(out_dir, "ImageSequenceMotion.lila"))
