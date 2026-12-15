"""The registry behind Maya's UI commands: names, parents, flags and callbacks of every control, layout, menu and window."""

import builtins
import inspect
import itertools
import os
import re
import sys
import traceback

import _lila
import maya
from maya import cmds
from maya._registry import ALL, CREATE, EDIT, QUERY, Flag, command
from PySide6 import QtCore, QtGui, QtWidgets
from shiboken6 import isValid

CE, CQ, QE, C, Q, E, A = CREATE | EDIT, CREATE | QUERY, QUERY | EDIT, CREATE, QUERY, EDIT, ALL

MAIN_WINDOW = "MayaWindow"

# ------------------------------------------------------------------ application

_app = None
_main_window = None


def app():
    """The running QApplication. Offscreen sessions without one (tests, the harness) get their own; batch has none."""
    global _app
    current = QtWidgets.QApplication.instance()
    if current is None and QtCore.QCoreApplication.instance() is None and os.environ.get("QT_QPA_PLATFORM") in ("offscreen", "minimal"):
        current = _app = QtWidgets.QApplication(sys.argv[:1] or ["lila"])
    return current if isinstance(current, QtWidgets.QApplication) else None


def need_app(name):
    found = app()
    if found is None:
        raise RuntimeError(f"{name}: Lila has no UI in batch mode")
    return found


def set_main_window(widget):
    """The window tools see as Maya's main window. Lila's own is found without this; tests set one."""
    global _main_window
    _main_window = widget


def main_window():
    global _main_window
    if _main_window is not None and isValid(_main_window):
        return _main_window
    running = QtWidgets.QApplication.instance()
    if not isinstance(running, QtWidgets.QApplication):
        return None
    for w in running.topLevelWidgets():
        if isinstance(w, QtWidgets.QMainWindow) and w.metaObject().className().startswith("lila::"):
            # Kept: when its wrapper goes, PySide drops the wrappers of everything found under it.
            _main_window = w
            return w
    return None


def interactive():
    """True when a person can answer a dialog: there is a main window, and Qt draws to a real screen."""
    return main_window() is not None and QtGui.QGuiApplication.platformName() not in ("offscreen", "minimal")


# ------------------------------------------------------------------ callbacks

_from_mel = False
_rows = {}


def from_mel():
    """True while a command that MEL called is running: its script flags are MEL."""
    return _from_mel


class Script:
    """A callback as given: a callable, or source in the language of the caller."""

    __slots__ = ("source", "language")

    def __init__(self, source, language=None):
        self.source = source
        self.language = language or ("mel" if _from_mel else "python")

    def __bool__(self):
        return callable(self.source) or bool(self.source)


def _accepts(fn, args):
    try:
        signature = inspect.signature(fn)
    except (TypeError, ValueError):
        return True
    try:
        signature.bind(*args)
        return True
    except TypeError:
        pass
    try:
        signature.bind()
        return False
    except TypeError:
        return True


def _text(value):
    return value if isinstance(value, str) else str(int(value)) if isinstance(value, bool) else str(value)


def evaluate(script, *args):
    """Runs a Script with Maya's arguments and returns its value. Errors propagate."""
    global _from_mel
    source = script.source
    was, _from_mel = _from_mel, False
    try:
        if callable(source):
            return source(*args) if not args or _accepts(source, args) else source()
        text = str(source)
        mark = "#" if script.language == "mel" else "%"
        for i, value in enumerate(args, 1):
            text = re.sub(re.escape(f"{mark}{i}") + r"(?!\d)", lambda _m, v=value: _text(v), text)
        if script.language == "mel":
            from maya import mel

            return mel.eval(text)
        import __main__

        try:
            code = compile(text, "<callback>", "eval")
        except SyntaxError:
            exec(compile(text, "<callback>", "exec"), __main__.__dict__)
            return None
        return eval(code, __main__.__dict__)
    finally:
        _from_mel = was


errors = []


def step_name(script):
    """What Undo calls a callback's step: its function's name, or the first line of its command."""
    source = script.source
    if callable(source):
        name = getattr(source, "__name__", "")
        return name if name and name != "<lambda>" else "Maya script"
    line = next((x.strip() for x in str(source).splitlines() if x.strip()), "Maya script")
    return line if len(line) <= 60 else line[:57] + "..."


