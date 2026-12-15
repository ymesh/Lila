"""maya.OpenMayaRender: every class imports, and raises unsupported when used."""

from maya import _om

_om.publish(globals(), 1, "render")
__getattr__ = _om.missing("OpenMayaRender")
