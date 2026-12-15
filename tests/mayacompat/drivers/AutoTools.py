import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import _kit as kit  # noqa: E402
from maya import cmds  # noqa: E402


def imports(root):
    kit.add_path(root)
    kit.import_all(["Utils", "UDIMUtil"])


def pivots_and_joints(root):
    import Utils

    cmds.polyCube(name="box")
    cmds.move(3, 2, 1, "box")
    cmds.select(clear=True)
    cmds.joint(name="j", orientation=(10, 20, 30))
    cmds.select("box")
    Utils.zeroPivot()
    kit.near(cmds.xform("box", query=True, worldSpace=True, rotatePivot=True), (0, 0, 0))
    cmds.select("j")
    Utils.resetJointOrientation()
    kit.near(cmds.getAttr("j.jointOrient")[0], (0, 0, 0))


def udims(root):
    import UDIMUtil

    cmds.polyPlane(name="card", subdivisionsX=1, subdivisionsY=1)
    cmds.select("card")
    UDIMUtil.UDIMUtil().moveUVOnSelection(1, 0)
    us = cmds.polyEditUV("card.map[*]", query=True, uValue=True)[::2]
    assert min(us) >= 1 - 1e-6, us
    cmds.select("card")
    UDIMUtil.UDIMUtil().resetUVOnSelection()
    us = cmds.polyEditUV("card.map[*]", query=True, uValue=True)[::2]
    assert min(us) >= -1e-6 and max(us) <= 1 + 1e-6, us


STEPS = [imports, pivots_and_joints, udims]
