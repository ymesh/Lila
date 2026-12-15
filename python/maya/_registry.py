"""How Python-written commands join maya.cmds and MEL: @command(name, flags...) over a function taking a parsed Call."""

import _lila

import maya
from maya import cmds

CREATE, QUERY, EDIT = 1, 2, 4
ALL = CREATE | QUERY | EDIT


class Flag:
    def __init__(self, name, short="", type="bool", modes=ALL, multi=False, count=1, query_value=False):
        self.name, self.short, self.type, self.modes = name, short, type, modes
        self.multi, self.count, self.query_value = multi, count, query_value

    def row(self):
        return (self.name, self.short, self.type, self.modes, self.multi, self.count, self.query_value)


class Names(list):
    """A call's objects. Asking for one past the end is Maya's error for a missing object, not an IndexError."""

    def __init__(self, items, command):
        super().__init__(items)
        self.command = command

    def __getitem__(self, i):
        try:
            return super().__getitem__(i)
        except IndexError:
            raise RuntimeError(f"{self.command}: Not enough objects or values.") from None


class Call:
    """One call: mode ("create", "query" or "edit"), positional objects, and flags by long name."""

    def __init__(self, name, mode, objects, flags):
        self.name, self.mode, self.objects, self.flags = name, mode, objects, flags

    @property
    def query(self):
        return self.mode == "query"

    @property
    def edit(self):
        return self.mode == "edit"

    def has(self, flag):
        return flag in self.flags

    def get(self, flag, default=None):
        return self.flags.get(flag, default)

    def names(self):
        """Positional objects flattened to strings."""
        out = []

        def take(v):
            if isinstance(v, (list, tuple)):
                for x in v:
                    take(x)
            elif v is not None:
                out.append(str(v))

        take(self.objects)
        return Names(out, self.name)

    def picked(self, long=False):
        """names(), or the selection as ls gives it when there are none."""
        return Names(self.names() or cmds.ls(selection=True, long=long), self.name)

    def targets(self):
        """names() with object wildcards expanded, or the selection when there are none."""
        out = []
        for n in self.names():
            found = cmds.ls(n) if ("*" in n or "?" in n) and "[" not in n else None
            out += found or [n]
        return Names(out or cmds.ls(selection=True, long=True), self.name)

    def unsupported(self, *names):
        """Raises for flags given that the command takes but can't honour."""
        for n in names:
            if self.flags.get(n) not in (None, False):
                raise maya.unsupported(f"cmds.{self.name}: flag '{n}'")


MODES = {"create": CREATE, "query": QUERY, "edit": EDIT}


TYPES = {"b": "bool", "i": "int", "f": "float", "s": "string", "v": "vec3", "t": "tuple", "r": "range", "l": "list", "a": "any", "c": "script"}


def flags(spec):
    """Flags from text: "long:short:type[:modes]" words, type a letter of TYPES with * for multi and a digit for a tuple's
    size, modes letters of c, q, e (all of them when left out) with ! when the value is given in query mode too."""
    out = []
    for word in spec.split():
        long, short, kind, modes = (word.split(":") + ["", ""])[:4]
        kind = kind or "b"
        count = int("".join(ch for ch in kind if ch.isdigit()) or 1)
        bits = sum(v for k, v in (("c", CREATE), ("q", QUERY), ("e", EDIT)) if k in modes) or ALL
        out.append(Flag(long, short, TYPES[kind[0]], bits, "*" in kind, count, "!" in modes))
    return out


def _renamed(value, renames):
    if isinstance(value, str):
        head, dot, rest = value.partition(".")
        return "|".join(renames.get(p, p) for p in head.split("|")) + dot + rest
    if isinstance(value, (list, tuple)):
        return type(value)(_renamed(v, renames) for v in value)
    return value


def _named(fn, call):
    """Runs fn as one call: nodes the outermost call makes go into the current namespace, and its result names them so."""
    _lila.maya.begin_call()
    try:
        result = fn(call)
    except BaseException:
        _lila.maya.end_call()
        raise
    renames = dict(_lila.maya.end_call())
    return _renamed(result, renames) if renames else result