def fire(script, *args, undo=True):
    """Runs a callback Qt triggered: one undo step, and an error is printed rather than lost in the event loop."""
    if not script:
        return None
    chunk = undo and _lila.maya.has("undoInfo")
    if chunk:
        cmds.undoInfo(openChunk=True, chunkName=step_name(script))
    try:
        return evaluate(script, *args)
    except Exception as e:
        del errors[:-20]
        errors.append(e)
        traceback.print_exc()
    finally:
        if chunk:
            cmds.undoInfo(closeChunk=True)
    return None


# ------------------------------------------------------------------ the registry

windows = {}
classes = {}
_counters = {}
_deleted_hooks = {}
_parent = None
_menu_parent = None
last_control = None


def clean_name(name):
    name = re.sub(r"[^A-Za-z0-9_:.]", "_", name)
    return "_" + name if name[:1].isdigit() else name


def short(name):
    return str(name).rsplit("|", 1)[-1]


def unapplied(command, flag):
    """Says once that a flag was taken and remembered but changes nothing in Lila."""
    maya.unsupported(f"cmds.{command}: flag '{flag}'")
    if (command, flag) not in _unapplied:
        _unapplied.add((command, flag))
        _lila.maya.print_warning(f"{command}: Lila keeps the flag '{flag}' but does not apply it")


_unapplied = set()


def prop_kept(cls, name):
    """The class's flag of that name when it is one that is only remembered."""
    return next((p for p in getattr(cls, "_order", ()) if p.name == name and p.keep), None)


class Prop:
    """One flag of a UI command. The class's set_<name>/get_<name> do the work; a kept flag is only remembered, for what
    tools store on a control and read back."""

    def __init__(self, name, short="", type="bool", modes=ALL, multi=False, count=1, query_value=False, keep=False, default=None):
        self.flag = Flag(name, short, type, modes, multi, count, query_value)
        self.name, self.type, self.keep, self.default = name, type, keep, default


class Item:
    """A control, layout, menu, menu item, collection or window made by a UI command, or standing for one of Lila's."""

    type = "control"
    kind = "control"
    scripts_sent = True
    props = [
        Prop("exists", "ex", modes=C),
        Prop("useTemplate", "ut", "string", keep=True),
        Prop("docTag", "dtg", "string", keep=True, default=""),
        Prop("parent", "p", "string"),
    ]

    def __init__(self, name, parent):
        self.name, self.parent = name, parent
        self.children = []
        self.values = {}
        self.widget = None
        self.dead = False

    # -- names

    @property
    def path(self):
        up = self.parent
        return f"{up.path}|{self.name}" if up is not None else self.name

    def window(self):
        item = self
        while item.parent is not None:
            item = item.parent
        return item

    def walk(self):
        yield self
        for child in list(self.children):
            yield from child.walk()

    # -- building

    def build(self, call):
        """Makes the Qt widget. Flags are applied afterwards, in declaration order."""

    def attach(self):
        """Puts the widget into the parent's."""
        if self.parent is not None and self.widget is not None:
            self.parent.adopt(self)

    def adopt(self, child):
        raise RuntimeError(f"{self.type} '{self.name}' cannot hold '{child.name}'")

    def release(self, child):
        pass

    def enter(self):
        """Makes a layout or menu the current parent."""

    def finish(self):
        """After creation flags are applied."""

    def settle(self):
        """After an edit's flags are applied."""

    def result(self):
        return self.path

    # -- flags

    def put(self, name, value):
        setter = getattr(self, "set_" + name, None)
        if setter is not None:
            setter(value)
        else:
            self.values[name] = value
            if prop_kept(type(self), name) and name != "docTag" and value not in (None, "", False, prop_kept(type(self), name).default):
                unapplied(self.type, name)

    def ask(self, name, value=True):
        getter = getattr(self, "get_" + name, None)
        prop = self._table[name]
        if getter is not None:
            return getter(value) if prop.flag.query_value else getter()
        value = self.values.get(name, prop.default)
        if isinstance(value, Script):
            return value.source
        if value is None and prop.type == "bool":
            return False
        return value

    def script(self, name):
        return self.values.get(name)

    def fire(self, name, *args, undo=True):
        return fire(self.values.get(name), *args, undo=undo)

    def get_parent(self):
        return self.parent.path if self.parent else ""

    def set_parent(self, value):
        target = resolve(value, where=self.parent)
        if target is self.parent or target is self:
            return
        if isinstance(target, Window):
            target = target.container()
        for sibling in target.children:
            if sibling.name == self.name:
                raise RuntimeError(f"Object's name '{self.name}' is not unique.")
        if self.parent is not None:
            self.parent.release(self)
            self.parent.children.remove(self)
        self.parent = target
        target.children.append(self)
        self.attach()

    # -- deletion

    def delete(self):
        if self.dead:
            return
        for child in list(self.children):
            child.delete()
        self.dead = True
        path = self.path
        self.destroy()
        if self.parent is not None and self in self.parent.children:
            self.parent.children.remove(self)
        if windows.get(self.name) is self:
            del windows[self.name]
        _forget(self)
        for hook in _deleted_hooks.pop(path, []):
            hook()

    def destroy(self):
        w = self.widget
        if w is not None and isValid(w):
            if self.parent is not None:
                self.parent.release(self)
            discard(w)


