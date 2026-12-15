"""Translates every corpus tool and counts what converts, what is left and why.

lilabatch -b scripts/maya_translate_corpus.py -- [tools...] [--root X:/maya-corpus] [--out <dir>] [--baseline <json>] [--top 60]
Writes the translated tools to <out>/tools/<tool> and the numbers to <out>/translation.json. maya_harness.py --translated runs them.
"""

import argparse
import collections
import json
import os
import shutil
import sys

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(REPO, "scripts"))


def main():
    import maya_corpus
    from maya import translate

    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("tools", nargs="*")
    parser.add_argument("--root", default=os.environ.get("LILA_MAYA_CORPUS", maya_corpus.DEFAULT_ROOT))
    parser.add_argument("--out", default=os.path.join(REPO, "build-wt", "mayacompat", "translated"))
    parser.add_argument("--baseline")
    parser.add_argument("--top", type=int, default=60)
    args = parser.parse_args(sys.argv[1:])

    converted, left = collections.defaultdict(collections.Counter), collections.defaultdict(collections.Counter)
    tools = {}
    for tool in maya_corpus.load()["tools"]:
        name, source = tool["name"], os.path.join(args.root, tool["name"])
        if (args.tools and name not in args.tools) or not os.path.isdir(source):
            continue
        out = os.path.join(args.out, "tools", name)
        shutil.rmtree(out, ignore_errors=True)
        reports = translate.folder(source, out)
        with open(os.path.join(out, "lila_translation.txt"), "w", encoding="utf-8") as f:
            f.write(translate.summary(reports))
        tools[name] = {"apis": translate.totals(reports), "excluded": bool(tool.get("excluded")),
                       "unread": sum(bool(r["error"]) and not f.endswith(".mel") for f, r in reports.items()), "mel": sum(f.endswith(".mel") for f in reports)}
        for r in reports.values():
            for api, commands in r["commands"].items():
                converted[api].update(commands)
            for _, api, command, why in r["left"]:
                left[api][command, why] += 1

    total = translate.totals(dict(enumerate(tools.values())))
    print(f"{'':28}{'  '.join(f'{api:>14}' for api in sorted(total))}")
    for name, t in tools.items():
        print(f"{name:28}{'  '.join('{:>14}'.format('/'.join(map(str, t['apis'].get(api, (0, 0))))) for api in sorted(total))}")
    print(f"{'all, converted/left':28}{'  '.join('{:>14}'.format('/'.join(map(str, total[api]))) for api in sorted(total))}")
    print("\nConverted:", ", ".join(f"{c} {n}" for c, n in converted["cmds"].most_common()))
    commands = collections.Counter()
    for (command, _), n in left["cmds"].items():
        commands[command] += n
    print("\nLeft on maya.cmds, with the commonest reasons:")
    for command, n in commands.most_common(args.top):
        why = sorted(((k, w) for (c, w), k in left["cmds"].items() if c == command), reverse=True)
        print(f"  {n:5} {command:22} " + ", ".join(f"{w} ({k})" for k, w in why[:4]))
    reasons = collections.Counter()
    for (_, why), n in left["cmds"].items():
        reasons[why] += n
    print("\nReasons:", ", ".join(f"{w} ({n})" for w, n in reasons.most_common(25)))
    data = {"tools": tools, "total": total, "converted": {a: c.most_common() for a, c in converted.items()},
            "left": {a: [[c, w, n] for (c, w), n in r.most_common()] for a, r in left.items()}}
    if args.baseline:
        with open(args.baseline, encoding="utf-8") as f:
            old = json.load(f)["total"]
        print("\nSince the baseline: " + ", ".join(f"{api} {old.get(api, [0, 0])[0]} to {row[0]}" for api, row in sorted(total.items())))
    with open(os.path.join(args.out, "translation.json"), "w", encoding="utf-8") as f:
        json.dump(data, f, indent=1)


main()
