import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import _kit as kit  # noqa: E402
from maya import cmds  # noqa: E402


def custom_nodes(root):
    kit.add_path(root, "scripts")
    import maya

    # The tool is a set of plug-in nodes, which Lila doesn't run: it has to say so by name.
    try:
        import mrh.plugins.angle_helper  # noqa: F401
    except maya.LilaUnsupportedError as e:
        raise AssertionError(f"plug-in nodes: {e}")


STEPS = [custom_nodes]
