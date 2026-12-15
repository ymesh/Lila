"""Menus, popup menus and menu items."""

from PySide6 import QtCore, QtGui, QtWidgets
from shiboken6 import isValid

from . import controls, core
from .core import A, C, CE, CQ, E, Q, QE, Item, Prop, Script, ui


class MenuBase(Item):
    """Something menu items go in: self.menu is its QMenu."""

    kind = "menu"
    props = [
        Prop("allowOptionBoxes", "aob", keep=True, default=True),
        Prop("postMenuCommand", "pmc", "script"),
        Prop("postMenuCommandOnce", "pmo"),
        Prop("deleteAllItems", "dai", modes=E),
        Prop("itemArray", "ia", modes=Q),
        Prop("numberOfItems", "ni", modes=Q),
        Prop("enable", "en"),
        Prop("visible", "vis"),
    ]

    def make_menu(self, parent=None):
        menu = QtWidgets.QMenu(parent)
        menu.setToolTipsVisible(True)
        menu.aboutToShow.connect(self.about_to_show)
        self.menu = menu
        self.sections = []
        return menu

    def about_to_show(self):
        script = self.values.get("postMenuCommand")
        if script:
            if self.values.get("postMenuCommandOnce"):
                self.values["postMenuCommand"] = None
            core.fire(script, *self.post_arguments(), undo=False)

    def post_arguments(self):
        return self.path, self.parent.path if self.parent is not None else ""

    def items(self):
        return [c for c in self.children if c.kind == "menuItem"]

    def set_postMenuCommandOnce(self, v):
        self.values["postMenuCommandOnce"] = v

    def set_deleteAllItems(self, v):
        if v:
            for child in list(self.children):
                child.delete()

    def get_itemArray(self):
        return [i.name for i in self.items()] or None

    def get_numberOfItems(self):
        return len(self.items())

    def set_enable(self, v):
        self.menu.menuAction().setEnabled(v)

    def get_enable(self):
        return self.menu.menuAction().isEnabled()

    def set_visible(self, v):
        self.menu.menuAction().setVisible(v)

    def get_visible(self):
        return self.menu.menuAction().isVisible()

    def adopt(self, child):
        pass

    def add_row(self, row, action, after):
        """Puts an action at the end, or after the item insertAfter names ("" for the top)."""
        actions = self.menu.actions()
        if after is None:
            self.menu.addAction(action)
        elif after == "":
            self.menu.insertAction(actions[0] if actions else None, action)
        else:
            target = getattr(core.resolve(after, where=self), "action", None)
            if target not in actions:
                raise RuntimeError(f"menuItem: '{after}' is not an item of this menu")
            at = actions.index(target) + 1
            self.menu.insertAction(actions[at] if at < len(actions) else None, action)

    def destroy(self):
        if isValid(self.menu):
            self.menu.menuAction().setVisible(False)
            if self.parent is not None:
                self.parent.release(self)
            bar = self.menu.parentWidget()
            if isinstance(bar, (QtWidgets.QMenuBar, QtWidgets.QMenu)):
                bar.removeAction(self.menu.menuAction())
            self.menu.deleteLater()


@ui("menu")
class Menu(MenuBase):
    props = [
        Prop("label", "l", "string"),
        Prop("tearOff", "to", modes=CQ),
        Prop("helpMenu", "hm"),
        Prop("mnemonic", "mn", "string"),
        Prop("familyImage", "fi", "string", keep=True, default=""),
    ]

    @classmethod
    def accept_parent(cls, call, parent):
        while parent is not None and not hasattr(parent, "menu_bar"):
            parent = parent.parent
        if parent is None:
            raise RuntimeError("menu: the parent has no menu bar")
        return parent

    def build(self, call):
        self.widget = self.make_menu()
        self.menu.setTitle(self.name)

    def enter(self):
        core.set_menu(self)

    def set_label(self, v):
        self.menu.setTitle(v.replace("&", "&&"))

    def get_label(self):
        return self.menu.title().replace("&&", "&")

    def set_tearOff(self, v):
        self.menu.setTearOffEnabled(v)

    def get_tearOff(self):
        return self.menu.isTearOffEnabled()

    def set_helpMenu(self, v):
        self.values["helpMenu"] = v
        bar = self.parent.menu_bar()
        if v:
            bar.removeAction(self.menu.menuAction())
            bar.addMenu(self.menu)

    def get_helpMenu(self):
        return self.values.get("helpMenu", False)

    def set_mnemonic(self, v):
        title = self.get_label()
        at = title.find(v)
        if v and at >= 0:
            self.menu.setTitle(title[:at].replace("&", "&&") + "&" + title[at:].replace("&", "&&"))
        self.values["mnemonic"] = v

    def destroy(self):
        bar = self.parent.menu_bar()
        if isValid(self.menu) and isValid(bar):
            bar.removeAction(self.menu.menuAction())
        super().destroy()


