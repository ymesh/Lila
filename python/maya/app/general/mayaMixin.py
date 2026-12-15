"""Base classes for a tool's own Qt windows: parented to Lila's main window, and dockable as a workspaceControl."""

import uuid

from PySide6 import QtCore, QtWidgets
from shiboken6 import isValid

import maya
from maya import cmds
from maya._ui import core

SUFFIX = "WorkspaceControl"

AREAS = {
    "left": QtCore.Qt.LeftDockWidgetArea,
    "right": QtCore.Qt.RightDockWidgetArea,
    "top": QtCore.Qt.TopDockWidgetArea,
    "bottom": QtCore.Qt.BottomDockWidgetArea,
    "all": QtCore.Qt.AllDockWidgetAreas,
}


class MayaQWidgetBaseMixin:
    """Mix in ahead of a QWidget class: the window belongs to Lila's main window and always has an object name."""

    def __init__(self, parent=None, *args, **kwargs):
        super().__init__(parent=parent, *args, **kwargs)
        self._initForMaya(parent=parent)

    def _initForMaya(self, parent=None, *args, **kwargs):
        if parent is None:
            main = core.main_window()
            if main is not None:
                self.setParent(main)
        self._makeMayaStandaloneWindow()

    def _makeMayaStandaloneWindow(self):
        if not self.objectName():
            self.setObjectName(f"{type(self).__name__}_{uuid.uuid4().hex}")
        main = core.main_window()
        if main is not None and self.parent() is main:
            # setParent drops a widget's window flags.
            self.setWindowFlags(QtCore.Qt.Window)


class _Signals(QtCore.QObject):
    """The mixin's signals. They live on an object of their own because the mixin is not a QObject."""

    closed = QtCore.Signal()
    stateChanged = QtCore.Signal()


