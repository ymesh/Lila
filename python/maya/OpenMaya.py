"""maya.OpenMaya, the 1.0 API, on Lila's scene."""

from maya import _om
from maya._om.stubs import kUnknownParameter  # noqa: F401

_om.publish(globals(), 1, "core")
__getattr__ = _om.missing("OpenMaya")


def _tolerances():
    """1.0 spells the tolerances kTol, and has them flat as well."""
    for name in ("MVector", "MPoint", "MMatrix", "MQuaternion", "MEulerRotation", "MFloatVector", "MFloatPoint", "MTransformationMatrix", "MColor"):
        cls = globals()[name]
        value = getattr(cls, "kTol", None) or getattr(cls, "kTolerance", None) or (1e-5 if "Float" in name else 1e-10)
        cls.kTol = value
        globals()[f"{name}_kTol"] = value
        __all__.append(f"{name}_kTol")


_tolerances()
