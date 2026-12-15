"""Every Lila command as a function: lila.ops.name(*objects, flag=value).

Flags take long or short names. Generated from the live command registry, so extension commands appear
here too after refresh().
"""

import _lila

from ._stubgen import command_doc

__all__ = []


class Report(dict):
    """A command result whose readable form a command chose (often already in Script Output): the prompt shows that text, not the dict."""

    def __init__(self, data, echo):
        super().__init__(data)
        self._echo = echo

    def __repr__(self):
        return self._echo


def _make(spec):
    name = spec["name"]

    def command(*args, **flags):
        call = dict(flags)
        if args:
            call["args"] = list(args)
        result = _lila.execute(name, call)
        # A command puts the text to show at the prompt under "_echo"; scripts get the dict without it.
        if isinstance(result, dict) and isinstance(result.get("_echo"), str):
            echo = result.pop("_echo")
            return Report(result, echo)
        return result

    command.__name__ = name
    command.__qualname__ = name
    command.__doc__ = command_doc(spec)
    return command


def refresh():
    """Rebuild from the registry. Called at startup and when extensions load."""
    g = globals()
    for name in list(__all__):
        g.pop(name, None)
    __all__.clear()
    for spec in _lila.commands():
        g[spec["name"]] = _make(spec)
        __all__.append(spec["name"])
    try:
        from . import _startup

        _startup.expose_commands()
    except ImportError:
        pass
    try:
        from . import _stubgen

        _stubgen.write_extensions()
    except Exception as e:
        # Stubs only help editors, so a failure must not stop startup, but it has to show.
        _lila.write(_lila.LOG_WARNING, f"python stubs not written: {type(e).__name__}: {e}\n")


def __getattr__(name):
    """A command registered after the last refresh (the UI registers some after Python starts): picks it up on first use."""
    if not name.startswith("_"):
        for spec in _lila.commands():
            if spec["name"] == name:
                command = _make(spec)
                globals()[name] = command
                __all__.append(name)
                return command
    raise AttributeError(f"module 'lila.ops' has no command {name!r}")


def __dir__():
    return sorted(set(globals()) | {spec["name"] for spec in _lila.commands()})


refresh()
