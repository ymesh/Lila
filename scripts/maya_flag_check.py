"""Checks Maya Compatibility's flag names against Maya's own: a short name that differs, or a long name that is Maya's short.

lilabatch -q -b scripts/maya_flag_check.py <mayaCmdsList.py>

Maya's names come from pymel's cache (mayaCmdsList<version>.py). pymel gives the long name as the short one where the short
is a Python keyword (is, in, as), so those aren't reported. Exits 1 when anything is.
"""

import ast
import sys

import _lila
from maya import cmds  # noqa: F401  (registers the commands written in Python)

KEYWORDS = {"is", "in", "as"}
# Pairs sharing a short name on purpose: read as one flag, or the short is Maya's for the later one (pasteKey -cp is copies).
ALIASES = {frozenset(p) for p in (("i", "import"), ("dag", "dagObjects"), ("set", "setNamespace"), ("add", "addTo"), ("controlPoints", "copies"),
                                  ("insertAfter", "itemArray"), ("new", "newFile"), ("add", "addNamespace"))}


def maya_commands(path):
    with open(path, encoding="utf-8") as f:
        tree = ast.parse(f.read())
    for node in tree.body:
        if isinstance(node, ast.Assign) and any(getattr(t, "id", "") == "data" for t in node.targets):
            return ast.literal_eval(node.value)[0]
    raise SystemExit(f"{path}: no data")


def main():
    maya = maya_commands(sys.argv[1])
    found = []
    for name, flags in sorted(_lila.maya.commands().items()):
        theirs = maya.get(name, {}).get("flags")
        if not theirs:
            continue
        shorts = {v.get("shortname"): k for k, v in theirs.items() if v.get("shortname")}
        for row in flags:
            long, short = row[0], row[1]
            if long in theirs:
                want = theirs[long].get("shortname")
                # An alias row (short name its long name) is fine when another row already has Maya's short name.
                alias = short == long and any(r[1] == want for r in flags)
                if short and want and short != want and want != long and short not in KEYWORDS and not alias:
                    found.append(f"{name} -{long}: short name '{short}', Maya's is '{want}'")
            elif long in shorts and not any(r[0] == shorts[long] for r in flags):
                found.append(f"{name} -{long}: Maya's long name is '{shorts[long]}'")
        # One short name for two flags leaves the earlier unreachable by it, unless the two are read as one.
        names = {}
        for row in flags:
            for key in {row[0], row[1]} - {""}:
                names.setdefault(key, set()).add(row[0])
        for key, longs in names.items():
            if len(longs) > 1 and frozenset(longs) not in ALIASES:
                found.append(f"{name} -{key}: names {sorted(longs)}")
    print("\n".join(found) or "flag names match")
    if found:
        sys.exit(1)


main()
