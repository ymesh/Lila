import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import _kit as kit  # noqa: E402
from maya import cmds  # noqa: E402


def window(root):
    kit.add_path(root)
    import ny_copySDK

    ny_copySDK.runUI()
    kit.close_windows()


STEPS = [window]
