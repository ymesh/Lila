import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import _kit as kit  # noqa: E402
from maya import cmds  # noqa: E402


def generate(root):
    kit.add_path(root)
    from LOD_Generator import generator

    cmds.polySphere(name="ball")
    cmds.select("ball")
    generator.generate_lods([{"name": "LOD1", "percent": 50}])
    assert cmds.objExists("ball_LOD1")


def window(root):
    from LOD_Generator import ui_panel

    ui_panel.create_ui()
    kit.close_windows()


STEPS = [generate, window]
