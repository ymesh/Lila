"""Machine-wide queue for builds and test runs: one runs at a time, targeted work goes before full builds.

State lives in %LOCALAPPDATA%\\Lila-build-queue (LILA_BUILD_QUEUE_DIR overrides it), shared by every checkout. A place in
the queue is an OS file lock, so it frees itself when its process exits.
"""

import ctypes
import json
import msvcrt
import os
import subprocess
import time
from contextlib import contextmanager
from ctypes import wintypes

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
QUEUE_DIR = os.environ.get("LILA_BUILD_QUEUE_DIR") or os.path.join(os.environ["LOCALAPPDATA"], "Lila-build-queue")
RUN_LOCK = os.path.join(QUEUE_DIR, "run.lock")
RUN_INFO = os.path.join(QUEUE_DIR, "running.json")
RESULTS = os.path.join(QUEUE_DIR, "full_builds.json")
POLL_SECONDS = 1.0
# A full build that has waited this long queues as targeted work, so a steady stream of small builds can't starve it.
PROMOTE_SECONDS = 30 * 60

SOURCES = ("src", "extensions", "sdk", "tests", "cmake", "resources", "third_party", "python", "ue", "tools",
           "CMakeLists.txt", "CMakePresets.json", "vcpkg.json")
# Written by every lila and lilabatch start.
GENERATED = {"python/lila/ops.pyi"}

kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
kernel32.OpenProcess.restype = wintypes.HANDLE
kernel32.OpenProcess.argtypes = (wintypes.DWORD, wintypes.BOOL, wintypes.DWORD)
kernel32.GetProcessTimes.argtypes = (wintypes.HANDLE,) + (ctypes.POINTER(wintypes.FILETIME),) * 4
kernel32.GetExitCodeProcess.argtypes = (wintypes.HANDLE, ctypes.POINTER(wintypes.DWORD))
kernel32.CloseHandle.argtypes = (wintypes.HANDLE,)


def process_started(pid):
    """Creation time of a running process, None once it has exited. With the pid it identifies a process for good."""
    handle = kernel32.OpenProcess(0x1000, False, pid)  # PROCESS_QUERY_LIMITED_INFORMATION
    if not handle:
        return None
    try:
        code = wintypes.DWORD()
        times = [wintypes.FILETIME() for _ in range(4)]
        if not kernel32.GetExitCodeProcess(handle, ctypes.byref(code)) or code.value != 259:  # STILL_ACTIVE
            return None
        if not kernel32.GetProcessTimes(handle, *(ctypes.byref(t) for t in times)):
            return None
        return (times[0].dwHighDateTime << 32) | times[0].dwLowDateTime
    finally:
        kernel32.CloseHandle(handle)


def try_lock(path):
    """The open, locked file, or None when another process holds it."""
    try:
        f = open(path, "a+b")
    except OSError:
        return None
    try:
        f.seek(0)
        msvcrt.locking(f.fileno(), msvcrt.LK_NBLCK, 1)
        return f
    except OSError:
        f.close()
        return None


def read_json(path, default):
    try:
        with open(path, encoding="utf-8") as f:
            return json.load(f)
    except (OSError, ValueError):
        return default


def write_json(path, value):
    temp = f"{path}.{os.getpid()}"
    with open(temp, "w", encoding="utf-8") as f:
        json.dump(value, f, indent=1)
    # A reader has the file open for an instant, and Windows refuses to replace an open file.
    for _ in range(50):
        try:
            os.replace(temp, path)
            return
        except OSError:
            time.sleep(0.05)
    os.remove(temp)


def live_tickets():
    """Names of the tickets whose process still waits; the ones left by dead processes are deleted."""
    names = []
    for name in os.listdir(QUEUE_DIR):
        if not name.endswith(".ticket"):
            continue
        path = os.path.join(QUEUE_DIR, name)
        abandoned = try_lock(path)
        if abandoned:
            abandoned.close()
            try:
                os.remove(path)
            except OSError:
                pass
        elif os.path.exists(path):
            names.append(name)
    return names


def order(name, now):
    priority, stamp, _ = name.split("-", 2)
    queued = int(stamp) / 1000
    return (0 if now - queued > PROMOTE_SECONDS else int(priority), queued, name)


def orphan(info):
    """True while the command of a killed runner is still going: its lock is free but the machine is not."""
    return bool(info.get("child")) and process_started(info["child"]) == info.get("childStarted")


def describe(info):
    if not info:
        return "another run"
    return f"{info['what']} (running {(time.time() - info['since']) / 60:.0f} min)"


@contextmanager
def turn(what, full):
    """Waits for this process's turn, then holds it. `full` work lets targeted work go first."""
    os.makedirs(QUEUE_DIR, exist_ok=True)
    queued = time.time()
    name = f"{int(full)}-{int(queued * 1000)}-{os.getpid()}.ticket"
    path = os.path.join(QUEUE_DIR, name)
    ticket = try_lock(path)
    # Another waiter tests the lock of every ticket it sees, and can hold a new one for an instant.
    while ticket is None:
        time.sleep(0.01)
        ticket = try_lock(path)
    held = None
    told = False
    try:
        while True:
            now = time.time()
            first = min(live_tickets() + [name], key=lambda n: order(n, now)) == name
            held = try_lock(RUN_LOCK) if first else None
            info = read_json(RUN_INFO, {})
            if held and not orphan(info):
                break
            if held:
                held.close()
                held = None
            if not told:
                print(f"queued behind {describe(info)}; starts by itself, no need to retry", flush=True)
                told = True
            time.sleep(POLL_SECONDS)
        write_json(RUN_INFO, {"what": what, "pid": os.getpid(), "since": time.time()})
    except BaseException:
        if held:
            held.close()
        raise
    finally:
        ticket.close()
        try:
            os.remove(path)
        except OSError:
            pass
    try:
        if told:
            print(f"started after {(time.time() - queued) / 60:.1f} min in the queue", flush=True)
        yield
    finally:
        write_json(RUN_INFO, {})
        held.close()


def running(process):
    """Records the command the current turn started, so a turn whose runner is killed lasts until the command ends."""
    info = read_json(RUN_INFO, {})
    if info.get("pid") == os.getpid():
        write_json(RUN_INFO, dict(info, child=process.pid, childStarted=process_started(process.pid)))


def source_state():
    """Changes whenever a file the build reads does: path, size and time of each one in this checkout."""
    import hashlib

    listed = subprocess.run(["git", "ls-files", "-z", "-co", "--exclude-standard", "--", *SOURCES], cwd=ROOT,
                            capture_output=True)
    if listed.returncode != 0:
        return None
    h = hashlib.sha1(ROOT.lower().encode())
    for name in sorted(set(listed.stdout.decode("utf-8", "replace").split("\0"))):
        if not name or name in GENERATED:
            continue
        try:
            s = os.stat(os.path.join(ROOT, name))
            h.update(f"{name}|{s.st_size}|{s.st_mtime_ns}\n".encode())
        except OSError:
            h.update(f"{name}|gone\n".encode())
    return h.hexdigest()


def finished_full_build(kind, state):
    """The record of a full build of exactly this source, whichever build dir it ran in."""
    record = read_json(RESULTS, {}).get(kind)
    return record if state and record and record["state"] == state else None


def record_full_build(kind, state, build_dir, code, summary):
    """Call while holding the turn. Skipped when the source moved during the build: the result fits neither version."""
    if state and source_state() == state:
        results = read_json(RESULTS, {})
        results[kind] = {"state": state, "dir": build_dir, "code": code, "summary": summary, "at": time.time()}
        write_json(RESULTS, results)