def discard(w):
    """Deletes a widget once the event that led here is over. Its names go now, so nothing finds it in between."""
    w.hide()
    w.setParent(None)
    for named in [w] + w.findChildren(QtWidgets.QWidget):
        named.setObjectName("")
    w.deleteLater()


class Window(Item):
    """Base of what sits at the top of a path: windows, docked controls, Lila's main window."""

    kind = "window"

    def container(self):
        """Where children that name this window go: the menu bar layout when it has one is not a child, so itself."""
        return self


def _forget(item):
    global _parent, _menu_parent
    if _parent is not None and _parent.dead:
        _parent = item.parent if item.parent is not None and not item.parent.dead else None
    if _menu_parent is not None and _menu_parent.dead:
        _menu_parent = None


def on_deleted(name, hook):
    """Calls hook() once when the named UI object is deleted (scriptJob's uiDeleted)."""
    item = resolve(name)
    _deleted_hooks.setdefault(item.path, []).append(hook)


def all_items():
    for window in list(windows.values()):
        yield from window.walk()


_builtin = {}


def builtin(name, factory):
    """Registers a UI object Lila itself provides under Maya's name, made when first looked up."""
    _builtin[name] = factory


_eager = []


def eager(name):
    """A builtin whose children are found by their short names alone."""
    _eager.append(name)


def builtin_names():
    return list(_builtin)


def alive(item):
    if item.dead:
        return False
    if item.widget is not None and not isValid(item.widget):
        # Qt deleted the widget behind our back (a tool closing its own window).
        item.widget = None
        item.delete()
        return False
    return True


def _matches(name, where):
    parts = [p for p in str(name).split("|") if p]
    if not parts:
        return []
    for root in {parts[0], *_eager}:
        if root not in windows and root in _builtin:
            made = _builtin[root]()
            if made is not None:
                windows[root] = made
    found = []
    leaves = (parts[-1], clean_name(parts[-1]))
    for item in all_items():
        if item.name not in leaves or not alive(item):
            continue
        if len(parts) > 1:
            # A path names ancestors in order, full or partial: "window1|button1" finds window1|columnLayout1|button1.
            up, left = item.parent, parts[:-1]
            while up is not None and left:
                if up.name == left[-1]:
                    left = left[:-1]
                up = up.parent
            if left:
                continue
        found.append(item)
    if len(found) > 1:
        exact = [i for i in found if i.path == "|".join(parts)]
        if exact:
            return exact
        scope = where or _parent
        while scope is not None:
            inside = [i for i in found if i in scope.children]
            if len(inside) == 1:
                return inside
            scope = scope.parent
        if where or _parent:
            top = (where or _parent).window()
            inside = [i for i in found if i.window() is top]
            if len(inside) == 1:
                return inside
    return found


