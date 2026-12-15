"""workspaceControl, dockControl and toolBar on Lila's dock panels."""

import sys

import maya
from PySide6 import QtCore, QtWidgets
from shiboken6 import isValid

from . import core, form, layouts
from .core import A, C, CE, CQ, E, Q, QE, Prop, Script, ui

# Lila's panels under the names Maya gives the same thing.
PANELS = {
    "AttributeEditor": "attributeEditor",
    "ChannelBoxLayerEditor": "channelBox",
    "ChannelBox": "channelBox",
    "Outliner": "outliner",
    "ModelingToolkit": "modelingToolkit",
    "NEXDockControl": "modelingToolkit",
    "TimeSlider": "timeSlider",
    "Shelf": "shelf",
    "ScriptEditor": "scriptEditor",
    "UVToolkitDockControl": "uvEditor",
}

AREAS = {
    "left": QtCore.Qt.LeftDockWidgetArea,
    "right": QtCore.Qt.RightDockWidgetArea,
    "top": QtCore.Qt.TopDockWidgetArea,
    "bottom": QtCore.Qt.BottomDockWidgetArea,
}


def lila_dock(name):
    """Lila's dock for a Maya panel name, an object name of a dock, or a docked control."""
    item = core.lookup(name)
    if isinstance(item, DockBase):
        return item.dock
    window = core.main_window()
    if window is None:
        return None
    return window.findChild(QtWidgets.QDockWidget, PANELS.get(name, name))


class _CloseWatch(QtCore.QObject):
    def __init__(self, item):
        super().__init__(item.dock)
        self._item = item

    def eventFilter(self, watched, event):
        if event.type() == QtCore.QEvent.Close and not self._item.dead:
            QtCore.QTimer.singleShot(0, self._item.closed)
        return False


class DockBase(layouts.ContainerBase):
    """A control in a dock: self.dock is the QDockWidget, self.widget the content that layouts and tools fill."""

    find_parent = classmethod(layouts.no_parent)
    dock = None
    registered = False

    def make_dock(self, label, area):
        self.widget = form.Holder()
        box = QtWidgets.QVBoxLayout(self.widget)
        box.setContentsMargins(0, 0, 0, 0)
        box.setSpacing(0)
        self.bar = None
        self.layout = None
        self.box = box
        main = core.main_window()
        self.dock = self._panel(main, label, area) if main is not None else None
        self.registered = self.dock is not None
        if self.dock is None:
            self.dock = QtWidgets.QDockWidget(main)
            self.dock.setWindowTitle(label)
            self.dock.setObjectName(self.name + "_dock")
            self.dock.setWidget(self.widget)
            if main is not None:
                main.addDockWidget(AREAS[area], self.dock)
            self.dock.hide()
        self.dock.installEventFilter(_CloseWatch(self))
        self.dock.topLevelChanged.connect(lambda on: self.floated(on))
        self.dock.visibilityChanged.connect(lambda on: self.shown(on))

    def _panel(self, main, label, area):
        """A real Lila panel when this session has the UI library: it joins the sidebars, layouts and the Windows menu."""
        from lila import ui as lila_ui

        if getattr(lila_ui, "_lila_sdk", None) is None:
            return None
        try:
            lila_ui.add_panel(self.name, lambda: self.widget, title=label, area=area, open=False, owner="maya")
        except Exception as e:
            print(f"Maya Compatibility: '{self.name}' could not become a Lila panel and floats instead: {e}", file=sys.stderr)
            return None
        dock = main.findChild(QtWidgets.QDockWidget, self.name)
        if dock is not None and self.widget.parent() is None:
            dock.setWidget(self.widget)
        return dock

    def contents(self):
        """Maya layouts in the control go in a layout of their own, so a tool's own addWidget keeps working."""
        if self.layout is None:
            self.layout = form.Fill()
            self.box.addLayout(self.layout, 1)
        return self.layout

    def adopt(self, child):
        if child.type == "menu":
            return super().adopt(child)
        if child.kind in ("menu", "menuItem", "collection"):
            return None
        self.contents()
        super().adopt(child)

    def release(self, child):
        if self.layout is not None:
            super().release(child)

    def changed(self):
        core.relayout(self.widget)

    def attach(self):
        pass

    def floated(self, on):
        pass

    def shown(self, on):
        pass

    def result(self):
        return self.name

    def show(self):
        self.dock.show()
        if not self.dock.isFloating() and core.main_window() is None:
            self.dock.setFloating(True)
        self.dock.raise_()

    def destroy(self):
        dock, widget = self.dock, self.widget
        if dock is not None and isValid(dock):
            dock.hide()
            if isValid(widget):
                widget.setParent(None)
            if self.registered:
                from lila import ui as lila_ui

                lila_ui.remove_panel(self.name, owner="maya")
            else:
                core.discard(dock)
        if widget is not None and isValid(widget):
            core.discard(widget)

    def set_visible(self, v):
        self.show() if v else self.dock.hide()

    def get_visible(self):
        return not self.dock.isHidden()

    def _show(self):
        self.set_visible(self.values.get("manage", True))

    def finish(self):
        pass

    def set_label(self, v):
        self.dock.setWindowTitle(v)

    def get_label(self):
        return self.dock.windowTitle()

    def set_floating(self, v):
        self.dock.setFloating(v)

    def get_floating(self):
        return self.dock.isFloating()

    def set_width(self, v):
        self.values["width"] = v
        if self.dock.isFloating():
            self.dock.resize(v, self.dock.height())
        core.size(self.widget, width=v)

    def set_height(self, v):
        self.values["height"] = v
        if self.dock.isFloating():
            self.dock.resize(self.dock.width(), v)
        core.size(self.widget, height=v)

    def set_parent(self, v):
        raise core.unsupported_flag(self.type, "parent")


