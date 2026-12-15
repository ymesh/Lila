"""Lila scripting API.

    import lila
    loc = lila.locator("Target")          # object API (lila.nodes)
    loc.translate_y = 10
    lila.ops.parent("Target", "Rig")     # every command, also as bare names in the script editor
"""

from contextlib import contextmanager

from _lila import CommandError

try:
    from _lila import Progress
except ImportError:  # an older lila binary running against newer python files
    Progress = None

from . import ops, debug_draw, docs, events, math, nodes, prefs, scene_data, tasks, ui
from .nodes import Node, exists, group, locator, node, selected
from .tasks import run_in_background

__all__ = ["ops", "debug_draw", "docs", "events", "math", "nodes", "prefs", "scene_data", "tasks", "ui", "CommandError", "Progress", "version", "build_id", "workspace", "set_workspace", "undo_chunk",
           "Node", "node", "selected", "exists", "locator", "group", "run_in_background", "info", "warning", "error"]


def info(message):
    """Writes an info line to the log and the script editor output."""
    import _lila

    _lila.write(_lila.LOG_INFO, str(message))


def warning(message):
    """Writes a warning to the log, shown in the script editor output and the status line."""
    import _lila

    _lila.write(_lila.LOG_WARNING, str(message))


def error(message):
    """Writes an error to the log without raising. Raise an exception to stop the script."""
    import _lila

    _lila.write(_lila.LOG_ERROR, str(message))


def version():
    """Lila's version, major.minor.patch: "0.1.0"."""
    import _lila

    return _lila.version()


def build_id():
    """The exact build: commit time (UTC) and sha, "-dirty" with uncommitted changes: "202610281430-9641744ab1"."""
    import _lila

    return _lila.build_id()


def workspace():
    """Root of the open workspace folder, or None."""
    import _lila

    return _lila.workspace()


def set_workspace(path):
    """Opens the folder as the workspace, as File > Open Folder does; None closes it. The scene stays open."""
    import _lila

    _lila.set_workspace(path)


@contextmanager
def undo_chunk(name="chunk"):
    """Groups every edit made inside into one undo step. Chunks nest, and only the outermost becomes a step.

        with lila.undo_chunk("Build arm"):
            ...

        @lila.undo_chunk("Build arm")
        def build_arm(): ...
    """
    ops.undoInfo(openChunk=True, chunkName=name)
    try:
        yield
    finally:
        ops.undoInfo(closeChunk=True)
