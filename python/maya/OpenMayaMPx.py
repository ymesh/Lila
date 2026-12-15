"""maya.OpenMayaMPx: plugin classes import and subclass, and raise unsupported when used."""

from maya import _om
from maya._om.core import unsupported

_om.publish(globals(), 1, "mpx")


asMPxPtr = _om.plugins.as_mpx_ptr


def asHashable(obj):
    raise unsupported("OpenMayaMPx.asHashable")
__getattr__ = _om.missing("OpenMayaMPx")
