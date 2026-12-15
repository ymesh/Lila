"""Calls every maya.cmds command the layer has with each flag alone, in each mode it takes, on a small scene, and lists the
Python errors (IndexError, TypeError, KeyError ...) that came out where Maya gives its own error, and queries that made or
deleted nodes.

LILA_CONFIG_DIR=<scratch> lilabatch -b scripts/maya_command_fuzz.py -- [command ...]
LILA_CONFIG_DIR=<scratch> lilabatch -b scripts/maya_command_fuzz.py -- --pairs <seed>   (20,000 random pairs of flags)
The first takes about ten minutes for every command. Exits 1 when anything is listed.
"""

import os
import random
import sys
import traceback

if not os.environ.get("LILA_CONFIG_DIR"):
    sys.exit("maya_command_fuzz.py: set LILA_CONFIG_DIR to a scratch folder first; commands change preferences")

import _lila  # noqa: E402
from maya import cmds  # noqa: E402

# Dialogs and windows that wait, file and preference writers, and commands that run other code.
SKIP = {"file", "sysFile", "quit", "confirmDialog", "promptDialog", "fileDialog", "fileDialog2", "layoutDialog", "progressWindow",
        "loadPlugin", "unloadPlugin", "scriptJob", "evalDeferred", "showWindow", "deleteUI", "workspace", "savePrefs", "saveShelf",
        "loadPrefObjects", "commandPort", "python", "eval", "source", "evalEcho", "refresh", "pause", "help", "launch", "exportEdits",
        "loadUI", "dirmap", "colorEditor", "warning", "error", "undo", "redo", "flushUndo", "about", "date", "memory", "system",
        "getFileList", "filePathEditor", "internalVar", "optionVar", "reference", "referenceQuery", "namespace", "playblast", "renderSettings",
        "dgdirty", "dgeval"}
VALUES = {"bool": [True], "int": [1, 0], "float": [1.5], "string": ["c", "x"], "vec3": [(1, 2, 3)], "script": [lambda *a: None], "time": [1]}
TARGETS = (["c"], [], ["c.vtx[1]"], ["j"], ["cv"], ["l"], ["c", "j"], ["c.e[2]"])
PYTHON_ERRORS = (TypeError, IndexError, KeyError, AttributeError, ZeroDivisionError, UnboundLocalError, NameError, AssertionError)


def scene():
    cmds.file(new=True, force=True)
    cmds.polyCube(name="c")
    cmds.select(clear=True)
    cmds.joint(name="j")
    cmds.curve(name="cv", p=[(0, 0, 0), (1, 1, 0), (2, 0, 0), (3, 1, 0)])
    cmds.spaceLocator(name="l")
    cmds.setKeyframe("c", attribute="tx", time=1, value=0)
    cmds.setKeyframe("c", attribute="tx", time=5, value=2)
    cmds.select("c")


def main(only):
    seen = {}
    table = _lila.maya.commands()
    for name in sorted(table):
        if name in SKIP or (only and name not in only):
            continue
        for row in table[name]:
            flag, modes, kind, query_value = row[0], row[2], row[4], row[6]
            for mode, bit in (("create", 1), ("query", 2), ("edit", 4)):
                values = VALUES.get(kind, []) if mode != "query" or query_value else [True]
                if not modes & bit:
                    continue
                for value in values:
                    for target in TARGETS:
                        try:
                            scene()
                            before = len(cmds.ls()) if mode == "query" else None
                            getattr(cmds, name)(*target, **{flag: value, **({mode: True} if mode != "create" else {})})
                            if before is not None and len(cmds.ls()) != before:
                                seen.setdefault((name, flag, mode, "query changed the scene"), [])
                        except PYTHON_ERRORS as e:
                            seen.setdefault((name, flag, mode, type(e).__name__), traceback.format_exc().strip().splitlines()[-3:])
                        except Exception:
                            pass
    for (name, flag, mode, kind), tb in sorted(seen.items()):
        print(f"{name} -{flag} ({mode}): {kind} | {' / '.join(x.strip() for x in tb)[:300]}")
    print(f"{len(seen)} found")
    return 1 if seen else 0


def pairs(seed, count=20000):
    """Random commands with two flags each, in create or edit mode."""
    rng = random.Random(seed)
    table = {k: v for k, v in _lila.maya.commands().items() if k not in SKIP}
    names, seen = sorted(table), {}
    for _ in range(count):
        name = rng.choice(names)
        mode = rng.choice(["create", "create", "edit"])
        usable = [r for r in table[name] if r[2] & (1 if mode == "create" else 4) and VALUES.get(r[4])]
        if len(usable) < 2:
            continue
        a, b = rng.sample(usable, 2)
        flags = {a[0]: rng.choice(VALUES[a[4]]), b[0]: rng.choice(VALUES[b[4]]), **({"edit": True} if mode == "edit" else {})}
        try:
            scene()
            getattr(cmds, name)(*rng.choice(TARGETS), **flags)
        except PYTHON_ERRORS as e:
            seen.setdefault((name, f"{a[0]} {b[0]}", mode, type(e).__name__), traceback.format_exc().strip().splitlines()[-3:])
        except Exception:
            pass
    for (name, flag, mode, kind), tb in sorted(seen.items()):
        print(f"{name} -{flag} ({mode}): {kind} | {' / '.join(x.strip() for x in tb)[:300]}")
    print(f"{len(seen)} found")
    return 1 if seen else 0


if sys.argv[1:2] == ["--pairs"]:
    sys.exit(pairs(int(sys.argv[2]) if len(sys.argv) > 2 else 1))
sys.exit(main(sys.argv[1:]))
