"""Nightly regression run: builds every target in build-night, runs the full test suite, and on Sundays (or with
--coverage) measures line coverage with OpenCppCoverage. Results go to build-night\\nightly\\latest.txt, one line
per run is appended to history.txt.

pythonw scripts\\nightly.py [--coverage] [--no-build]

Registered as the LilaNightly scheduled task by scripts\\nightly_task.ps1. Runs without a console window.
"""

import argparse
import datetime
import json
import os
import re
import subprocess
import sys
import xml.etree.ElementTree as ET
from collections import defaultdict
from concurrent.futures import ThreadPoolExecutor

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BUILD_DIR = "build-night"
CONFIG = "RelWithDebInfo"
# Unoptimized RelWithDebInfo (/Od): instrumenting optimized code corrupts it, and Debug needs a debug Python.
COVERAGE_BUILD_DIR = "build-coverage"
OUT = os.path.join(REPO, BUILD_DIR, "nightly")
COVERAGE_DIR = os.path.join(REPO, "build-coverage", "report")
OPENCPPCOVERAGE = os.path.join(os.environ.get("LOCALAPPDATA", ""), "OpenCppCoverage", "OpenCppCoverage.exe")
NO_WINDOW = 0x08000000


def shell(command):
    """Runs a command line after scripts\\env.cmd (compiler, cmake, ctest on PATH) and returns (code, output)."""
    full = f'cmd /c "scripts\\env.cmd >nul 2>&1 && {command}"'
    process = subprocess.run(full, cwd=REPO, capture_output=True, text=True, errors="replace", creationflags=NO_WINDOW)
    return process.returncode, process.stdout + process.stderr


def build_night_busy():
    """True when another session is building or testing in build-night, which must not be shared concurrently."""
    query = ("Get-CimInstance Win32_Process | Where-Object { $_.CommandLine -like '*build-night*' -and "
             "$_.Name -match '^(cmake|ninja|ctest|cl|lld-link|python|lila.*)\\.exe$' } | Select-Object -ExpandProperty ProcessId")
    process = subprocess.run(["powershell", "-NoProfile", "-Command", query], capture_output=True, text=True,
                             creationflags=NO_WINDOW)
    others = [pid for pid in process.stdout.split() if pid.strip() and int(pid) != os.getpid()]
    return bool(others)


def failed_tests(log_path):
    try:
        with open(log_path, encoding="utf-8", errors="replace") as log:
            return [line.strip() for line in log if re.match(r"\s*\d+ - .*\((Failed|Timeout|SEGFAULT|Exception|Not Run)", line)]
    except OSError:
        return []


def area_of(path):
    """...\\src\\geo\\Mesh.cpp -> src/geo, ...\\extensions\\Tailor\\Pattern.cpp -> extensions/Tailor.

    Matched anywhere in the path: sccache hits keep the path of whichever checkout or worktree compiled them.
    """
    path = path.replace("\\", "/")
    match = re.search(r"/(src|extensions)/([^/]+)/", path)
    return f"{match.group(1)}/{match.group(2)}" if match else "other"


def coverage_by_area(xml_path):
    totals = defaultdict(lambda: [0, 0])
    root = ET.parse(xml_path).getroot()
    source = root.findtext("sources/source", "")
    for cls in root.iter("class"):
        filename = "/" + os.path.join(source, cls.get("filename", ""))
        lines = cls.findall("lines/line")
        area = totals[area_of(filename)]
        area[0] += sum(1 for line in lines if int(line.get("hits", "0")) > 0)
        area[1] += len(lines)
    return totals


COVERAGE_FILTERS = [
    "--sources", "\\src\\", "--sources", "\\extensions\\",
    "--excluded_sources", "vcpkg", "--excluded_sources", "\\_work\\", "--excluded_sources", "\\tests\\",
    "--excluded_sources", "Windows Kits", "--excluded_sources", "Microsoft Visual Studio",
    "--excluded_sources", "minkernel", "--excluded_sources", "\\_deps\\",
]
SUITE_TIMEOUT = 900


def coverage_tests():
    """The suites to measure, as ctest knows them: name, command, working dir, environment."""
    _, output = shell(f"ctest --test-dir {COVERAGE_BUILD_DIR} -C {CONFIG} -LE known_failing --show-only=json-v1")
    tests = []
    for test in json.loads(output[output.index("{"):])["tests"]:
        props = {p["name"]: p["value"] for p in test.get("properties", [])}
        env = dict(os.environ)
        for entry in props.get("ENVIRONMENT", []):
            key, _, value = entry.partition("=")
            env[key] = value
        tests.append((test["name"], test["command"], props.get("WORKING_DIRECTORY", REPO), env))
    return tests


