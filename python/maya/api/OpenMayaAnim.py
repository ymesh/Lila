"""maya.api.OpenMayaAnim on Lila's scene."""

from maya import _om

_om.publish(globals(), 2, "anim")
__getattr__ = _om.missing("api.OpenMayaAnim")
