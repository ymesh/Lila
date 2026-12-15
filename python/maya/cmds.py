"""maya.cmds: Maya's commands as functions, name(*objects, flag=value), with query=True and edit=True modes."""

import _lila

import maya as _maya

_maya_api = _lila.maya
_python = {}


def _wrap(name):
    def command(*args, **flags):
        # A string value given as another object is stored as Python writes it, as Maya does.
        if name == "setAttr" and flags.get("type", flags.get("typ")) == "string" and len(args) > 1:
            args = (args[0], *(a if isinstance(a, str) else str(a) for a in args[1:]))
        return _maya_api.execute(name, args, flags)

    command.__name__ = command.__qualname__ = name
    return command


def _register(name, flags, fn):
    """Adds a command written in Python (see maya._registry). cmds calls fn directly; MEL goes through the table."""
    _maya_api.register(name, flags, fn)
    _python[name] = fn
    globals()[name] = fn


def __getattr__(name):
    if _maya_api.has(name):
        command = _wrap(name)
        globals()[name] = command
        return command
    raise _maya.unsupported_member("cmds", name)


def __dir__():
    return sorted(n for n in set(globals()) | set(_maya_api.commands()) if not n.startswith("_"))


def _load():
    import importlib
    import importlib.util

    for module in ("scene", "anim", "rig", "geo", "system", "absent"):
        importlib.import_module(f"maya._commands.{module}")
    # Headless builds ship no Qt: the scene commands work without the UI ones.
    if importlib.util.find_spec("maya._cmdsui"):
        importlib.import_module("maya._cmdsui")


_load()

import maya.app.startup.basic  # noqa: E402, F401
