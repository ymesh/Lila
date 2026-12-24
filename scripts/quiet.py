"""Builds or runs tests with the full log on disk and only errors, failures and a summary on stdout.

quiet.py build <build dir> [config] [-nounity] target ...   -nounity turns unity builds off in that build dir
quiet.py build <build dir> [config] [-nounity] -full [-fresh]
quiet.py test <build dir> [config] -R <area> [ctest args ...]
quiet.py test <build dir> [config] -full [-noqueue] [ctest args ...]

One build or test run goes at a time on this machine; the rest queue (build_queue.py), full ones last.
-full is every target or every suite. A full build of source that already had one returns that result, from whichever
build dir it ran in; -fresh builds in this dir regardless. -noqueue starts a test run without waiting.
"""

import os
import re
import subprocess
import sys
import time

import build_queue

MAX_LINES = 40

BUILD_ERROR = re.compile(r"\berror\b|: fatal error|\bLNK\d{4}\b|^FAILED:|CMake Error|ninja: build stopped", re.I)
TEST_DETAIL = re.compile(r"ERROR:|FATAL|logged:|REQUIRE|CHECK|TEST CASE:|SUBCASE:|Exception|\*\*\*|values:|Timeout|Failed|SEGFAULT")
TEST_SUMMARY = re.compile(r"tests passed|The following tests FAILED|^\s*\d+ - .*\((Failed|Timeout|SEGFAULT|Exception|Not Run)|Total Test time")


def run(command, log_path):
    start = time.time()
    with open(log_path, "w", encoding="utf-8", errors="replace") as log:
        process = subprocess.Popen(command, stdout=log, stderr=subprocess.STDOUT)
        build_queue.running(process)
        process.wait()
    with open(log_path, encoding="utf-8", errors="replace") as log:
        lines = log.read().splitlines()
    return process.returncode, lines, time.time() - start


def shown(lines):
    seen = []
    for line in lines:
        line = line.rstrip()
        if line and line not in seen:
            seen.append(line)
    more = [f"... {len(seen) - MAX_LINES} more"] if len(seen) > MAX_LINES else []
    return seen[:MAX_LINES] + more


def emit(lines):
    for line in shown(lines):
        print(line)


def take(args, flag):
    """Whether `flag` was given, and the arguments without it."""
    return flag in args, [a for a in args if a != flag]


def unity_off(build_dir):
    try:
        with open(os.path.join(build_dir, "CMakeCache.txt"), encoding="utf-8", errors="replace") as cache:
            return "LILA_UNITY_BUILD:BOOL=OFF" in cache.read()
    except OSError:
        return False


def config_and_rest(args):
    if args and args[0] in ("Debug", "RelWithDebInfo", "Release"):
        return args[0], args[1:]
    return "RelWithDebInfo", args


def configure(build_dir, extra=()):
    if os.path.exists(os.path.join(build_dir, "CMakeCache.txt")):
        command = ["cmake", build_dir, *extra]
    else:
        command = ["cmake", "--preset", "windows", "-B", build_dir, *extra]
    os.makedirs(build_dir, exist_ok=True)
    code, lines, _ = run(command, os.path.join(build_dir, "last_configure.log"))
    if code != 0:
        emit(line for line in lines if BUILD_ERROR.search(line))
        print(f"configure FAILED, log {os.path.join(build_dir, 'last_configure.log')}")
    return code


def build(build_dir, args):
    full, args = take(args, "-full")
    fresh, args = take(args, "-fresh")
    nounity, args = take(args, "-nounity")
    config, targets = config_and_rest(args)
    if not full and (not targets or "all" in targets):
        print("Name the targets you touched, e.g. lila_ui lila_dock_tests. Every target needs -full: only for a release, a\n"
              "merge to main, or when Jared asks. The nightly builds everything else.")
        return 2
    if full and targets:
        print("-full builds every target; drop it or the target names.")
        return 2
    what = f"build {build_dir} {'everything' if full else ' '.join(targets)}"
    with build_queue.turn(what, full):
        if not full:
            return build_now(build_dir, config, targets, nounity)[0]
        kind = f"{config}{' nounity' if nounity or unity_off(build_dir) else ''}"
        state = build_queue.source_state()
        done = None if fresh else build_queue.finished_full_build(kind, state)
        if done and os.path.normcase(os.path.abspath(done["dir"])) != os.path.normcase(os.path.abspath(build_dir)):
            print("\n".join(done["summary"]))
            print(f"same source already built in {done['dir']} at {time.strftime('%H:%M', time.localtime(done['at']))}; "
                  "-fresh builds it here")
            return done["code"]
        code, summary = build_now(build_dir, config, targets, nounity)
        if summary:
            build_queue.record_full_build(kind, state, os.path.abspath(build_dir), code, summary)
        return code