def command(name, *flags, undo=False):
    """Registers a function as a command. With undo, everything one call changes is one undo step."""
    table = {}
    for f in flags:
        table[f.name] = f
        if f.short:
            table[f.short] = f

    def decorate(fn):
        def run(*objects, **given):
            query = any(given.pop(k, False) for k in ("query", "q") if k not in table)
            edit = any(given.pop(k, False) for k in ("edit", "e") if k not in table)
            mode = "query" if query else "edit" if edit else "create"
            parsed = {}
            for key, value in given.items():
                f = table.get(key)
                if f is None:
                    raise maya.unsupported(f"cmds.{name}: flag '{key}'")
                if not f.modes & MODES[mode]:
                    raise maya.unsupported(f"cmds.{name}: flag '{f.name}' in {mode} mode")
                if f.multi and not (query and not f.query_value):
                    wide = f.type in ("tuple", "vec3", "range")
                    if not isinstance(value, (list, tuple)):
                        # Vectors and points of other libraries are sequences too.
                        value = list(value) if hasattr(value, "__iter__") and not isinstance(value, (str, dict)) else [value]
                        if wide and value and not hasattr(value[0], "__iter__"):
                            value = [value]
                    elif wide and value and (isinstance(value[0], str) or not hasattr(value[0], "__iter__")):
                        value = [value]
                parsed[f.name] = value
            call = Call(name, mode, list(objects), parsed)
            if query:
                return fn(call)
            if not undo:
                return _named(fn, call)
            _lila.execute("undoInfo", {"openChunk": True, "chunkName": name})
            try:
                return _named(fn, call)
            finally:
                _lila.execute("undoInfo", {"closeChunk": True})

        run.__name__ = run.__qualname__ = name
        run.__doc__ = fn.__doc__
        cmds._register(name, [f.row() for f in flags], run)
        return run

    return decorate


class Entry:
    """One row of the command table. flags: {long or short name: long name}."""

    def __init__(self, name, rows):
        self.name = name
        self.flags = {key: row[0] for row in rows for key in (row[1], row[0]) if key}


class Equivalent:
    """What a command becomes in a Lila script (maya.translate).

    rule(call) gives the new call, or None. returns(call) is what the Maya command gives back, as a fact. does(call) is what it may
    drive or lock, as maya._translate.facts.Analysis reads it: nothing when it gives (), anything when it is left out. note is
    the reason reported when nothing matches.
    """

    def __init__(self, rule=None, returns=None, does=None, note=""):
        self.rule, self.returns, self.does, self.note = rule, returns, does, note


def harmless(call):
    """For a command that drives and locks nothing."""
    return ()


EQUIVALENTS = {}
_entries = {}


def entry(name):
    """The table's row for a command, or None."""
    if not _entries:
        _entries.update({n: Entry(n, rows) for n, rows in _lila.maya.commands().items()})
    return _entries.get(name)


def equivalent(*names, returns=None, does=None, note=""):
    """Puts the Lila equivalent of a command beside it in the table: @equivalent("rename") over a function of a translate Call."""

    def decorate(rule):
        for n in names:
            if entry(n) is None:
                raise KeyError(f"{n} isn't in the command table")
            EQUIVALENTS[n] = Equivalent(rule, returns, does, note)
        return rule

    return decorate


def remark(note, *names):
    """The reason reported for commands that have no equivalent."""
    for n in names:
        if entry(n) is None:
            raise KeyError(f"{n} isn't in the command table")
        old = EQUIVALENTS.get(n)
        if old is None or not old.note:
            EQUIVALENTS[n] = Equivalent(old.rule if old else None, old.returns if old else None, old.does if old else None, note)


def gives(*names, does=None, note=""):
    """For a command with no equivalent: what it gives back, as a fact, over a function of a translate Call."""

    def decorate(returns):
        for n in names:
            if entry(n) is None:
                raise KeyError(f"{n} isn't in the command table")
            EQUIVALENTS[n] = Equivalent(None, returns, does, note)
        return returns

    return decorate
