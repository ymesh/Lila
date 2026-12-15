"""Shelves: shelfLayout and shelfTabLayout in a tool's own window, and Lila's shelves under ShelfLayout."""

import _lila
from PySide6 import QtCore, QtWidgets

from . import controls, core, form, layouts
from .core import A, C, CE, CQ, E, Q, QE, Prop, ui

ROOT = "ShelfLayout"


@ui("shelfTabLayout")
class ShelfTabLayout(layouts.TabLayout):
    props = [
        Prop("image", "i", "string", keep=True, default=""),
        Prop("imageVisible", "iv", keep=True, default=False),
    ]

    @classmethod
    def before(cls, call):
        refresh()


@ui("shelfLayout")
class ShelfLayout(layouts.Layout):
    qt_layout = form.Flow
    props = [
        Prop("cellWidth", "cw", "int"),
        Prop("cellHeight", "ch", "int"),
        Prop("cellWidthHeight", "cwh", "tuple", count=2),
        Prop("style", "st", "string"),
        Prop("spacing", "spa", "int"),
        Prop("position", "pos", "tuple", E, multi=True, count=2),
        Prop("preventOverride", "po", keep=True, default=False),
        Prop("version", "ver", "string", keep=True, default=""),
    ]
    page = None

    @classmethod
    def before(cls, call):
        refresh()

    def build(self, call):
        super().build(call)
        self.layout.cell = (35, 34)
        self.layout.wrap = True
        if isinstance(self.parent, ShelfRoot):
            # A shelf of Lila's: it lives in the shelf prefs, and Lila draws it.
            self.page = self.name
            self.parent.add_shelf(self.name)

    def adopt(self, child):
        if self.page is None:
            super().adopt(child)
        elif child.type not in ("shelfButton", "popupMenu", "separator"):
            raise core.unsupported_flag("shelfLayout", f"parent' of a {child.type} on Lila's shelf '{self.name}")

    def release(self, child):
        if self.page is None:
            super().release(child)

    def finish(self):
        if self.page is None:
            super().finish()

    def sync(self):
        if self.page is not None and not _loading:
            _set_items(self.page, [c.entry() for c in self.children if isinstance(c, ShelfButton)])

    def set_cellWidth(self, v):
        self.layout.cell = (v, self.layout.cell[1])
        self.changed()

    def get_cellWidth(self):
        return self.layout.cell[0]

    def set_cellHeight(self, v):
        self.layout.cell = (self.layout.cell[0], v)
        self.changed()

    def get_cellHeight(self):
        return self.layout.cell[1]

    def set_cellWidthHeight(self, v):
        self.layout.cell = (int(v[0]), int(v[1]))
        self.changed()

    def get_cellWidthHeight(self):
        return list(self.layout.cell)

    def set_style(self, v):
        if v not in controls.STYLES:
            raise RuntimeError(f"Invalid style '{v}'.")
        self.values["style"] = v
        for child in self.children:
            if isinstance(child, ShelfButton) and "style" not in child.values:
                child.put("style", v)
                del child.values["style"]

    def get_style(self):
        return self.values.get("style", "iconOnly")

    def set_spacing(self, v):
        self.layout.spacing_x = v
        self.changed()

    def get_spacing(self):
        return self.layout.spacing_x

    def set_position(self, values):
        for name, index in values:
            child = core.resolve(name, where=self)
            self.children.remove(child)
            self.children.insert(int(index) - 1, child)
            self.layout.put_widget_at(child.widget, int(index) - 1)
        self.sync()

    def destroy(self):
        if self.page is not None:
            if not _loading and isinstance(self.parent, ShelfRoot):
                self.parent.remove_shelf(self.page)
            self.widget.deleteLater()
        else:
            super().destroy()