def lookup(name, kinds=None, where=None):
    """The item a short name, partial or full path means, or None. Several matches are an error, as in Maya."""
    if isinstance(name, Item):
        return name
    found = _matches(name, where)
    if kinds:
        found = [i for i in found if i.kind in kinds]
    if len(found) > 1:
        raise RuntimeError(f"Object's name '{name}' is not unique.")
    return found[0] if found else None


def resolve(name, kinds=None, where=None):
    item = lookup(name, kinds, where)
    if item is None:
        raise RuntimeError(f"Object '{name}' not found.")
    return item


def foreign(name):
    """A Qt widget a tool made itself and named with setObjectName, which Maya's lookups find too."""
    running = QtWidgets.QApplication.instance()
    leaf = short(name)
    if not leaf or not isinstance(running, QtWidgets.QApplication):
        return None
    for w in running.allWidgets():
        if w.objectName() == leaf and isValid(w):
            return w
    return None


def find_widget(name):
    """The Qt widget, or the QAction of a menu item, that a UI name means; None when there is none. Takes short and full
    names, and the object names of a tool's own Qt widgets."""
    try:
        item = lookup(name)
    except RuntimeError:
        item = _matches(name, None)[0]
    if item is not None:
        return item.widget
    return foreign(name)


def item_for(widget):
    for item in all_items():
        if item.widget is widget:
            return item
    return None


def full_name(widget):
    """The path of a widget or action, through the Qt parents of one that no UI command made."""
    parts = []
    lookup(MAIN_WINDOW)
    while widget is not None:
        item = item_for(widget)
        if item is not None:
            return "|".join([item.path] + parts)
        if widget.objectName():
            parts.insert(0, widget.objectName())
        widget = widget.parent()
    return "|".join(parts)


def free_name(base, siblings=None):
    """base with the first number that makes it unused."""
    used = {i.name for i in all_items()}
    for n in itertools.count(1):
        if f"{base}{n}" not in used and (f"{base}{n}" not in _builtin):
            return f"{base}{n}"


def current_parent():
    return _parent if _parent is not None and not _parent.dead else None


def current_menu():
    return _menu_parent if _menu_parent is not None and not _menu_parent.dead else None


def set_current(item):
    global _parent
    _parent = item


def set_menu(item):
    global _menu_parent
    _menu_parent = item


# ------------------------------------------------------------------ commands from classes


def _pick(props):
    table = {}
    for p in props:
        table[p.name] = p
        if p.flag.short:
            table.setdefault(p.flag.short, p)
    return table


def _clean(cls, call):
    """Drops None for flags that have no meaning for it, and checks and shapes tuple values."""
    for key in list(call.flags):
        value = call.flags[key]
        prop = cls._table[key]
        if call.query and not prop.flag.query_value:
            if not value:
                del call.flags[key]
            continue
        if prop.type == "script":
            call.flags[key] = None if value is None or value == "" else Script(value)
            if prop.flag.multi:
                call.flags[key] = [Script(v) for v in value]
        elif value is None:
            del call.flags[key]
        elif prop.flag.multi:
            call.flags[key] = [convert(call, prop, v) for v in value]
        else:
            call.flags[key] = convert(call, prop, value)


def convert(call, prop, value):
    """A flag's value as its type, with Maya's error when it can't be."""
    kind, flag = prop.type, prop.flag
    try:
        if kind == "bool":
            if isinstance(value, str):
                return value.lower() in ("on", "true", "yes", "1")
            return builtins.bool(value)
        if isinstance(value, (list, tuple)) and len(value) == 1 and kind in ("int", "float", "string"):
            value = value[0]
        if kind == "int":
            return int(float(value)) if isinstance(value, str) else int(value)
        if kind == "float":
            return float(value)
        if kind == "string":
            if isinstance(value, (list, tuple, dict)):
                raise TypeError
            return str(value)
        if kind in ("tuple", "vec3"):
            count = 3 if kind == "vec3" else flag.count
            if isinstance(value, (list, tuple)) and len(value) == 1 and isinstance(value[0], (list, tuple)):
                value = value[0]
            if isinstance(value, str) or len(value) != count:
                raise TypeError
            return tuple(value)
    except (TypeError, ValueError):
        raise TypeError(f"Invalid arguments for flag '{flag.name}' of {call.name}: {value!r}") from None
    return value


