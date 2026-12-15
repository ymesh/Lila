import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import _kit as kit  # noqa: E402
from maya import cmds  # noqa: E402


def imports(root):
    kit.add_path(root)
    import pyblish_maya

    assert pyblish_maya.lib is not None


def selection(root):
    import pyblish_maya.lib as lib

    cmds.polyCube(name="cube")
    with lib.maintained_selection():
        cmds.select(clear=True)
    assert cmds.ls(selection=True) == ["cube"]


STEPS = [imports, selection]
