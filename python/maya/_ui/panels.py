"""Maya's panels and editors onto Lila's: viewports, the outliner, the graph editor and the channel box."""

import maya
from PySide6 import QtCore, QtGui, QtWidgets
from shiboken6 import isValid

from . import core
from .core import A, C, CE, CQ, E, Q, QE, Flag, Item, Prop, ui


def viewports():
    """Lila's viewport widgets, in the order they were made."""
    main = core.main_window()
    if main is None:
        return []
    return [w for w in main.findChildren(QtWidgets.QWidget) if w.metaObject().className().split("::")[-1] == "ViewportWidget"]


class Panel(Item):
    kind = "panel"

    def __init__(self, name, widget):
        super().__init__(name, None)
        self.widget = widget

    def delete(self):
        if self.widget is None or not isValid(self.widget):
            self.dead = True
            core.windows.pop(self.name, None)
            return
        raise RuntimeError(f"Lila's '{self.name}' cannot be deleted")


# Maya's own names for the panels Lila has one of. The four default viewports are modelPanel1 to modelPanel4.
SINGLES = {
    "outlinerPanel1": ("outlinerPanel", "", "outliner"),
    "graphEditor1": ("scriptedPanel", "graphEditor", "graphEditor"),
    "nodeEditorPanel1": ("scriptedPanel", "nodeEditorPanel", "nodeEditor"),
    "polyTexturePlacementPanel1": ("scriptedPanel", "polyTexturePlacementPanel", "uvEditor"),
    "scriptEditorPanel1": ("scriptedPanel", "scriptEditorPanel", "scriptEditor"),
}


def _model_panel(index):
    def make():
        views = viewports()
        if index >= len(views):
            return None
        panel = Panel(f"modelPanel{index + 1}", views[index])
        panel.type, panel.index = "modelPanel", index
        return panel

    return make


def _single(name):
    kind, script, dock_name = SINGLES[name]

    def make():
        main = core.main_window()
        dock = main.findChild(QtWidgets.QDockWidget, dock_name) if main is not None else None
        if dock is None:
            return None
        panel = Panel(name, dock)
        panel.type, panel.script_type = kind, script
        return panel

    return make


for _n in range(8):
    core.builtin(f"modelPanel{_n + 1}", _model_panel(_n))
for _name in SINGLES:
    core.builtin(_name, _single(_name))


def panels():
    names = [f"modelPanel{n + 1}" for n in range(8)] + list(SINGLES)
    found = [core.lookup(n) for n in names]
    return [p for p in found if isinstance(p, Panel)]


def panel_at(widget):
    while widget is not None:
        for p in panels():
            if p.widget is widget:
                return p
        widget = widget.parentWidget()
    return None


@core.function(
    "getPanel",
    Flag("allPanels", "all", modes=C),
    Flag("visiblePanels", "vis", modes=C),
    Flag("invisiblePanels", "inv", modes=C),
    Flag("withFocus", "wf", modes=C),
    Flag("underPointer", "up", modes=C),
    Flag("type", "typ", "string", C),
    Flag("scriptType", "sty", "string", C),
    Flag("typeOf", "to", "string", C),
    Flag("withLabel", "wl", "string", C),
)
def get_panel(call):
    """The names of Lila's panels under Maya's names: all, of a type, visible, focused or under the pointer."""
    f = call.flags
    if f.get("typeOf"):
        item = core.lookup(f["typeOf"])
        return item.type if isinstance(item, Panel) else ""
    if "type" in f:
        return [p.name for p in panels() if p.type == f["type"]] or None
    if "scriptType" in f:
        return [p.name for p in panels() if getattr(p, "script_type", None) == f["scriptType"]] or None
    if f.get("withFocus"):
        p = panel_at(QtWidgets.QApplication.focusWidget()) if core.app() else None
        if p is None:
            # Focus on a tool's window leaves the panel used last as Maya's focused panel, which is Lila's active view.
            p = next((v for v in panels() if v.type == "modelPanel" and active_view(v)), None)
        return p.name if p else ""
    if f.get("underPointer"):
        if core.app() is None:
            return ""
        p = panel_at(QtWidgets.QApplication.widgetAt(QtGui.QCursor.pos()))
        return p.name if p else ""
    if f.get("withLabel"):
        raise core.unsupported_flag("getPanel", "withLabel")
    found = panels()
    if f.get("visiblePanels"):
        found = [p for p in found if p.widget.isVisible()]
    elif f.get("invisiblePanels"):
        found = [p for p in found if not p.widget.isVisible()]
    return [p.name for p in found] or None


