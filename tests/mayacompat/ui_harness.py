"""Runs the Maya Compatibility UI tests without Lila: a stub _lila, the bundled PySide6, and an offscreen QApplication.

    python ui_harness.py [bin dir]      every test_ui*.py beside this file

The bin dir is a build's bin/RelWithDebInfo (for python-site and Qt); LILA_BIN names it too. Inside lilabatch the real
_lila is used: lilabatch --batch ui_harness.py.
"""

import glob
import importlib.machinery
import os
import sys
import threading
import traceback
import types

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))


def stub():
    """A _lila with the parts the maya package calls."""
    lila = types.ModuleType("_lila")
    maya = types.ModuleType("_lila.maya")
    table, log, queue, prefs = {}, {}, [], {}

    class Unsupported(RuntimeError):
        pass

    def note(what):
        log[what] = log.get(what, 0) + 1

    def execute(name, args, flags):
        if name not in table:
            note(f"cmds.{name}")
            raise Unsupported(f"cmds.{name} is not supported")
        return table[name][1](*args, **flags)

    def drain():
        # What runs may post more: that waits for the next drain, as on a real event loop.
        now, queue[:] = list(queue), []
        for fn in now:
            fn()

    maya.Unsupported = Unsupported
    maya.note_unsupported = note
    maya.unsupported_log = lambda: dict(log)
    maya.register = lambda name, flags, fn: table.__setitem__(name, (flags, fn))
    maya.has = lambda name: name in table
    maya.commands = lambda: {n: [(f[0], f[1], f[3], f[4]) for f in flags] for n, (flags, _) in table.items()}
    maya.execute = execute
    maya.mel_eval = lambda source: None
    maya.mel_set_defer = maya.mel_set_global = lambda *args: None
    lila.maya = maya
    lila.is_main_thread = lambda: threading.current_thread() is threading.main_thread()
    lila.post_to_main = queue.append
    lila.drain_main = drain
    lila.pref = lambda file, key, default=None: prefs.get((file, key), default)
    lila.set_pref = lambda file, key, value, workspace=False: prefs.__setitem__((file, key), value)
    lila.pref_locked = lambda file, key: False
    sys.modules["_lila"] = lila
    sys.modules["_lila.maya"] = maya
    # The scene commands need a real Lila.
    class Commands:
        @staticmethod
        def find_spec(fullname, path=None, target=None):
            if fullname.startswith("maya._commands."):
                return importlib.machinery.ModuleSpec(fullname, Commands)

        create_module = exec_module = staticmethod(lambda *args: None)

    sys.meta_path.insert(0, Commands)


def setup(bin_dir=None):
    os.environ["QT_QPA_PLATFORM"] = "offscreen"
    os.environ["LILA_CRASH_NO_UI"] = "1"
    try:
        import _lila  # noqa: F401
    except ImportError:
        bin_dir = os.path.abspath(bin_dir or os.environ["LILA_BIN"])
        if hasattr(os, "add_dll_directory"):
            os.add_dll_directory(bin_dir)
        os.environ["PATH"] = bin_dir + os.pathsep + os.environ["PATH"]
        sys.path.insert(0, os.path.join(bin_dir, "python-site"))
        sys.path.insert(0, os.path.join(ROOT, "python"))
        stub()
        os.environ.setdefault("QT_PLUGIN_PATH", bin_dir)
        # The lila package needs the real module: the parts the maya package imports are optional without it.
        lila = types.ModuleType("lila")
        lila.ui = types.ModuleType("lila.ui")
        lila.ui._lila_sdk = None
        sys.modules["lila"], sys.modules["lila.ui"] = lila, lila.ui
    from PySide6 import QtWidgets

    if QtWidgets.QApplication.instance() is None:
        global _app
        _app = QtWidgets.QApplication(["lila"])
    if HERE not in sys.path:
        sys.path.insert(0, HERE)


_app = None


def pump(times=3):
    """Runs the event loop and Lila's idle queue."""
    import _lila
    from PySide6 import QtCore, QtWidgets

    for _ in range(times):
        QtWidgets.QApplication.processEvents()
        QtCore.QCoreApplication.sendPostedEvents(None, QtCore.QEvent.DeferredDelete)
        _lila.drain_main()


def reset():
    """Deletes every window a test left, so each starts clean."""
    from maya._ui import core, dialogs, layouts

    for item in list(core.windows.values()):
        if item.type in ("window", "workspaceControl", "dockControl"):
            try:
                item.delete()
            except RuntimeError:
                pass
    pump()
    core.windows.clear()
    core.set_current(None)
    core.set_menu(None)
    core.set_main_window(None)
    core.last_control = None
    core.errors.clear()
    dialogs.answer = None
    layouts.prefs.clear()


def run(only=""):
    passed = failed = 0
    for path in sorted(glob.glob(os.path.join(HERE, "test_ui*.py"))):
        module = importlib.import_module(os.path.splitext(os.path.basename(path))[0])
        for name in [n for n in dir(module) if n.startswith("test_") and only in n]:
            reset()
            try:
                getattr(module, name)()
                from maya._ui import core

                if core.errors and not getattr(getattr(module, name), "errors_expected", False):
                    raise AssertionError(f"callback error: {core.errors[-1]!r}")
                passed += 1
            except Exception:
                failed += 1
                print(f"FAILED {module.__name__}.{name}", flush=True)
                traceback.print_exc(file=sys.stdout)
    reset()
    print(f"{passed} passed, {failed} failed", flush=True)
    return failed


if __name__ == "__main__":
    arguments = [a for a in sys.argv[1:] if os.path.isdir(a)]
    words = [a for a in sys.argv[1:] if not os.path.isdir(a) and not a.endswith(".py")]
    setup(arguments[0] if arguments else None)
    code = run(words[0] if words else "")
    sys.stdout.flush()
    if sys.platform == "win32":
        # PySide tears down widgets Python still holds after its own tables are gone, so the process ends without teardown.
        import ctypes

        kernel = ctypes.windll.kernel32
        kernel.TerminateProcess(ctypes.c_void_p(kernel.GetCurrentProcess()), 1 if code else 0)
    os._exit(1 if code else 0)