def _edit(item, call):
    for prop in item._order:
        if prop.name in call.flags:
            item.put(prop.name, call.flags[prop.name])
    item.settle()


def _target(cls, call, name):
    if call.objects:
        name = call.objects[0]
    where = None
    item = lookup(name, where=where)
    if item is not None and not cls.holds(item):
        named = [i for i in _matches(name, None) if cls.holds(i)]
        item = named[0] if len(named) == 1 else None
    if item is None:
        raise RuntimeError(f"{call.name}: Object '{name}' not found.")
    return item


def create(cls, call):
    """Makes an item: its name, its place, its widget, then its flags."""
    global last_control
    need_app(call.name)
    given = str(call.objects[0]) if call.objects and call.objects[0] else ""
    parent = cls.find_parent(call, given)
    leaf = clean_name(short(given)) if given else ""
    if given.endswith("#"):
        leaf = free_name(clean_name(short(given)[:-1]))
    if not leaf:
        leaf = free_name(cls.default_name or cls.type)
    clash = windows.get(leaf) if parent is None else next((i for i in parent.children if i.name == leaf), None)
    if clash is not None and alive(clash):
        raise RuntimeError(f"Object's name '{leaf}' is not unique.")
    item = cls(leaf, parent)
    call.item = item
    if parent is None:
        windows[leaf] = item
    else:
        parent.children.append(item)
    try:
        item.build(call)
        if item.widget is not None and hasattr(item.widget, "setObjectName"):
            item.widget.setObjectName(leaf)
        item.attach()
        for prop in item._order:
            if prop.name in call.flags and prop.name not in ("exists", "parent"):
                item.put(prop.name, call.flags[prop.name])
        item.finish()
    except Exception:
        item.delete()
        raise
    item.enter()
    if item.kind in ("control", "layout"):
        last_control = item
    return item.result()


def _find_parent(cls, call, given):
    """The parent flag, the path in the name, or the current parent."""
    if "parent" in call.flags:
        parent = resolve(call.flags["parent"])
    elif "|" in given:
        parent = resolve(given.rsplit("|", 1)[0])
    else:
        parent = current_parent()
    if parent is None:
        raise RuntimeError(f"{call.name}: No current parent: create a window or layout, or use setParent")
    if isinstance(parent, Window):
        parent = parent.container()
    return cls.accept_parent(call, parent)


def _accept_parent(cls, call, parent):
    if parent.kind not in ("layout", "window"):
        raise RuntimeError(f"{call.name}: '{parent.name}' cannot hold controls")
    return parent


Item.find_parent = classmethod(_find_parent)
Item.accept_parent = classmethod(_accept_parent)
Item.holds = classmethod(lambda cls, item: isinstance(item, cls))
Item.default_name = ""


def run(cls, call):
    _clean(cls, call)
    cls.before(call)
    if "exists" in call.flags and (not call.query or call.flags["exists"]):
        return exists(cls, call)
    if call.mode == "create":
        return create(cls, call)
    if not call.objects and not cls.singleton:
        raise RuntimeError(f"{call.name}: an object name is needed in {call.mode} mode")
    item = _target(cls, call, cls.singleton)
    if call.edit:
        _edit(item, call)
        return item.result()
    for key, value in call.flags.items():
        return item.ask(key, value)
    return None


Item.singleton = ""
Item.before = classmethod(lambda cls, call: None)


def exists(cls, call):
    if not call.objects:
        return False
    found = [i for i in _matches(call.objects[0], None) if cls.holds(i)]
    return bool(found) or cls.exists_foreign(str(call.objects[0]))


Item.exists_foreign = classmethod(lambda cls, name: False)