def active_view(panel):
    """Whether a viewport is the one Lila's commands act on. viewportRenderer answers for the active view by default."""
    views = [p for p in panels() if p.type == "modelPanel"]
    if len(views) == 1:
        return True
    last = _last_view[0]
    return panel.widget is last if last is not None and isValid(last) else panel is views[0]


_last_view = [None]


class _ViewWatch(QtCore.QObject):
    """Remembers the viewport last focused or entered: Lila makes that one active."""

    def eventFilter(self, watched, event):
        if event.type() in (QtCore.QEvent.FocusIn, QtCore.QEvent.MouseButtonPress) and watched in viewports():
            _last_view[0] = watched
        return False


_watch = None


def watch_views():
    global _watch
    if _watch is None and viewports():
        _watch = _ViewWatch()
        for v in viewports():
            v.installEventFilter(_watch)


def view_camera(panel):
    watch_views()
    if not active_view(panel):
        raise maya.unsupported(f"cmds.{panel.type}: the camera of a view that is not the active one")
    import lila

    name = lila.ops.lookThru()
    return {"right": "side"}.get(name, name)


def look_through(panel, camera):
    watch_views()
    if not active_view(panel):
        raise maya.unsupported(f"cmds.{panel.type}: changing the camera of a view that is not the active one")
    import lila

    lila.ops.lookThru(core.short(camera).replace("Shape", "") if camera in ("perspShape", "topShape", "frontShape", "sideShape") else camera)


def _panel_of(name):
    """The panel a name means: itself, or the panel an editor's path starts with."""
    if not name:
        return None
    for part in reversed(str(name).split("|")):
        item = core.lookup(part)
        if isinstance(item, Panel):
            return item
    return None


def _model(call):
    panel = _panel_of(call.objects[0]) if call.objects else None
    if panel is not None and panel.type == "modelPanel":
        return panel
    raise RuntimeError(f"{call.name}: Object '{call.objects[0] if call.objects else ''}' not found.")


@core.function(
    "modelPanel",
    Flag("exists", "ex", modes=CQ),
    Flag("camera", "cam", "string", QE),
    Flag("label", "l", "string", Q),
    Flag("modelEditor", "me", modes=Q),
    Flag("menuBarVisible", "mbv", modes=Q),
    Flag("control", "ctl", modes=Q),
)
def model_panel(call):
    """A viewport: which camera it looks through. Lila's viewports are not made or parented by scripts."""
    f = call.flags
    if "exists" in f:
        p = _panel_of(call.objects[0]) if call.objects else None
        return p is not None and p.type == "modelPanel"
    if call.mode == "create":
        raise maya.unsupported("cmds.modelPanel: creating a viewport")
    panel = _model(call)
    if call.query:
        if "camera" in f:
            return view_camera(panel)
        if "modelEditor" in f or "control" in f:
            return panel.name
        if "label" in f:
            return panel.widget.windowTitle() or panel.name
        return False
    if "camera" in f:
        look_through(panel, f["camera"])
    return panel.name


@core.function(
    "modelEditor",
    Flag("exists", "ex", modes=CQ),
    Flag("camera", "cam", "string", QE),
    Flag("activeView", "av", modes=QE),
    Flag("modelPanel", "mp", modes=Q),
    Flag("panel", "pnl", modes=Q),
)
def model_editor(call):
    """A viewport's settings. Only the camera and which view is active are readable from scripts so far."""
    f = call.flags
    if "exists" in f:
        p = _panel_of(call.objects[0]) if call.objects else None
        return p is not None and p.type == "modelPanel"
    if call.mode == "create":
        raise maya.unsupported("cmds.modelEditor: creating a viewport")
    panel = _model(call)
    if call.query:
        if "camera" in f:
            return view_camera(panel)
        if "activeView" in f:
            return active_view(panel)
        return panel.name
    if "camera" in f:
        look_through(panel, f["camera"])
    if f.get("activeView") and not active_view(panel):
        panel.widget.setFocus()
        _last_view[0] = panel.widget
    return panel.name


