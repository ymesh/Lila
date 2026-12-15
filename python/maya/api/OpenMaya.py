"""maya.api.OpenMaya on Lila's scene."""

from maya import _om
from maya._om.stubs import kUnknownParameter  # noqa: F401

_om.publish(globals(), 2, "core")
__getattr__ = _om.missing("api.OpenMaya")
