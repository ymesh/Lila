import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import _kit as kit  # noqa: E402
from maya import cmds  # noqa: E402


def imports(root):
    kit.add_path(root, "scripts")
    kit.import_all(["skinning.utils.api", "skinning.utils.influence", "skinning.utils.skin", "skinning.utils.weights", "skinning.utils.undo",
                    "skinning.tools.delinear_weights", "skinning.tools.weights_to_ng_layers"] if False else
                   kit.modules_in(os.path.join(root, "scripts", "skinning", "utils"), "skinning.utils"))


def tools(root):
    kit.import_all(kit.modules_in(os.path.join(root, "scripts", "skinning", "tools"), "skinning.tools"))


STEPS = [imports, tools]
