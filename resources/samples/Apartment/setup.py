"""Turns the downloaded apartment capture into apartment.lila. Lila runs it after the download with SOURCE (the downloaded
folder) and OUT (the .lila to write) set; to run it by hand, set both first."""

import os

from lila import ops

capture = next((os.path.join(root, f) for root, _, files in os.walk(SOURCE) for f in files if f.lower().endswith(".sog")), None)
if not capture:
    raise RuntimeError("the capture's .sog is not in the download")

ops.newScene()
splat = ops.importGaussianSplat(capture, name="Apartment")["node"]
ops.splatCollision(splat)
# Standing in the living room, looking past the sofa to the dining table.
ops.viewCamera(eye=[0, 150, 0], lookAt=[-400, 120, -100])
ops.select(clear=True)
ops.saveScene(OUT)