@ui("workspaceControl")
class WorkspaceControl(DockBase):
    kind = "window"
    props = [
        Prop("label", "l", "string"),
        Prop("retain", "rt", modes=CQ),
        Prop("floating", "fl"),
        Prop("uiScript", "ui", "script"),
        Prop("closeCommand", "cc", "script"),
        Prop("visibleChangeCommand", "vcc", "script"),
        Prop("floatingChangeCommand", "fcc", "script"),
        Prop("loadImmediately", "li", modes=C),
        Prop("checksPlugins", "cp", keep=True, default=False),
        Prop("requiredPlugin", "rp", "string", keep=True, multi=True),
        Prop("requiredControl", "rc", "string", keep=True, multi=True),
        Prop("actLikeMayaUIElement", "alm", keep=True, default=False),
        Prop("initialWidth", "iw", "int"),
        Prop("initialHeight", "ih", "int"),
        Prop("minimumWidth", "mw", "int"),
        Prop("minimumHeight", "mh", "int"),
        Prop("widthProperty", "wp", "string"),
        Prop("heightProperty", "hp", "string"),
        Prop("dockToMainWindow", "dtm", "tuple", CE, count=2),
        Prop("tabToControl", "ttc", "tuple", CE, count=2),
        Prop("dockToControl", "dtc", "tuple", CE, count=2),
        Prop("resizeWidth", "rsw", "int", E),
        Prop("resizeHeight", "rsh", "int", E),
        Prop("collapse", "clp", modes=QE),
        Prop("restore", "rs", modes=E),
        Prop("raise", "r", modes=QE),
        Prop("close", "cl", modes=E),
    ]

    def build(self, call):
        f = call.flags
        area = "right"
        if "dockToMainWindow" in f:
            area = f["dockToMainWindow"][0]
            if area not in AREAS:
                raise RuntimeError(f"workspaceControl: invalid area '{area}'")
        self.values["retain"] = True
        self.make_dock(f.get("label", self.name), area)
        self.loaded = False
        self.was_visible = False
        if not any(k in f for k in ("dockToMainWindow", "tabToControl", "dockToControl")):
            self.dock.setFloating(True)

    def finish(self):
        self.restore()

    def enter(self):
        core.set_current(self)
        if not self.loaded and self.script("uiScript"):
            self.load()

    def load(self):
        self.loaded = True
        before = core.current_parent()
        core.set_current(self)
        core.fire(self.script("uiScript"))
        core.set_current(before)

    def restore(self):
        width, height = self.values.get("initialWidth"), self.values.get("initialHeight")
        if self.dock.isFloating() and (width or height):
            hint = self.dock.sizeHint()
            self.dock.resize(width or hint.width(), height or hint.height())
        self.show()

    def closed(self):
        """Closing hides a retained control and deletes one that is not."""
        if self.dead:
            return
        self._report_close()
        if not self.values.get("retain") and not self.dead:
            self.delete()

    # A docked MayaQWidgetDockableMixin window's own close handler.
    close_hook = None

    def _report_close(self):
        if self.close_hook is not None:
            self.close_hook()
        self.fire("closeCommand")

    def floated(self, on):
        if not self.dead:
            self.fire("floatingChangeCommand")

    def shown(self, on):
        if not self.dead and on != self.was_visible:
            self.was_visible = on
            self.fire("visibleChangeCommand")

    def set_retain(self, v):
        self.values["retain"] = v

    def set_loadImmediately(self, v):
        if v and self.script("uiScript") and not self.loaded:
            self.load()

    def set_initialWidth(self, v):
        self.values["initialWidth"] = v
        core.size(self.widget, width=v)

    def set_initialHeight(self, v):
        self.values["initialHeight"] = v
        core.size(self.widget, height=v)

    def set_minimumWidth(self, v):
        self.values["minimumWidth"] = v
        self.widget.setMinimumWidth(v)

    def set_minimumHeight(self, v):
        self.values["minimumHeight"] = v
        self.widget.setMinimumHeight(v)

    def _policy(self, v):
        if v not in ("free", "preferred", "fixed"):
            raise RuntimeError(f"workspaceControl: invalid size property '{v}'")
        kinds = {"free": QtWidgets.QSizePolicy.Expanding, "preferred": QtWidgets.QSizePolicy.Preferred, "fixed": QtWidgets.QSizePolicy.Fixed}
        return kinds[v]

    def set_widthProperty(self, v):
        policy = self.widget.sizePolicy()
        policy.setHorizontalPolicy(self._policy(v))
        self.widget.setSizePolicy(policy)
        self.values["widthProperty"] = v

    def set_heightProperty(self, v):
        policy = self.widget.sizePolicy()
        policy.setVerticalPolicy(self._policy(v))
        self.widget.setSizePolicy(policy)
        self.values["heightProperty"] = v

    def set_dockToMainWindow(self, v):
        main = core.main_window()
        if v[0] not in AREAS:
            raise RuntimeError(f"workspaceControl: invalid area '{v[0]}'")
        if main is not None:
            self.dock.setFloating(False)
            main.addDockWidget(AREAS[v[0]], self.dock)

    def _beside(self, name):
        other = lila_dock(str(name))
        if other is None and core.main_window() is not None:
            raise RuntimeError(f"workspaceControl: Object '{name}' not found.")
        return other

    def set_tabToControl(self, v):
        other = self._beside(v[0])
        if other is not None and core.main_window() is not None:
            self.dock.setFloating(False)
            self.dock.show()
            core.main_window().tabifyDockWidget(other, self.dock)

    def set_dockToControl(self, v):
        main, other = core.main_window(), self._beside(v[0])
        if v[1] not in AREAS:
            raise RuntimeError(f"workspaceControl: invalid area '{v[1]}'")
        if other is None or main is None:
            return
        self.dock.setFloating(False)
        across = QtCore.Qt.Horizontal if v[1] in ("left", "right") else QtCore.Qt.Vertical
        main.splitDockWidget(other, self.dock, across)
        if v[1] in ("left", "top"):
            main.splitDockWidget(self.dock, other, across)

    def set_resizeWidth(self, v):
        self.dock.resize(v, self.dock.height())
        if core.main_window() is not None and not self.dock.isFloating():
            core.main_window().resizeDocks([self.dock], [v], QtCore.Qt.Horizontal)

    def set_resizeHeight(self, v):
        self.dock.resize(self.dock.width(), v)
        if core.main_window() is not None and not self.dock.isFloating():
            core.main_window().resizeDocks([self.dock], [v], QtCore.Qt.Vertical)

    def set_collapse(self, v):
        self.dock.setVisible(not v)

    def get_collapse(self):
        return self.dock.isHidden()

    def set_restore(self, v):
        if v:
            if not self.loaded and self.script("uiScript") and not self.box.count():
                self.load()
            self.restore()

    def get_raise(self):
        return self.dock.isVisible() and not self.dock.visibleRegion().isEmpty()

    def set_close(self, v):
        if v and not self.dead:
            was = self.dock.isVisible()
            self.dock.hide()
            if was:
                self._report_close()
            if not self.values.get("retain"):
                self.delete()

    def set_raise(self, v):
        if v:
            self.show()

    @classmethod
    def holds(cls, item):
        return isinstance(item, (WorkspaceControl, LilaPanel))


