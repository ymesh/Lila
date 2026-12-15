"""What a tool's calls come to when it runs: the commands, flags and MEL it makes from variables.

    with trace.recording() as seen:
        tool.run()
    trace.save(seen, "tool_trace.json")
    translate.folder("X:/tools", "X:/tools_lila", trace="tool_trace.json")

A recording shows what one run did, never everything a call can do, so it adds to the report and converts nothing by itself.
"""

import contextlib
import json
import os
import sys

from maya import cmds, mel


@contextlib.contextmanager
def recording():
    """Notes every maya.cmds and maya.mel call made inside, as {file: {line: [what it ran as, ...]}}."""
    seen, before = {}, {}

    def note(text):
        frame = sys._getframe(2)
        path = os.path.normcase(os.path.abspath(frame.f_code.co_filename))
        told = seen.setdefault(path, {}).setdefault(str(frame.f_lineno), [])
        if text not in told and len(told) < 8:
            told.append(text)

    def watched(name, fn):
        def call(*args, **flags):
            note(f"cmds.{name}({', '.join(sorted(flags))})")
            return fn(*args, **flags)

        return call

    def evaluated(text):
        note(f"MEL {str(text).strip()[:120]!r}")
        return before["mel.eval"](text)

    for name in dir(cmds):
        fn = getattr(cmds, name)
        if callable(fn) and not isinstance(fn, type):
            before[name] = fn
            setattr(cmds, name, watched(name, fn))
    before["mel.eval"], mel.eval = mel.eval, evaluated
    try:
        yield seen
    finally:
        mel.eval = before.pop("mel.eval")
        for name, fn in before.items():
            setattr(cmds, name, fn)


def save(seen, path):
    with open(path, "w", encoding="utf-8") as f:
        json.dump(seen, f, indent=1)


def load(path):
    with open(path, encoding="utf-8") as f:
        return json.load(f)


# Reasons a run can say more about.
MADE_AS_IT_RUNS = ("flags come from a dict", "the command's name is made as it runs", "the MEL is made as it runs", "what it is given isn't known",
                   "the number of arguments isn't known")


def explain(left, lines):
    """The calls left in one file, with what a recording saw each of the dynamic ones run as."""
    out = []
    for line, api, name, why in left:
        told = lines.get(str(line)) if why in MADE_AS_IT_RUNS else None
        out.append((line, api, name, f"{why}. When run it was {', '.join(told)}" if told else why))
    return out
