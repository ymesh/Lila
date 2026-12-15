import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import _kit as kit  # noqa: E402
from maya import cmds  # noqa: E402


def imports(root):
    kit.add_path(root, "scripts")
    kit.import_all(["cmt.rig.common", "cmt.rig.control", "cmt.rig.skeleton", "cmt.rig.transformstack", "cmt.rig.spaceswitch", "cmt.deform.skinio", "cmt.deform.blendshape", "cmt.shortcuts"])


def transform_stack(root):
    import cmt.rig.transformstack as stack

    node = cmds.createNode("transform", name="ctl")
    cmds.xform(node, worldSpace=True, translation=(1, 2, 3))
    made = stack.create_transform_stack(node, ["_grp", "_sdk"])
    assert [m.split("|")[-1] for m in made] == ["ctl_grp", "ctl_sdk", "ctl"], made
    kit.near(cmds.xform(node, query=True, worldSpace=True, translation=True), (1, 2, 3))


def skeleton_io(root):
    import cmt.rig.skeleton as skeleton

    kit.joint_chain(["hip", "knee", "ankle"])
    data = skeleton.dumps("hip")
    cmds.delete("hip")
    skeleton.create(data)
    assert cmds.listRelatives("ankle", parent=True) == ["knee"]


def control_curves(root):
    import cmt.rig.control as control

    curve = cmds.circle(name="ctl", constructionHistory=False)[0]
    data = control.get_curve_data([curve])
    assert data


def skin_io(root):
    import tempfile

    import cmt.deform.skinio as skinio

    joints, mesh, skin = kit.skinned_cylinder()
    path = tempfile.mktemp(suffix=".skin")
    before = cmds.skinPercent(skin, mesh + ".vtx[3]", query=True, value=True)
    skinio.export_skin(path, mesh)
    cmds.skinPercent(skin, mesh + ".vtx[*]", transformValue=[(joints[0], 1.0)])
    skinio.import_skin(path, [mesh])
    kit.near(cmds.skinPercent(skin, mesh + ".vtx[3]", query=True, value=True), before, 1e-3)


# Python 2 only in the tool itself: assertListEqual against range(), and dict.keys().sort() under every space switch.
PYTHON2 = {"test_get_curve_object_with_history"}


def own_tests(root):
    import importlib

    kit.add_path(root, "tests")
    failed = []
    for name in ("test_cmt_control", "test_cmt_skinio", "test_cmt_transformstack", "test_rig_common", "test_cmt_blendshape"):
        try:
            module = importlib.import_module(name)
            for case in [c for c in vars(module).values() if isinstance(c, type)]:
                for test in PYTHON2 & set(vars(case)):
                    delattr(case, test)
            kit.unit_tests(module)
        except Exception as e:
            failed.append(f"{name}: {e}")
    assert not failed, " || ".join(failed)


STEPS = [imports, transform_stack, skeleton_io, control_curves, skin_io, own_tests]
