import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import _kit as kit  # noqa: E402
from maya import cmds  # noqa: E402


def imports(root):
    import types

    # AYON's own packages come from its server install; these are the names the host imports from them.
    class Meta(type):
        def __getattr__(cls, name):
            if name.startswith("__"):
                raise AttributeError(name)
            if name[0].isupper():
                return Meta(name, (), {})
            return lambda *a, **k: __import__("logging").getLogger("ayon")

    class Any(types.ModuleType):
        def __getattr__(self, name):
            if name.startswith("__"):
                raise AttributeError(name)
            value = Meta(name, (), {"__init__": lambda self, *a, **k: None})
            setattr(self, name, value)
            return value

    class Finder:
        @staticmethod
        def find_spec(name, path=None, target=None):
            import importlib.machinery

            if name.split(".")[0] in ("ayon_core", "ayon_api", "ayon_server", "capture"):
                return importlib.machinery.ModuleSpec(name, Finder, is_package=True)

        @staticmethod
        def create_module(spec):
            return Any(spec.name)

        @staticmethod
        def exec_module(module):
            pass

    sys.meta_path.append(Finder)
    kit.add_path(root, "client")
    import ayon_maya.api.lib  # noqa: F401


def lib(root):
    from ayon_maya.api import lib

    cube = cmds.polyCube(name="cube", constructionHistory=False)[0]
    with lib.maintained_selection():
        cmds.select(clear=True)
    with lib.suspended_refresh():
        pass
    assert lib.get_id(cube) is None
    lib.set_id(cube, "asset:0001", overwrite=True)
    assert lib.get_id(cube) == "asset:0001"
    data = {"a": 1, "b": "text", "c": 2.5, "d": True}
    node = cmds.createNode("objectSet", name="inst")
    lib.imprint(node, data)
    assert cmds.getAttr(node + ".b") == "text" and cmds.getAttr(node + ".a") == 1
    assert lib.read(node)["c"] == 2.5
    with lib.undo_chunk() if hasattr(lib, "undo_chunk") else lib.maintained_selection():
        pass


def values(root):
    from ayon_maya.api import lib

    cube = cmds.polyCube(name="cube")[0]
    with lib.attribute_values({cube + ".translateX": 4.0}):
        assert cmds.getAttr(cube + ".translateX") == 4.0
    assert cmds.getAttr(cube + ".translateX") == 0.0
    assert lib.unique_namespace("test") is not None
    assert lib.get_highest_in_hierarchy([cube] + cmds.listRelatives(cube, fullPath=True)) is not None


STEPS = [imports, lib, values]