def collect(cls):
    props, seen = [], set()
    for base in cls.__mro__:
        for p in base.__dict__.get("props", []):
            if p.name not in seen:
                seen.add(p.name)
                props.append(p)
    # Shared flags apply last so a control's own (its range before its value) come first, in the order it declares them.
    cls._order = props
    cls._table = _pick(props)
    for p in props:
        if p.keep or p.type == "script" or p.name in ("exists", "parent"):
            continue
        sets = getattr(cls, "set_" + p.name, None)
        gets = getattr(cls, "get_" + p.name, None)
        if p.flag.modes & CE and sets is None:
            raise TypeError(f"{cls.__name__}: flag '{p.name}' has no setter")
        if p.flag.modes & Q and gets is None and sets is None:
            raise TypeError(f"{cls.__name__}: flag '{p.name}' has no getter")
    return props


def register(name, flags, fn):
    """Registers fn(Call) under name for maya.cmds, and for MEL with script flags read as MEL."""
    command(name, *flags)(fn)
    direct = cmds._python[name]

    def called_from_mel(*objects, **given):
        global _from_mel
        was, _from_mel = _from_mel, True
        try:
            value = direct(*objects, **given)
        finally:
            _from_mel = was
        return "" if callable(value) else value

    _lila.maya.register(name, [f.row() for f in flags], called_from_mel)


def ui(name):
    """Class decorator: the class is the UI command `name`."""

    def decorate(cls):
        cls.type = name
        classes[name] = cls
        # Maya reads exists in query mode too; it never edits.
        props = collect(cls)
        flags = [p.flag for p in props]
        for f in flags:
            if f.name == "exists":
                f.modes = CQ
        register(name, flags, lambda call: run(cls, call))
        return cls

    return decorate


def function(name, *flags):
    """Decorator: a UI command that is not a class of items."""

    def decorate(fn):
        def cleaned(call):
            values = {f.name: f.query_value for f in flags}
            for key in [k for k, v in call.flags.items() if v is None or (call.query and not values[k] and not v)]:
                del call.flags[key]
            return fn(call)

        register(name, list(flags), cleaned)
        return fn

    return decorate


# ------------------------------------------------------------------ icons and colours

_icon_missing = set()


def icon_path(name):
    """The file an image flag names: a path, or a file name on XBMLANGPATH. None when there is none, said once."""
    if not name:
        return None
    if name.startswith(":"):
        return name if QtCore.QFile.exists(name) else _lila_icon(name) or _missing(name)
    if os.path.isfile(name):
        return name
    for folder in os.environ.get("XBMLANGPATH", "").split(os.pathsep):
        folder = folder.replace("%B", "").strip()
        candidate = os.path.join(folder, name)
        if folder and os.path.isfile(candidate):
            return candidate
    return _lila_icon(name) or _missing(name)


# Maya's own icons that tools name, drawn with Lila's icon of the same meaning.
_MAYA_ICONS = {
    "arrowDown": "arrow-down", "arrowUp": "arrow-up", "arrowLeft": "arrow-left", "arrowRight": "arrow-right", "item_up": "chevron-up",
    "item_down": "chevron-down", "left": "chevron-left", "fileNew": "file-plus", "fileOpen": "folder-open", "fileSave": "device-floppy",
    "delete": "trash", "help": "help", "menuIconHelp": "help", "home": "home", "lock": "lock", "Lock_ON": "lock", "Lock_OFF": "lock-open",
    "filter": "filter", "filter_active": "filter-check", "grid": "grid-3x3", "list": "list", "camera": "camera", "locator": "map-pin",
    "kinJoint": "bone", "ikHandle": "bone", "pythonFamily": "brand-python", "advancedSettings": "settings", "confirm": "check",
    "cycle": "refresh", "hidden": "eye-off", "pinItem": "pin", "Bookmark": "bookmark", "layerEditor": "stack-2", "Light": "bulb",
    "clockwise": "rotate-clockwise", "loadPreset": "folder-open", "menuIconAdd": "plus", "addClip": "plus", "imageDisplay": "photo",
    "mesh": "cube", "nurbsCurve": "vector-spline", "blendShape": "adjustments", "bakeAnimation": "keyframes", "motionTrail": "route",
    "increaseDepth": "chevrons-down", "reduceDepth": "chevrons-up",
}


