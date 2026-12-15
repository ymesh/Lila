"""Loads the maya package for the OpenMaya tests: in plain python over a stub _lila (no scene), in lilabatch over the real one.

    python tests/mayacompat/om_harness.py            the tests that need no scene
    lilabatch -b tests/mayacompat/om_harness.py      all of them
"""

import os
import sys
import types
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
PYTHON = os.path.join(os.path.dirname(os.path.dirname(HERE)), "python")


def load():
    """True with a scene behind it."""
    if PYTHON not in sys.path:
        sys.path.insert(0, PYTHON)
    try:
        import _lila

        if not getattr(_lila, "stub", False):
            return hasattr(_lila, "maya")
    except ImportError:
        pass
    if "_lila" not in sys.modules:
        lila, api = types.ModuleType("_lila"), types.ModuleType("_lila.maya")

        class Unsupported(RuntimeError):
            pass

        units = {"linear": "cm", "angle": "deg", "time": "film"}

        def execute(name, args, flags):
            if name == "currentUnit":
                for k in units:
                    if flags.get("query") and flags.get(k):
                        return units[k]
                units.update(flags)
                return None
            raise Unsupported(name)

        api.Unsupported, api.execute = Unsupported, execute
        api.noted = []
        api.note_unsupported = api.noted.append
        api.has = lambda name: name == "currentUnit"
        api.commands = dict
        api.register = lambda *a: None
        lila.maya, lila.stub = api, True
        lila.written = []
        lila.write = lambda level, text: lila.written.append((level, text))
        sys.modules["_lila"] = lila
    return False


SCENE = load()
if not SCENE:
    # The UI commands need Qt and a scene; the tests without one have neither.
    cmds = types.ModuleType("maya.cmds")
    import _lila

    cmds.currentUnit = lambda **flags: _lila.maya.execute("currentUnit", (), flags)
    sys.modules["maya.cmds"] = cmds
import maya  # noqa: E402

if not SCENE:
    maya.cmds = cmds


def run():
    suite = unittest.defaultTestLoader.discover(HERE, pattern="test_om*.py", top_level_dir=HERE)
    result = unittest.TextTestRunner(verbosity=1, stream=sys.stdout).run(suite)
    return 0 if result.wasSuccessful() else 1


if __name__ == "__main__":
    sys.modules.setdefault("om_harness", sys.modules["__main__"])
    code = run()
    sys.stdout.flush()
    os._exit(code)