class LilaPanel(core.Window):
    """One of Lila's own panels under its Maya name, for exists, visible, raise and tabbing next to it."""

    type = "workspaceControl"
    kind = "window"

    def __init__(self, name, dock):
        super().__init__(name, None)
        self.widget = self.dock = dock

    def put(self, name, value):
        if name in ("visible", "restore", "raise"):
            self.dock.setVisible(True) if value else self.dock.hide()
            self.dock.raise_()
        elif name == "close":
            self.dock.hide()
        else:
            raise core.unsupported_flag("workspaceControl", f"{name}' on Lila's panel '{self.name}")

    def ask(self, name, value=True):
        if name == "visible":
            return not self.dock.isHidden()
        if name in ("raise",):
            return self.dock.isVisible() and not self.dock.visibleRegion().isEmpty()
        if name == "floating":
            return self.dock.isFloating()
        if name == "label":
            return self.dock.windowTitle()
        if name == "width":
            return self.dock.width()
        if name == "height":
            return self.dock.height()
        if name == "collapse":
            return self.dock.isHidden()
        raise core.unsupported_flag("workspaceControl", f"{name}' on Lila's panel '{self.name}")

    def delete(self):
        if self.widget is None:
            self.dead = True
            core.windows.pop(self.name, None)
            return
        raise RuntimeError(f"Lila's panel '{self.name}' cannot be deleted")

    def result(self):
        return self.name


