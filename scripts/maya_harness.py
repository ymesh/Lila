"""Runs every corpus tool's driver in lilabatch and reports what passes and what Lila lacks.

maya_harness.py [tools...] --lilabatch <exe> [--root X:/maya-corpus] [--out <dir>] [--jobs 8] [--timeout 180] [--verbose]
                [--translated | --no-maya]

--translated runs the tools scripts/maya_translate_corpus.py translated, beside the originals, and lists what does worse.
--no-maya does the same with the maya package blocked from the tools' own imports, and lists what each still needs it for.

A driver (tests/mayacompat/drivers/<tool>.py) is a list of steps, each a function taking the tool's folder, that does what a
user of the tool would and asserts the result. A tool passes when every step does. The report ranks what was missing.
"""

import argparse
import collections
import concurrent.futures
import datetime
import json
import os
import re
import socket
import subprocess
import sys

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DRIVERS = os.path.join(REPO, "tests", "mayacompat", "drivers")
RUNNER = os.path.join(DRIVERS, "_run.py")


def driver_of(tool):
    return os.path.join(DRIVERS, tool.get("driver") or tool["name"].replace("-", "_").replace(".", "_") + ".py")


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def run_tool(tool, args):
    driver = driver_of(tool)
    if not os.path.isfile(driver):
        return {"tool": tool["name"], "category": tool["category"], "steps": [], "state": "no driver"}
    data = run_steps(tool, args, driver, False)
    with open(driver, encoding="utf-8") as f:
        windowed = re.search(r"^WINDOW\s*=", f.read(), re.M)
    if windowed:
        more = run_steps(tool, args, driver, True)
        data["steps"] += more["steps"]
        for key in ("unsupported", "calls"):
            for what, n in more.get(key, {}).items():
                data.setdefault(key, {})[what] = data.get(key, {}).get(what, 0) + n
        data["needs"] = data.get("needs", []) + more.get("needs", [])
    good = bool(data["steps"]) and all(s["ok"] for s in data["steps"])
    return {"tool": tool["name"], "category": tool["category"], "state": "pass" if good else "fail", **data}


def run_steps(tool, args, driver, in_window):
    """One run of a driver: in lilabatch, or with in_window the steps it lists in WINDOW in an offscreen lila.exe."""
    name = tool["name"] + ("-window" if in_window else "")
    result = os.path.abspath(os.path.join(args.out, name + ".json"))
    if os.path.exists(result):
        os.remove(result)
    config = os.path.abspath(os.path.join(args.out, "config", name))
    os.makedirs(config, exist_ok=True)
    env = dict(os.environ, QT_QPA_PLATFORM="offscreen", LILA_CRASH_NO_UI="1", LILA_CONFIG_DIR=config, LILA_LOG_LEVEL="warning")
    env["LILA_MAYA_DEPS"] = os.path.join(args.corpus, "_deps")
    if args.no_maya:
        env["LILA_BLOCK_MAYA"] = "1"
    folder = os.path.join(args.root, tool["name"])
    if in_window:
        # Its own MCP port, so it never meets a Lila someone is using, and nothing fetched or reported.
        env.update(LILA_RUN_WINDOW="1", LILA_MCP_PORT=str(free_port()), LILA_NO_TELEMETRY="1", LILA_NO_UPDATE_CHECK="1")
        os.makedirs(os.path.join(config, "prefs"), exist_ok=True)
        with open(os.path.join(config, "prefs", "general.json"), "w", encoding="utf-8") as f:
            json.dump({"docs": {"autoUpdate": False}, "startup": {"news": False}, "gpuDriver": {"fetchedAt": 4102444800}}, f)
        start = f"import runpy, sys\nsys.argv = {[RUNNER, driver, folder, result]!r}\nrunpy.run_path({RUNNER!r}, run_name='__main__')"
        command = [os.path.join(os.path.dirname(os.path.abspath(args.lilabatch)), "lila.exe"), "-c", start]
    else:
        command = [os.path.abspath(args.lilabatch), "-q", "-b", RUNNER, driver, folder, result]
    log_path = os.path.join(args.out, name + ".log")
    crashed = None
    with open(log_path, "w", encoding="utf-8", errors="replace") as log:
        try:
            code = subprocess.run(command, stdout=log, stderr=subprocess.STDOUT, env=env, timeout=args.timeout).returncode
            if code not in (0, 1):
                crashed = f"exit code {code & 0xFFFFFFFF:#x}"
        except subprocess.TimeoutExpired:
            crashed = f"timed out after {args.timeout} s"
    data = {"steps": [], "unsupported": {}, "calls": {}}
    if os.path.exists(result):
        with open(result, encoding="utf-8") as f:
            data = json.load(f)
    if not crashed and len(data["steps"]) != data.get("count", -1):
        crashed = "stopped before its last step"
    if crashed:
        data["steps"].append({"name": data.get("running", "start"), "ok": False, "error": crashed})
    return data


