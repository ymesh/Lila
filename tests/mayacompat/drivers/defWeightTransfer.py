import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import _kit as kit  # noqa: E402
from maya import cmds  # noqa: E402


def read_weights(root):
    kit.add_path(root)
    import ss_copyDefWeightFromOther as tool

    joints, mesh, skin = kit.skinned_cylinder()
    weights = tool.ss_getSkinWeights(mesh)
    assert weights


def shift(root):
    import ss_copyDefWeightFromOther as tool

    joints, mesh, skin = kit.skinned_cylinder()
    fn = tool._skin_fn(skin)
    assert tool._skin_influence_index(fn, joints[1]) == 1


STEPS = [read_weights, shift]
