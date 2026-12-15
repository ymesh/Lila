"""maya.api.OpenMayaUI: the 2.0 API's view class."""

import maya
from maya import OpenMayaUI as _om1


class M3dView(_om1.M3dView):
    """A viewport: its widget, size and camera."""

    @classmethod
    def get3dView(cls, index):
        return cls(cls._indexed(index))

    @classmethod
    def getM3dViewFromModelPanel(cls, name):
        return cls(cls._named(name))

    getM3dViewFromModelEditor = getM3dViewFromModelPanel

    def getCamera(self):
        from maya.api import OpenMaya

        path = OpenMaya.MSelectionList().add(_om1._panels().view_camera(self._panel)).getDagPath(0)
        return path.extendToShape()


def __getattr__(name):
    raise maya.unsupported_member("api.OpenMayaUI", name)


from maya import _om  # noqa: E402

_om.publish(globals(), 2, "ui")
