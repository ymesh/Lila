"""Runs one driver inside lilabatch: _run.py <driver.py> <tool folder> <result.json>.

With LILA_RUN_WINDOW set it runs inside lila.exe instead, only the steps the driver lists in WINDOW, which need Lila's own
window (its Channel Box, its time slider), and then closes Lila. lilabatch runs the rest. A driver's prepare(folder), when it
has one, runs before the steps in both.
"""

import json
import os
import runpy
import sys
import traceback

driver, folder, result = sys.argv[1:4]
state = {"steps": [], "unsupported": {}, "calls": {}, "running": "import maya"}


def save():
    import _lila

    state["unsupported"] = _lila.maya.unsupported_log()
    state["calls"] = _lila.maya.call_log()
    with open(result, "w", encoding="utf-8") as f:
        json.dump(state, f, indent=1)


def step(name, fn, *args):
    state["running"] = name
    save()
    try:
        fn(*args)
        state["steps"].append({"name": name, "ok": True})
    except (Exception, SystemExit) as e:
        traceback.print_exc()
        last = traceback.extract_tb(e.__traceback__)[-1]
        where = f"{last.filename.replace(chr(92), '/').split('/')[-1]}:{last.lineno}"
        state["steps"].append({"name": name, "ok": False, "error": f"{type(e).__name__}: {e} ({where})"})
    save()


sys.argv = [""]
in_window = bool(os.environ.get("LILA_RUN_WINDOW"))
try:
    from PySide6 import QtWidgets

    app = QtWidgets.QApplication.instance() or QtWidgets.QApplication([])
    if not in_window:
        window = QtWidgets.QMainWindow()
        window.setObjectName("LilaMainWindow")
except ImportError:
    app = None

from maya import cmds  # noqa: E402

if app and not in_window:
    from maya._ui import core

    core._main_window = window
# The tools' own dependencies (pyblish-base, qtpy, pymel), installed beside the corpus.
deps = os.environ.get("LILA_MAYA_DEPS") or os.path.join(os.path.dirname(folder), "_deps")
if os.path.isdir(deps):
    sys.path.insert(0, deps)



def block_maya():
    """Maya's packages stop being importable from the tool's own files. The driver, which builds the test scene, keeps them."""
    import builtins

    from maya import mel

    real, home, seen = builtins.__import__, os.path.normcase(os.path.abspath(folder)), set()
    files = {os.path.normcase(f) for _, _, names in os.walk(folder) for f in names if f.endswith(".py")}
    state["needs"] = []

    def refuse(whats, path):
        for what in whats:
            if (what, path) not in seen:
                seen.add((what, path))
                state["needs"].append([what, path])
        raise ImportError(f"{whats[0]} is blocked")

    def guarded(name, globals=None, locals=None, fromlist=(), level=0):
        if level == 0 and name.partition(".")[0] in ("maya", "pymel"):
            # By the code's own file, since a driver may run a tool's source without importing it.
            path = os.path.normcase(sys._getframe(1).f_code.co_filename)
            if os.path.abspath(path).startswith(home + os.sep) or not os.path.dirname(path) and path in files:
                refuse([f"{name}.{f}" for f in fromlist or ()] or [name], os.path.basename(path))
        return real(name, globals, locals, fromlist, level)

    run_mel = mel.eval

    def guarded_mel(command):
        if home.replace("\\", "/") in os.path.normcase(str(command)).replace("\\", "/"):
            refuse(["MEL"], str(command)[-60:])
        return run_mel(command)

    builtins.__import__, mel.eval = guarded, guarded_mel


if os.environ.get("LILA_BLOCK_MAYA"):
    block_maya()
space = runpy.run_path(driver)
windowed = set(space.get("WINDOW", ()))
steps = [fn for fn in space["STEPS"] if (fn.__name__ in windowed) == in_window]
state["count"] = len(steps)
if "prepare" in space:
    space["prepare"](folder.replace("\\", "/"))
for fn in steps:
    cmds.file(new=True, force=True)
    # Each step starts as a fresh session would: a progress window an earlier step died with is closed.
    cmds.progressWindow(endProgress=True)
    step(fn.__name__, fn, folder.replace("\\", "/"))

if app and not in_window:
    # A thread a tool left running (Studio Library looks for an update) would take the process down with it.
    import gc

    from PySide6 import QtCore

    for thread in [o for o in gc.get_objects() if isinstance(o, QtCore.QThread)]:
        if thread.isRunning():
            thread.wait(20000)

if in_window:
    import ctypes

    save()
    # Ending at once: PySide's exit-time cleanup crashes in a Lila whose window is still up.
    kernel = ctypes.windll.kernel32
    kernel.TerminateProcess(ctypes.c_void_p(kernel.GetCurrentProcess()), 0)
