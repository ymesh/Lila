import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import _kit as kit  # noqa: E402
from maya import cmds  # noqa: E402


def imports(root):
    kit.add_path(root)
    for folder in ("rigging", "utilities", "animation"):
        kit.add_path(root, folder)
    kit.import_all(["calculate_pole_vector", "look_at_target", "rotate_around", "rotate_around_matrix", "search_replace_names", "ctrl_creator",
                    "ikfk_matching"])


def pole_vector(root):
    import calculate_pole_vector

    kit.joint_chain(["a", "b", "c"], bend=2.0)
    cmds.select("a", "b", "c")
    calculate_pole_vector.create_loc()
    assert cmds.ls(type="locator")


def look_at(root):
    import look_at_target

    cmds.polyCube(name="a")
    cmds.polyCube(name="b")
    cmds.setAttr("b.t", 5, 0, 0)
    look_at_target.look("a", "b")
    kit.near(cmds.getAttr("a.ry"), 90, 1e-3)


def windows(root):
    import ctrl_creator
    import ikfk_matching
    import search_replace_names

    for m in (search_replace_names, ctrl_creator, ikfk_matching):
        m.start()
    kit.close_windows()


STEPS = [imports, pole_vector, look_at, windows]