def report(results, args):
    ran = [r for r in results if r["state"] != "no driver"]
    passed = [r for r in ran if r["state"] == "pass"]
    steps = [s for r in ran for s in r["steps"]]
    missing, calls = collections.Counter(), collections.Counter()
    tools_missing = collections.defaultdict(set)
    for r in ran:
        for what, n in r.get("unsupported", {}).items():
            missing[what] += n
            tools_missing[what].add(r["tool"])
        calls.update(r.get("calls", {}))
    for r in sorted(results, key=lambda r: (r["state"], r["tool"])):
        ok = sum(s["ok"] for s in r["steps"])
        print(f"{r['state']:9} {r['tool']:26} {ok}/{len(r['steps'])}")
        for s in r["steps"]:
            if not s["ok"]:
                print(f"            {s['name']}: {s['error'][:220 if not args.verbose else 2000]}")
    print(f"\n{len(passed)}/{len(ran)} tools pass, {sum(s['ok'] for s in steps)}/{len(steps)} steps, "
          f"{sum(calls.values()) - sum(missing.values())}/{sum(calls.values())} calls supported")
    print("\nMissing, by tools then calls:")
    for what in sorted(missing, key=lambda w: (-len(tools_missing[w]), -missing[w]))[:40]:
        print(f"  {len(tools_missing[what]):3} {missing[what]:5}  {what}")
    by_category = collections.defaultdict(list)
    for r in ran:
        by_category[r["category"]].append(r["state"] == "pass")
    summary = {
        "date": datetime.datetime.now().isoformat(timespec="seconds"),
        "tools": len(ran),
        "passed": len(passed),
        "steps": len(steps),
        "stepsPassed": sum(s["ok"] for s in steps),
        "categories": {k: [sum(v), len(v)] for k, v in sorted(by_category.items())},
    }
    with open(os.path.join(args.out, "report.json"), "w", encoding="utf-8") as f:
        json.dump({"summary": summary, "results": results, "missing": missing.most_common()}, f, indent=1)
    if not args.tools:
        history = os.path.join(args.out, "history.json")
        past = []
        if os.path.exists(history):
            with open(history, encoding="utf-8") as f:
                past = json.load(f)
        with open(history, "w", encoding="utf-8") as f:
            json.dump(past + [summary], f, indent=1)
    return len(passed) == len(ran)


def beside(args, tools):
    """Runs the originals and their translations, and compares them step by step."""
    runs = []
    for translated in (False, True):
        at = argparse.Namespace(**vars(args))
        at.root = args.translation if translated else args.corpus
        at.no_maya = args.no_maya and translated
        at.out = os.path.join(args.out, ("blocked" if args.no_maya else "translated") + ("-after" if translated else "-before"))
        os.makedirs(at.out, exist_ok=True)
        with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
            runs.append(list(pool.map(lambda t: run_tool(t, at), tools)))
    left = {}
    numbers = os.path.join(os.path.dirname(args.translation), "translation.json")
    if os.path.exists(numbers):
        with open(numbers, encoding="utf-8") as f:
            left = {t: {api: n for api, (_, n) in row["apis"].items() if n and api != "PySide2"} for t, row in json.load(f)["tools"].items()}
    worse = same = passed = clean = 0
    for a, b in zip(*runs):
        before, after = ({s["name"]: s for s in r["steps"]} for r in (a, b))
        lost = [n for n, s in before.items() if s["ok"] and not after.get(n, {}).get("ok")]
        gained = [n for n, s in before.items() if not s["ok"] and after.get(n, {}).get("ok")]
        changed = [n for n, s in before.items() if not s["ok"] and n in after and not after[n]["ok"] and _plain(s["error"]) != _plain(after[n]["error"])]
        worse += bool(lost)
        same += not lost
        passed += b["state"] == "pass"
        # A step that never reaches a Maya call says nothing about the rest of the tool.
        clean += b["state"] == "pass" and not b.get("needs") and not left.get(a["tool"])
        ok = sum(s["ok"] for s in b["steps"])
        print(f"{'worse' if lost else 'same':6} {a['tool']:26} {sum(s['ok'] for s in a['steps'])} then {ok} of {len(a['steps'])}")
        for n in lost + (changed if args.verbose else []):
            print(f"         {n}: {after.get(n, {}).get('error', 'not run')[: 2000 if args.verbose else 260]}")
        if gained:
            print(f"         now passes: {', '.join(gained)}")
        if args.no_maya and left.get(a["tool"]):
            print(f"         left in it: {', '.join(f'{n} {api}' for api, n in left[a['tool']].items())} calls")
        if args.no_maya and b.get("needs"):
            needs = collections.Counter(what for what, _ in b["needs"])
            print(f"         needs {', '.join(f'{w} in {n} files' if n > 1 else w for w, n in needs.most_common(8))}")
    print(f"\n{same}/{len(tools)} translated tools do what their originals do, {passed} pass every step"
          + (f", {clean} without a Maya call left" if args.no_maya else ""))
    return not worse


def _plain(error):
    """An error without the line it came from, which a translation may move."""
    return re.sub(r"\(?[\w.]+\.(py|mel):\d+\)?|line \d+|0x[0-9a-fA-F]+", "", error)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("tools", nargs="*")
    parser.add_argument("--lilabatch", required=True)
    parser.add_argument("--root", default=os.environ.get("LILA_MAYA_CORPUS", "X:/maya-corpus"))
    parser.add_argument("--out", default=os.path.join(REPO, "build-wt", "mayacompat"))
    parser.add_argument("--jobs", type=int, default=8)
    parser.add_argument("--timeout", type=float, default=180)
    parser.add_argument("--verbose", action="store_true")
    parser.add_argument("--translated", action="store_true")
    parser.add_argument("--no-maya", action="store_true")
    args = parser.parse_args()
    args.corpus, args.translation = args.root, os.path.join(args.out, "translated", "tools")
    sys.path.insert(0, os.path.join(REPO, "scripts"))
    import maya_corpus

    if not os.path.isdir(args.root):
        print(f"no corpus at {args.root} (scripts/maya_corpus.py fetch)")
        return 0
    os.makedirs(args.out, exist_ok=True)
    tools = [t for t in maya_corpus.load()["tools"] if (t["name"] in args.tools if args.tools else not t.get("excluded"))]
    if args.translated or args.no_maya:
        return 0 if beside(args, tools) else 1
    with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
        results = list(pool.map(lambda t: run_tool(t, args), tools))
    return 0 if report(results, args) else 1


if __name__ == "__main__":
    sys.exit(main())
