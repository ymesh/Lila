"""Python plug-ins: a .py whose initializePlugin registers commands, loaded with loadPlugin. A command's doIt is one undo step, made of
the edits it makes. Node types, translators, contexts and the rest of what MFnPlugin registers stay unsupported."""

import importlib.util
import os
import sys

import _lila

from .core import ns1, ns2, unsupported

LOADED = {}


class _Constants(type):
    """Constants a tool reads off these classes that Lila has no use for read as 0, as the placeholders before them did."""

    def __getattr__(cls, name):
        if name[:1] == "k" and name[1:2].isupper():
            return 0
        raise AttributeError(name)


class Loaded:
    """The plug-in object initializePlugin and uninitializePlugin get: its module, file and what it registered."""

    def __init__(self, name, path, module):
        self.name, self.path, self.module = name, path, module
        self.vendor, self.version, self.commands = "Unknown", "Unknown", {}

    def isNull(self):
        return False


class MFnPlugin(metaclass=_Constants):
    def __init__(self, obj=None, vendor=None, version=None, apiVersion="Any"):
        if not isinstance(obj, Loaded):
            raise RuntimeError("MFnPlugin takes the plug-in object initializePlugin was given")
        self._p = obj
        if vendor is not None:
            obj.vendor = str(vendor)
        if version is not None:
            obj.version = str(version)

    def name(self):
        return self._p.name

    def vendor(self):
        return self._p.vendor

    def version(self):
        return self._p.version

    def loadPath(self):
        return os.path.dirname(self._p.path).replace("\\", "/")

    def setName(self, name, allowRename=True):
        self._p.name = name

    def setVersion(self, version):
        self._p.version = str(version)

    def registerCommand(self, name, creator, syntaxCreator=None):
        from maya import cmds

        if hasattr(cmds, name) or _lila.maya.has(name):
            raise RuntimeError(f"(kFailure): Command '{name}' is already registered")
        syntax = syntaxCreator() if syntaxCreator else None
        self._p.commands[name] = _command(name, creator, syntax)
        setattr(cmds, name, self._p.commands[name])

    def deregisterCommand(self, name):
        from maya import cmds

        if self._p.commands.pop(name, None) is not None and hasattr(cmds, name):
            delattr(cmds, name)

    def __getattr__(self, name):
        if name.startswith(("register", "deregister")):
            raise unsupported(f"MFnPlugin.{name}: a plug-in's {name.removeprefix('de').removeprefix('register')}")
        raise AttributeError(name)


def _command(name, creator, syntax):
    from maya import cmds

    def run(*objects, **flags):
        args = MArgList._from_call(objects, flags, syntax)
        command = creator()
        command._result, command._syntax = None, syntax
        # Lila records what doIt changes as one step, which undoes and redoes it; undoIt and redoIt would do it twice.
        cmds.undoInfo(openChunk=True, chunkName=name)
        try:
            command.doIt(args)
        finally:
            cmds.undoInfo(closeChunk=True)
        return command._result

    run.__name__ = run.__qualname__ = name
    return run


class MPxCommand(metaclass=_Constants):
    """The class a plug-in's commands subclass."""

    def __init__(self, *args, **kwargs):
        self._result = None

    def doIt(self, args):
        return None

    def undoIt(self):
        return None

    def redoIt(self):
        return None

    def isUndoable(self):
        return False

    def hasSyntax(self):
        return True

    def syntax(self):
        """The syntax the command was registered with."""
        return getattr(self, "_syntax", None) or MSyntax()

    def setResult(self, value):
        self._result = list(value) if isinstance(value, (list, tuple)) else value

    def appendToResult(self, value):
        if not isinstance(self._result, list):
            self._result = [] if self._result is None else [self._result]
        self._result.extend(value if isinstance(value, (list, tuple)) else [value])

    def clearResult(self):
        self._result = None

    def currentResult(self):
        return self._result

    def isCurrentResultArray(self):
        return isinstance(self._result, list)

    @staticmethod
    def displayInfo(text):
        print(text)

    @staticmethod
    def displayWarning(text):
        from maya import cmds

        cmds.warning(text)

    @staticmethod
    def displayError(text):
        print(f"# Error: {text} #", file=sys.stderr)

    setResult_ = setResult


class MArgList(metaclass=_Constants):
    """A command's arguments as Maya passes them: flags as "-name" words followed by their values, then the objects."""

    def __init__(self, items=None):
        self._items = list(items or [])

    @classmethod
    def _from_call(cls, objects, flags, syntax):
        items = []
        for key, value in flags.items():
            if key in ("q", "query", "e", "edit") and value:
                items.append("-" + key)
                continue
            takes = syntax._takes(key) if syntax else None
            if takes == 0 or (takes is None and value is True):
                if value:
                    items.append("-" + key)
                continue
            items.append("-" + key)
            items.extend(value if isinstance(value, (list, tuple)) else [value])
        for o in objects:
            items.extend(o if isinstance(o, (list, tuple)) else [o])
        return cls(items)

    def length(self):
        return len(self._items)

    __len__ = length

    def asString(self, i):
        return str(self._items[i])

    def asInt(self, i):
        return int(self._items[i])

    def asDouble(self, i):
        return float(self._items[i])

    def asBool(self, i):
        v = self._items[i]
        return v.lower() in ("1", "true", "on", "yes") if isinstance(v, str) else bool(v)

    def flagIndex(self, short, long=None):
        for i, v in enumerate(self._items):
            if isinstance(v, str) and v in ("-" + short, "-" + (long or short)):
                return i
        return -1

    def addArg(self, value):
        self._items.append(value)
        return self