@ui("shelfButton")
class ShelfButton(controls.IconTextButton):
    props = [
        Prop("enableCommandRepeat", "ecr", keep=True, default=True),
        Prop("label", "l", "string"),
        Prop("align", "al", "string", keep=True, default="center"),
        Prop("labelOffset", "lo", "int", keep=True, default=0),
        Prop("rotation", "rot", "float", keep=True, default=0.0),
        Prop("flipX", "fx", keep=True, default=False),
        Prop("flipY", "fy", keep=True, default=False),
        Prop("useAlpha", "ua", keep=True, default=True),
        Prop("highlightColor", "hlc", "vec3", keep=True),
        Prop("flexibleWidthType", "fwt", "int", keep=True, default=1),
        Prop("flexibleWidthValue", "fwv", "int", keep=True, default=32),
        Prop("image2", "i2", "string", keep=True, default=""),
        Prop("image3", "i3", "string", keep=True, default=""),
        Prop("menuItem", "mi", "any", CE, multi=True),
        Prop("menuItemPython", "mip", "int", CE, multi=True),
        Prop("noDefaultPopup", "ndp", keep=True, default=False),
    ]
    original = None

    @classmethod
    def before(cls, call):
        refresh()

    def on_shelf(self):
        return isinstance(self.parent, ShelfLayout) and self.parent.page is not None

    def finish(self):
        for name in ("rotation", "flipX", "flipY"):
            if self.values.get(name):
                raise core.unsupported_flag("shelfButton", name)
        if self.on_shelf():
            self._face()
            script = self.values.get("command")
            if script and callable(script.source):
                raise core.unsupported_flag("shelfButton", f"command' as a callable on Lila's shelf '{self.parent.name}")
            self.parent.sync()
        else:
            if isinstance(self.parent, ShelfLayout) and "style" not in self.values:
                self.put("style", self.parent.get_style())
                del self.values["style"]
            super().finish()

    def settle(self):
        if self.on_shelf():
            self.original = None
            self.parent.sync()

    def set_menuItem(self, values):
        self.values["menuItem"] = list(values)
        self._popup()

    def set_menuItemPython(self, values):
        self.values["menuItemPython"] = list(values)
        self._popup()

    def _popup(self):
        rows = self.values.get("menuItem", [])
        python = set(self.values.get("menuItemPython", []))
        pairs = [r for r in rows if isinstance(r, (list, tuple))] or ([rows] if len(rows) == 2 else [])
        old = getattr(self, "menu", None)
        if old is not None:
            old.deleteLater()
        self.menu = QtWidgets.QMenu(self.widget)
        for n, (label, command) in enumerate(pairs):
            kind = "python" if n in python else None
            script = command if callable(command) else str(command)
            action = self.menu.addAction(str(label))
            action.triggered.connect(lambda *_, s=core.Script(script, kind): core.fire(s, False))
        self.widget.setContextMenuPolicy(QtCore.Qt.CustomContextMenu)
        try:
            self.widget.customContextMenuRequested.disconnect()
        except (RuntimeError, TypeError):
            pass
        self.widget.customContextMenuRequested.connect(lambda at: self.menu.popup(self.widget.mapToGlobal(at)))

    def entry(self):
        """This button as an item of a Lila shelf."""
        if self.original is not None:
            return self.original
        script = self._script("command")
        code = str(script.source) if script else ""
        if script and script.language == "mel":
            code = f"import maya.mel\nmaya.mel.eval({code!r})"
        label = self.values.get("imageOverlayLabel") or self.widget.overlay or self.values.get("label") or self.name
        kept = {k: v for k, v in self.values.items() if isinstance(v, (str, int, float, bool, list)) and k != "menuItem"}
        kept["imageOverlayLabel"] = self.widget.overlay
        return {
            "label": label,
            "icon": "brand-python" if not script or script.language == "python" else "terminal",
            "tooltip": self.widget.toolTip() or self.values.get("label", ""),
            "target": {"python": code},
            "maya": {"name": self.name, "flags": kept, "source": str(script.source) if script else "", "language": script.language if script else "python"},
        }

    def destroy(self):
        if self.on_shelf():
            page = self.parent
            if self in page.children:
                page.children.remove(self)
            page.sync()
            self.widget.deleteLater()
        else:
            super().destroy()


# ------------------------------------------------------------------ Lila's shelves

_loading = False


def _items(shelf):
    return _lila.pref(f"shelves/{shelf}", "/items", []) or []


def _set_items(shelf, items):
    locked = getattr(_lila, "pref_locked", None)
    if locked is not None and locked(f"shelves/{shelf}", "/items"):
        raise RuntimeError(f"Shelf '{shelf}' is a studio shelf and read-only")
    _lila.set_pref(f"shelves/{shelf}", "/items", items)


def _names():
    return list(_lila.pref("general", "/shelves/order", ["General", "Custom"]) or [])