def cover_suite(test):
    """Runs one suite under its own OpenCppCoverage. A suite stuck under the debugger can't be killed on its own,
    so on timeout the whole tree goes and only this suite's result is lost."""
    name, command, cwd, env = test
    out = os.path.join(COVERAGE_DIR, "suites", name + ".cov")
    args = [OPENCPPCOVERAGE, "--quiet", "--cover_children", "--continue_after_cpp_exception", *COVERAGE_FILTERS,
            "--export_type", f"binary:{out}", "--", *command]
    process = subprocess.Popen(args, cwd=cwd, env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                               creationflags=NO_WINDOW)
    try:
        process.wait(SUITE_TIMEOUT)
    except subprocess.TimeoutExpired:
        subprocess.run(["taskkill", "/PID", str(process.pid), "/T", "/F"], capture_output=True, creationflags=NO_WINDOW)
        return name, "timed out"
    return name, None if os.path.exists(out) else "no result"


def run_coverage():
    os.makedirs(os.path.join(COVERAGE_DIR, "suites"), exist_ok=True)
    xml_path = os.path.join(COVERAGE_DIR, "coverage.xml")
    code, output = shell(f"python scripts\\quiet.py build {COVERAGE_BUILD_DIR} {CONFIG} -full -fresh")
    if code != 0:
        return [f"coverage FAILED: {COVERAGE_BUILD_DIR} build failed", output.strip()]
    for stale in os.listdir(os.path.join(COVERAGE_DIR, "suites")):
        os.remove(os.path.join(COVERAGE_DIR, "suites", stale))
    jobs = max(1, (os.cpu_count() or 2) // 4)
    with ThreadPoolExecutor(jobs) as pool:
        problems = [f"  {name}: {why}" for name, why in pool.map(cover_suite, coverage_tests()) if why]
    inputs = []
    for cov in sorted(os.listdir(os.path.join(COVERAGE_DIR, "suites"))):
        inputs += ["--input_coverage", os.path.join(COVERAGE_DIR, "suites", cov)]
    if os.path.exists(xml_path):
        os.remove(xml_path)
    subprocess.run([OPENCPPCOVERAGE, "--quiet", *inputs, "--export_type", f"html:{COVERAGE_DIR}\\html",
                    "--export_type", f"cobertura:{xml_path}"], cwd=COVERAGE_DIR, capture_output=True,
                   creationflags=NO_WINDOW)
    if not os.path.exists(xml_path):
        return ["coverage FAILED: no report written"] + problems
    totals = coverage_by_area(xml_path)
    covered = sum(c for c, _ in totals.values())
    total = sum(t for _, t in totals.values())
    lines = [f"coverage {100 * covered / max(total, 1):.1f}% ({covered}/{total} lines), report {COVERAGE_DIR}\\html\\index.html"]
    # A link that couldn't replace a locked DLL leaves a PDB that no longer matches it, and the module drops out.
    if "src/geo" not in totals:
        lines.insert(1, "  WARNING: LilaScene missing, its PDB doesn't match the DLL; rebuild with nothing running from build-coverage")
    for area, (c, t) in sorted(totals.items(), key=lambda item: item[1][0] / max(item[1][1], 1)):
        lines.append(f"  {100 * c / max(t, 1):5.1f}%  {t:7d}  {area}")
    if problems:
        lines[1:1] = ["  suites missing from the report:"] + problems
    with open(os.path.join(COVERAGE_DIR, "summary.txt"), "w", encoding="utf-8") as summary:
        summary.write("\n".join(lines) + "\n")
    return lines


def run_maya_corpus():
    """The Maya Compatibility harness over the corpus, when the corpus is on this machine, with a drop since last night called out."""
    root = os.environ.get("LILA_MAYA_CORPUS", "X:/maya-corpus")
    if not os.path.isdir(root):
        return [f"maya corpus skipped: {root} missing"]
    exe = os.path.join(REPO, BUILD_DIR, "bin", CONFIG, "lilabatch.exe")
    out = os.path.join(OUT, "maya")
    _, output = shell(f'python scripts\\maya_harness.py --lilabatch "{exe}" --root "{root}" --out "{out}" --jobs 4')
    lines = [line for line in output.splitlines() if "tools pass" in line] or ["maya corpus: no summary (see the harness output)"]
    lines = ["maya corpus: " + lines[0].strip()]
    try:
        with open(os.path.join(out, "history.json"), encoding="utf-8") as f:
            past = json.load(f)
        if len(past) >= 2 and (past[-1]["passed"] < past[-2]["passed"] or past[-1]["stepsPassed"] < past[-2]["stepsPassed"]):
            lines.append(f"  WARNING: maya corpus fell from {past[-2]['passed']} tools, {past[-2]['stepsPassed']} steps "
                         f"to {past[-1]['passed']} tools, {past[-1]['stepsPassed']} steps")
    except (OSError, ValueError, KeyError):
        pass
    return lines + run_tool_suites(root) + run_command_fuzz()


# Tools' own test suites run against Maya Compatibility: (name, folder under the corpus, pytest arguments).
TOOL_SUITES = [
    ("mgear core", "mgear/tests", ["test_mgear/test_core"]),
    ("mgear rigbits", "mgear/tests", ["test_mgear/test_rigbits"]),
    ("mgear animbits", "mgear/tests", ["test_mgear/test_animbits"]),
    ("studiolibrary", "studiolibrary/src", ["mutils/tests", "-o", "pythonpath=mutils/tests"]),
]


def run_tool_suites(root):
    """How many of each tool's own tests pass, against last night's."""
    exe = os.path.join(REPO, BUILD_DIR, "bin", CONFIG, "lilabatch.exe")
    path = os.path.join(OUT, "maya", "tool_tests.json")
    try:
        with open(path, encoding="utf-8") as f:
            last = json.load(f)
    except (OSError, ValueError):
        last = {}
    now, lines = {}, []
    for name, folder, args in TOOL_SUITES:
        if not os.path.isdir(os.path.join(root, folder)):
            continue
        # A config of its own: the tools' tests change preferences (up axis, playback speed) as they would in Maya.
        config = os.path.join(OUT, "maya", "config", name.replace(" ", "_"))
        os.makedirs(config, exist_ok=True)
        env = dict(os.environ, QT_QPA_PLATFORM="offscreen", LILA_CRASH_NO_UI="1", LILA_CONFIG_DIR=config, LILA_NO_TELEMETRY="1",
                   LILA_NO_UPDATE_CHECK="1", LILA_MAYA_DEPS=os.path.join(root, "_deps"))
        process = subprocess.run([exe, "-q", "-b", os.path.join("scripts", "maya_tool_tests.py"), os.path.join(root, folder), *args], cwd=REPO,
                                 env=env, capture_output=True, text=True, errors="replace", creationflags=NO_WINDOW, timeout=1800)
        output = process.stdout + process.stderr
        found = re.search(r"(\d+) passed", output)
        now[name] = int(found.group(1)) if found else 0
        line = f"  {name}: {now[name]} passed"
        if name in last and now[name] < last[name]:
            line += f"  WARNING: was {last[name]}"
        lines.append(line)
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w", encoding="utf-8") as f:
        json.dump(now, f, indent=1)
    return lines


def run_command_fuzz():
    """Every maya.cmds command and flag on a small scene: Python errors where Maya gives its own, queries that change the scene."""
    exe = os.path.join(REPO, BUILD_DIR, "bin", CONFIG, "lilabatch.exe")
    config = os.path.join(OUT, "maya", "config", "command_fuzz")
    os.makedirs(config, exist_ok=True)
    env = dict(os.environ, QT_QPA_PLATFORM="offscreen", LILA_CRASH_NO_UI="1", LILA_CONFIG_DIR=config, LILA_NO_TELEMETRY="1", LILA_NO_UPDATE_CHECK="1")
    try:
        process = subprocess.run([exe, "-q", "-b", os.path.join("scripts", "maya_command_fuzz.py")], cwd=REPO, env=env, capture_output=True, text=True,
                                 errors="replace", creationflags=NO_WINDOW, timeout=3600)
    except subprocess.TimeoutExpired:
        return ["  command fuzz: WARNING: timed out"]
    found = [x for x in process.stdout.splitlines() if " | " in x]
    head = f"  command fuzz: {len(found)} found"
    return [head + ("  WARNING" if found or process.returncode not in (0, 1) else ""), *(f"    {x[:200]}" for x in found[:10])]


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--coverage", action="store_true")
    parser.add_argument("--no-build", action="store_true")
    args = parser.parse_args()

    os.makedirs(OUT, exist_ok=True)
    now = datetime.datetime.now()
    _, head = shell("git rev-parse --short HEAD")
    _, dirty = shell("git status --porcelain")
    report = [f"Lila nightly {now:%Y-%m-%d %H:%M}, HEAD {head.strip()}, {len(dirty.splitlines())} uncommitted files"]

    if build_night_busy():
        report.append("skipped: another session is using build-night")
        status = "SKIPPED"
    else:
        build_code = 0
        if not args.no_build:
            build_code, output = shell(f"python scripts\\quiet.py build {BUILD_DIR} {CONFIG} -full -fresh")
            report.append(output.strip())
        if build_code != 0:
            status = "BUILD FAILED"
        else:
            test_code, output = shell(f"python scripts\\quiet.py test {BUILD_DIR} {CONFIG} -full -noqueue -LE known_failing")
            report.append(output.strip().splitlines()[-1] if output.strip() else "no test output")
            report += failed_tests(os.path.join(REPO, BUILD_DIR, "last_test.log"))
            status = "OK" if test_code == 0 else "TESTS FAILED"
            report += run_maya_corpus()
            if args.coverage or now.weekday() == 6:
                report += run_coverage() if os.path.exists(OPENCPPCOVERAGE) else [f"coverage skipped: {OPENCPPCOVERAGE} missing"]

    report.insert(1, f"status: {status}")
    with open(os.path.join(OUT, "latest.txt"), "w", encoding="utf-8") as latest:
        latest.write("\n".join(report) + "\n")
    with open(os.path.join(OUT, "history.txt"), "a", encoding="utf-8") as history:
        history.write(f"{now:%Y-%m-%d %H:%M}  {head.strip()}  {status}\n")
    return 0 if status in ("OK", "SKIPPED") else 1


if __name__ == "__main__":
    sys.exit(main())
