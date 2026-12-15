"""Commands libraries name when they are imported, which Lila doesn't have. They exist, and raise when called."""

import _lila

import maya
from maya import cmds

NAMES = """
tangentConstraint
pointOnPolyConstraint
normalConstraint
geometryConstraint
EnterEditModePress
EnterEditModeRelease
""".split()


def _make(name):
    def command(*args, **flags):
        raise maya.unsupported(f"cmds.{name}")

    command.__name__ = command.__qualname__ = name
    return command


for _name in NAMES:
    if not _lila.maya.has(_name):
        # In cmds only: MEL already raises for what the table lacks.
        setattr(cmds, _name, _make(_name))