def _lila_icon(name):
    """A tinted copy of Lila's icon for one of Maya's, or None."""
    tabler = _MAYA_ICONS.get(os.path.splitext(name.lstrip(":/").rsplit("/", 1)[-1])[0])
    source = tabler and os.path.join(os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))),
                                     "resources", "icons", "tabler", tabler + ".svg")
    if not source or not os.path.isfile(source):
        return None
    import tempfile

    colour = QtWidgets.QApplication.palette().color(QtGui.QPalette.ButtonText).name()
    made = os.path.join(tempfile.gettempdir(), "lila-maya-icons", f"{tabler}-{colour[1:]}.svg")
    if not os.path.isfile(made):
        os.makedirs(os.path.dirname(made), exist_ok=True)
        with open(source, encoding="utf-8") as f, open(made, "w", encoding="utf-8") as out:
            out.write(f.read().replace("currentColor", colour))
    return made


def _missing(name):
    if name not in _icon_missing:
        _icon_missing.add(name)
        _lila.maya.note_unsupported(f"icon '{name}'")
        print(f"Maya Compatibility: icon '{name}' was not found, its label or name is shown instead", file=sys.stderr)
    return None


def icon(name):
    path = icon_path(name)
    return QtGui.QIcon(path) if path else None


def colour(rgb):
    r, g, b = (min(max(float(c), 0.0), 1.0) for c in rgb)
    return QtGui.QColor.fromRgbF(r, g, b)


def css(rgb):
    return colour(rgb).name()


FONTS = {
    "boldLabelFont": (True, False, 0, False),
    "smallBoldLabelFont": (True, False, -1, False),
    "tinyBoldLabelFont": (True, False, -2, False),
    "plainLabelFont": (False, False, 0, False),
    "smallPlainLabelFont": (False, False, -1, False),
    "obliqueLabelFont": (False, True, 0, False),
    "smallObliqueLabelFont": (False, True, -1, False),
    "fixedWidthFont": (False, False, 0, True),
    "smallFixedWidthFont": (False, False, -1, True),
}


def set_font(widget, name):
    if name not in FONTS:
        raise RuntimeError(f"Invalid font '{name}'.")
    bold, italic, step, fixed = FONTS[name]
    base = QtWidgets.QApplication.font()
    font = QtGui.QFontDatabase.systemFont(QtGui.QFontDatabase.FixedFont) if fixed else QtGui.QFont(base)
    if base.pointSizeF() > 0:
        font.setPointSizeF(max(base.pointSizeF() + step, 1))
    font.setBold(bold)
    font.setItalic(italic)
    widget.setFont(font)


def unsupported_flag(name, flag):
    return maya.unsupported(f"cmds.{name}: flag '{flag}'")


# ------------------------------------------------------------------ what every control shares


