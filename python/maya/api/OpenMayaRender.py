"""maya.api.OpenMayaRender: every class imports and subclasses, and raises unsupported when used."""

from maya import _om

_om.publish(globals(), 2, "render")
__getattr__ = _om.missing("api.OpenMayaRender")
