"""Reconfigures a build dir when the CMake files changed since its last configure: cmake_stamp.py <build dir>

Ninja only reconfigures when a CMakeLists.txt is newer than build.ninja. An edit made while another configure was
running gets an older time than the build.ninja that configure writes, so it is never picked up. This compares
contents instead.
"""

import hashlib
import os
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TREES = ("cmake", "src", "extensions", "tests", "sdk")
TOP = ("CMakeLists.txt", "CMakePresets.json", "vcpkg.json")
STAMP = "lila_cmake_inputs.sha1"


def inputs_hash():
    h = hashlib.sha1()
    paths = [os.path.join(ROOT, name) for name in TOP]
    for tree in TREES:
        for folder, dirs, files in os.walk(os.path.join(ROOT, tree)):
            dirs.sort()
            paths += [os.path.join(folder, f) for f in sorted(files) if f == "CMakeLists.txt" or f.endswith(".cmake")]
    for path in paths:
        if os.path.isfile(path):
            h.update(os.path.relpath(path, ROOT).encode())
            with open(path, "rb") as f:
                h.update(f.read())
    return h.hexdigest()


def main():
    if len(sys.argv) != 2:
        print(__doc__.strip())
        return 2
    build_dir = sys.argv[1]
    if not os.path.exists(os.path.join(build_dir, "CMakeCache.txt")):
        return 0
    stamp = os.path.join(build_dir, STAMP)
    # Hashed before cmake reads the files, so an edit made during this configure still differs next time.
    now = inputs_hash()
    if os.path.exists(stamp) and open(stamp).read().strip() == now:
        return 0
    with open(os.path.join(build_dir, "last_configure.log"), "w", encoding="utf-8", errors="replace") as log:
        code = subprocess.run(["cmake", build_dir], stdout=log, stderr=subprocess.STDOUT).returncode
    if code != 0:
        print(f"configure FAILED, log {os.path.join(build_dir, 'last_configure.log')}")
        return code
    with open(stamp, "w") as f:
        f.write(now)
    return 0


if __name__ == "__main__":
    sys.exit(main())