LilaPanel._order, LilaPanel._table = WorkspaceControl._order, WorkspaceControl._table


def _panel(name):
    def make():
        main = core.main_window()
        dock = main.findChild(QtWidgets.QDockWidget, PANELS[name]) if main is not None else None
        return LilaPanel(name, dock) if dock is not None else None

    return make


for _name in PANELS:
    core.builtin(_name, _panel(_name))


@ui("dockControl")
class DockControl(DockBase):
    """The older docking command: wraps a window or layout made before it."""

    props = [
        Prop("label", "l", "string"),
        Prop("content", "con", "string"),
        Prop("area", "a", "string"),
        Prop("allowedArea", "aa", "string", multi=True),
        Prop("floating", "fl"),
        Prop("fixedWidth", "fw", modes=CE),
        Prop("fixedHeight", "fh", modes=CE),
        Prop("moveable", "mov", modes=CE),
        Prop("sizeable", "s", modes=CE),
        Prop("closeCommand", "cc", "script"),
        Prop("floatChangeCommand", "fcc", "script"),
        Prop("raise", "r", modes=E),
    ]

    def build(self, call):
        f = call.flags
        if "area" not in f or "content" not in f:
            raise RuntimeError("dockControl: area and content are needed")
        if f["area"] not in AREAS:
            raise RuntimeError(f"dockControl: invalid area '{f['area']}'")
        self.make_dock(f.get("label", self.name), f["area"])
        self.area = f["area"]

    def finish(self):
        self.show()

    def closed(self):
        self.fire("closeCommand")

    def floated(self, on):
        self.fire("floatChangeCommand")

    def set_content(self, v):
        item = core.lookup(v)
        widget = item.widget if item is not None else core.foreign(v)
        if widget is None:
            raise RuntimeError(f"Object '{v}' not found.")
        widget.setWindowFlags(QtCore.Qt.Widget)
        self.box.addWidget(widget)
        widget.show()
        self.values["content"] = v

    def set_raise(self, v):
        if v:
            self.show()

    def set_area(self, v):
        if v not in AREAS:
            raise RuntimeError(f"dockControl: invalid area '{v}'")
        self.area = v
        main = core.main_window()
        if main is not None:
            main.addDockWidget(AREAS[v], self.dock)

    def get_area(self):
        return self.area

    def set_allowedArea(self, values):
        areas = QtCore.Qt.DockWidgetAreas()
        for v in values:
            areas |= QtCore.Qt.AllDockWidgetAreas if v == "all" else AREAS[v]
        self.dock.setAllowedAreas(areas)
        self.values["allowedArea"] = values

    def set_fixedWidth(self, v):
        policy = self.widget.sizePolicy()
        policy.setHorizontalPolicy(QtWidgets.QSizePolicy.Fixed if v else QtWidgets.QSizePolicy.Preferred)
        self.widget.setSizePolicy(policy)

    def set_fixedHeight(self, v):
        policy = self.widget.sizePolicy()
        policy.setVerticalPolicy(QtWidgets.QSizePolicy.Fixed if v else QtWidgets.QSizePolicy.Preferred)
        self.widget.setSizePolicy(policy)

    def set_moveable(self, v):
        bit = QtWidgets.QDockWidget.DockWidgetMovable
        features = self.dock.features()
        self.dock.setFeatures(features | bit if v else features & ~bit)

    def set_sizeable(self, v):
        if not v:
            self.widget.setFixedSize(self.widget.sizeHint())

    def set_floating(self, v):
        if core.main_window() is not None:
            self.dock.setFloating(v)
        else:
            self.dock.setFloating(True)

    def destroy(self):
        # Only the dock goes: the content window is the caller's, and is deleted with it as in Maya.
        item = core.lookup(self.values.get("content", "")) if self.values.get("content") else None
        if item is not None and item is not self and not item.dead:
            item.delete()
        super().destroy()