class MayaQWidgetDockableMixin(MayaQWidgetBaseMixin):
    """Adds docking: show(dockable=True) puts the window in a workspaceControl named after it."""

    _dockable = False
    _docking = False
    _closing = False

    @property
    def closeEventTriggered(self):
        return self._mixin_signals().closed

    @property
    def windowStateChanged(self):
        return self._mixin_signals().stateChanged

    def _mixin_signals(self):
        if "_mayaSignals" not in self.__dict__:
            self._mayaSignals = _Signals()
        return self._mayaSignals

    def workspaceControlName(self):
        return self.objectName() + SUFFIX

    def _control(self):
        item = core.lookup(self.workspaceControlName()) if self.objectName() else None
        return item if item is not None and item.type == "workspaceControl" else None

    # -- docking

    def setDockableParameters(
        self,
        dockable=None,
        floating=None,
        area=None,
        allowedArea=None,
        width=None,
        widthSizingProperty=None,
        initWidthAsMinimum=None,
        height=None,
        heightSizingProperty=None,
        x=None,
        y=None,
        retain=True,
        plugins=None,
        controls=None,
        uiScript=None,
        closeCallback=None,
        *args,
        **kwargs,
    ):
        if kwargs:
            raise maya.unsupported(f"MayaQWidgetDockableMixin: argument '{next(iter(kwargs))}'")
        if not dockable:
            if dockable is False and self._dockable:
                self._undock()
            if not self._dockable:
                if width is not None or height is not None:
                    self.resize(width or self.width(), height or self.height())
                if x is not None or y is not None:
                    self.move(self.x() if x is None else x, self.y() if y is None else y)
            return
        if self._dockable and self._control() is not None:
            item = self._control()
            if floating is not None:
                cmds.workspaceControl(item.name, edit=True, floating=floating)
        else:
            flags = {"label": self.windowTitle() or self.objectName(), "retain": bool(retain)}
            if floating is False or (floating is None and area):
                flags["dockToMainWindow"] = (area or "right", 1)
            if width:
                flags["initialWidth"] = int(width)
            if height:
                flags["initialHeight"] = int(height)
            if initWidthAsMinimum and width:
                flags["minimumWidth"] = int(width)
            if widthSizingProperty:
                flags["widthProperty"] = widthSizingProperty
            if heightSizingProperty:
                flags["heightProperty"] = heightSizingProperty
            if plugins:
                flags["requiredPlugin"] = plugins
            if controls:
                flags["requiredControl"] = controls
            before = core.current_parent()
            item = core.lookup(cmds.workspaceControl(self.workspaceControlName(), **flags))
            core.set_current(before)
            # An uiScript rebuilds the window where a panel reopens without it; here the window is already built.
            if uiScript:
                item.values["uiScript"] = core.Script(uiScript)
            item.loaded = True
            if closeCallback:
                cmds.workspaceControl(item.name, edit=True, closeCommand=closeCallback)
            item.close_hook = self._dock_closed
            item.dock.topLevelChanged.connect(self._floating_changed)
            self._dockable = True
            self._docking = True
            self.setWindowFlags(QtCore.Qt.Widget)
            item.box.addWidget(self, 1)
            self._docking = False
            if x is not None or y is not None:
                item.dock.move(item.dock.x() if x is None else x, item.dock.y() if y is None else y)
        if allowedArea:
            areas = QtCore.Qt.DockWidgetAreas()
            for a in [allowedArea] if isinstance(allowedArea, str) else allowedArea:
                areas |= AREAS[a]
            item.dock.setAllowedAreas(areas)

    def _undock(self):
        item = self._control()
        self._dockable = False
        self.setParent(core.main_window())
        self.setWindowFlags(QtCore.Qt.Window)
        if item is not None:
            item.delete()

    def _floating_changed(self, on):
        if isValid(self):
            self.floatingChanged(on)
            self._mixin_signals().stateChanged.emit()

    def _dock_closed(self):
        if isValid(self):
            self.dockCloseEventTriggered()
            self._mixin_signals().closed.emit()

    # -- hooks tools override

    def dockCloseEventTriggered(self):
        """Called when the control the window is docked in is closed."""

    def floatingChanged(self, isFloating):
        """Called when the window starts or stops floating."""

    # -- state

    def isDockable(self):
        return self._dockable

    def isFloating(self):
        item = self._control()
        return item.dock.isFloating() if self._dockable and item is not None else True

    def dockArea(self):
        item, main = self._control(), core.main_window()
        if not self._dockable or item is None or main is None or item.dock.isFloating():
            return None
        area = main.dockWidgetArea(item.dock)
        return next((n for n, a in AREAS.items() if a == area), None)

    def show(self, *args, **kwargs):
        """QWidget.show, with setDockableParameters' arguments first: dockable=True docks the window."""
        if args or kwargs:
            self.setDockableParameters(*args, **kwargs)
        item = self._control() if self._dockable else None
        if item is not None:
            item.show()
        QtWidgets.QWidget.setVisible(self, True)

    def hide(self, *args, **kwargs):
        item = self._control() if self._dockable else None
        if item is not None:
            item.dock.hide()
        QtWidgets.QWidget.setVisible(self, False)

    def close(self):
        item = self._control() if self._dockable else None
        if item is None or self._closing:
            return super().close()
        self._closing = True
        try:
            closed = super().close()
            if closed and self._control() is not None:
                cmds.workspaceControl(item.name, edit=True, close=True)
        finally:
            self._closing = False
        return closed

    def raise_(self):
        item = self._control() if self._dockable else None
        if item is not None:
            item.dock.raise_()
        super().raise_()

    def setVisible(self, makeVisible, *args, **kwargs):
        if args or kwargs:
            self.setDockableParameters(*args, **kwargs)
        super().setVisible(makeVisible)

    def setWindowTitle(self, value):
        item = self._control() if self._dockable else None
        if item is not None:
            item.dock.setWindowTitle(value)
        super().setWindowTitle(value)


class MayaQDockWidget(MayaQWidgetBaseMixin, QtWidgets.QDockWidget):
    """A QDockWidget of Lila's main window."""

    def _makeMayaStandaloneWindow(self):
        if not self.objectName():
            self.setObjectName(f"{type(self).__name__}_{uuid.uuid4().hex}")

    def setArea(self, area):
        main = core.main_window()
        if main is not None:
            main.addDockWidget(area, self)


def __getattr__(name):
    raise maya.unsupported_member("app.general.mayaMixin", name)
