"""maya.utils: running code when Lila is idle or on its main thread, and formatting errors."""

import traceback

import _lila

import maya


def _runner(function, args, kwargs):
    if callable(function):
        return lambda: function(*args, **kwargs)

    def run():
        import __main__

        exec(compile(str(function), "<executeDeferred>", "exec"), __main__.__dict__)

    return run


def executeDeferred(function, *args, **kwargs):
    """Runs a callable, or Python source, when Lila is next idle. Called during startup (from userSetup.py, say), it waits
    until the window, its layout and the extensions are ready, as Maya's waits for its UI."""
    from maya._ui import dialogs

    run = _runner(function, args, kwargs)
    if not getattr(_lila, "startup_completed", lambda: True)():
        try:
            from lila import events

            events.subscribe("startupComplete", lambda _event: dialogs.defer(run), owner="python")
            return
        except RuntimeError:
            pass  # batch: no window to wait for
    dialogs.defer(run)


def executeInMainThreadWithResult(function, *args, **kwargs):
    """Runs a callable, or Python source, on the main thread, waits for it, and returns its result or raises its error."""
    run = _runner(function, args, kwargs)
    if _lila.is_main_thread():
        return run()
    from lila import tasks

    return tasks.call_on_main(run).result()


def processIdleEvents():
    """Runs what is waiting for Lila to be idle, now."""
    from PySide6 import QtCore, QtWidgets

    running = QtCore.QCoreApplication.instance()
    if isinstance(running, QtWidgets.QApplication):
        QtCore.QCoreApplication.processEvents()
    drain = getattr(_lila, "drain_main", None)
    if drain is not None:
        drain()


def formatGuiException(exceptionType, exceptionObject, traceBack, detail=2):
    """An error as the script output shows it: 0 the message, 1 with where it happened, 2 with the whole stack."""
    message = f"{exceptionType.__name__}: {exceptionObject}"
    frames = traceback.extract_tb(traceBack)
    if detail <= 0 or not frames:
        return message
    if detail == 1:
        last = frames[-1]
        return f"{message} # file {last.filename} line {last.lineno}"
    lines = "".join(f"#   File {f.filename}, line {f.lineno}, in {f.name}\n#     {f.line or ''}\n" for f in frames)
    return f"{message}\n# Traceback (most recent call last):\n{lines}# {message}"


def __getattr__(name):
    raise maya.unsupported_member("utils", name)


def shellLogHandler():
    """A logging handler writing where print does."""
    import logging
    import sys

    return logging.StreamHandler(sys.stdout)


class MayaGuiLogHandler(__import__("logging").Handler):
    """Log records as lines in the script editor."""

    def emit(self, record):
        print(self.format(record))


def guiLogHandler():
    return MayaGuiLogHandler()
