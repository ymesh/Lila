import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import _kit as kit  # noqa: E402
from maya import cmds  # noqa: E402


def imports(root):
    kit.add_path(root)
    import cmdx

    assert cmdx.createNode("transform").typeName == "transform"


def dag(root):
    import cmdx

    parent = cmdx.createNode("transform", name="parent")
    child = cmdx.createNode("transform", name="child", parent=parent)
    child["tx"] = 5
    assert child.parent() == parent
    parent["ty"] = 3
    kit.near(child.transform(cmdx.sWorld).translation(), (5, 3, 0)) if hasattr(child, "transform") else None


def connections(root):
    import cmdx

    a, b = cmdx.createNode("transform", name="a"), cmdx.createNode("transform", name="b")
    a["tx"] >> b["ty"]
    a["tx"] = 4
    assert b["ty"].read() == 4
    assert b["ty"].connection() == a


def own_tests(root):
    import types

    import unittest

    nose, tools = types.ModuleType("nose"), types.ModuleType("nose.tools")
    case = unittest.TestCase()
    tools.assert_equals, tools.assert_not_equals, tools.assert_raises = case.assertEqual, case.assertNotEqual, case.assertRaises
    tools.assert_is, tools.assert_is_not, tools.assert_almost_equals = case.assertIs, case.assertIsNot, case.assertAlmostEqual
    def with_setup(setup=None, teardown=None):
        def decorate(fn):
            def run():
                if setup:
                    setup()
                fn()

            run.__name__ = fn.__name__
            return run

        return decorate

    tools.with_setup = with_setup
    nose.tools = tools
    sys.modules["nose"], sys.modules["nose.tools"] = nose, tools
    import tests

    # Its tests count frames at Maya's default rate, which a studio's Lila preferences would set.
    kit.functions(tests, fresh=lambda: cmds.currentUnit(time="film"))


STEPS = [imports, dag, connections, own_tests]