@ui("popupMenu")
class PopupMenu(MenuBase):
    """A menu a control opens with a mouse button. Without a parent it goes on the control made last."""

    props = [
        Prop("button", "b", "int"),
        Prop("altModifier", "alt"),
        Prop("ctrlModifier", "ctl"),
        Prop("shiftModifier", "sh"),
    ]
    BUTTONS = {1: QtCore.Qt.LeftButton, 2: QtCore.Qt.MiddleButton, 3: QtCore.Qt.RightButton}

    @classmethod
    def find_parent(cls, call, given):
        if "parent" in call.flags:
            parent = core.resolve(call.flags["parent"])
        elif "|" in given:
            parent = core.resolve(given.rsplit("|", 1)[0])
        else:
            parent = core.last_control
            if parent is None or parent.dead:
                parent = core.current_parent()
        if parent is None:
            raise RuntimeError("popupMenu: there is no control to attach to")
        return parent

    def build(self, call):
        self.widget = self.make_menu(None)
        self.button, self.modifiers = 3, {}

    def attach(self):
        host = self.parent.widget
        self.hosts = [host] + host.findChildren(QtWidgets.QWidget) if host is not None else []
        self.watch = _PopupWatch(self, host)
        for w in self.hosts:
            w.installEventFilter(self.watch)

    def set_parent(self, value):
        for w in self.hosts:
            if isValid(w):
                w.removeEventFilter(self.watch)
        super().set_parent(value)

    def enter(self):
        core.set_menu(self)

    def set_button(self, v):
        if v not in self.BUTTONS:
            raise RuntimeError(f"popupMenu: invalid button {v}")
        self.button = v

    def get_button(self):
        return self.button

    def set_altModifier(self, v):
        self.modifiers[QtCore.Qt.AltModifier] = v

    def get_altModifier(self):
        return self.modifiers.get(QtCore.Qt.AltModifier, False)

    def set_ctrlModifier(self, v):
        self.modifiers[QtCore.Qt.ControlModifier] = v

    def get_ctrlModifier(self):
        return self.modifiers.get(QtCore.Qt.ControlModifier, False)

    def set_shiftModifier(self, v):
        self.modifiers[QtCore.Qt.ShiftModifier] = v

    def get_shiftModifier(self):
        return self.modifiers.get(QtCore.Qt.ShiftModifier, False)

    def wants(self, event):
        if event.button() != self.BUTTONS[self.button]:
            return False
        keys = (QtCore.Qt.AltModifier, QtCore.Qt.ControlModifier, QtCore.Qt.ShiftModifier)
        return all(bool(event.modifiers() & k) == bool(self.modifiers.get(k)) for k in keys)

    def open_at(self, at):
        self.menu.popup(at)

    def destroy(self):
        for w in getattr(self, "hosts", []):
            if isValid(w):
                w.removeEventFilter(self.watch)
        super().destroy()


