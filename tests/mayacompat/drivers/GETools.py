import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import _kit as kit  # noqa: E402
from maya import cmds  # noqa: E402


def imports(root):
    kit.add_path(root)
    kit.import_all(kit.modules_in(os.path.join(root, "GETOOLS_SOURCE", "utils"), "GETOOLS_SOURCE.utils"))


def constraints(root):
    from GETOOLS_SOURCE.utils import Constraints

    cmds.polyCube(name="a")
    cmds.polyCube(name="b")
    cmds.select("b", "a")
    Constraints.ConstrainSelectedToLastObject()
    cmds.setAttr("a.tx", 4)
    kit.near(cmds.getAttr("b.tx"), 4)


def locators(root):
    from GETOOLS_SOURCE.utils import Locators

    cmds.polyCube(name="a")
    cmds.setAttr("a.t", 1, 2, 3)
    cmds.select("a")
    Locators.CreateOnSelected()
    assert cmds.ls(type="locator")


def windows(root):
    from GETOOLS_SOURCE.modules import GeneralWindow

    GeneralWindow.GeneralWindow().RUN_DOCKED() if hasattr(GeneralWindow.GeneralWindow, "RUN_DOCKED") else None
    kit.close_windows()


STEPS = [imports, constraints, locators, windows]
