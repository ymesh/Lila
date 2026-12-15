"""Adds the UI commands to maya.cmds. A session without Qt goes without them."""

import os
from importlib.util import find_spec

# Where image flags look for icons; tools read and extend it.
os.environ.setdefault("XBMLANGPATH", "")

import maya.app  # noqa: F401, E402

if find_spec("PySide6"):
    from maya import _pyside2

    _pyside2.install()

    from maya._ui import controls, dialogs, docks, groups, layouts, menus, panels, shelves  # noqa: F401