def build_now(build_dir, config, targets, nounity):
    """The exit code and the printed lines, which are empty when the build never got past configuring."""
    if nounity:
        code = configure(build_dir, ["-DLILA_UNITY_BUILD=OFF"])
        if code != 0:
            return code, []
    elif not os.path.exists(os.path.join(build_dir, "CMakeCache.txt")):
        code = configure(build_dir)
        if code != 0:
            return code, []
    code = subprocess.run([sys.executable, os.path.join(os.path.dirname(__file__), "cmake_stamp.py"), build_dir]).returncode
    if code != 0:
        return code, []
    command = ["cmake", "--build", build_dir, "--config", config]
    for target in targets:
        command += ["--target", target]
    # Keep going past the first failure so one pass reports every broken file.
    command += ["--", "-k", "0"]
    log_path = os.path.join(build_dir, "last_build.log")
    code, lines, seconds = run(command, log_path)
    # MSVC's "warning C4100" and slangc's "warning[E30056]" with the "-->" location line after it.
    warned = [i for i, line in enumerate(lines) if re.search(r"\bwarning(\[[A-Z]+\d+\]| [A-Z]+\d+)", line)]
    if code == 0:
        summary = shown(lines[i].rstrip() + (" " + lines[i + 1].strip() if i + 1 < len(lines) and "-->" in lines[i + 1] else "") for i in warned)
        summary.append(f"build OK {seconds:.0f}s, {len(warned)} warnings")
    else:
        summary = shown(line for line in lines if BUILD_ERROR.search(line))
        summary.append(f"build FAILED {seconds:.0f}s, log {log_path}")
    print("\n".join(summary))
    return code, summary


# ctest arguments that pick suites. -E and -LE only leave some out, so they still make a full run.
PICKS_TESTS = re.compile(r"(-R|-L|-I|-N|--tests-regex|--label-regex|--tests-information|--rerun-failed|--show-only)(=|$)")


def test(build_dir, args):
    full, args = take(args, "-full")
    noqueue, args = take(args, "-noqueue")
    config, extra = config_and_rest(args)
    if not full and not any(PICKS_TESTS.match(a) for a in extra):
        print("Pick the suites for the area you touched with -R <area>. Every suite needs -full: only for a release, a large\n"
              "body of work about to be pushed, or when Jared asks. The nightly runs everything else.")
        return 2
    if noqueue:
        return test_now(build_dir, config, extra)
    # A hung suite would hold up every other session.
    if not any(a.startswith("--timeout") for a in extra):
        extra = ["--timeout", "1200"] + extra
    with build_queue.turn(f"test {build_dir} {' '.join(extra)}", full):
        return test_now(build_dir, config, extra)


def test_now(build_dir, config, extra):
    command = ["ctest", "--test-dir", build_dir, "-C", config, "-j", str(os.cpu_count() // 2), "--output-on-failure"] + extra
    log_path = os.path.join(build_dir, "last_test.log")
    code, lines, seconds = run(command, log_path)
    if code == 0:
        summary = next((line for line in lines if "tests passed" in line), "")
        print(f"tests OK {seconds:.0f}s {summary.strip()}")
        return 0
    emit(line for line in lines if TEST_DETAIL.search(line) or TEST_SUMMARY.search(line))
    print(f"tests FAILED {seconds:.0f}s, log {log_path}")
    return code


def main():
    if len(sys.argv) < 3 or sys.argv[1] not in ("build", "test"):
        print(__doc__.strip())
        return 2
    mode, build_dir, rest = sys.argv[1], sys.argv[2], sys.argv[3:]
    return build(build_dir, rest) if mode == "build" else test(build_dir, rest)


if __name__ == "__main__":
    sys.exit(main())
