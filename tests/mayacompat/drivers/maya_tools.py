import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import _kit as kit  # noqa: E402
from maya import cmds  # noqa: E402


def imports(root):
    kit.add_path(root, "scripts")
    # Scripts that act on the selection when imported get something to act on.
    cmds.polyCube(name="cube")
    kit.joint_chain(["a", "b", "c"])
    cmds.select("cube", "a")
    # ViewSelHierarchy works on an outliner panel, which a batch run has none of.
    kit.import_all([m for m in kit.modules_in(os.path.join(root, "scripts", "macros_utils"), "macros_utils") if not m.endswith("ViewSelHierarchy")])


def rigging(root):
    kit.add_path(root)
    kit.add_path(os.path.dirname(root), "mgear/release/scripts")
    kit.joint_chain(["a", "b", "c"])
    curve = cmds.curve(point=[(0, 0, 0), (1, 0, 0), (2, 1, 0), (3, 0, 0)], degree=3)
    cmds.select(curve)
    import rigging_utils.ClusterOnCurvePoints  # noqa: F401

    # It makes an end joint under each selected leaf joint when imported, oriented from the leaf's parent.
    cmds.select("c")
    import rigging_utils.JointOrientFromParent  # noqa: F401

    assert cmds.listRelatives("c", children=True) == ["c_end"]
    cmds.select("a", "b", "c")
    # rig_io and skin_utils need ngSkinTools2, a Maya plug-in that isn't in the corpus.
    skip = ("JointOrientFromParent", "rig_io", "skin_utils")
    kit.import_all([m for m in kit.modules_in(os.path.join(root, "scripts", "rigging_utils"), "rigging_utils") if not m.endswith(skip)])


STEPS = [imports, rigging]
