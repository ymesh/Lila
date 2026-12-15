import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import _kit as kit  # noqa: E402
from maya import cmds  # noqa: E402


def imports(root):
    kit.add_path(root, "src")
    kit.import_all(["mutils", "mutils.pose", "mutils.animation", "mutils.selectionset", "mutils.mirrortable", "studiolibrary"])


def pose(root):
    import tempfile

    import mutils

    cmds.polyCube(name="cube")
    cmds.setAttr("cube.t", 1, 2, 3)
    path = os.path.join(tempfile.mkdtemp(), "a.json")
    mutils.savePose(path, ["cube"])
    cmds.setAttr("cube.t", 0, 0, 0)
    mutils.loadPose(path, ["cube"])
    kit.near(cmds.getAttr("cube.t"), (1, 2, 3))


def selection_set(root):
    import tempfile

    import mutils

    cmds.polyCube(name="cube")
    path = os.path.join(tempfile.mkdtemp(), "a.set")
    mutils.saveSelectionSet(path, ["cube"])
    cmds.select(clear=True)
    mutils.SelectionSet.fromPath(path).load()
    assert cmds.ls(selection=True) == ["cube"]


def animation(root):
    import tempfile

    import mutils

    cmds.polyCube(name="cube")
    cmds.setKeyframe("cube", attribute="tx", time=1, value=0)
    cmds.setKeyframe("cube", attribute="tx", time=10, value=5)
    path = tempfile.mkdtemp() + "/a.anim"
    mutils.saveAnim(["cube"], path, time=(1, 10), metadata={})
    cmds.cutKey("cube", attribute="tx", clear=True)
    mutils.loadAnims([path], objects=["cube"])
    assert cmds.keyframe("cube.tx", query=True, valueChange=True) == [0, 5]


def window(root):
    import studiolibrary

    studiolibrary.main(name="test", path=__import__("tempfile").mkdtemp())
    kit.close_windows()


STEPS = [imports, pose, selection_set, animation, window]
