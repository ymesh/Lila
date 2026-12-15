"""Runs a piece of a Maya tool and its translation on the same scene, and compares everything they leave behind."""

import _lila

from lila import ops
from maya import cmds, translate

HEAD = "from maya import cmds\n"


def _tried(fn):
    try:
        return fn()
    except RuntimeError as e:
        return f"error: {type(e).__name__}"


def scene():
    """The scene as Lila and as a Maya script see it. What the layer keeps for itself is left out."""
    nodes = {}
    for i in _lila.all_node_ids():
        path = _lila.node_path(i)
        parent = _lila.node_parent(i)
        values = {}
        for a in _lila.node_attrs(i):
            if a["name"] not in ("mayaData", "mayaOwner"):
                values[a["name"]] = (_tried(lambda: ops.getAttr(f"{path}.{a['name']}")), a["keyable"], _tried(lambda: ops.getAttr(f"{path}.{a['name']}", lock=True)))
        nodes[path] = (_lila.node_type(i), _lila.node_path(parent) if parent is not None else None, values,
                       _tried(lambda: ops.listConnections(path, source=True, destination=False, plugs=True, connections=True)))
    seen = {}
    for n in cmds.ls(long=True):
        seen[n] = (cmds.nodeType(n), _tried(lambda: cmds.listAttr(n)), _tried(lambda: cmds.listAttr(n, keyable=True)), _tried(lambda: cmds.listAttr(n, userDefined=True)),
                   _tried(lambda: cmds.listConnections(n, plugs=True, connections=True)), _tried(lambda: cmds.listRelatives(n, fullPath=True)))
    return {"nodes": nodes, "order": list(nodes), "maya": seen, "selection": cmds.ls(selection=True, long=True), "time": ops.currentTime(), "range": ops.playbackOptions(query=True)}


def run(text, setup):
    """What running it gives: its result or error, the scene after, and the scene after undoing it."""
    cmds.file(new=True, force=True)
    # What a new scene keeps from the one before.
    ops.playbackOptions(fps=30)
    ops.autoKeyframe(state=False)
    ops.undoInfo(state=True)
    exec(compile(HEAD + setup, "setup", "exec"), {})
    before = scene()
    ops.flushUndo()
    space = {}
    cmds.undoInfo(openChunk=True)
    try:
        exec(compile(text, "tool", "exec"), space)
        result = space.get("result")
    except Exception as e:
        # CommandError is a RuntimeError, and a tool that catches Maya's errors catches that.
        result = ("error", "RuntimeError" if isinstance(e, RuntimeError) else type(e).__name__)
    cmds.undoInfo(closeChunk=True)
    after = scene()
    changed = after != before
    if changed:
        _tried(ops.undo)
    return {"result": result, "type": _types(result), "after": after, "undone": scene()}


def _types(value):
    if isinstance(value, (list, tuple)):
        return [type(value).__name__, *map(_types, value)]
    return type(value).__name__


def differences(a, b, at=""):
    if isinstance(a, dict) and isinstance(b, dict):
        out = []
        for k in {**a, **b}:
            out += [f"{at}/{k}: only in one"] if (k in a) != (k in b) else differences(a[k], b[k], f"{at}/{k}")
        return out
    return [] if same(a, b) else [f"{at}: {str(a)[:200]} != {str(b)[:200]}"]


def same(a, b):
    """Equal, with floats a different but equivalent sum of the same terms may round apart allowed for."""
    if isinstance(a, float) and isinstance(b, float):
        return abs(a - b) <= 1e-9 * max(1.0, abs(a), abs(b))
    if isinstance(a, (list, tuple)) and isinstance(b, (list, tuple)) and type(a) is type(b):
        return len(a) == len(b) and all(same(x, y) for x, y in zip(a, b))
    if isinstance(a, dict) and isinstance(b, dict):
        return a.keys() == b.keys() and all(same(a[k], b[k]) for k in a)
    return a == b


def compare(code, setup=""):
    """(translated text, report, what differs) of a piece of a tool."""
    source = HEAD + code
    text, report = translate.source(source)
    return text, report, differences(run(source, setup), run(text, setup))
