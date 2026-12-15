"""Scenes with loops between nodes: everything that walks the graph has to end. CTest's timeout is the check."""

import os
import sys
import tempfile
import unittest

import _lila

from maya import cmds


def lila(name, /, *args, **kw):
    if args:
        kw["args"] = list(args)
    return _lila.execute(name, kw)


def looped():
    """A control driving its own channels: directly, through a node, through keys, and through its child and a mesh."""
    cmds.file(new=True, force=True)
    cmds.circle(name="ctl", constructionHistory=False)
    cmds.addAttr("ctl", longName="ik", attributeType="double", keyable=True)
    cmds.addAttr("ctl", longName="fk", attributeType="double", keyable=True)
    cmds.createNode("reverse", name="rev")
    cmds.connectAttr("ctl.ik", "rev.inputX")
    cmds.connectAttr("rev.outputX", "ctl.fk")
    cmds.connectAttr("ctl.tx", "ctl.ty")
    for at, v in ((0, 0), (10, 5)):
        cmds.setDrivenKeyframe("ctl.tz", currentDriver="ctl.tx", driverValue=at, value=v)
    cmds.polyCube(name="box")
    cmds.parent("box", "ctl")
    cmds.addAttr("box", longName="amount", attributeType="double")
    cmds.connectAttr("box.amount", "ctl.rx")
    cmds.select(clear=True)
    cmds.joint(name="a", position=(0, 0, 0))
    cmds.joint(name="b", position=(0, 4, 0))
    cmds.polyCylinder(name="body", height=4)
    cmds.skinCluster("a", "b", "body", toSelectedBones=True, name="sk")
    cmds.connectAttr("ctl.rx", "a.rz")
    cmds.addAttr("a", longName="back", attributeType="double")
    cmds.connectAttr("a.back", "ctl.ry")
    cmds.setKeyframe("ctl", attribute="sx", time=1, value=1)
    cmds.setKeyframe("ctl", attribute="sx", time=10, value=2)


class Loops(unittest.TestCase):
    def setUp(self):
        looped()

    def holds(self):
        cmds.setAttr("ctl.ik", 0.25)
        self.assertAlmostEqual(cmds.getAttr("ctl.fk"), 0.75)
        cmds.setAttr("ctl.tx", 4)
        self.assertEqual(cmds.getAttr("ctl.ty"), 4)
        cmds.setAttr("box.amount", 30)
        self.assertEqual(cmds.getAttr("ctl.rx"), 30)

    def test_values(self):
        self.holds()

    def test_undo_redo(self):
        self.holds()
        for _ in range(20):
            lila("undo")
        for _ in range(20):
            lila("redo")
        self.holds()

    def test_save_load(self):
        path = os.path.join(tempfile.mkdtemp(), "loops.lila")
        cmds.file(rename=path)
        cmds.file(save=True)
        cmds.file(path, open=True, force=True)
        self.holds()

    def test_duplicate_delete(self):
        copy = cmds.duplicate("ctl")[0]
        cmds.delete(copy)
        cmds.delete("ctl")
        cmds.undo()
        self.holds()

    def test_real_cycles_still_refused(self):
        with self.assertRaises(RuntimeError):
            cmds.connectAttr("ctl.ty", "ctl.tx")
        with self.assertRaises(RuntimeError):
            cmds.connectAttr("rev.outputX", "ctl.ik")
        self.holds()

    def test_lila_refuses_loops(self):
        lila("createNode", "transform", name="p")
        with self.assertRaises(_lila.CommandError):
            lila("connectAttr", "p.translateX", "p.translateY")

    def test_playback(self):
        for cached in (True, False):
            lila("cachedPlayback", state=cached) if cached else None
            for _ in range(2):
                for f in range(1, 11):
                    cmds.currentTime(f)
        self.holds()

    def test_bake(self):
        cmds.bakeResults("ctl", time=(1, 10), attribute=["sx", "ty", "fk"])
        self.assertEqual(cmds.keyframe("ctl.ty", query=True, keyframeCount=True), 10)

    def test_commands(self):
        out = tempfile.mkdtemp()
        calls = [("exportFbx", [out + "/a.fbx"], {}), ("exportGltf", [out + "/a.gltf"], {}), ("exportCollada", [out + "/a.dae"], {}),
                 ("exportObj", [out + "/a.obj"], {}), ("exportUsd", [out + "/a.usda"], {}), ("exportAlembic", [out + "/a.abc"], {}),
                 ("sceneGraphInfo", [], {}), ("listIssues", [], {}), ("listAnimLayers", [], {}), ("createTake", [], {"name": "t"}),
                 ("drivenChannels", [], {}), ("listSpaces", ["ctl"], {}), ("sceneInfo", [], {}), ("freezeTransforms", ["box"], {}),
                 ("createAnimLayer", ["ctl"], {"name": "layer"}), ("parentConstraint", ["b", "ctl"], {}), ("addSpace", ["ctl", "b"], {}),
                 ("addSpace", ["ctl", "box"], {}), ("orientPivot", ["ctl"], {}), ("relocateScene", [], {}), ("displayOrigin", [], {}),
                 ("convertRotationCurves", ["ctl"], {}), ("expression", ["b.tx"], {"string": "ctl.ty * 2"}), ("bakeModifierStack", ["body"], {}),
                 ("duplicate", ["a"], {}), ("instance", ["box"], {}), ("makeUnique", ["box"], {}), ("group", ["ctl"], {}), ("gameExport", [], {}),
                 ("mirrorJoints", ["a"], {}), ("deleteTake", ["t"], {})]
        refused = []
        for name, args, flags in calls:
            print(" ", name, flush=True)
            looped()
            try:
                lila(name, *args, **flags)
            except RuntimeError as e:
                refused.append(f"{name}: {e}")
            cmds.getAttr("ctl.fk") if cmds.objExists("ctl.fk") else None
        print("refused:", *refused, sep="\n  ", flush=True)


result = unittest.TextTestRunner(stream=sys.stdout).run(unittest.defaultTestLoader.loadTestsFromTestCase(Loops))
if not result.wasSuccessful():
    raise SystemExit(1)