class ShelfRoot(core.Window, layouts.Layout):
    """Lila's shelf panel under Maya's name: its children are the shelves in Lila's prefs."""

    type = "shelfTabLayout"
    kind = "layout"
    items_seen = None

    def build_for(self, tabs):
        self.widget = tabs.parentWidget()
        self.tabs = tabs
        self.layout = None
        return self

    def adopt(self, child):
        pass

    def release(self, child):
        pass

    def container(self):
        return self

    def add_shelf(self, name):
        names = _names()
        if name not in names:
            _lila.set_pref("general", "/shelves/order", names + [name])
            _set_items(name, [])

    def remove_shelf(self, name):
        _lila.set_pref("general", "/shelves/order", [n for n in _names() if n != name])

    def load(self):
        """Makes the children match the prefs; the user edits shelves too."""
        global _loading
        seen = {n: _items(n) for n in _names()}
        if seen == self.items_seen:
            return
        _loading = True
        parent, menu = core.current_parent(), core.current_menu()
        last = core.last_control
        try:
            for child in list(self.children):
                if child.page not in seen or self.items_seen is None or self.items_seen.get(child.page) != seen[child.page]:
                    child.delete()
            for name, items in seen.items():
                leaf = core.clean_name(name)
                if any(c.name == leaf for c in self.children):
                    continue
                page = ShelfLayout(leaf, self)
                self.children.append(page)
                layouts.Layout.build(page, None)
                page.layout.cell = (35, 34)
                page.widget.setObjectName(leaf)
                page.page = name
                for n, item in enumerate(items, 1):
                    self._button(page, item, n)
        finally:
            _loading = False
            core.set_current(parent)
            core.set_menu(menu)
            core.last_control = last
        self.items_seen = seen

    def _button(self, page, item, n):
        kept = item.get("maya") or {}
        name = kept.get("name") or f"shelfButton_{page.name}_{n}"
        if any(c.name == name for c in page.children):
            name = f"{name}_{n}"
        b = ShelfButton(name, page)
        page.children.append(b)
        b.build(None)
        b.widget.setObjectName(name)
        b.values.update(kept.get("flags") or {})
        b.values.setdefault("label", item.get("label", ""))
        b.widget.overlay = b.values.get("imageOverlayLabel", "")
        b.widget.setToolTip(item.get("tooltip", ""))
        target = item.get("target")
        source = kept.get("source") or (target.get("python", "") if isinstance(target, dict) else "")
        b.values["command"] = core.Script(source, kept.get("language", "python"))
        b.original = item

    def get_selectTab(self):
        return core.clean_name(self.tabs.tabText(self.tabs.currentIndex())) if self.tabs.count() else None

    def set_selectTab(self, v):
        for n in range(self.tabs.count()):
            if core.clean_name(self.tabs.tabText(n)) == core.short(v):
                self.tabs.setCurrentIndex(n)
                return
        raise RuntimeError(f"shelfTabLayout: no shelf '{v}'")

    def get_selectTabIndex(self):
        return self.tabs.currentIndex() + 1

    def set_selectTabIndex(self, v):
        self.tabs.setCurrentIndex(v - 1)

    def get_tabLabel(self):
        return [c.page for c in self.children] or None

    def get_childArray(self):
        return [c.name for c in self.children] or None

    def get_numberOfChildren(self):
        return len(self.children)

    def put(self, name, value):
        if name not in ("selectTab", "selectTabIndex", "visible", "manage"):
            raise core.unsupported_flag("shelfTabLayout", f"{name}' on Lila's shelves, '{self.name}")
        super().put(name, value)

    def delete(self):
        if self.widget is None:
            for child in list(self.children):
                child.page = None
            self.dead = True
            core.windows.pop(self.name, None)
            return
        raise RuntimeError("Lila's shelves cannot be deleted as a whole")


ShelfRoot._order, ShelfRoot._table = ShelfTabLayout._order, ShelfTabLayout._table
ShelfTabLayout.holds = classmethod(lambda cls, item: isinstance(item, (ShelfTabLayout, ShelfRoot)))


def _make_root():
    main = core.main_window()
    tabs = main.findChild(QtWidgets.QTabBar, "shelfTabs") if main is not None else None
    if tabs is None or not hasattr(_lila, "pref"):
        return None
    root = ShelfRoot(ROOT, None).build_for(tabs)
    core.windows[ROOT] = root
    root.load()
    return root


def refresh():
    root = core.windows.get(ROOT)
    if root is not None and core.alive(root):
        root.load()


core.builtin(ROOT, _make_root)
core.eager(ROOT)


@core.function("saveAllShelves")
def save_all_shelves(call):
    """Lila saves its shelves as they change, so there is nothing left to write."""
    return None
