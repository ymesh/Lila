"""maya.mel: running MEL. Its procs and global variables last for the session and are shared by every caller."""

import importlib.util
import inspect
import sys

import _lila

import maya

# MEL finds the commands written in Python once this has registered them.
from maya import cmds  # noqa: F401

_wrapped = {}


def eval(command):
    """Runs MEL at global scope and returns the value of its last statement."""
    try:
        return _lila.maya.mel_eval(command)
    except RuntimeError as e:
        om = sys.modules.get("maya._om.messages")
        if om:
            om.MCommandMessage._error(str(e))
        raise


def createMelWrapper(function, types=None, returnCmd=False, procName=None):
    """Defines a global MEL proc that calls a Python function, and returns the proc's name, or its source with returnCmd.

    types names the MEL type of each argument ("string", "int", "float"); string for the ones it leaves out.
    """
    name = procName or function.__name__
    kinds = (inspect.Parameter.POSITIONAL_ONLY, inspect.Parameter.POSITIONAL_OR_KEYWORD)
    parameters = [p.name for p in inspect.signature(function).parameters.values() if p.kind in kinds]
    types = list(types or [])
    types += ["string"] * (len(parameters) - len(types))
    _wrapped[name] = function

    declared = ", ".join(f"{t} ${p}" for t, p in zip(types, parameters))
    values = [f'"\\"" + encodeString(${p}) + "\\""' if t == "string" else f"${p}" for t, p in zip(types, parameters)]
    passed = ' + ", " + '.join(values) or '""'
    call = f"__import__('maya.mel', fromlist=['mel'])._call('{name}', "
    source = f'global proc string {name}({declared})\n{{\n    return python("{call}" + {passed} + ")");\n}}\n'
    eval(source)
    return source if returnCmd else name


def _call(name, *args):
    result = _wrapped[name](*args)
    return "" if result is None else str(result)


def _start():
    """Connects the interpreter to Lila's idle queue and names the parts of the UI tools find by global variable."""
    if importlib.util.find_spec("maya._ui") is None:
        return
    try:
        from maya import _ui, utils
    except ImportError:
        # Headless builds ship no Qt: deferred MEL runs when the outermost eval ends.
        return
    _lila.maya.mel_set_defer(utils.executeDeferred)
    for name, value in _ui.GLOBALS.items():
        _lila.maya.mel_set_global(name.lstrip("$"), value)


_start()


def __getattr__(name):
    raise maya.unsupported_member("mel", name)
