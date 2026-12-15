import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import _kit as kit  # noqa: E402
from maya import cmds  # noqa: E402


NAMES = ["ml_utilities", "ml_arcTracer", "ml_breakdown", "ml_centerOfMass", "ml_colorControl", "ml_copyAnim", "ml_deleteKey", "ml_goToKeyframe",
         "ml_hold", "ml_lockAndHideAttributes", "ml_parentShape", "ml_pivot", "ml_resetChannels", "ml_selectKeyed", "ml_setKey", "ml_snap",
         "ml_stopwatch", "ml_toggleVisibility", "ml_transferKeytimes", "ml_worldBake", "ml_convertRotationOrder"]


def prepare(root):
    kit.add_path(root, "scripts")


def imports(root):
    kit.import_all(NAMES)


def keyed():
    cmds.polyCube(name="cube")
    for t, v in ((1, 0), (10, 5), (20, 0)):
        cmds.setKeyframe("cube", attribute=["tx", "ty"], time=t, value=v)
    cmds.select("cube")


def reset_channels(root):
    import ml_resetChannels

    cmds.polyCube(name="cube")
    cmds.setAttr("cube.t", 1, 2, 3)
    cmds.setAttr("cube.sx", 4)
    cmds.select("cube")
    ml_resetChannels.main(selectedChannels=False)
    kit.near(cmds.getAttr("cube.t"), (0, 0, 0))
    assert cmds.getAttr("cube.sx") == 1


def snap(root):
    import ml_snap

    cmds.polyCube(name="a")
    cmds.polyCube(name="b")
    cmds.setAttr("b.t", 1, 2, 3)
    cmds.select("a", "b")
    ml_snap.snap("a", "b")
    kit.near(cmds.getAttr("a.t"), (1, 2, 3))


def set_key(root):
    import ml_setKey

    keyed()
    cmds.currentTime(5)
    ml_setKey.setKey()
    assert 5.0 in cmds.keyframe("cube.tx", query=True, timeChange=True)


def hold(root):
    import ml_hold

    keyed()
    cmds.currentTime(5)
    ml_hold.previous()


def copy_anim(root):
    import ml_copyAnim

    keyed()
    cmds.polyCube(name="other")
    ml_copyAnim.copyAnimation(source="cube", destination="other", pasteMethod="replace")
    assert cmds.keyframe("other.tx", query=True, valueChange=True) == [0, 5, 0]


def world_bake(root):
    import ml_worldBake

    keyed()
    ml_worldBake.toLocators(bakeOnOnes=True)
    assert cmds.ls(type="locator")


def parent_shape(root):
    import ml_parentShape

    cmds.circle(name="a", constructionHistory=False)
    cmds.circle(name="b", constructionHistory=False)
    cmds.select("a", "b")
    ml_parentShape.parentShape("a", "b") if ml_parentShape.parentShape.__code__.co_argcount > 1 else ml_parentShape.parentShape()


def windows(root):
    import importlib

    failed = []
    for n in NAMES:
        m = importlib.import_module(n)
        if not hasattr(m, "ui"):
            continue
        try:
            m.ui()
        except Exception as e:
            failed.append(f"{n}: {e}")
    kit.close_windows()
    assert not failed, " | ".join(failed)


# It reads the Channel Box, which only Lila's window has: in Maya too, batch mode has none.
WINDOW = ["reset_channels"]
STEPS = [imports, reset_channels, snap, set_key, hold, copy_anim, world_bake, parent_shape, windows]
