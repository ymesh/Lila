import os
import sys

import _lila


# Object API names put in the interactive namespace beside the commands; they don't collide with any.
API_NAMES = ("Node", "node", "selected", "exists")


class _LogWriter:
    def __init__(self, level):
        self._level = level

    def write(self, text):
        if text:
            _lila.write(self._level, text)
        return len(text)

    def flush(self):
        pass

    def isatty(self):
        return False


def _add_site_dir():
    """The user's Lila site-packages (tools installed for scripts) goes last on sys.path, behind the bundled PySide6."""
    if sys.platform == "win32":
        base = os.environ.get("LOCALAPPDATA", "")
    else:
        base = os.environ.get("XDG_DATA_HOME") or os.path.expanduser("~/.local/share")
    site = os.path.join(base, "Lila", "site-packages")
    if os.path.isdir(site) and site not in sys.path:
        sys.path.append(site)


def boot():
    sys.stdout = _LogWriter(_lila.LOG_OUTPUT)
    sys.stderr = _LogWriter(_lila.LOG_ERROR)
    _add_site_dir()

    import lila  # noqa: F401  (registers lila in __main__ for the script editor)
    import __main__

    from . import usd

    usd._install_import_hook()

    __main__.lila = lila
    __main__.ops = lila.ops
    expose_commands()
    for name in API_NAMES:
        setattr(__main__, name, getattr(lila, name))

    _install_maya()
    _run_user_setup()
    try:
        from . import _stubgen

        _stubgen.write()
    except Exception as e:
        # Stubs only help editors, so a failure must not stop startup, but it has to show.
        _lila.write(_lila.LOG_WARNING, f"python stubs not written: {type(e).__name__}: {e}\n")


def _install_maya():
    """What Maya tools expect before they import maya: PySide2's name and Maya's path variables."""
    if not hasattr(_lila, "maya"):
        return
    for name in ("MAYA_SCRIPT_PATH", "MAYA_MODULE_PATH", "MAYA_PLUG_IN_PATH"):
        os.environ.setdefault(name, "")
    # Maya's user and install folders, as internalVar -userAppDir and -mayaInstallDir give them.
    os.environ.setdefault("MAYA_APP_DIR", os.path.join(os.environ.get("LILA_CONFIG_DIR") or _config_dir(), "maya").replace("\\", "/"))
    os.environ.setdefault("MAYA_LOCATION", os.path.dirname(sys.executable).replace("\\", "/"))
    scripts = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "maya", "scripts").replace("\\", "/")
    os.environ["MAYA_SCRIPT_PATH"] = os.pathsep.join(p for p in (os.environ["MAYA_SCRIPT_PATH"], scripts) if p)
    from maya import _modules, _pyside2

    _modules.load()
    _pyside2.install()


def script_dirs():
    """The scripts/ folders startup scripts run from, in order: each studio folder (the most general first), the user config
    dir, then the open workspace's .lila/."""
    roots = list(reversed(getattr(_lila, "studio_dirs", lambda: [])()))
    roots.append(os.environ.get("LILA_CONFIG_DIR") or _config_dir())
    ws = _lila.workspace()
    if ws:
        roots.append(os.path.join(ws, ".lila"))
    return [os.path.join(root, "scripts") for root in roots]


def _run_scripts(file_name):
    from . import _runner

    for folder in script_dirs():
        path = os.path.join(folder, file_name)
        if os.path.isfile(path):
            print(f"Running {path}")
            _runner.run_file(path)


def _run_user_setup():
    """userSetup.py from every script folder, at Python boot: before extensions load and before the window exists. Then Maya's,
    from its modules and script paths."""
    _run_scripts("userSetup.py")
    if hasattr(_lila, "maya"):
        from maya import _modules

        _modules.run_user_setup(skip=[os.path.join(folder, "userSetup.py") for folder in script_dirs()])


def run_user_ready():
    """userReady.py from every script folder, once the window, its layout and the extensions are ready. Lila calls it
    after the startupComplete event."""
    _run_scripts("userReady.py")


def _config_dir():
    if sys.platform == "win32":
        return os.path.join(os.environ.get("APPDATA", ""), "Lila")
    if sys.platform == "darwin":
        return os.path.expanduser("~/Library/Application Support/Lila")
    return os.path.join(os.environ.get("XDG_CONFIG_HOME") or os.path.expanduser("~/.config"), "Lila")


def expose_commands():
    """Every command as a bare name in the interactive namespace: parent(), ls(sl=True).

    Python builtins always win, so a command that shares a builtin's name stays reachable only as ops.<name>.
    Called again after extensions add commands.
    """
    import builtins

    import __main__
    from . import ops

    for name in ops.__all__:
        if not hasattr(builtins, name):
            setattr(__main__, name, getattr(ops, name))
