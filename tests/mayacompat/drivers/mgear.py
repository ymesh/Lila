import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import _kit as kit  # noqa: E402
from maya import cmds  # noqa: E402


def imports(root):
    kit.add_path(root, "release/scripts")
    kit.import_all(["mgear", "mgear.core", "mgear.core.transform", "mgear.core.primitive", "mgear.core.curve", "mgear.core.applyop",
                    "mgear.core.attribute", "mgear.core.icon", "mgear.core.skin", "mgear.core.node", "mgear.core.vector",
                    "mgear.rigbits", "mgear.shifter", "mgear.animbits", "mgear.simpleRig"])


def primitives(root):
    from mgear.core import icon, primitive, transform
    from mgear.pymaya import datatypes

    t = primitive.addTransform(None, "top", datatypes.Matrix())
    c = icon.create(t, "ctl", datatypes.Matrix(), [1, 0, 0], "cube")
    assert cmds.listRelatives("ctl", shapes=True), c
    assert transform.getTransform(t) is not None


def networks(root):
    from mgear.core import node, primitive

    a = primitive.addTransform(None, "a")
    m = node.createMulNode(a + ".tx" if isinstance(a, str) else a.tx, 2.0)
    cmds.setAttr("a.tx", 3)
    kit.near(cmds.getAttr(str(m) + ".outputX"), 6.0)


def guide(root):
    from mgear.shifter import io

    io.import_sample_template("biped.sgt")
    assert cmds.objExists("guide")


def build(root):
    from mgear.shifter import io
    from mgear import shifter

    io.import_sample_template("biped.sgt")
    cmds.select("guide", replace=True)
    shifter.Rig().buildFromSelection()
    assert cmds.objExists("rig") or cmds.ls("*_C0_ctl")


STEPS = [imports, primitives, networks, guide, build]
