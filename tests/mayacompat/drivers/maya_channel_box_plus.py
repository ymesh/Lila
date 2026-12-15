import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import _kit as kit  # noqa: E402
from maya import cmds  # noqa: E402


def prepare(root):
    kit.add_path(root, "scripts")


def imports(root):
    kit.import_all(kit.modules_in(os.path.join(root, "scripts"), ""))


def search(root):
    from channel_box_plus import install, utils, widgets

    cmds.polyCube(name="box")
    cmds.addAttr("box", longName="speed", attributeType="double", keyable=True)
    cmds.select("box")
    install.execute()
    parent = utils.get_channel_box().parent()
    found = [parent.layout().itemAt(i).widget() for i in range(parent.layout().count())]
    assert any(isinstance(w, widgets.SearchWidget) for w in found), found


# It adds a search field to Maya's Channel Box, which only Lila's window has.
WINDOW = ["search"]
STEPS = [imports, search]
