"""Maya Compatibility: Maya's Python API on Lila's scene, so tools written for Maya run in Lila.

Anything not supported yet raises LilaUnsupportedError naming what is missing. Maya is a registered trademark of Autodesk, Inc.
Lila is not affiliated with or endorsed by Autodesk.
"""

import importlib

import _lila

from . import _pycompat

LilaUnsupportedError = _lila.maya.Unsupported
REPORT = "is not supported by Lila's Maya Compatibility yet. Help > Request Feature to ask for it."


class UnsupportedName(LilaUnsupportedError, AttributeError):
    """An unsupported module member. Also an AttributeError, so hasattr() and getattr() defaults work as in Maya."""


def unsupported(what, kind=LilaUnsupportedError):
    """The error for something Maya has and Lila lacks, counted in the harness's log."""
    _lila.maya.note_unsupported(what)
    return kind(f"{what} {REPORT}")


def unsupported_member(module, name):
    """For a module's __getattr__: the error to raise for a member the module lacks."""
    if name.startswith("__"):
        return AttributeError(f"module {module!r} has no attribute {name!r}")
    return unsupported(f"{module}.{name}", UnsupportedName)


def __getattr__(name):
    if name in ("cmds", "mel", "utils", "standalone", "OpenMaya", "OpenMayaUI", "OpenMayaAnim", "OpenMayaMPx", "OpenMayaRender", "OpenMayaFX", "api", "app"):
        return importlib.import_module(f"{__name__}.{name}")
    raise AttributeError(f"module {__name__!r} has no attribute {name!r}")


_pycompat.install()
