"""Writes the Maya Compatibility coverage table: Maya's commands by category, which ones Lila has, and how many of their flags.

lilabatch -q -b scripts/maya_coverage.py <mayaCmdsList.py> <out.md>

Maya's command list and flags come from pymel's cache (mayaCmdsList<version>.py, in the pymel package). Runtime commands and
tool contexts are left out: they are menu items and viewport tools, not script commands.
"""

import ast
import collections
import sys

import _lila
from maya import cmds  # noqa: F401  (registers the commands written in Python)

LEFT_OUT = {"runtime", "context"}


def maya_commands(path):
    with open(path, encoding="utf-8") as f:
        tree = ast.parse(f.read())
    for node in tree.body:
        if isinstance(node, ast.Assign) and any(getattr(t, "id", "") == "data" for t in node.targets):
            return ast.literal_eval(node.value)[0]
    raise SystemExit(f"{path}: no data")


def main():
    source, out = sys.argv[1], sys.argv[2]
    maya = maya_commands(source)
    ours = _lila.maya.commands()
    rows = collections.defaultdict(lambda: [0, 0, 0, 0])
    for name, info in maya.items():
        kind = info.get("type") or "other"
        if kind in LEFT_OUT:
            continue
        flags = {f for f in info.get("flags", {}) if f not in ("query", "edit", "help")}
        row = rows[kind]
        row[0] += 1
        if name in ours:
            row[1] += 1
            row[2] += len(flags)
            have = {f[0] for f in ours[name]}
            row[3] += len(flags & have)
    lines = ["| Category | Commands | In Lila | Flags of those in Lila |", "|---|---:|---:|---:|"]
    total = [0, 0, 0, 0]
    for kind in sorted(rows):
        n, have, flags, flags_have = rows[kind]
        total = [a + b for a, b in zip(total, rows[kind])]
        lines.append(f"| {kind.capitalize()} | {n} | {have} | {flags_have} of {flags} |")
    lines.append(f"| All | {total[0]} | {total[1]} | {total[3]} of {total[2]} |")
    with open(out, "w", encoding="utf-8") as f:
        f.write("\n".join(lines) + "\n")
    print("\n".join(lines))


main()