class _PopupWatch(QtCore.QObject):
    def __init__(self, item, parent):
        super().__init__(parent)
        self._item = item

    def eventFilter(self, watched, event):
        kind = event.type()
        if kind == QtCore.QEvent.MouseButtonPress and not self._item.dead and self._item.wants(event):
            self._item.open_at(event.globalPosition().toPoint())
            return True
        # Qt follows a right press with a context menu event, which a line edit would answer with its own menu.
        return kind == QtCore.QEvent.ContextMenu and not self._item.dead and self._item.button == 3


@ui("radioMenuItemCollection")
class RadioMenuItemCollection(Item):
    kind = "collection"
    current = None
    props = [Prop("global", "gl", modes=C)]

    @classmethod
    def find_parent(cls, call, given):
        parent = core.resolve(call.flags["parent"]) if "parent" in call.flags else core.current_menu() or core.current_parent()
        if parent is None:
            raise RuntimeError("radioMenuItemCollection: no current menu")
        return parent

    def build(self, call):
        self.group = QtGui.QActionGroup(None)
        self.group.setExclusive(True)

    def attach(self):
        pass

    def enter(self):
        RadioMenuItemCollection.current = self

    def set_global(self, v):
        self.values["global"] = v


@ui("menuItem")
class MenuItem(MenuBase):
    """A row: an action, a check, a radio, a divider, a submenu, or the option box of the row before it."""

    kind = "menuItem"
    RADIAL = ("N", "NE", "E", "SE", "S", "SW", "W", "NW")
    props = [
        Prop("label", "l", "string"),
        Prop("subMenu", "sm", modes=CQ),
        Prop("divider", "d", modes=CQ),
        Prop("dividerLabel", "dl", "string"),
        Prop("longDivider", "ld", keep=True, default=True),
        Prop("optionBox", "ob", modes=CQ),
        Prop("optionBoxIcon", "obi", "string"),
        Prop("isOptionBox", "iob", modes=Q),
        Prop("isCheckBox", "icb", modes=Q),
        Prop("isRadioButton", "irb", modes=Q),
        Prop("collection", "cl", "string", C),
        Prop("radioButton", "rb"),
        Prop("checkBox", "cb"),
        Prop("data", "da", "int", keep=True, default=0),
        Prop("insertAfter", "ia", "string", C),
        Prop("image", "i", "string"),
        Prop("imageOverlayLabel", "iol", "string", keep=True, default=""),
        Prop("annotation", "ann", "string"),
        Prop("tearOff", "to", modes=CQ),
        Prop("italicized", "itl", modes=CQ),
        Prop("boldFont", "bld", modes=CQ),
        Prop("sourceType", "stp", "string"),
        Prop("enableCommandRepeat", "ecr", keep=True, default=True),
        Prop("echoCommand", "ec", keep=True, default=False),
        Prop("command", "c", "script"),
        Prop("familyImage", "fi", "string", keep=True, default=""),
        Prop("version", "ver", "string", keep=True, default=""),
        Prop("keyEquivalent", "ke", "string"),
        Prop("altModifier", "alt"),
        Prop("ctrlModifier", "ctl"),
        Prop("shiftModifier", "sh"),
        Prop("commandModifier", "cmd"),
        Prop("optionModifier", "opt"),
        Prop("docTag", "dtg", "string", keep=True, default=""),
    ]

    @classmethod
    def find_parent(cls, call, given):
        if "parent" in call.flags:
            parent = core.resolve(call.flags["parent"])
        elif "|" in given:
            parent = core.resolve(given.rsplit("|", 1)[0])
        else:
            parent = core.current_menu()
        if hasattr(parent, "part"):
            parent = parent.part
        if parent is None or not (hasattr(parent, "menu") and parent.menu is not None or hasattr(parent, "combo")):
            raise RuntimeError("menuItem: no current menu: make a menu, or use setParent with menu")
        return parent

    # Flags drawn on the row's action, which an optionMenu's rows don't have.
    _ACTION_ONLY = {"dividerLabel", "italicized", "boldFont", "keyEquivalent", "altModifier", "ctrlModifier", "shiftModifier",
                    "commandModifier", "optionModifier", "visible", "checkBox", "radioButton"}

    def put(self, name, value):
        if getattr(self, "action", True) is None and name in self._ACTION_ONLY:
            raise core.unsupported_flag("menuItem", f"{name}' in an optionMenu, item '{self.name}")
        super().put(name, value)

    def ask(self, name, value=True):
        if getattr(self, "action", True) is None and name in self._ACTION_ONLY:
            raise core.unsupported_flag("menuItem", f"{name}' in an optionMenu, item '{self.name}")
        return super().ask(name, value)

    def build(self, call):
        f = call.flags
        self.menu = None
        self.row = hasattr(self.parent, "combo")
        self.owner_of_box = None
        self.after = f.get("insertAfter")
        if self.row:
            for flag in ("subMenu", "divider", "checkBox", "radioButton", "optionBox", "image", "insertAfter"):
                if f.get(flag):
                    raise core.unsupported_flag("menuItem", f"{flag}' in an optionMenu, item '{self.name}")
            self.parent.add_row(self, f.get("label", self.name))
            self.action = self.widget = None
            return
        if f.get("subMenu"):
            self.make_menu()
            self.action = self.menu.menuAction()
        else:
            self.action = QtGui.QAction(None)
            self.action.triggered.connect(self._triggered)
        if f.get("divider"):
            self.action.setSeparator(True)
        if f.get("optionBox"):
            before = [i for i in self.parent.items() if i is not self and not i.ask("optionBox")]
            self.owner_of_box = before[-1] if before else None
        self.action.setText(self.name if not f.get("divider") else "")
        self.widget = self.action

    def attach(self):
        if self.row:
            return
        if self.owner_of_box is not None:
            # Lila's option boxes open from their row: the box is a row of its own here, named after it.
            self.action.setText(f"{self.owner_of_box.ask('label')} Options...")
            self.after = self.after if self.after is not None else self.owner_of_box.path
        self.parent.add_row(self, self.action, self.after)

    def finish(self):
        if not self.row and self.owner_of_box is not None and "label" not in self.values:
            self.action.setText(f"{self.owner_of_box.ask('label')} Options...")

    def enter(self):
        if self.menu is not None:
            core.set_menu(self)

    def _triggered(self, checked=False):
        if self.script("command"):
            core.fire(self._command(), bool(checked) if self.action.isCheckable() else False)

    def _command(self):
        script = self.values.get("command")
        kind = self.values.get("sourceType")
        return Script(script.source, kind) if kind and not callable(script.source) else script

    def get_command(self):
        script = self.values.get("command")
        return script.source if script else None

    def set_label(self, v):
        if self.row:
            self.parent.combo.setItemText(self.parent.rows.index(self), v)
        else:
            self.values["label"] = v
            self.action.setText(v.replace("&", "&&"))

    def get_label(self):
        if self.row:
            return self.parent.combo.itemText(self.parent.rows.index(self))
        return self.values.get("label", "" if self.action.isSeparator() else self.name)

    def set_subMenu(self, v):
        pass

    def get_subMenu(self):
        return self.menu is not None

    def set_divider(self, v):
        pass

    def get_divider(self):
        return self.action is not None and self.action.isSeparator()

    def set_dividerLabel(self, v):
        self.values["dividerLabel"] = v
        self.action.setText(v)

    def get_dividerLabel(self):
        return self.values.get("dividerLabel", "")

    def set_optionBox(self, v):
        self.values["optionBox"] = v

    def get_optionBox(self):
        return bool(self.values.get("optionBox"))

    get_isOptionBox = get_optionBox

    def set_optionBoxIcon(self, v):
        self.set_image(v)

    def get_optionBoxIcon(self):
        return self.get_image()

    def set_collection(self, v):
        core.resolve(v)
        self.values["collection"] = v

    def set_radioButton(self, v):
        if not self.values.get("radio"):
            self.values["radio"] = True
            self.action.setCheckable(True)
            named = self.values.get("collection")
            group = core.resolve(named) if named else RadioMenuItemCollection.current
            if group is not None and not group.dead:
                group.group.addAction(self.action)
        self.action.setChecked(v)

    def get_radioButton(self):
        return bool(self.values.get("radio")) and self.action.isChecked()

    def get_isRadioButton(self):
        return bool(self.values.get("radio"))

    def set_checkBox(self, v):
        self.action.setCheckable(True)
        self.action.setChecked(v)

    def get_checkBox(self):
        return self.action is not None and self.action.isChecked()

    def get_isCheckBox(self):
        return self.action is not None and self.action.isCheckable() and not self.values.get("radio")

    def set_insertAfter(self, v):
        pass

    def set_image(self, v):
        self.values["image"] = v
        picture = core.icon(v) if v else None
        if picture:
            self.action.setIcon(picture)

    def get_image(self):
        return self.values.get("image", "")

    def set_annotation(self, v):
        self.values["annotation"] = v
        if self.action is not None:
            self.action.setToolTip(v)
            self.action.setStatusTip(v)

    def get_annotation(self):
        return self.values.get("annotation", "")

    def set_tearOff(self, v):
        if self.menu is not None:
            self.menu.setTearOffEnabled(v)

    def get_tearOff(self):
        return self.menu is not None and self.menu.isTearOffEnabled()

    def _font(self, put):
        font = self.action.font()
        put(font)
        self.action.setFont(font)

    def set_italicized(self, v):
        self._font(lambda f: f.setItalic(v))

    def get_italicized(self):
        return self.action.font().italic()

    def set_boldFont(self, v):
        self._font(lambda f: f.setBold(v))

    def get_boldFont(self):
        return self.action.font().bold()

    def set_sourceType(self, v):
        if v not in ("mel", "python"):
            raise RuntimeError(f"Invalid source type '{v}'.")
        self.values["sourceType"] = v

    def get_sourceType(self):
        command = self.values.get("command")
        return self.values.get("sourceType") or (command.language if command else "mel")

    def _keys(self):
        key = self.values.get("keyEquivalent", "")
        if not key:
            self.action.setShortcut(QtGui.QKeySequence())
            return
        # An upper case letter means Shift, as it does on the keyboard.
        shift = self.values.get("shiftModifier") or (len(key) == 1 and key.isupper())
        parts = [n for n, on in (("Ctrl", self.values.get("ctrlModifier") or self.values.get("commandModifier")),
                                 ("Alt", self.values.get("altModifier") or self.values.get("optionModifier")), ("Shift", shift)) if on]
        self.action.setShortcut(QtGui.QKeySequence("+".join(parts + [key.upper()])))
        self.action.setShortcutContext(QtCore.Qt.WidgetWithChildrenShortcut)

    def set_keyEquivalent(self, v):
        self.values["keyEquivalent"] = v
        self._keys()

    def _modifier(name):
        def put(self, v):
            self.values[name] = v
            self._keys()

        return put

    set_altModifier = _modifier("altModifier")
    set_ctrlModifier = _modifier("ctrlModifier")
    set_shiftModifier = _modifier("shiftModifier")
    set_commandModifier = _modifier("commandModifier")
    set_optionModifier = _modifier("optionModifier")

    def set_enable(self, v):
        if self.row:
            self.parent.combo.model().item(self.parent.rows.index(self)).setEnabled(v)
        else:
            self.action.setEnabled(v)

    def get_enable(self):
        if self.row:
            return self.parent.combo.model().item(self.parent.rows.index(self)).isEnabled()
        return self.action.isEnabled()

    def set_visible(self, v):
        self.action.setVisible(v)

    def get_visible(self):
        return self.action is None or self.action.isVisible()

    def set_parent(self, value):
        raise core.unsupported_flag("menuItem", "parent' in edit mode, item '" + self.name)

    def destroy(self):
        if self.row:
            self.parent.remove_row(self)
            return
        menu = getattr(self.parent, "menu", None)
        if self.action is not None and isValid(self.action):
            if menu is not None and isValid(menu):
                menu.removeAction(self.action)
            if self.menu is not None:
                self.menu.deleteLater()
            else:
                self.action.deleteLater()


controls.OptionMenuBase.menu = None
