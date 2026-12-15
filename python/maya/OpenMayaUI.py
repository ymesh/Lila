"""maya.OpenMayaUI: finding the Qt widgets behind UI names, and the active view."""

import os

import maya

try:
    from PySide6 import QtGui, QtWidgets
    from shiboken6 import getCppPointer, isValid, wrapInstance
except ImportError:  # a headless build without Qt: the names import, and nothing is found
    QtWidgets = None


def _core():
    from maya import cmds  # noqa: F401
    from maya._ui import core

    return core


def _panels():
    from maya import cmds  # noqa: F401
    from maya._ui import panels

    return panels


def _pointer(thing):
    return int(getCppPointer(thing)[0]) if thing is not None and isValid(thing) else None


def _widget(pointer):
    return wrapInstance(int(pointer), QtWidgets.QWidget)


def _item(address):
    core = _core()
    return next((i for i in core.all_items() if core.alive(i) and i.widget is not None and _pointer(i.widget) == address), None)


class MQtUtil:
    """Pointers to Lila's widgets by Maya UI name; wrapInstance turns them into widgets. None when there is no such widget."""

    @staticmethod
    def mainWindow():
        return _pointer(_core().main_window()) if QtWidgets else None

    @staticmethod
    def findControl(name, parent=0):
        found = _core().find_widget(str(name))
        return _pointer(found if isinstance(found, QtWidgets.QWidget) else None)

    @staticmethod
    def findLayout(name, parent=0):
        core = _core()
        item = core.lookup(str(name))
        if item is not None:
            return _pointer(item.widget) if item.kind in ("layout", "window") or hasattr(item, "row") else None
        return _pointer(core.foreign(str(name)))

    @staticmethod
    def findWindow(name, parent=0):
        core = _core()
        item = core.lookup(str(name))
        if item is not None:
            return _pointer(item.widget) if item.kind == "window" else None
        widget = core.foreign(str(name))
        return _pointer(widget) if widget is not None and widget.isWindow() else None

    @staticmethod
    def findMenuItem(name, parent=0):
        item = _core().lookup(str(name))
        return _pointer(item.widget) if item is not None and item.kind in ("menuItem", "menu") else None

    @staticmethod
    def fullName(pointer):
        item = _item(int(pointer))
        return item.path if item is not None else _core().full_name(_widget(pointer))

    @staticmethod
    def getCurrentParent():
        item = _core().current_parent()
        return _pointer(item.widget) if item is not None else None

    @staticmethod
    def getParent(pointer):
        return _pointer(_widget(pointer).parentWidget())

    @staticmethod
    def addWidgetToMayaLayout(widget, layout):
        """Puts a tool's widget into a layout, window or workspaceControl."""
        item, child = _item(int(layout)), _widget(widget)
        box = getattr(item, "box", None) or getattr(item, "layout", None) or _widget(layout).layout()
        if box is None:
            raise RuntimeError("addWidgetToMayaLayout: that widget has no layout")
        box.addWidget(child)
        _core().relayout(child)

    @staticmethod
    def dpiScale(value=1):
        """Qt and Lila's UI scale do the scaling: sizes are logical, so the factor is 1."""
        return value


MQtUtil_mainWindow = MQtUtil.mainWindow
MQtUtil_findControl = MQtUtil.findControl
MQtUtil_findLayout = MQtUtil.findLayout
MQtUtil_findWindow = MQtUtil.findWindow
MQtUtil_findMenuItem = MQtUtil.findMenuItem
MQtUtil_fullName = MQtUtil.fullName
MQtUtil_getCurrentParent = MQtUtil.getCurrentParent
MQtUtil_addWidgetToMayaLayout = MQtUtil.addWidgetToMayaLayout


class M3dView:
    """A viewport: its widget, size and camera."""

    def __init__(self, panel=None):
        self._panel = panel

    @classmethod
    def active3dView(cls):
        panels = _panels()
        panels.watch_views()
        found = [p for p in panels.panels() if p.type == "modelPanel" and panels.active_view(p)]
        if not found:
            raise RuntimeError("(kFailure): there is no 3D view")
        return cls(found[0])

    @classmethod
    def numberOf3dViews(cls):
        return len(_panels().viewports())

    @staticmethod
    def _named(name):
        panel = _panels()._panel_of(name)
        if panel is None or panel.type != "modelPanel":
            raise RuntimeError(f"(kInvalidParameter): '{name}' is not a model panel")
        return panel

    @classmethod
    def _indexed(cls, index):
        found = [p for p in _panels().panels() if p.type == "modelPanel"]
        if not 0 <= index < len(found):
            raise RuntimeError("(kInvalidParameter): no such 3D view")
        return found[index]

    @classmethod
    def get3dView(cls, index, view):
        view._panel = cls._indexed(index)

    @classmethod
    def getM3dViewFromModelPanel(cls, name, view):
        view._panel = cls._named(name)

    getM3dViewFromModelEditor = getM3dViewFromModelPanel

    def widget(self):
        return _pointer(self._panel.widget)

    def portWidth(self):
        return round(self._panel.widget.width() * self._panel.widget.devicePixelRatioF())

    def portHeight(self):
        return round(self._panel.widget.height() * self._panel.widget.devicePixelRatioF())

    def getCamera(self, path):
        from maya import OpenMaya

        found = OpenMaya.MSelectionList()
        found.add(_panels().view_camera(self._panel))
        found.getDagPath(0, path)
        path.extendToShape()

    def refresh(self, all=False, force=False):
        for widget in _panels().viewports() if all else [self._panel.widget]:
            widget.repaint() if force else widget.update()

    def readColorBuffer(self, image, readRGBA=False):
        """Fills an MImage with what the view shows, drawn again offscreen at the view's size."""
        import tempfile

        import lila

        if not _panels().active_view(self._panel):
            raise maya.unsupported("M3dView.readColorBuffer of a view that is not the active one")
        with tempfile.TemporaryDirectory() as folder:
            path = lila.ops.captureView(view="active", display="viewport", overlays=True, width=self.portWidth(), height=self.portHeight(),
                                        path=os.path.join(folder, "view.png"))
            image.readFromFile(path)

    def scheduleRefresh(self):
        self._panel.widget.update()

    def __getattr__(self, name):
        if name.startswith("__"):
            raise AttributeError(name)
        raise maya.unsupported(f"M3dView.{name}", maya.UnsupportedName)


def __getattr__(name):
    raise maya.unsupported_member("OpenMayaUI", name)


from maya import _om  # noqa: E402

_om.publish(globals(), 1, "ui")

for _name in ("CircleSweepManip CurveSegmentManip DirectionManip DiscManip DistanceManip FreePointTriadManip Manip3D PointOnCurveManip "
              "PointOnSurfaceManip RotateManip ScaleManip StateManip ToggleManip ToolContext").split():
    globals()["MFn" + _name] = _om.stubs.unused("MFn" + _name)