class MSyntax(metaclass=_Constants):
    kNoArg, kBoolean, kLong, kDouble, kString, kUnsigned, kDistance, kAngle, kTime, kSelectionItem = 1, 2, 3, 4, 5, 6, 7, 8, 9, 10
    kInvalidArgType, kLastArgType = 0, 11
    kNone, kStringObjects, kSelectionList, kLastObjectFormat = 1, 2, 3, 4

    def __init__(self):
        self._flags, self._query, self._edit = {}, False, False

    def addFlag(self, short, long, *types):
        given = [t for t in types if t != MSyntax.kNoArg]
        spec = {"short": short.lstrip("-"), "long": long.lstrip("-"), "types": given}
        self._flags[spec["short"]] = self._flags[spec["long"]] = spec
        return self

    def makeFlagMultiUse(self, flag):
        return self

    def makeFlagQueryWithFullArgs(self, flag, value):
        return self

    def addArg(self, *types):
        return self

    def setObjectType(self, kind, minimum=0, maximum=None):
        return self

    def useSelectionAsDefault(self, on):
        return self

    def setMinObjects(self, n):
        return self

    def setMaxObjects(self, n):
        return self

    def enableQuery(self, on=True):
        self._query = on
        return self

    def enableEdit(self, on=True):
        self._edit = on
        return self

    def _takes(self, name):
        spec = self._flags.get(name)
        return len(spec["types"]) if spec else None


class MArgParser(metaclass=_Constants):
    def __init__(self, syntax, args):
        self._syntax, self._args = syntax, args
        self._values, self._objects, self._query, self._edit = {}, [], False, False
        items, i = args._items, 0
        while i < len(items):
            word = items[i]
            if isinstance(word, str) and word.startswith("-") and word[1:] in ("q", "query"):
                self._query, i = True, i + 1
                continue
            if isinstance(word, str) and word.startswith("-") and word[1:] in ("e", "edit"):
                self._edit, i = True, i + 1
                continue
            spec = syntax._flags.get(word[1:]) if isinstance(word, str) and word.startswith("-") else None
            if spec is None:
                self._objects.append(word)
                i += 1
                continue
            n = len(spec["types"])
            self._values[spec["short"]] = items[i + 1:i + 1 + n]
            i += 1 + n

    def _flag(self, name):
        spec = self._syntax._flags.get(name.lstrip("-"))
        if spec is None:
            raise RuntimeError(f"(kInvalidParameter): flag {name} isn't in the command's syntax")
        return spec["short"]

    def isFlagSet(self, name):
        return self._flag(name) in self._values

    def flagArgumentString(self, name, i):
        return str(self._values[self._flag(name)][i])

    def flagArgumentInt(self, name, i):
        return int(self._values[self._flag(name)][i])

    def flagArgumentDouble(self, name, i):
        return float(self._values[self._flag(name)][i])

    def flagArgumentBool(self, name, i):
        return MArgList(self._values[self._flag(name)]).asBool(i)

    def isQuery(self):
        return self._query

    def isEdit(self):
        return self._edit

    def numberOfFlagsUsed(self):
        return len(self._values)

    def getObjectStrings(self):
        return [str(o) for o in self._objects]

    def commandArgumentString(self, i):
        return str(self._objects[i])

    def commandArgumentInt(self, i):
        return int(self._objects[i])

    def commandArgumentDouble(self, i):
        return float(self._objects[i])

    def commandArgumentBool(self, i):
        return MArgList(self._objects).asBool(i)

    def getObjects(self, into=None):
        names = self.getObjectStrings()
        if into is None:
            return names
        for n in names:
            into.add(n)
        return into


class MArgDatabase(MArgParser):
    pass


def as_mpx_ptr(obj):
    """OpenMayaMPx.asMPxPtr: a 1.0 creator's way of handing Maya its command. The command is used as it is."""
    return obj


def find(name):
    """A plug-in's .py by path or name, on MAYA_PLUG_IN_PATH. None when there is none."""
    if os.path.isfile(name):
        return os.path.abspath(name)
    stem = name if name.endswith(".py") else name + ".py"
    for folder in os.environ.get("MAYA_PLUG_IN_PATH", "").split(os.pathsep):
        path = os.path.join(folder, stem)
        if folder and os.path.isfile(path):
            return os.path.abspath(path)
    return None


def load(path):
    """Imports a plug-in file and runs its initializePlugin. Returns its name."""
    name = os.path.splitext(os.path.basename(path))[0]
    if name in LOADED:
        return name
    # A module of its own, as Maya runs plug-in files apart from the modules a tool imports.
    spec = importlib.util.spec_from_file_location(f"_maya_plugin_{name}", path)
    module = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = module
    try:
        spec.loader.exec_module(module)
    except BaseException:
        sys.modules.pop(spec.name, None)
        raise
    if not hasattr(module, "initializePlugin"):
        raise RuntimeError(f"(kFailure): {path} is not a plug-in: it has no initializePlugin")
    loaded = Loaded(name, path, module)
    LOADED[name] = loaded
    try:
        module.initializePlugin(loaded)
    except Exception:
        LOADED.pop(name, None)
        for command in list(loaded.commands):
            MFnPlugin(loaded).deregisterCommand(command)
        raise
    return name


def unload(name):
    loaded = LOADED.get(name)
    if loaded is None:
        return False
    if hasattr(loaded.module, "uninitializePlugin"):
        loaded.module.uninitializePlugin(loaded)
    for command in list(loaded.commands):
        MFnPlugin(loaded).deregisterCommand(command)
    del LOADED[name]
    sys.modules.pop(f"_maya_plugin_{name}", None)
    return True


for _ns in (ns1, ns2):
    for _cls in (MFnPlugin, MPxCommand, MArgList, MSyntax, MArgParser, MArgDatabase):
        setattr(_ns, _cls.__name__, _cls)
del _ns, _cls