class Control(Item):
    """Flags every control and layout takes."""

    props = [
        Prop("width", "w", "int"),
        Prop("height", "h", "int"),
        Prop("enable", "en"),
        Prop("manage", "m"),
        Prop("visible", "vis"),
        Prop("annotation", "ann", "string"),
        Prop("backgroundColor", "bgc", "vec3"),
        Prop("enableBackground", "ebg"),
        Prop("noBackground", "nbg", modes=CE),
        Prop("statusBarMessage", "sbm", "string", CE),
        Prop("popupMenuArray", "pma", modes=Q),
        Prop("numberOfPopupMenus", "npm", modes=Q),
        Prop("isObscured", "io", modes=Q),
        Prop("fullPathName", "fpn", modes=Q),
        Prop("preventOverride", "po", keep=True, default=False),
        Prop("visibleChangeCommand", "vcc", "script"),
    ]

    def set_width(self, v):
        self.values["width"] = v
        size(self.widget, width=v)

    def get_width(self):
        return self._extent("width", 0)

    def set_height(self, v):
        self.values["height"] = v
        size(self.widget, height=v)

    def get_height(self):
        return self._extent("height", 1)

    def _extent(self, key, axis):
        w = self.widget
        if w.isVisible():
            return w.width() if axis == 0 else w.height()
        if key in self.values:
            return self.values[key]
        hint = preferred(w)
        return hint.width() if axis == 0 else hint.height()

    def set_enable(self, v):
        self.widget.setEnabled(v)

    def get_enable(self):
        return not self.widget.testAttribute(QtCore.Qt.WA_ForceDisabled)

    def _show(self):
        manage, visible = self.values.get("manage", True), self.values.get("visible", True)
        policy = self.widget.sizePolicy()
        # An invisible control keeps its space; an unmanaged one gives it up.
        if policy.retainSizeWhenHidden() != (manage and not visible):
            policy.setRetainSizeWhenHidden(manage and not visible)
            self.widget.setSizePolicy(policy)
        self.widget.setVisible(manage and visible)
        relayout(self.widget)

    def set_manage(self, v):
        self.values["manage"] = v
        self._show()

    def get_manage(self):
        return self.values.get("manage", True)

    def set_visible(self, v):
        changed = v != self.values.get("visible", True)
        self.values["visible"] = v
        self._show()
        if changed:
            self.fire("visibleChangeCommand")

    def get_visible(self):
        return self.values.get("visible", True)

    def set_annotation(self, v):
        self.widget.setToolTip(v)

    def get_annotation(self):
        return self.widget.toolTip()

    def set_statusBarMessage(self, v):
        self.widget.setStatusTip(v)

    def set_backgroundColor(self, v):
        self.values["backgroundColor"] = [float(c) for c in v]
        self._paint_background(True)

    def get_backgroundColor(self):
        rgb = self.values.get("backgroundColor")
        if rgb:
            return list(rgb)
        c = self.widget.palette().color(QtGui.QPalette.Window)
        return [c.redF(), c.greenF(), c.blueF()]

    def set_enableBackground(self, v):
        self.values["enableBackground"] = v
        self._paint_background(v)

    def get_enableBackground(self):
        return bool(self.values.get("enableBackground", "backgroundColor" in self.values))

    def set_noBackground(self, v):
        if v:
            self._paint_background(False)

    def _paint_background(self, on):
        rgb = self.values.get("backgroundColor")
        name = self.widget.objectName()
        sheet = ""
        if on and rgb:
            self.widget.setAttribute(QtCore.Qt.WA_StyledBackground, True)
            text = "" if self.kind == "layout" else f" color: {'#000' if colour(rgb).lightnessF() > 0.5 else '#fff'};"
            sheet = f'*[objectName="{name}"] {{ background-color: {css(rgb)};{text} }}'
        self.widget.setStyleSheet(sheet)

    def get_popupMenuArray(self):
        return [c.name for c in self.children if c.type == "popupMenu"] or None

    def get_numberOfPopupMenus(self):
        return len([c for c in self.children if c.type == "popupMenu"])

    def get_isObscured(self):
        return not self.widget.isVisible() or self.widget.visibleRegion().isEmpty()

    def get_fullPathName(self):
        return self.path

    def adopt(self, child):
        if child.type != "popupMenu":
            super().adopt(child)

    def finish(self):
        if self.values.get("manage", True) and self.values.get("visible", True) and self.widget.parent() is not None:
            self.widget.setVisible(True)


def size(widget, width=None, height=None):
    """The preferred size a flag asks for; layouts read it, so a widget still stretches where its layout says."""
    if width is not None:
        widget.setProperty("mayaWidth", max(int(width), 0))
    if height is not None:
        widget.setProperty("mayaHeight", max(int(height), 0))
    relayout(widget)


def preferred(widget):
    """A widget's size in a layout: what its flags set, else its own hint."""
    hint = widget.sizeHint().expandedTo(widget.minimumSizeHint()).expandedTo(widget.minimumSize()).boundedTo(widget.maximumSize())
    w, h = widget.property("mayaWidth"), widget.property("mayaHeight")
    if not h and widget.hasHeightForWidth() and w:
        hint.setHeight(widget.heightForWidth(w))
    return QtCore.QSize(w or hint.width(), h or hint.height())


def relayout(widget):
    widget.updateGeometry()
    up = widget.parentWidget()
    while up is not None:
        if up.layout() is not None:
            up.layout().invalidate()
        up.updateGeometry()
        up = None if up.isWindow() else up.parentWidget()
