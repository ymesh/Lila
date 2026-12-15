import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import _kit as kit  # noqa: E402
from maya import cmds  # noqa: E402


def run(root):
    kit.add_path(root)
    with open(root + "/ny_jointsFollowingCurve.py", encoding="utf-8") as f:
        space = {"__name__": "tool"}
        exec(compile(f.read(), "ny_jointsFollowingCurve.py", "exec"), space)
    kit.close_windows()
    cmds.curve(point=[(0, 0, 0), (3, 2, 0), (6, 0, 0), (9, 2, 0)], degree=3, name="path")
    cmds.select("path")
    space["grpEach"]()
    assert cmds.objExists("path_offset")


STEPS = [run]
