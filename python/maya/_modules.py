"""Maya modules (.mod files) and Maya's userSetup scripts, as Maya loads them at startup.

Each entry in a module file names the module, its version and its folder, with optional Maya version and platform
conditions. The lines under it set folders for scripts, plug-ins and icons, and set or extend environment variables,
where := and +:= take a path relative to the module's folder.
"""

import glob
import os
import sys

import _lila

VERSION = "2024"
PLATFORM = {"win32": "win64", "darwin": "mac"}.get(sys.platform, "linux")
_FOLDERS = {"scripts": "MAYA_SCRIPT_PATH", "plug-ins": "MAYA_PLUG_IN_PATH", "icons": "XBMLANGPATH", "presets": "MAYA_PRESET_PATH"}
loaded = []


def _norm(path):
    return os.path.normpath(path).replace("\\", "/")


def _prepend(var, value):
    parts = [p for p in os.environ.get(var, "").split(os.pathsep) if p]
    if value not in parts:
        os.environ[var] = os.pathsep.join([value] + parts)


def _append(var, value):
    parts = [p for p in os.environ.get(var, "").split(os.pathsep) if p]
    if value not in parts:
        os.environ[var] = os.pathsep.join(parts + [value])


def module_dirs():
    """The folders .mod files are read from, in Maya's order."""
    app = os.environ.get("MAYA_APP_DIR", "")
    out = [p for p in os.environ.get("MAYA_MODULE_PATH", "").split(os.pathsep) if p]
    if app:
        out += [os.path.join(app, VERSION, "modules"), os.path.join(app, "modules")]
    out.append(os.path.join(os.environ.get("MAYA_LOCATION", ""), "modules"))
    return [_norm(p) for p in dict.fromkeys(out)]


def _entries(path):
    """[(name, root, lines)] of the entries in a module file that apply to this Maya version and platform."""
    out, current = [], None
    with open(path, encoding="utf-8", errors="replace") as f:
        for raw in f:
            line = raw.strip()
            if not line or line.startswith("//") or line.startswith("#"):
                continue
            if line[0] in "+-":
                current = None
                words = line[1:].split()
                conditions = [w for w in words if ":" in w and w.split(":")[0].isupper()]
                rest = [w for w in words if w not in conditions]
                if line[0] == "-" or len(rest) < 3:
                    continue
                wants = dict(w.split(":", 1) for w in conditions)
                if wants.get("MAYAVERSION", VERSION) != VERSION or wants.get("PLATFORM", PLATFORM) != PLATFORM:
                    continue
                name, root = rest[0], " ".join(rest[2:])
                root = _norm(root if os.path.isabs(root) else os.path.join(os.path.dirname(path), root))
                if not os.path.isdir(root) or any(n == name for n, _, _ in out):
                    continue
                current = (name, root, [])
                out.append(current)
            elif current is not None:
                current[2].append(line)
    return out


def _apply(name, root, lines):
    folders = {}
    for line in lines:
        if ":" in line.split("=")[0] and not any(op in line for op in ("=", "+=")):
            key, _, value = line.partition(":")
            if key.strip() in _FOLDERS:
                folders[key.strip()] = value.strip()
            continue
        for op in ("+:=", ":=", "+=", "="):
            var, found, value = line.partition(op)
            if found:
                var, value = var.strip(), value.strip()
                if ":" in op:
                    value = _norm(os.path.join(root, value))
                if op.startswith("+"):
                    _append(var, value)
                else:
                    os.environ[var] = value
                if var == "PYTHONPATH" and value not in sys.path:
                    sys.path.append(value)
                break
    for folder, var in _FOLDERS.items():
        path = _norm(os.path.join(root, folders.get(folder, folder)))
        if os.path.isdir(path):
            _prepend(var, path)
            if folder == "scripts" and path not in sys.path:
                sys.path.append(path)
    loaded.append((name, root))


def load():
    """Reads every module file and applies the entries for this Maya version and platform."""
    for folder in module_dirs():
        for path in sorted(glob.glob(os.path.join(folder, "*.mod"))):
            try:
                for name, root, lines in _entries(path):
                    if not any(n == name for n, _ in loaded):
                        _apply(name, root, lines)
            except OSError as e:
                print(f"Maya module {path}: {e}", file=sys.stderr)
    app = os.environ.get("MAYA_APP_DIR", "")
    for scripts in (os.path.join(app, VERSION, "scripts"), os.path.join(app, "scripts")) if app else ():
        if os.path.isdir(scripts):
            _append("MAYA_SCRIPT_PATH", _norm(scripts))
            if _norm(scripts) not in sys.path:
                sys.path.append(_norm(scripts))


def run_user_setup(skip=()):
    """Every userSetup.py on sys.path and the first userSetup.mel on MAYA_SCRIPT_PATH, as Maya runs them."""
    from lila import _runner

    done = {_norm(os.path.realpath(p)) for p in skip}
    for folder in list(sys.path):
        path = _norm(os.path.realpath(os.path.join(folder or ".", "userSetup.py")))
        if os.path.isfile(path) and path not in done:
            done.add(path)
            print(f"Running {path}")
            _runner.run_file(path)
    for folder in os.environ.get("MAYA_SCRIPT_PATH", "").split(os.pathsep):
        path = os.path.join(folder, "userSetup.mel")
        if folder and os.path.isfile(path):
            print(f"Running {_norm(path)}")
            try:
                _lila.maya.mel_source(_norm(path))
            except RuntimeError as e:
                print(f"userSetup.mel: {e}", file=sys.stderr)
            break