@core.function("outlinerEditor", Flag("exists", "ex", modes=CQ), Flag("panel", "pnl", modes=Q))
def outliner_editor(call):
    """Whether an outliner editor exists."""
    p = _panel_of(call.objects[0]) if call.objects else None
    if "exists" in call.flags:
        return p is not None and p.type == "outlinerPanel"
    if call.mode == "create":
        raise maya.unsupported("cmds.outlinerEditor: creating an outliner")
    return p.name if p else ""


@core.function("outlinerPanel", Flag("exists", "ex", modes=CQ), Flag("outlinerEditor", "oe", modes=Q))
def outliner_panel(call):
    """Lila's outliner under Maya's name."""
    p = _panel_of(call.objects[0]) if call.objects else None
    if "exists" in call.flags:
        return p is not None and p.type == "outlinerPanel"
    if call.mode == "create":
        raise maya.unsupported("cmds.outlinerPanel: creating an outliner")
    return p.name if p else ""


@core.function("scriptedPanel", Flag("exists", "ex", modes=CQ), Flag("type", "typ", "string", Q), Flag("label", "l", "string", Q))
def scripted_panel(call):
    """An editor panel's script type."""
    p = _panel_of(call.objects[0]) if call.objects else None
    good = p is not None and p.type == "scriptedPanel"
    if "exists" in call.flags:
        return good
    if call.mode == "create":
        raise maya.unsupported("cmds.scriptedPanel: creating a panel")
    if not good:
        raise RuntimeError(f"scriptedPanel: Object '{call.objects[0] if call.objects else ''}' not found.")
    return p.script_type if "type" in call.flags else p.widget.windowTitle()


# ------------------------------------------------------------------ channel box

BOX = "mainChannelBox"
SHORT = {f"{long}{axis}": f"{s}{axis.lower()}" for long, s in (("translate", "t"), ("rotate", "r"), ("scale", "s")) for axis in "XYZ"}
SHORT["visibility"] = "v"
TIP_ROLE = QtCore.Qt.UserRole + 1


class ChannelBoxItem(Panel):
    type = "channelBox"
    kind = "control"


def _box():
    main = core.main_window()
    if main is None:
        return None
    for w in main.findChildren(QtWidgets.QWidget):
        if w.metaObject().className().split("::")[-1] == "ChannelBox":
            return ChannelBoxItem(BOX, w)
    return None


core.builtin(BOX, _box)


def _highlighted(box):
    """The highlighted channels under their header: the node's own first, then shapes and inputs."""
    table = box.widget.findChild(QtWidgets.QTableWidget)
    out = {"main": [], "shape": [], "history": []}
    section = "main"
    picked = {i.row() for i in table.selectedItems()} if table is not None else set()
    for row in range(table.rowCount() if table is not None else 0):
        item = table.item(row, 0)
        if item is None:
            continue
        if table.columnSpan(row, 0) > 1:
            title = item.text().upper()
            section = "shape" if title.startswith("SHAPE") else "history" if title.startswith(("INPUT", "OUTPUT")) else section
            continue
        if row in picked:
            attr = (item.data(TIP_ROLE) or item.text()).split("\n", 1)[0]
            out[section].append(SHORT.get(attr, attr))
    return out


_CHANNELS = {
    "selectedMainAttributes": ("sma", "main"),
    "selectedShapeAttributes": ("ssa", "shape"),
    "selectedHistoryAttributes": ("sha", "history"),
    "selectedOutputAttributes": ("soa", None),
}


@core.function(
    "channelBox",
    Flag("exists", "ex", modes=CQ),
    Flag("mainObjectList", "mol", modes=Q),
    *[Flag(n, s, modes=Q) for n, (s, _) in _CHANNELS.items()],
)
def channel_box(call):
    """What is highlighted in Lila's channel box."""
    box = core.lookup(call.objects[0]) if call.objects else None
    box = box if isinstance(box, ChannelBoxItem) else None
    if "exists" in call.flags:
        return box is not None
    if call.mode != "query":
        raise maya.unsupported(f"cmds.channelBox in {call.mode} mode")
    if box is None:
        raise RuntimeError(f"channelBox: Object '{call.objects[0] if call.objects else ''}' not found.")
    for name, (_, section) in _CHANNELS.items():
        if name in call.flags:
            return (_highlighted(box)[section] if section else []) or None
    if "mainObjectList" in call.flags:
        return maya.cmds.ls(selection=True) or None
    return None
