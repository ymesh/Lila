"""maya.OpenMayaAnim, the 1.0 API, on Lila's scene."""

from maya import _om

_om.publish(globals(), 1, "anim")
__getattr__ = _om.missing("OpenMayaAnim")
