"""maya.cmds in lilabatch: expectations from Maya's public documentation and how corpus tools use each call."""

import json
import math
import os
import sys
import tempfile
import unittest

import maya
from maya import cmds, mel


class Case(unittest.TestCase):
    def setUp(self):
        cmds.file(new=True, force=True)

    def near(self, a, b, places=5):
        a = list(a[0]) if isinstance(a, list) and a and isinstance(a[0], tuple) else list(a)
        for x, y in zip(a, b):
            self.assertAlmostEqual(x, y, places)

    def world(self, n):
        return cmds.xform(n, query=True, worldSpace=True, translation=True)


class Names(Case):
    def test_virtual_shape(self):
        self.assertEqual(cmds.polyCube(name="box"), ["box", "polyCube1"])
        self.assertEqual(cmds.listRelatives("box", shapes=True, fullPath=True), ["|box|boxShape"])
        self.assertEqual((cmds.nodeType("box"), cmds.nodeType("boxShape")), ("transform", "mesh"))
        self.assertEqual(cmds.listRelatives("boxShape", parent=True), ["box"])

    def test_shape_follows_rename(self):
        cmds.polyCube()
        self.assertEqual(cmds.listRelatives("pCube1", shapes=True), ["pCubeShape1"])
        cmds.rename("pCube1", "a")
        self.assertEqual(cmds.listRelatives("a", shapes=True), ["aShape"])
        cmds.rename("aShape", "other")
        cmds.rename("a", "b")
        self.assertEqual(cmds.listRelatives("b", shapes=True), ["other"])

    def test_paths(self):
        for p in ("x", "y"):
            cmds.createNode("transform", name=p)
            cmds.createNode("transform", name="same", parent=p)
        self.assertEqual(cmds.ls("same"), ["x|same", "y|same"])
        self.assertEqual(cmds.ls("x|same", long=True), ["|x|same"])
        with self.assertRaisesRegex(RuntimeError, "More than one object matches name"):
            cmds.getAttr("same.tx")
        with self.assertRaisesRegex(RuntimeError, "No object matches name"):
            cmds.getAttr("nothing.tx")

    def test_wildcards(self):
        for n in ("a_ctl", "b_ctl", "ns:c_ctl"):
            cmds.createNode("transform", name=n)
        self.assertEqual(cmds.ls("*_ctl"), ["a_ctl", "b_ctl"])
        self.assertEqual(cmds.ls("*:*_ctl"), ["ns:c_ctl"])
        self.assertEqual(sorted(cmds.ls("*_ctl", recursive=True)), ["a_ctl", "b_ctl", "ns:c_ctl"])

    def test_numbering(self):
        self.assertEqual([cmds.createNode("transform", name="n#") for _ in range(3)], ["n1", "n2", "n3"])
        self.assertEqual(cmds.group(empty=True), "null1")

    def test_types(self):
        cmds.createNode("joint", name="j")
        self.assertEqual(cmds.ls(type="transform"), ["j"])
        self.assertEqual(cmds.ls(exactType="transform"), [])
        self.assertTrue(cmds.objectType("j", isAType="dagNode"))
        with self.assertRaisesRegex(RuntimeError, "node type 'hairSystem'"):
            cmds.createNode("hairSystem")

    def test_returns_none_or_list(self):
        cmds.createNode("transform", name="t")
        self.assertIsNone(cmds.listRelatives("t", children=True))
        self.assertIsNone(cmds.listConnections("t"))
        self.assertEqual(cmds.ls("nothing"), [])


class Shapes(Case):
    def test_parent_shape(self):
        cmds.circle(name="a", constructionHistory=False)
        cmds.circle(name="b", constructionHistory=False)
        cmds.setAttr("b.t", 1, 2, 3)
        cmds.parent("bShape", "a", shape=True, relative=True)
        self.assertEqual(sorted(cmds.listRelatives("a", shapes=True)), ["aShape", "bShape"])
        self.assertIsNone(cmds.listRelatives("b", shapes=True))
        self.near(cmds.getAttr("b.t"), (1, 2, 3))
        cmds.undo()
        self.assertEqual(cmds.listRelatives("b", shapes=True), ["bShape"])

    def test_create_shape_under_parent(self):
        cmds.createNode("transform", name="t")
        s = cmds.createNode("nurbsCurve", parent="t")
        self.assertEqual(cmds.listRelatives("t", shapes=True), [s])
        cmds.setAttr(s + ".cc", 1, 1, 0, False, 3, [0, 1], 2, 2, (0, 0, 0), (1, 0, 0), type="nurbsCurve")
        self.assertEqual(cmds.getAttr(s + ".spans"), 1)

    def test_hidden_shape_leaves_transform(self):
        cmds.polyCube(name="a")
        cmds.polyCube(name="b")
        cmds.parent("b", "a")
        cmds.setAttr("aShape.visibility", False)
        self.assertTrue(cmds.getAttr("a.visibility"))
        self.assertFalse(cmds.getAttr("aShape.visibility"))
        self.assertEqual(cmds.listRelatives("a", children=True, type="transform"), ["b"])


class Attributes(Case):
    def setUp(self):
        super().setUp()
        cmds.createNode("transform", name="t")

    def test_values(self):
        cmds.setAttr("t.translate", 1, 2, 3)
        self.assertEqual(cmds.getAttr("t.translate"), [(1.0, 2.0, 3.0)])
        self.assertEqual(cmds.getAttr("t.ty"), 2.0)
        self.assertEqual(cmds.getAttr("t.tx", type=True), "doubleLinear")
        self.assertEqual(cmds.getAttr("t.rx", type=True), "doubleAngle")
        self.assertEqual(len(cmds.getAttr("t.worldMatrix[0]")), 16)
        self.assertEqual(cmds.getAttr("t.worldMatrix[0]")[12:15], [1, 2, 3])
        self.assertEqual(cmds.getAttr("t.worldInverseMatrix[0]")[12:15], [-1, -2, -3])

    def test_add(self):
        cmds.addAttr("t", longName="num", shortName="nm", attributeType="double", defaultValue=2, minValue=0, keyable=True)
        cmds.addAttr("t", longName="txt", dataType="string")
        cmds.addAttr("t", longName="pick", attributeType="enum", enumName="a:b:c")
        self.assertEqual(cmds.listAttr("t", userDefined=True), ["num", "txt", "pick"])
        self.assertEqual(cmds.getAttr("t.nm"), 2)
        cmds.setAttr("t.txt", "hello", type="string")
        self.assertEqual(cmds.getAttr("t.txt"), "hello")
        cmds.setAttr("t.pick", 1)
        self.assertEqual(cmds.getAttr("t.pick", asString=True), "b")
        self.assertEqual(cmds.attributeQuery("pick", node="t", listEnum=True), ["a:b:c"])
        self.assertEqual(cmds.addAttr("t.num", query=True, minValue=True), 0)
        cmds.deleteAttr("t.num")
        self.assertFalse(cmds.attributeQuery("num", node="t", exists=True))
        with self.assertRaises(RuntimeError):
            cmds.deleteAttr("t.translateX")

    def test_compound(self):
        cmds.addAttr("t", longName="vec", attributeType="double3")
        for a in "XYZ":
            cmds.addAttr("t", longName="vec" + a, attributeType="double", parent="vec")
        cmds.setAttr("t.vec", 1, 2, 3, type="double3")
        self.assertEqual(cmds.getAttr("t.vecY"), 2)
        self.assertEqual(cmds.attributeQuery("vec", node="t", listChildren=True), ["vecX", "vecY", "vecZ"])

    def test_lock(self):
        cmds.setAttr("t.tx", lock=True)
        self.assertTrue(cmds.getAttr("t.tx", lock=True))
        with self.assertRaisesRegex(RuntimeError, "locked or connected"):
            cmds.setAttr("t.tx", 1)

    def test_keyable(self):
        cmds.setAttr("t.v", keyable=False, channelBox=False)
        self.assertNotIn("visibility", cmds.listAttr("t", keyable=True))

    def test_unsupported_is_named(self):
        with self.assertRaisesRegex(maya.LilaUnsupportedError, "cmds.ls: flag 'live'.*Request Feature"):
            cmds.ls(live=True)
        self.assertFalse(hasattr(cmds, "noSuchCommand"))


class Connections(Case):
    def setUp(self):
        super().setUp()
        for n in "abc":
            cmds.createNode("transform", name=n)

    def test_connect(self):
        cmds.connectAttr("a.tx", "b.ty")
        cmds.setAttr("a.tx", 4)
        self.assertEqual(cmds.getAttr("b.ty"), 4)
        self.assertEqual(cmds.listConnections("b.ty", plugs=True), ["a.translateX"])
        self.assertEqual(cmds.listConnections("a", connections=True, plugs=True), ["a.translateX", "b.translateY"])
        self.assertTrue(cmds.isConnected("a.tx", "b.ty"))
        with self.assertRaisesRegex(RuntimeError, "already has an incoming"):
            cmds.connectAttr("c.tx", "b.ty")
        cmds.connectAttr("c.tx", "b.ty", force=True)
        cmds.disconnectAttr("c.tx", "b.ty")
        self.assertFalse(cmds.isConnected("c.tx", "b.ty"))

    def test_message(self):
        cmds.addAttr("a", longName="link", attributeType="message")
        cmds.addAttr("a", longName="many", attributeType="message", multi=True)
        cmds.connectAttr("b.message", "a.link")
        cmds.connectAttr("b.message", "a.many", nextAvailable=True)
        cmds.connectAttr("c.message", "a.many", nextAvailable=True)
        self.assertEqual(cmds.listConnections("a.link"), ["b"])
        self.assertEqual(cmds.listConnections("a.many"), ["b", "c"])
        cmds.rename("b", "renamed")
        self.assertEqual(cmds.listConnections("a.link"), ["renamed"])

    def test_array_component(self):
        cmds.createNode("plusMinusAverage", name="pma")
        cmds.connectAttr("a.tx", "pma.input3D[0].input3Dx")
        cmds.setAttr("pma.input3D[1].input3Dx", 5)
        cmds.setAttr("a.tx", 2)
        self.assertEqual(cmds.getAttr("pma.output3Dx"), 7)
        self.assertEqual(cmds.listConnections("pma.input3D[0].input3Dx", plugs=True), ["a.translateX"])

    def test_inverse_matrix(self):
        cmds.createNode("multMatrix", name="mm")
        cmds.connectAttr("a.worldMatrix[0]", "mm.matrixIn[0]")
        cmds.connectAttr("a.worldInverseMatrix[0]", "mm.matrixIn[1]")
        cmds.setAttr("a.t", 1, 2, 3)
        self.near(cmds.getAttr("mm.matrixSum")[12:15], (0, 0, 0))
        self.assertEqual(cmds.listConnections("mm.matrixIn[1]", plugs=True), ["a.worldInverseMatrix[0]"])
        self.assertEqual(cmds.ls(type="inverseMatrix"), [])

    def test_loops(self):
        cmds.connectAttr("a.tx", "a.ty")
        cmds.setAttr("a.tx", 3)
        self.assertEqual(cmds.getAttr("a.ty"), 3)
        cmds.createNode("multiplyDivide", name="md")
        cmds.setAttr("md.input2X", 2)
        cmds.connectAttr("b.tx", "md.input1X")
        cmds.connectAttr("md.outputX", "b.ty")
        cmds.setAttr("b.tx", 5)
        self.assertEqual(cmds.getAttr("b.ty"), 10)
        cmds.undoInfo(openChunk=True)
        cmds.disconnectAttr("md.outputX", "b.ty")
        cmds.undoInfo(closeChunk=True)
        cmds.undo()
        cmds.setAttr("b.tx", 1)
        self.assertEqual(cmds.getAttr("b.ty"), 2)
        with self.assertRaises(RuntimeError):
            cmds.connectAttr("b.ty", "b.tx")

    def test_parent_inverse_follows_reparent(self):
        cmds.createNode("multMatrix", name="mm")
        cmds.connectAttr("b.parentInverseMatrix[0]", "mm.matrixIn[0]")
        cmds.setAttr("a.tx", 4)
        cmds.parent("b", "a")
        self.near(cmds.getAttr("mm.matrixSum")[12:15], (-4, 0, 0))

    def test_save_and_load(self):
        cmds.addAttr("a", longName="link", attributeType="message")
        cmds.connectAttr("b.message", "a.link")
        cmds.connectAttr("a.tx", "a.ty")
        cmds.circle(name="ctl", constructionHistory=False)
        cmds.rename("ctlShape", "named")
        path = os.path.join(tempfile.mkdtemp(), "scene.lila").replace("\\", "/")
        cmds.file(rename=path)
        cmds.file(save=True)
        cmds.file(new=True, force=True)
        cmds.file(path, open=True, force=True)
        self.assertEqual(cmds.listConnections("a.link"), ["b"])
        self.assertEqual(cmds.listRelatives("ctl", shapes=True), ["named"])
        cmds.setAttr("a.tx", 2)
        self.assertEqual(cmds.getAttr("a.ty"), 2)


class Transforms(Case):
    def test_xform(self):
        cmds.createNode("transform", name="p")
        cmds.createNode("transform", name="c", parent="p")
        cmds.setAttr("p.t", 10, 0, 0)
        cmds.setAttr("p.ry", 90)
        cmds.xform("c", worldSpace=True, translation=(1, 2, 3))
        self.near(self.world("c"), (1, 2, 3))
        self.near(cmds.getAttr("c.t"), (-3, 2, -9))
        cmds.xform("c", worldSpace=True, rotation=(0, 0, 0))
        self.near(cmds.getAttr("c.r"), (0, -90, 0))

    def test_move_rotate_scale(self):
        cmds.polyCube(name="a")
        cmds.move(1, 2, 3, "a")
        cmds.move(1, 0, 0, "a", relative=True)
        self.near(cmds.getAttr("a.t"), (2, 2, 3))
        cmds.rotate(0, 45, 0, "a")
        cmds.scale(2, 2, 2, "a")
        self.near(cmds.getAttr("a.r"), (0, 45, 0))
        self.near(cmds.getAttr("a.s"), (2, 2, 2))
        cmds.move(0, 1, 0, "a.vtx[0]", relative=True, objectSpace=True)
        self.near(cmds.pointPosition("a.vtx[0]", local=True), (-0.5, 0.5, 0.5))

    def test_freeze(self):
        cmds.polyCube(name="a")
        before = cmds.pointPosition("a.vtx[3]")
        cmds.setAttr("a.t", 1, 1, 1)
        cmds.makeIdentity("a", apply=True, translate=True, rotate=True, scale=True)
        self.near(cmds.getAttr("a.t"), (0, 0, 0))
        self.near(cmds.pointPosition("a.vtx[3]"), [v + 1 for v in before])
        self.near(cmds.xform("a", query=True, worldSpace=True, rotatePivot=True), (1, 1, 1))

    def test_freeze_joint(self):
        cmds.joint(name="j", position=(0, 0, 0))
        cmds.setAttr("j.r", 10, 20, 30)
        m = cmds.getAttr("j.worldMatrix[0]")
        cmds.makeIdentity("j", apply=True, rotate=True)
        self.near(cmds.getAttr("j.r"), (0, 0, 0))
        self.near(cmds.getAttr("j.worldMatrix[0]"), m)

    def test_group_parent(self):
        cmds.polyCube(name="a")
        cmds.setAttr("a.tx", 5)
        cmds.group("a", name="g")
        self.assertEqual(cmds.listRelatives("a", parent=True), ["g"])
        cmds.setAttr("g.tx", 5)
        cmds.parent("a", world=True)
        self.near(self.world("a"), (10, 0, 0))


class Rigging(Case):
    def chain(self):
        cmds.select(clear=True)
        return [cmds.joint(name=n, position=p) for n, p in (("a", (0, 0, 0)), ("b", (4, 0, 1)), ("c", (8, 0, 0)))]

    def test_joints(self):
        self.chain()
        self.assertEqual(cmds.listRelatives("a", allDescendents=True), ["c", "b"])
        cmds.joint("a", edit=True, orientJoint="xyz", secondaryAxisOrient="yup", children=True)
        self.near(self.world("c"), (8, 0, 0))
        self.assertAlmostEqual(cmds.getAttr("b.ty"), 0, 5)

    def test_constraints(self):
        cmds.createNode("transform", name="driver")
        cmds.createNode("transform", name="obj")
        cmds.setAttr("obj.tx", 2)
        self.assertEqual(cmds.parentConstraint("driver", "obj", maintainOffset=True), ["obj_parentConstraint1"])
        cmds.setAttr("driver.ty", 3)
        self.near(self.world("obj"), (2, 3, 0))
        self.assertEqual(cmds.listRelatives("obj", type="parentConstraint"), ["obj_parentConstraint1"])
        self.assertEqual(cmds.parentConstraint("obj", query=True, targetList=True), ["driver"])
        self.assertEqual(cmds.parentConstraint("obj", query=True, weightAliasList=True), ["driverW0"])
        cmds.delete("obj", constraints=True)
        self.assertIsNone(cmds.listRelatives("obj", type="parentConstraint"))

    def test_temporary_constraint(self):
        cmds.createNode("transform", name="a")
        cmds.createNode("transform", name="b")
        cmds.setAttr("a.t", 1, 2, 3)
        cmds.delete(cmds.pointConstraint("a", "b"))
        self.near(cmds.getAttr("b.t"), (1, 2, 3))
        cmds.setAttr("b.tx", 9)
        self.assertEqual(cmds.getAttr("b.tx"), 9)

    def test_skin(self):
        self.chain()
        cmds.polyCylinder(name="body", height=8, subdivisionsY=8, axis=(1, 0, 0))
        self.assertEqual(cmds.polyEvaluate("body", vertex=True), 182)
        cmds.skinCluster("a", "b", "c", "body", toSelectedBones=True, name="sk")
        self.assertEqual(cmds.skinCluster("sk", query=True, influence=True), ["a", "b", "c"])
        cmds.skinPercent("sk", "body.vtx[0:3]", transformValue=[("a", 1.0)])
        self.near(cmds.skinPercent("sk", "body.vtx[0]", query=True, value=True), (1, 0, 0))
        self.assertIn("sk", cmds.listHistory("body"))

    def test_ik(self):
        self.chain()
        handle, effector = cmds.ikHandle(startJoint="a", endEffector="c", solver="ikRPsolver", name="ik")
        self.assertEqual(cmds.nodeType(effector), "ikEffector")
        cmds.xform("ik", worldSpace=True, translation=(5, 3, 0))
        self.near(self.world("c"), (5, 3, 0), 3)

    def test_ik_single_chain(self):
        self.chain()
        cmds.ikHandle(startJoint="a", endEffector="c", solver="ikSCsolver", name="ik")
        before = self.world("b")
        # Half a turn about the line through the ends swings the middle joint to the other side.
        cmds.setAttr("ik.rx", 180)
        self.near(self.world("b"), (before[0], -before[1], -before[2]), 3)
        self.near(self.world("c"), (8, 0, 0), 3)
        self.assertEqual(cmds.ikHandle("ik", query=True, solver=True), "ikSCsolver")

    def test_blend_shape(self):
        cmds.polySphere(name="base")
        cmds.duplicate("base", name="smile")
        cmds.move(0, 1, 0, "smile.vtx[0]", relative=True, objectSpace=True)
        cmds.blendShape("smile", "base", name="bs")
        self.assertEqual(cmds.blendShape("bs", query=True, target=True), ["smile"])
        before = cmds.pointPosition("base.vtx[0]")
        cmds.setAttr("bs.smile", 0.5)
        self.assertEqual(cmds.getAttr("bs.w[0]"), 0.5)
        self.near(cmds.pointPosition("base.vtx[0]"), [before[0], before[1] + 0.5, before[2]])

    def test_driven_key(self):
        cmds.createNode("transform", name="d")
        cmds.createNode("transform", name="o")
        for at, v in ((0, 0), (10, 5)):
            cmds.setDrivenKeyframe("o.ty", currentDriver="d.tx", driverValue=at, value=v, inTangentType="linear", outTangentType="linear")
        cmds.setAttr("d.tx", 4)
        self.assertAlmostEqual(cmds.getAttr("o.ty"), 2)
        self.assertEqual(cmds.nodeType(cmds.listConnections("o.ty")[0]), "animCurveUL")

    def test_curve_nodes(self):
        cmds.curve(point=[(0, 0, 0), (10, 0, 0)], degree=1, name="line")
        cmds.createNode("curveInfo", name="ci")
        cmds.connectAttr("lineShape.worldSpace[0]", "ci.inputCurve")
        self.assertAlmostEqual(cmds.getAttr("ci.arcLength"), 10)
        self.assertEqual(cmds.getAttr("ci.knots[*]"), [0, 1])
        cmds.createNode("pointOnCurveInfo", name="pc")
        cmds.connectAttr("lineShape.worldSpace[0]", "pc.inputCurve")
        cmds.setAttr("pc.parameter", 0.25)
        self.near(cmds.getAttr("pc.position"), (2.5, 0, 0))


class Transient(Case):
    def test_not_saved(self):
        import os
        import tempfile

        import maya.OpenMaya as om
        from lila import ops

        for n in ("keep", "drop"):
            cmds.createNode("network", name=n)
        cmds.polyCube(name="box")
        cmds.addAttr("drop", longName="v", attributeType="double", keyable=True)
        cmds.connectAttr("drop.v", "box.tx")
        cmds.setAttr("drop.v", 4)
        sel, obj = om.MSelectionList(), om.MObject()
        sel.add("drop")
        sel.getDependNode(0, obj)
        om.MFnDependencyNode(obj).setDoNotWrite(True)
        with tempfile.TemporaryDirectory() as folder:
            path = os.path.join(folder, "t.lila")
            ops.saveScene(path)
            self.assertTrue(cmds.objExists("drop"))
            ops.openScene(path)
        self.assertEqual([cmds.objExists(n) for n in ("keep", "drop", "box")], [True, False, True])
        self.assertFalse(cmds.listConnections("box.tx"))
        self.near([cmds.getAttr("box.tx")], [4])


class ExpressionScripts(Case):
    def run_script(self, text, **values):
        cmds.file(new=True, force=True)
        cmds.createNode("transform", name="a")
        cmds.createNode("transform", name="b")
        for k, v in values.items():
            cmds.setAttr("b." + k, v)
        return cmds.expression(string=text, name="e")

    def tx(self):
        return cmds.getAttr("a.tx")

    def test_last_semicolon(self):
        self.run_script("a.tx = b.tx", tx=4)
        self.near([self.tx()], [4])

    def test_if(self):
        self.run_script("if (b.tx > 1) a.tx = 5; else if (b.tx > 0) { a.tx = 3; } else a.tx = -1;", tx=2)
        self.near([self.tx()], [5])
        cmds.setAttr("b.tx", 0.5)
        self.near([self.tx()], [3])
        cmds.setAttr("b.tx", -4)
        self.near([self.tx()], [-1])

    def test_variables_through_branches(self):
        self.run_script("float $v = b.tx; if ($v < 0) $v = -$v; $v *= 2; a.tx = $v;", tx=-3)
        self.near([self.tx()], [6])

    def test_loop(self):
        self.run_script("float $s = 0; int $i; for ($i = 0; $i < 4; $i++) { $s += b.tx * $i; } a.tx = $s;", tx=2)
        self.near([self.tx()], [12])

    def test_loop_never_entered(self):
        self.run_script("float $s = 7; int $i; for ($i = 0; $i < 0; ++$i) $s = 1; a.tx = $s + b.tx;", tx=1)
        self.near([self.tx()], [8])

    def test_whole_numbers(self):
        self.run_script("a.tx = 7 / 2; a.ty = 7 / 2.0; a.tz = 7 % 4 + b.tx * 0;")
        self.near(cmds.getAttr("a.t"), (3, 3.5, 3))

    def test_int_variable_truncates(self):
        self.run_script("int $i = b.tx; a.tx = $i / 2;", tx=5.9)
        self.near([self.tx()], [2])

    def test_precedence_and_ternary(self):
        self.run_script("a.tx = 1 + 2 * 3 - 4 / 2; a.ty = b.tx > 1 && !(b.ty > 1) ? 10 : b.tz > 1 || b.tx > 5 ? 20 : 30;", tx=2, ty=3, tz=0)
        self.near(cmds.getAttr("a.t")[0][:2], (5, 30))
        cmds.setAttr("b.ty", 0)
        self.near([cmds.getAttr("a.ty")], [10])
        cmds.setAttr("b.ty", 3)
        cmds.setAttr("b.tz", 2)
        self.near([cmds.getAttr("a.ty")], [20])

    def test_reads_what_it_set(self):
        self.run_script("a.tx = b.tx + 1; a.ty = a.tx * 2;", tx=2)
        self.near(cmds.getAttr("a.t")[0][:2], (3, 6))

    def test_refusals_leave_nothing(self):
        for text in ("if (b.tx > 0) a.tx = 1;", "a.tx += 1;", "while (b.tx > 0) a.tx = 1;", "a.tx = `getAttr b.tx`;", "a.tx = $no;",
                     "int $i; for ($i = 0; $i < b.tx; $i++) a.tx = $i;", "select a;", "string $s = 1;", "a.tx = 1 b.ty = 2"):
            with self.assertRaises(RuntimeError, msg=text):
                self.run_script(text)
            self.assertFalse(cmds.objExists("e"), text)
            self.assertFalse(cmds.listConnections("a.tx"), text)

    def test_a_refused_edit_keeps_the_old_one(self):
        e = self.run_script("a.tx = b.tx;", tx=2)
        with self.assertRaises(RuntimeError):
            cmds.expression(e, edit=True, string="a.tx += 1;")
        cmds.setAttr("b.tx", 9)
        self.near([self.tx()], [9])


class Binding(Case):
    def test_nearest_bones(self):
        joints = [cmds.joint(position=p) for p in ((-0.5, -0.5, 0), (0, 0, 0), (0.5, 0.5, 0))]
        box = cmds.polyCube()[0]
        skin = cmds.skinCluster(joints, box)[0]
        rows = [cmds.skinPercent(skin, f"{box}.vtx[{i}]", query=True, value=True) for i in range(4)]
        for got, want in zip(rows, ([0.9, 0.1, 0], [0.5, 0.5, 0], [0.5, 0.5, 0], [0, 0.5, 0.5])):
            self.near(got, want, 4)
        self.assertEqual(cmds.getAttr(skin + ".maxInfluences"), 2)


class Numbering(Case):
    def points(self, n, count):
        flat = cmds.xform(f"{n}.vtx[0:{count - 1}]", query=True, worldSpace=True, translation=True)
        return [tuple(round(x, 3) + 0 for x in flat[i : i + 3]) for i in range(0, len(flat), 3)]

    def edge(self, n, i):
        return [int(x) for x in cmds.polyInfo(f"{n}.e[{i}]", edgeToVertex=True)[0].split()[2:4]]

    def face(self, n, i):
        return [int(x) for x in cmds.polyInfo(f"{n}.f[{i}]", faceToVertex=True)[0].split()[2:]]

    def test_cube(self):
        cmds.polyCube(name="a")
        h = 0.5
        self.assertEqual(self.points("a", 8), [(-h, -h, h), (h, -h, h), (-h, h, h), (h, h, h), (-h, h, -h), (h, h, -h), (-h, -h, -h), (h, -h, -h)])
        self.assertEqual([self.face("a", i) for i in range(6)], [[0, 1, 3, 2], [2, 3, 5, 4], [4, 5, 7, 6], [6, 7, 1, 0], [1, 7, 5, 3], [6, 0, 2, 4]])
        self.assertEqual([sorted(self.edge("a", i)) for i in range(12)],
                         [[0, 1], [2, 3], [4, 5], [6, 7], [0, 2], [1, 3], [2, 4], [3, 5], [4, 6], [5, 7], [0, 6], [1, 7]])
        self.assertEqual(cmds.polyEvaluate("a", uvcoord=True), 14)

    def test_cylinder(self):
        cmds.polyCylinder(name="a", subdivisionsX=20)
        self.assertEqual(self.points("a", 1), [(0.951, -1, -0.309)])
        self.assertEqual(self.points("a", 20)[19], (1, -1, 0))
        self.assertEqual(self.face("a", 0), [0, 1, 21, 20])
        self.assertEqual([sorted(self.edge("a", i)) for i in (0, 20, 40)], [[0, 1], [20, 21], [0, 20]])

    def test_sphere(self):
        cmds.polySphere(name="a")
        self.assertEqual(self.points("a", 1), [(0.149, -0.988, -0.048)])
        self.assertEqual(self.points("a", 382)[380:], [(0, -1, 0), (0, 1, 0)])
        self.assertEqual(self.face("a", 0), [0, 1, 21, 20])
        self.assertEqual(len(self.face("a", 360)), 3)

    def test_cone(self):
        cmds.polyCone(name="a")
        self.assertEqual(self.points("a", 1), [(0.951, -1, -0.309)])

    def test_still_closed(self):
        for make in (cmds.polyCube, cmds.polySphere, cmds.polyCylinder, cmds.polyCone):
            n = make()[0]
            self.assertEqual(cmds.polyEvaluate(n, vertex=True) - cmds.polyEvaluate(n, edge=True) + cmds.polyEvaluate(n, face=True), 2, n)

    def test_lila_unchanged(self):
        from lila import ops

        n = ops.polyCube()
        n = n if isinstance(n, str) else n[0]
        self.assertFalse(ops.getAttr(cmds.listHistory(n)[-1] + ".mayaOrder"))
        with self.assertRaises((TypeError, RuntimeError)):
            ops.polyCube(mayaOrder=True)

    def test_select_deselect_nothing(self):
        cmds.polyCube(name="a")
        cmds.select("a")
        cmds.select(deselect=True)
        self.assertEqual(cmds.ls(selection=True), [])


class Deformers(Case):
    def at(self, p):
        return cmds.pointPosition(p, world=True)

    def test_cluster(self):
        cmds.polyCube(name="box")
        before = [self.at(f"box.vtx[{i}]") for i in range(8)]
        node, handle = cmds.cluster("box.vtx[0:1]", name="cl")
        self.assertEqual((node, handle, cmds.nodeType(node)), ("cl", "clHandle", "cluster"))
        self.near(cmds.getAttr(handle + ".t"), (0, 0, 0))
        cmds.setAttr(handle + ".ty", 2)
        self.near(self.at("box.vtx[0]"), [before[0][0], before[0][1] + 2, before[0][2]])
        self.near(self.at("box.vtx[4]"), before[4])
        cmds.percent("cl", "box.vtx[0]", value=0.5)
        self.near(self.at("box.vtx[0]"), [before[0][0], before[0][1] + 1, before[0][2]])
        cmds.setAttr("cl.envelope", 0)
        self.near(self.at("box.vtx[0]"), before[0])

    def test_cluster_turns_about_its_middle(self):
        cmds.polyCube(name="box")
        cmds.move(5, 0, 0, "box")
        _, handle = cmds.cluster("box")
        cmds.setAttr(handle + ".ry", 180)
        self.near(self.at("box.vtx[0]"), (5.5, -0.5, -0.5))

    def test_cluster_curve(self):
        cmds.curve(point=[(0, 0, 0), (1, 0, 0), (2, 0, 0), (3, 0, 0)], degree=3, name="c")
        _, handle = cmds.cluster("c.cv[1:2]")
        cmds.setAttr(handle + ".ty", 3)
        self.near(self.at("c.cv[1]"), (1, 3, 0))
        self.near(self.at("c.cv[3]"), (3, 0, 0))
        _, other = cmds.cluster("c.cv[3]")
        cmds.setAttr(other + ".tz", 1)
        self.near(self.at("c.cv[3]"), (3, 0, 1))
        self.near(self.at("c.cv[1]"), (1, 3, 0))

    def test_lattice(self):
        cmds.polyCube(name="box", height=2, subdivisionsY=4)
        ffd, cage, base = cmds.lattice("box", divisions=(2, 3, 2))
        self.assertEqual((ffd, cage, base), ("ffd1", "ffd1Lattice", "ffd1Base"))
        self.assertEqual(cmds.lattice("box", name="bend")[0::2], ["bend", "bendBase"])
        self.assertEqual((cmds.nodeType(ffd), cmds.nodeType(cmds.listRelatives(cage, shapes=True)[0])), ("ffd", "lattice"))
        cmds.setAttr(cage + ".tx", 2)
        self.near(self.at("box.vtx[0]"), (1.5, -1, 0.5), 3)

    def test_lattice_base_and_points(self):
        cmds.polyCube(name="box")
        ffd, cage, base = cmds.lattice("box", divisions=(2, 3, 4))
        self.assertEqual(cmds.listConnections(ffd + ".baseMatrix"), [base])
        self.assertEqual(cmds.listConnections(ffd, type="baseLattice", shapes=True), [base + "Shape"])
        before = self.at("box.vtx[0]")
        cmds.move(0.1, 0, 0, cage, relative=True)
        self.near(self.at("box.vtx[0]"), (before[0] + 0.1, before[1], before[2]), 3)
        cmds.move(0.1, 0, 0, base, relative=True)
        self.near(self.at("box.vtx[1]"), (0.5, -0.5, 0.5), 3)
        self.assertEqual([cmds.getAttr(f"{cage}.{a}Divisions") for a in "stu"], [2, 3, 4])
        cmds.setAttr(cage + ".sDivisions", 3)
        self.assertEqual([cmds.getAttr(f"{cage}.{a}Divisions") for a in "stu"], [3, 3, 4])
        cmds.setAttr(cage + ".sDivisions", 2)
        self.assertEqual(len(cmds.ls(cage + ".pt[*][*][*]", flatten=True)), 24)
        self.assertEqual(cmds.ls(cage + ".pt[1][2][3]", flatten=True), cmds.ls(cage + ".pt[23]", flatten=True))
        cmds.xform(cage + ".pt[0][1][2]", objectSpace=True, translation=(4, 5, 6))
        self.near(cmds.xform(cage + ".pt[0][1][2]", query=True, objectSpace=True, translation=True), (4, 5, 6), 5)
        shape = cmds.listRelatives(cage, shapes=True)[0]
        cmds.setAttr(shape + ".controlPoints[0:23]", *[x for i in range(24) for x in (i, 0, 0)])
        self.near(cmds.xform(cage + ".pt[1][2][3]", query=True, objectSpace=True, translation=True), (23, 0, 0), 5)
        with self.assertRaises(RuntimeError):
            cmds.setAttr(shape + ".controlPoints[0:23]", 1, 2, 3, 4)

    def test_nonlinear(self):
        cmds.polyCylinder(name="tube", height=4, subdivisionsY=8)
        before = self.at("tube.vtx[0]")
        node, handle = cmds.nonLinear("tube", type="twist")
        self.assertEqual(cmds.nodeType(node), "nonLinear")
        cmds.setAttr(handle + ".v", False)
        self.near(self.at("tube.vtx[0]"), before, 3)

    def test_delta_mush(self):
        cmds.polyCube(name="box", subdivisionsX=4, subdivisionsY=4, subdivisionsZ=4)
        node = cmds.deltaMush("box", smoothingIterations=5)[0]
        self.assertEqual(cmds.deltaMush(node, query=True, smoothingIterations=True), 5)
        self.assertIn(node, cmds.listHistory("box"))


class Animation(Case):
    def test_keys(self):
        cmds.createNode("transform", name="t")
        for frame, v in ((1, 0), (10, 5), (20, 0)):
            cmds.setKeyframe("t", attribute="tx", time=frame, value=v)
        self.assertEqual(cmds.keyframe("t.tx", query=True, timeChange=True), [1, 10, 20])
        self.assertEqual(cmds.keyframe("t.tx", query=True, valueChange=True), [0, 5, 0])
        self.assertEqual(cmds.keyframe("t.tx", query=True, time=(5, 15), keyframeCount=True), 1)
        self.assertEqual(cmds.getAttr("t.tx", time=10), 5)
        cmds.keyTangent("t.tx", inTangentType="linear", outTangentType="linear")
        self.assertAlmostEqual(cmds.keyframe("t.tx", query=True, eval=True, time=(5.5, 5.5))[0], 2.5)
        self.assertEqual(cmds.findKeyframe("t", attribute="tx", time=(10, 10), which="next"), 20)
        cmds.cutKey("t", attribute="tx", time=(20, 20), clear=True)
        self.assertEqual(cmds.keyframe("t.tx", query=True, keyframeCount=True), 2)

    def test_bake(self):
        cmds.createNode("transform", name="a")
        cmds.createNode("transform", name="b")
        cmds.setKeyframe("a", attribute="tx", time=1, value=0, inTangentType="linear", outTangentType="linear")
        cmds.setKeyframe("a", attribute="tx", time=5, value=4, inTangentType="linear", outTangentType="linear")
        cmds.connectAttr("a.tx", "b.ty")
        cmds.bakeResults("b", time=(1, 5), attribute=["ty"], simulation=True)
        self.near(cmds.keyframe("b.ty", query=True, valueChange=True), [0, 1, 2, 3, 4])

    def test_range(self):
        cmds.playbackOptions(minTime=5, maxTime=50)
        self.assertEqual((cmds.playbackOptions(query=True, minTime=True), cmds.playbackOptions(query=True, maxTime=True)), (5, 50))
        cmds.currentTime(7)
        self.assertEqual(cmds.currentTime(query=True), 7)


class Scene(Case):
    def test_undo_chunk(self):
        cmds.undoInfo(openChunk=True)
        cmds.createNode("transform", name="a")
        cmds.createNode("transform", name="b")
        cmds.undoInfo(closeChunk=True)
        cmds.undo()
        self.assertFalse(cmds.objExists("a") or cmds.objExists("b"))
        cmds.redo()
        self.assertTrue(cmds.objExists("a") and cmds.objExists("b"))

    def test_python_command_is_one_step(self):
        cmds.circle(name="c", constructionHistory=False)
        cmds.undo()
        self.assertFalse(cmds.objExists("c"))

    def test_sets(self):
        cmds.polyCube(name="a")
        cmds.polyCube(name="b")
        self.assertEqual(cmds.sets("a", name="s"), "s")
        cmds.sets("b", edit=True, addElement="s")
        self.assertEqual(cmds.sets("s", query=True), ["a", "b"])
        self.assertTrue(cmds.sets("a", isMember="s"))
        cmds.sets("a", edit=True, remove="s")
        self.assertEqual(cmds.sets("s", query=True), ["b"])
        cmds.sets("s", name="outer")
        self.assertEqual(cmds.sets("outer", query=True), ["s"])

    def test_shading(self):
        cmds.polyCube(name="a")
        self.assertEqual(cmds.listConnections("aShape", type="shadingEngine"), ["initialShadingGroup"])
        cmds.shadingNode("lambert", asShader=True, name="red")
        cmds.setAttr("red.color", 1, 0, 0, type="double3")
        cmds.sets(renderable=True, noSurfaceShader=True, empty=True, name="redSG")
        cmds.connectAttr("red.outColor", "redSG.surfaceShader")
        cmds.sets("a", edit=True, forceElement="redSG")
        self.assertEqual(cmds.sets("redSG", query=True), ["aShape"])
        self.assertEqual(cmds.listConnections("aShape", type="shadingEngine"), ["redSG"])
        cmds.sets("a.f[0]", edit=True, forceElement="initialShadingGroup")
        self.assertEqual(cmds.sets("initialShadingGroup", query=True), ["a.f[0]"])

    def test_namespaces(self):
        cmds.namespace(add="foo")
        cmds.createNode("transform", name="foo:n")
        self.assertTrue(cmds.namespace(exists="foo"))
        self.assertEqual(cmds.namespaceInfo("foo", listNamespace=True), ["foo:n"])
        cmds.namespace(removeNamespace="foo", mergeNamespaceWithRoot=True)
        self.assertTrue(cmds.objExists("n"))
        self.assertFalse(cmds.namespace(exists="foo"))

    def test_option_var(self):
        cmds.optionVar(stringValue=("lilaTest", "x"), intValue=("lilaTestInt", 3))
        self.assertEqual((cmds.optionVar(query="lilaTest"), cmds.optionVar(q="lilaTestInt")), ("x", 3))
        self.assertTrue(cmds.optionVar(exists="lilaTest"))
        cmds.optionVar(remove="lilaTest")
        self.assertFalse(cmds.optionVar(exists="lilaTest"))

    def test_script_job(self):
        got = []
        cmds.createNode("transform", name="t")
        job = cmds.scriptJob(attributeChange=["t.tx", lambda: got.append(1)])
        cmds.setAttr("t.ty", 1)
        self.assertEqual(got, [])
        cmds.setAttr("t.tx", 1)
        self.assertEqual(got, [1])
        cmds.scriptJob(kill=job)
        cmds.setAttr("t.tx", 2)
        self.assertEqual(got, [1])
        self.assertFalse(cmds.scriptJob(exists=job))

    def test_components(self):
        cmds.polyCube(name="a")
        self.assertEqual(cmds.ls("a.vtx[0:1]", flatten=True), ["a.vtx[0]", "a.vtx[1]"])
        self.assertEqual(cmds.ls("a.vtx[*]"), ["a.vtx[0:7]"])
        self.assertEqual(len(cmds.ls(cmds.polyListComponentConversion("a.f[0]", toVertex=True), flatten=True)), 4)
        cmds.select("a.vtx[0]", "a.vtx[2]")
        self.assertEqual(cmds.ls(selection=True), ["a.vtx[0]", "a.vtx[2]"])

    def test_no_maya_files_written(self):
        cmds.file(rename=os.path.join(tempfile.gettempdir(), "x.ma"))
        with self.assertRaises(maya.LilaUnsupportedError):
            cmds.file(save=True, type="mayaAscii")


class Mel(Case):
    def test_shares_the_table(self):
        self.assertEqual(mel.eval("createNode transform -n foo"), "foo")
        self.assertEqual(mel.eval("setAttr foo.t 1 2 3; getAttr foo.tx"), 1)
        self.assertEqual(mel.eval("string $s[] = `ls -type transform`; size($s)"), 1)

    def test_python_commands(self):
        mel.eval('circle -n "c" -ch 0 -r 2')
        self.assertEqual(cmds.getAttr("cShape.spans"), 8)


class Expressions(Case):
    def test_assignment(self):
        cmds.createNode("transform", name="a")
        cmds.createNode("transform", name="b")
        cmds.expression(string="float $k = 2; b.ty = a.tx * $k + 1;", name="ex")
        cmds.setAttr("a.tx", 3)
        self.assertEqual(cmds.getAttr("b.ty"), 7)
        self.assertEqual(cmds.nodeType("ex"), "expression")

    def test_unsupported(self):
        cmds.createNode("transform", name="a")
        with self.assertRaisesRegex(maya.LilaUnsupportedError, "only one side"):
            cmds.expression(string="if (frame > 5) a.tx = 1;")


class OneName(Case):
    def test_utility_nodes_are_numbered(self):
        cmds.createNode("transform", name="arm", parent=cmds.createNode("transform", name="top"))
        self.assertEqual(cmds.createNode("multiplyDivide", name="arm"), "arm1")
        self.assertEqual(cmds.createNode("network", name="arm"), "arm2")
        self.assertEqual(cmds.rename("arm2", "arm"), "arm2")
        self.assertEqual(cmds.rename("arm2", "arm1"), "arm2")
        self.assertEqual(cmds.rename("arm2", "leg"), "leg")
        self.assertEqual(cmds.createNode("transform", name="arm"), "|arm")

    def test_the_cameras_keep_theirs(self):
        self.assertEqual(cmds.createNode("transform", name="top"), "top1")
        self.assertEqual(cmds.group(empty=True, name="top"), "top2")
        self.assertEqual(cmds.rename("top1", "side"), "side1")
        self.assertEqual(cmds.createNode("transform", name="front", parent="side1"), "front")


class FlagsOfSeveralValues(Case):
    def test_matrix_from_mel(self):
        cmds.createNode("transform", name="a")
        mel.eval("xform -ws -m 1 0 0 0 0 1 0 0 0 0 1 0 4 5 6 1 a")
        self.assertEqual(self.world("a"), [4, 5, 6])
        mel.eval("float $m[] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 7,8,9,1}; xform -matrix $m[0] $m[1] $m[2] $m[3] $m[4] $m[5] $m[6] $m[7] $m[8] $m[9] $m[10] $m[11] $m[12] $m[13] $m[14] $m[15] a;")
        self.assertEqual(self.world("a"), [7, 8, 9])
        cmds.xform("a", matrix=[(1, 0, 0, 0), (0, 1, 0, 0), (0, 0, 1, 0), (1, 2, 3, 1)])
        self.assertEqual(self.world("a"), [1, 2, 3])

    def test_jobs_from_mel(self):
        from lila import ops

        job = mel.eval('global int $gHeard; $gHeard = 0; scriptJob -event "timeChanged" "global int $gHeard; $gHeard += 1;";')
        ops.currentTime(1)
        ops.currentTime(2)
        self.assertEqual(mel.eval("$x = $gHeard"), 2)
        self.assertIn("timeChanged", [j for j in cmds.scriptJob(listJobs=True) if j.startswith(f"{job}:")][0])
        mel.eval(f"scriptJob -kill {job}")
        ops.currentTime(3)
        self.assertEqual(mel.eval("$x = $gHeard"), 2)


class DefaultNodes(Case):
    def test_they_refuse_changes(self):
        for change in (lambda: cmds.lockNode("top", lock=True), lambda: cmds.group("persp"), lambda: cmds.delete("persp"), lambda: cmds.parent("persp", world=True)):
            with self.assertRaises(RuntimeError):
                change()
        self.assertIsNone(cmds.delete("perspShape", constructionHistory=True))


class BesideLila(Case):
    """What a Maya script sees of a scene Lila's own commands and window change too."""

    def test_new_node_replaces_selected_components(self):
        cmds.polyCube(name="box")
        for make in (lambda: cmds.createNode("transform", name="a"), lambda: cmds.group(empty=True, name="b")):
            cmds.select("box.vtx[0:3]")
            made = make()
            self.assertEqual(cmds.ls(selection=True), [made])
        cmds.select("box.vtx[0:3]")
        cmds.createNode("transform", name="c", skipSelect=True)
        self.assertEqual(cmds.ls(selection=True), ["box.vtx[0:3]"])

    def test_parent_inverse_matrix_follows(self):
        from lila import ops

        for n, x in (("up", 5), ("other", 7)):
            cmds.createNode("transform", name=n)
            cmds.setAttr(n + ".tx", x)
        cmds.createNode("transform", name="kid", parent="up")
        cmds.createNode("decomposeMatrix", name="read")
        cmds.connectAttr("kid.parentInverseMatrix[0]", "read.inputMatrix")
        self.assertEqual(cmds.getAttr("read.outputTranslateX"), -5)
        cmds.undoInfo(openChunk=True)
        ops.parent("kid", "other")
        cmds.undoInfo(closeChunk=True)
        self.assertEqual(cmds.getAttr("read.outputTranslateX"), -7)
        cmds.undo()
        self.assertEqual(cmds.getAttr("read.outputTranslateX"), -5)
        cmds.redo()
        self.assertEqual(cmds.getAttr("read.outputTranslateX"), -7)
        ops.parent("kid", world=True)
        self.assertEqual(cmds.getAttr("read.outputTranslateX"), 0)

    def test_scripts_hear_lila(self):
        from lila import ops
        from maya.api import OpenMaya as om

        heard = []
        ids = [om.MEventMessage.addEventCallback("timeChanged", lambda *a: heard.append("om time")),
               om.MSceneMessage.addCallback(om.MSceneMessage.kBeforeNew, lambda *a: heard.append("before new")),
               om.MSceneMessage.addCallback(om.MSceneMessage.kAfterNew, lambda *a: heard.append("after new"))]
        jobs = [cmds.scriptJob(event=[e, lambda e=e: heard.append(e)]) for e in ("timeChanged", "NewSceneOpened", "Undo")]
        ops.currentTime(2)
        self.assertEqual(sorted(heard), ["om time", "timeChanged"])
        heard.clear()
        cmds.createNode("transform", name="a")
        cmds.undo()
        self.assertEqual(heard, ["Undo"])
        for new in (ops.newScene, lambda: cmds.file(new=True, force=True)):
            heard.clear()
            new()
            self.assertEqual(sorted(set(heard)), ["NewSceneOpened", "after new", "before new"])
            self.assertEqual(len(heard), 3)
        om.MMessage.removeCallbacks(ids)
        for j in jobs:
            cmds.scriptJob(kill=j, force=True)

    def test_scene_name(self):
        from lila import ops

        with tempfile.TemporaryDirectory() as d:
            mine, other = os.path.join(d, "mine.lila").replace("\\", "/"), os.path.join(d, "other.lila").replace("\\", "/")
            cmds.file(rename=mine)
            cmds.file(save=True)
            self.assertEqual(cmds.file(query=True, sceneName=True), mine)
            ops.saveScene(other)
            self.assertEqual(cmds.file(query=True, sceneName=True), other)
            ops.newScene()
            self.assertEqual(cmds.file(query=True, sceneName=True), "")
            ops.openScene(mine, force=True)
            self.assertEqual(cmds.file(query=True, sceneName=True), mine)
            ops.newScene()

    def test_a_reference_keeps_its_objects(self):
        from lila import ops

        with tempfile.TemporaryDirectory() as d:
            path = os.path.join(d, "kit.lila").replace("\\", "/")
            cmds.polyCube(name="box")
            cmds.createNode("joint", name="jnt", parent=cmds.createNode("transform", name="grp"))
            ops.saveScene(path)
            ops.newScene()
            ops.createReference(path, namespace="kit")
            before = cmds.ls()
            for name in ("kit:grp", "kit:jnt", "kit:box", "kit:boxShape"):
                with self.assertRaisesRegex(RuntimeError, "referenced file"):
                    cmds.delete(name)
            self.assertEqual(cmds.ls(), before)
            ops.newScene()

    def test_undo_after_clearing_in_a_chunk(self):
        cmds.undoInfo(openChunk=True)
        cmds.rename(cmds.createNode("transform", name="a"), "b")
        cmds.file(new=True, force=True)
        cmds.undoInfo(closeChunk=True)
        cmds.undo()
        self.assertEqual(cmds.ls("a", "b"), [])

    def test_a_component_has_no_channels(self):
        cmds.polyCube(name="box")
        for plug in ("box.vtx[0].tx", "box.vtx[0:3].tx"):
            with self.assertRaises(RuntimeError):
                cmds.getAttr(plug)


class TimeSlider(Case):
    def test_highlighted_range(self):
        import lila.ops as ops

        cmds.playbackOptions(minTime=1, maxTime=48)
        cmds.currentTime(7)
        ops.timeRange(clear=True)
        self.assertFalse(cmds.timeControl("timeSlider", query=True, rangeVisible=True))
        self.assertEqual(cmds.timeControl("timeSlider", query=True, rangeArray=True), [7.0, 8.0])
        fps = ops.playbackOptions(query=True)["fps"]
        ops.timeRange(start=10 / fps, end=20 / fps)
        try:
            self.assertTrue(cmds.timeControl("timeSlider", query=True, rangeVisible=True))
            self.assertEqual(cmds.timeControl("timeSlider", query=True, rangeArray=True), [10.0, 21.0])
            self.assertEqual(mel.eval("timeControl -q -rangeArray $gPlayBackSlider"), [10.0, 21.0])
        finally:
            ops.timeRange(clear=True)
        with self.assertRaises(RuntimeError):
            cmds.timeControl("noSlider", query=True, rangeVisible=True)

    def test_popup_help(self):
        cmds.help(popupMode=True)
        self.assertTrue(cmds.help(query=True, popupMode=True))
        with self.assertRaises(maya.LilaUnsupportedError):
            cmds.help("polyCube")


class ChannelBoxFlag(Case):
    def test_kept_apart_from_keyable(self):
        cmds.createNode("transform", name="t")
        self.assertEqual((cmds.getAttr("t.tx", keyable=True), cmds.getAttr("t.tx", channelBox=True)), (True, False))
        cmds.setAttr("t.tx", channelBox=True)
        self.assertEqual((cmds.getAttr("t.tx", keyable=True), cmds.getAttr("t.tx", channelBox=True)), (True, True))
        cmds.setAttr("t.tx", keyable=False)
        self.assertEqual((cmds.getAttr("t.tx", keyable=True), cmds.getAttr("t.tx", channelBox=True)), (False, True))


class ObjectsOnly(Case):
    def test_components_and_plugs_give_their_objects(self):
        cmds.polyCube(name="box")
        cmds.createNode("transform", name="t")
        cmds.select("box.vtx[0:2]")
        self.assertEqual(cmds.ls(selection=True, objectsOnly=True), ["boxShape"])
        cmds.select("t")
        self.assertEqual(cmds.ls(selection=True, objectsOnly=True), ["t"])
        self.assertEqual(cmds.ls("box.vtx[1]", "t.tx", o=True), ["boxShape", "t"])


class DefaultNodePlugs(Case):
    def test_default_cameras_say_why(self):
        self.assertEqual(cmds.getAttr("time1.outTime"), cmds.currentTime(query=True))
        for plug in ("persp.nearClipPlane", "topShape.orthographicWidth", "lambert1.color"):
            with self.assertRaises(maya.LilaUnsupportedError):
                cmds.getAttr(plug)
        with self.assertRaises(RuntimeError):
            cmds.getAttr("noSuchNode.tx")


class CurveClusters(Case):
    def test_envelope_and_weights_are_unsupported_by_name(self):
        cmds.circle(name="ring")
        node, _ = cmds.cluster("ring.cv[0]")
        for plug in (".envelope", ".weightList[0].weights[0]"):
            with self.assertRaises(maya.LilaUnsupportedError):
                cmds.setAttr(node + plug, 0.5)
        with self.assertRaises(RuntimeError):
            cmds.getAttr(node + ".noSuchAttr")


class PrimitiveNumbering(Case):
    """What Maya's own examples show of a primitive's numbering, in the pymel command examples of the corpus."""

    def test_cylinder_rings_run_up_and_the_cap_centres_come_last(self):
        cmds.polyCylinder(name="geo", radius=1, height=6, subdivisionsX=4, subdivisionsY=5, subdivisionsZ=1)
        # geometryAttrInfo's example: vtx[12:23] and vtx[25] lie from 0.6 to 3 high, all the way round.
        picked = [cmds.pointPosition(f"geo.vtx[{i}]") for i in [*range(12, 24), 25]]
        low, high = [min(p[k] for p in picked) for k in range(3)], [max(p[k] for p in picked) for k in range(3)]
        self.assertEqual([round(x, 4) for x in low + high], [-1.0, 0.6, -1.0, 1.0, 3.0, 1.0])
        self.assertEqual([round(x, 4) for x in cmds.pointPosition("geo.vtx[24]")], [0.0, -3.0, 0.0])

    def test_plane_rows_run_along_x_from_its_minus_side(self):
        cmds.polyPlane(name="pl", width=10, height=10, subdivisionsX=5, subdivisionsY=5)
        # copyDeformerWeights' example mirrors vtx[0, 6, 12, 18] on -x to vtx[5, 11, 17, 23].
        for left, right in ((0, 5), (6, 11), (12, 17), (18, 23)):
            a, b = cmds.pointPosition(f"pl.vtx[{left}]"), cmds.pointPosition(f"pl.vtx[{right}]")
            self.assertAlmostEqual(a[0], -5.0)
            self.assertAlmostEqual(b[0], 5.0)
            self.assertAlmostEqual(a[2], b[2])

    def test_plane_faces_start_at_plus_z_and_its_points_follow_them(self):
        cmds.polyPlane(name="plg", subdivisionsX=4, subdivisionsY=4, width=5, height=5)
        # polyEvaluate's example: f[2] and f[4] reach from -2.5 to 1.25 across and 0 to 2.5 deep.
        points = [cmds.pointPosition(v) for v in cmds.ls(cmds.polyListComponentConversion("plg.f[2]", "plg.f[4]", toVertex=True), flatten=True)]
        self.assertEqual([round(min(p[0] for p in points), 4), round(max(p[0] for p in points), 4)], [-2.5, 1.25])
        self.assertEqual([round(min(p[2] for p in points), 4), round(max(p[2] for p in points), 4)], [0.0, 2.5])
        # polyListComponentConversion's examples, on a 3 by 3 plane.
        cmds.polyPlane(name="p3", subdivisionsX=3, subdivisionsY=3)
        self.assertEqual(cmds.polyListComponentConversion("p3.vtx[5:6]", "p3.vtx[9:10]", fromVertex=True, toFace=True, internal=True), ["p3.f[4]"])
        faces = cmds.ls(cmds.polyListComponentConversion("p3.vtx[0]", "p3.vtx[3]", "p3.vtx[8]", toFace=True), flatten=True)
        self.assertEqual(faces, ["p3.f[0]", "p3.f[2]", "p3.f[3]", "p3.f[6]"])


class ShadingGroupRemoval(Case):
    def test_removing_from_a_shading_group_is_unsupported(self):
        shape = cmds.listRelatives(cmds.polyCube()[0], shapes=True)[0]
        with self.assertRaises(maya.LilaUnsupportedError):
            cmds.sets(shape, edit=True, remove="initialShadingGroup")


class SkinClusterInfluencePlugs(Case):
    def test_matrix_bindprematrix_and_lockweights_stand_for_the_influences(self):
        cube = cmds.polyCube()[0]
        cmds.select(clear=True)
        j1 = cmds.joint(position=(0, -1, 0))
        j2 = cmds.joint(position=(0, 1, 0))
        sk = cmds.skinCluster(j1, j2, cube)[0]
        self.assertEqual(cmds.listConnections(sk + ".matrix", source=True, destination=False), [j1, j2])
        self.assertEqual(cmds.listConnections(j2 + ".worldMatrix[0]", plugs=True), [sk + ".matrix[1]"])
        self.assertEqual(cmds.getAttr(sk + ".matrix", multiIndices=True), [0, 1])
        self.assertEqual(cmds.getAttr(sk + ".matrix[1]")[13], 1.0)
        self.assertEqual(cmds.getAttr(sk + ".bindPreMatrix[1]")[13], -1.0)
        m = [1.0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, -2, 0, 1]
        cmds.setAttr(sk + ".bindPreMatrix[1]", m, type="matrix")
        self.assertEqual(cmds.getAttr(sk + ".bindPreMatrix[1]")[13], -2.0)
        cmds.setAttr(sk + ".lockWeights[0]", True)
        self.assertTrue(cmds.getAttr(sk + ".lockWeights[0]"))
        with self.assertRaises(RuntimeError):
            cmds.getAttr(sk + ".matrix[7]")


class KeyedChannelsTakeValues(Case):
    def test_keyed_channels_are_settable_and_posed_by_xform(self):
        loc = cmds.spaceLocator(name="loc")[0]
        cmds.setKeyframe(loc, attribute="translateX", time=1, value=0)
        cmds.setKeyframe(loc, attribute="translateX", time=10, value=4)
        self.assertTrue(cmds.getAttr("loc.tx", settable=True))
        cmds.currentTime(5)
        cmds.xform(loc, worldSpace=True, translation=(3, 0, 0))
        cmds.setKeyframe("loc.translateX")
        self.assertEqual(cmds.keyframe("loc.translateX", query=True, timeChange=True), [1.0, 5.0, 10.0])
        self.assertEqual(cmds.keyframe("loc.translateX", time=(5, 5), query=True, valueChange=True), [3.0])
        cmds.setKeyframe(loc, attribute="translateX", time=7, value=2)
        self.assertIs(type(cmds.keyframe("loc.translateX", time=(7, 7), query=True, valueChange=True, timeChange=True)[1]), float)
        cmds.connectAttr(cmds.createNode("multiplyDivide") + ".outputX", "loc.ty")
        self.assertFalse(cmds.getAttr("loc.ty", settable=True))
        with self.assertRaises(RuntimeError):
            cmds.xform(loc, worldSpace=True, translation=(3, 1, 0))


class ConstraintConnections(Case):
    def test_a_constraint_and_its_object_are_connected(self):
        a, p = cmds.spaceLocator(name="a")[0], cmds.spaceLocator(name="p")[0]
        k = cmds.parentConstraint(p, a)[0]
        self.assertEqual(cmds.listConnections(a, type="constraint"), [k])
        self.assertIn("a", cmds.listConnections(k, source=True, destination=False))
        self.assertIsNone(cmds.listConnections(p, type="constraint", source=True, destination=False))


class DeleteTakesCurves(Case):
    def test_curves_driving_only_deleted_nodes_go_with_them(self):
        g = cmds.group(empty=True, name="g")
        loc = cmds.spaceLocator(name="loc")[0]
        cmds.parent(loc, g)
        cmds.setKeyframe(loc, attribute="rotateY", time=1, value=0)
        cmds.setKeyframe(loc, attribute="rotateY", time=5, value=4)
        other = cmds.spaceLocator(name="other")[0]
        cmds.setKeyframe(other, attribute="tx", time=1, value=2)
        cmds.connectAttr("other_translateX.output", "loc.tz")
        cmds.delete(g)
        self.assertEqual(cmds.ls(type="animCurve"), ["other_translateX"])
        cmds.undo()
        self.assertEqual(cmds.listConnections("loc.rotateY", source=True), ["loc_rotateY"])


class ApiCallbacksArentJobs(Case):
    def test_listjobs_leaves_out_openmaya_callbacks(self):
        from maya.api import OpenMaya as om

        before = set(cmds.scriptJob(listJobs=True) or [])
        ids = [om.MEventMessage.addEventCallback("timeChanged", lambda *a: None), om.MConditionMessage.addConditionCallback("playingBack", lambda *a: None)]
        self.assertEqual(set(cmds.scriptJob(listJobs=True) or []), before)
        cmds.scriptJob(killAll=True)
        om.MMessage.removeCallbacks(ids)


class AngleDefaults(Case):
    def test_an_angles_default_is_given_in_radians(self):
        cmds.createNode("transform", name="t")
        cmds.addAttr("t", longName="ang", attributeType="doubleAngle", defaultValue=0.5, keyable=True)
        self.assertAlmostEqual(cmds.getAttr("t.ang"), 28.6478897, places=5)
        self.assertAlmostEqual(cmds.attributeQuery("ang", node="t", listDefault=True)[0], 28.6478897, places=5)


class ClosedLines(Case):
    def test_two_points_make_a_periodic_line(self):
        c = cmds.curve(degree=1, periodic=True, point=[(0, 1, 0), (0, -1, 0), (0, 1, 0)], knot=[0, 1, 2])
        shape = cmds.listRelatives(c, shapes=True)[0]
        self.assertEqual((cmds.getAttr(shape + ".form"), cmds.getAttr(shape + ".spans"), cmds.getAttr(shape + ".degree")), (2, 2, 1))


class CompoundConnections(Case):
    def test_a_compound_lists_its_own_connections_only(self):
        cmds.createNode("transform", name="s")
        cmds.setKeyframe("s", attribute="translateX", time=1, value=2)
        self.assertIsNone(cmds.listConnections("s.translate", source=True, destination=False, plugs=True))
        self.assertEqual(cmds.listConnections("s.translateX", source=True, destination=False, plugs=True), ["s_translateX.output"])
        cmds.createNode("transform", name="d")
        cmds.connectAttr("d.translate", "s.rotate")
        self.assertEqual(cmds.listConnections("s.rotate", plugs=True), ["d.translate"])
        self.assertIsNone(cmds.listConnections("s.rotateX", plugs=True))


class Shear(Case):
    def test_zero_sets_and_more_is_unsupported(self):
        cmds.createNode("transform", name="t")
        self.assertTrue(cmds.attributeQuery("shearXY", node="t", writable=True))
        cmds.setAttr("t.shearXY", 0)
        cmds.setAttr("t.shear", 0, 0, 0)
        self.assertEqual(cmds.getAttr("t.shear"), [(0.0, 0.0, 0.0)])
        with self.assertRaises(maya.LilaUnsupportedError):
            cmds.setAttr("t.shearXY", 0.5)


class MayaExamples(Case):
    def test_poly_evaluate_area_and_format(self):
        cmds.polyCube(w=1, h=1, d=1)
        cmds.setAttr("pCube1.scaleY", 2)
        self.assertAlmostEqual(cmds.polyEvaluate(a=True), 6.0)
        self.assertAlmostEqual(cmds.polyEvaluate(wa=True), 10.0)
        cmds.polyPlane(n="plg", sx=4, sy=4, w=5, h=5)
        self.assertEqual(cmds.polyEvaluate("plg", v=True, f=True, fmt=True), "face=16 vertex=25")

    def test_alias_attr_counts_the_aliases_set(self):
        cmds.createNode("joint", name="elbow")
        self.assertEqual(cmds.aliasAttr("roll", "elbow.rx"), 1)
        cmds.createNode("blendShape", name="blender")
        self.assertEqual(cmds.aliasAttr("smile", "blender.w[0]", "frown", "blender.w[1]"), 2)

    def test_triangulate_and_soften_take_objects_and_faces(self):
        cmds.polyCube(n="plg1", sx=3, sy=3, sz=3)
        cmds.polyTriangulate("plg1.f[0:3]")
        self.assertEqual(cmds.polyEvaluate("plg1", f=True), 58)
        cmds.polyCube(n="plg2")
        cmds.polyTriangulate("plg2")
        self.assertEqual(cmds.polyEvaluate("plg2", f=True), 12)
        cmds.polySoftEdge("plg2", a=180)

    def test_poly_normal_reverses_objects_and_faces(self):
        cmds.polyPlane(n="flat", sx=1, sy=1, ch=False)
        cmds.polyNormal("flat", normalMode=0)
        self.assertIn("-1.0", cmds.polyInfo("flat.f[0]", faceNormals=True)[0])
        cmds.polyNormal("flat.f[0]", normalMode=0)
        self.assertNotIn("-1.0", cmds.polyInfo("flat.f[0]", faceNormals=True)[0])

    def test_cycle_check_answers_for_a_plug(self):
        cmds.createNode("transform", n="xNode")
        self.assertIs(cmds.cycleCheck("xNode.tx"), False)
        self.assertEqual(cmds.cycleCheck("xNode.tx", list=True), [])

    def test_skin_cluster_edit_takes_the_selected_mesh(self):
        cmds.select(clear=True)
        cmds.joint(name="joint1", position=(0, 0, 0))
        cmds.select(clear=True)
        cmds.joint(name="joint2", position=(0, 2, 0))
        cmds.polyPlane(name="pPlane1")
        skin = cmds.skinCluster("joint1", "pPlane1")[0]
        cmds.select("pPlane1")
        cmds.skinCluster(edit=True, ai="joint2")
        self.assertEqual(sorted(cmds.skinCluster(skin, query=True, influence=True)), ["joint1", "joint2"])

    def test_cone_takes_mayas_xyz_division_names(self):
        cmds.polyCone(sx=10, sy=15, sz=5)
        self.assertEqual(cmds.polyCone("pCone1", query=True, subdivisionsHeight=True), 15)
        self.assertEqual(cmds.polyCone("pCone1", query=True, subdivisionsCap=True), 5)

    def test_anim_layer_state_at_creation(self):
        cmds.animLayer("layer1", mute=True, solo=True, override=True, passthrough=False, lock=True)
        self.assertIs(cmds.animLayer("layer1", query=True, mute=True), True)
        self.assertIs(cmds.animLayer("layer1", query=True, lock=True), True)
        self.assertIs(cmds.animLayer("layer1", query=True, override=True), True)

    def test_hide_all_and_show_below_and_above(self):
        top = cmds.createNode("transform", name="grp")
        mid = cmds.createNode("transform", name="mid", parent=top)
        cmds.createNode("transform", name="leaf", parent=mid)
        cmds.createNode("transform", name="other")
        cmds.select("other")
        cmds.hide(all=True, clearSelection=True)
        self.assertFalse(cmds.getAttr("grp.visibility"))
        self.assertFalse(cmds.getAttr("other.visibility"))
        self.assertTrue(cmds.getAttr("mid.visibility"))
        self.assertEqual(cmds.ls(selection=True), [])
        cmds.hide("leaf")
        cmds.showHidden("leaf", above=True)
        self.assertTrue(cmds.getAttr("grp.visibility") and cmds.getAttr("leaf.visibility"))
        cmds.hide("mid", "leaf")
        cmds.showHidden("grp", below=True)
        self.assertTrue(cmds.getAttr("mid.visibility") and cmds.getAttr("leaf.visibility"))

    def test_poly_evaluate_with_no_flags_counts_everything(self):
        cmds.polyPlane(n="plg", sx=4, sy=4, w=5, h=5)
        cmds.select("plg.f[2]", "plg.f[4]")
        self.assertEqual(cmds.polyEvaluate(), {"edge": 40, "edgeComponent": 0, "face": 16, "faceComponent": 2, "shell": 1, "triangle": 32,
                                               "uvComponent": 0, "uvShell": 1, "uvcoord": 25, "vertex": 25, "vertexComponent": 0})
        cmds.polyCube(n="c")
        self.assertEqual(cmds.polyEvaluate("c", uvShell=True), 1)
        cmds.polyPlane(n="p1")
        cmds.polyPlane(n="p2")
        both = cmds.polyUnite("p1", "p2")[0]
        self.assertEqual(cmds.polyEvaluate(both, uvShell=True, shell=True), {"shell": 2, "uvShell": 2})

    def test_component_conversion_as_in_mayas_example(self):
        cmds.polyPlane(n="plg", sx=3, sy=3)
        self.assertEqual(cmds.polyListComponentConversion("plg.vtx[5:6]", "plg.vtx[9:10]", fv=True, tf=True, internal=True), ["plg.f[4]"])
        self.assertEqual(cmds.ls(cmds.polyListComponentConversion("plg.vtx[0]", "plg.vtx[3]", "plg.vtx[8]", tf=True), flatten=True),
                         ["plg.f[0]", "plg.f[2]", "plg.f[3]", "plg.f[6]"])
        self.assertEqual(cmds.polyListComponentConversion("plg", tf=True), ["plg.f[*]"])
        cmds.polyPlane(w=1, h=1, sx=1, sy=1)
        self.assertEqual(cmds.polyListComponentConversion("pPlane1.f[0]", ff=True, te=True), ["pPlane1.e[0:3]"])

    def test_skinning_methods_maya_lacks_are_unsupported(self):
        import maya
        cmds.select(clear=True)
        cmds.joint(name="j1")
        cmds.polyPlane(name="skinned")
        skin = cmds.skinCluster("j1", "skinned")[0]
        cmds.skinCluster(skin, edit=True, skinMethod=1)
        self.assertEqual(cmds.skinCluster(skin, query=True, skinMethod=True), 1)
        self.assertEqual(cmds.getAttr(skin + ".skinningMethod"), 1)
        with self.assertRaises(maya.LilaUnsupportedError):
            cmds.skinCluster(skin, edit=True, skinMethod=2)
        with self.assertRaises(maya.LilaUnsupportedError):
            cmds.setAttr(skin + ".skinningMethod", 2)
        import lila.ops as ops
        ops.setAttr(cmds.ls(skin)[0] + ".skinningMethod", 2)
        with self.assertRaises(maya.LilaUnsupportedError):
            cmds.getAttr(skin + ".skinningMethod")

    def test_angle_between_axis_angle(self):
        n = cmds.createNode("angleBetween")
        cmds.setAttr(n + ".vector1", 1, 0, 0)
        cmds.setAttr(n + ".vector2", 0, 1, 0)
        self.assertAlmostEqual(cmds.getAttr(n + ".axisAngle.angle"), 90.0)
        self.assertEqual([round(x, 6) for x in cmds.getAttr(n + ".axis")[0]], [0, 0, 1])
        self.assertAlmostEqual(cmds.getAttr(n + ".axisZ"), 1.0)
        self.assertEqual(cmds.attributeQuery("axisAngle", node=n, listChildren=True), ["axis", "angle"])
        cmds.createNode("transform", name="out")
        cmds.connectAttr(n + ".axisAngle.angle", "out.rx")
        self.assertAlmostEqual(cmds.getAttr("out.rx"), 90.0)

    def test_curve_replace_as_in_mayas_example(self):
        cmds.curve(p=[(0, 0, 0), (3, 5, 6), (5, 6, 7), (9, 9, 9)])
        self.assertEqual(cmds.curve("curve1", r=True, p=[(0, 0, 0), (3, 5, 6), (10, 12, 14), (9, 9, 9)]), "curve1")
        self.assertEqual([round(v, 6) for v in cmds.getAttr("curve1.cv[2]")[0]], [10, 12, 14])
        self.assertEqual(cmds.getAttr("curve1.spans"), 1)

    def test_connect_components_splits_a_face(self):
        p = cmds.polyPlane(name="sheet", subdivisionsX=4, subdivisionsY=4, constructionHistory=False)[0]
        cmds.polyConnectComponents(p + ".vtx[7]", p + ".vtx[11]")
        self.assertEqual(cmds.polyEvaluate(p, face=True, edge=True, vertex=True), {"vertex": 25, "edge": 41, "face": 17})
        self.assertEqual(cmds.polyInfo(p + ".e[40]", edgeToVertex=True)[0].split()[2:4], ["7", "11"])

    def test_ik_handle_names_a_missing_joint(self):
        cmds.select(clear=True)
        cmds.joint(name="joint1")
        with self.assertRaisesRegex(RuntimeError, "No object matches name: joint5"):
            cmds.ikHandle(sj="joint1", ee="joint5")

    def test_object_wildcards_expand(self):
        for i in (1, 2):
            cmds.createNode("transform", name=f"jt{i}")
            cmds.setKeyframe(f"jt{i}", attribute="tx", time=1, value=i)
        cmds.bakeResults("jt*", t=(1, 3), simulation=True)
        self.assertEqual(cmds.keyframe("jt2.tx", query=True, keyframeCount=True), 3)

    def test_move_and_rotate_values_with_units(self):
        import math
        n = cmds.createNode("transform", name="u")
        cmds.move("1in", "2cm", "0.5m", n)
        self.assertEqual([round(v, 6) for v in cmds.getAttr(n + ".t")[0]], [2.54, 2.0, 50.0])
        cmds.rotate("-10deg", "1rad", 0, n)
        self.assertEqual([round(v, 6) for v in cmds.getAttr(n + ".r")[0]], [-10.0, round(math.degrees(1), 6), 0.0])
        with self.assertRaises(RuntimeError):
            cmds.rotate("1in", 0, 0, n)

    def test_a_missing_object_is_mayas_error_not_an_index_error(self):
        cmds.select(clear=True)
        for call in (lambda: cmds.polySphere(query=True, radius=True), lambda: cmds.connectionInfo(isSource=True),
                     lambda: cmds.skinPercent(value=True, query=True), lambda: cmds.controller(edit=True, parent=True)):
            with self.assertRaises(RuntimeError) as e:
                call()
            self.assertNotIsInstance(e.exception, IndexError)

    def test_soft_mod_query_and_edit(self):
        cmds.polyPlane(name="sm")
        node = cmds.softMod("sm", falloffRadius=2.0)[0]
        self.assertEqual(len(cmds.ls(type="softMod")), 1)
        self.assertAlmostEqual(cmds.softMod(node, query=True, falloffRadius=True), 2.0)
        cmds.softMod(node, edit=True, falloffRadius=3.0)
        self.assertAlmostEqual(cmds.getAttr(node + ".falloffRadius"), 3.0)
        self.assertEqual(len(cmds.ls(type="softMod")), 1)

    def test_selecting_a_component_that_is_not_there(self):
        cmds.polyCube(name="sc")
        cmds.select(clear=True)
        for name in ("sc.vtx[99]", "sc.vtx[-1]"):
            with self.assertRaisesRegex(RuntimeError, "No object matches name"):
                cmds.select(name)
        self.assertEqual(cmds.ls(selection=True), [])
        cmds.select("sc.vtx[6:99]")
        self.assertEqual(cmds.ls(selection=True), ["sc.vtx[6:7]"])

    def test_skin_weight_list(self):
        cmds.polyPlane(name="wp", sx=2, sy=1)
        cmds.select(clear=True)
        cmds.joint(name="wj1", p=(-1, 0, 0))
        cmds.select(clear=True)
        cmds.joint(name="wj2", p=(1, 0, 0))
        skin = cmds.skinCluster("wj1", "wj2", "wp")[0]
        self.assertEqual(cmds.getAttr(skin + ".weightList", multiIndices=True), [0, 1, 2, 3, 4, 5])
        self.assertEqual(cmds.getAttr(skin + ".weightList[1].weights", multiIndices=True), [0, 1])
        self.assertEqual([round(w, 6) for w in cmds.getAttr(skin + ".weightList[1].weights")[0]], [0.5, 0.5])
        cmds.setAttr(skin + ".weightList[0].weights[0]", 0.25)
        cmds.setAttr(skin + ".wl[0].w[1]", 0.75)
        self.assertEqual([round(w, 6) for w in cmds.skinPercent(skin, "wp.vtx[0]", query=True, value=True)], [0.25, 0.75])
        self.assertAlmostEqual(cmds.getAttr(skin + ".weightList[0].weights[1]"), 0.75)
        with self.assertRaises(RuntimeError):
            cmds.setAttr(skin + ".weightList[0].weights[7]", 0.5)

    def test_children_of_default_cameras_are_unsupported(self):
        import maya
        with self.assertRaises(maya.LilaUnsupportedError):
            cmds.createNode("joint", parent="top")
        with self.assertRaises(maya.LilaUnsupportedError):
            cmds.parent(cmds.createNode("transform"), "persp")
        self.assertEqual(cmds.ls(type="joint"), [])

    def test_uv_components_are_unsupported_by_name(self):
        import maya
        cmds.polyCube(name="uvc")
        for call in (lambda: cmds.select("uvc.map[4]"), lambda: cmds.ls("uvc.map[*]", flatten=True), lambda: cmds.xform("uvc.map[2]", query=True, t=True)):
            with self.assertRaisesRegex(maya.LilaUnsupportedError, "map"):
                call()
        cmds.curve(name="uvcurve", p=[(0, 0, 0), (1, 1, 0), (2, 0, 0), (3, 1, 0)])
        with self.assertRaises(maya.LilaUnsupportedError):
            cmds.ls("uvcurve.u[0.5]")
        self.assertEqual(cmds.ls("uvcurve.e[0]"), [])

    def test_date_parts(self):
        import re
        self.assertRegex(cmds.date(shortDate=True), r"^\d\d/\d\d$")
        self.assertRegex(cmds.date(time=True), r"^\d\d:\d\d:\d\d$")
        self.assertTrue(re.match(r"^\d{4}/\d\d/\d\d$", cmds.date(date=True)))


class BlendShapeWeightAliases(Case):
    def test_weights_go_by_their_targets_names(self):
        body = cmds.polyPlane(name="body", ch=False)[0]
        a, b = cmds.polyPlane(name="tgtA", ch=False)[0], cmds.polyPlane(name="tgtB", ch=False)[0]
        bs = cmds.blendShape(a, body)[0]
        cmds.blendShape(bs, edit=True, target=(body, 1, b, 1.0))
        self.assertEqual(cmds.listAttr(bs + ".weight", multi=True), ["tgtA", "tgtB"])
        self.assertEqual(cmds.aliasAttr(bs, query=True), ["tgtA", "weight[0]", "tgtB", "weight[1]"])
        self.assertEqual(cmds.getAttr(bs + ".weight", multiIndices=True), [0, 1])


class SelectKeyAdd(Case):
    def test_add_and_add_to_keep_the_selection(self):
        cmds.createNode("transform", name="ctl")
        for t in (1, 5, 10):
            cmds.setKeyframe("ctl", attribute="tx", time=t, value=t)
        cmds.selectKey("ctl.translateX", time=(5, 5))
        cmds.selectKey("ctl_translateX", add=True, time=(10, 10))
        self.assertEqual(cmds.keyframe("ctl_translateX", query=True, selected=True, timeChange=True), [5.0, 10.0])
        cmds.selectKey("ctl_translateX", addTo=True, time=(1, 1))
        self.assertEqual(len(cmds.keyframe("ctl_translateX", query=True, selected=True, timeChange=True)), 3)


class OlderPython(unittest.TestCase):
    def test_what_mayas_pythons_had(self):
        import collections
        import imp  # noqa: F401
        import logging

        class Two(unittest.TestCase):
            def test_a(self):
                pass

            def test_b(self):
                pass

        self.assertEqual(unittest.makeSuite(Two).countTestCases(), 2)
        self.assertEqual(list(unittest.getTestCaseNames(Two, "test")), ["test_a", "test_b"])
        self.assertIs(collections.Mapping, collections.abc.Mapping)
        self.assertTrue(callable(logging._acquireLock))

    def test_distutils_without_setuptools(self):
        from maya import _pycompat

        parts = _pycompat._distutils()
        version = parts["distutils.version"]
        self.assertGreater(version.LooseVersion("1.10.2"), version.LooseVersion("1.9"))
        self.assertLess(version.StrictVersion("1.2b1"), version.StrictVersion("1.2"))
        self.assertEqual(version.StrictVersion("1.2"), version.StrictVersion("1.2.0"))
        self.assertEqual(parts["distutils.util"].strtobool("Off"), 0)
        self.assertIs(parts["distutils"].version, version)


class StringFromObject(Case):
    def test_a_dict_is_stored_as_python_writes_it(self):
        cmds.createNode("network", name="holder")
        cmds.addAttr("holder", longName="data", dataType="string")
        cmds.setAttr("holder.data", {"tabs": []}, type="string")
        self.assertEqual(cmds.getAttr("holder.data"), "{'tabs': []}")


class FlagTypes(Case):
    def test_maya_flag_types(self):
        c = cmds.curve(d=3.0, p=[(0, 0, 0), (1, 0, 0), (2, 1, 0), (3, 0, 0)])
        self.assertEqual(cmds.getAttr(cmds.listRelatives(c, shapes=True)[0] + ".degree"), 3)
        ball = cmds.polySphere()[0]
        node = cmds.cluster(ball)[0]
        cmds.percent(node, ball + ".vtx[0]", v=0.5)
        cmds.percent(node, ball + ".vtx[0]", v=0.5, multiplyPercent=True)
        cmds.percent(node, ball + ".vtx[0]", v=0.1, addPercent=True)
        self.assertAlmostEqual(cmds.percent(node, ball + ".vtx[0]", query=True, v=True)[0], 0.35, 5)


class MayaFlagNames(Case):
    def test_short_and_long_names_are_mayas(self):
        cmds.createNode("transform", name="t")
        cmds.addAttr("t", longName="mode", attributeType="enum", enumName="a:b")
        self.assertEqual(cmds.attributeQuery("mode", node="t", e=True), True)
        self.assertEqual(cmds.attributeQuery("translateX", node="t", sn=True), "tx")
        self.assertEqual(cmds.file(newFile=True, force=True), "untitled")
        self.assertEqual(cmds.namespace(addNamespace="ns"), "ns")


class Containers(Case):
    def test_nodes_made_while_current_are_members(self):
        loc = cmds.spaceLocator()[0]
        con = cmds.container(name="eq", current=True)
        md = cmds.createNode("multiplyDivide")
        cmds.connectAttr(loc + ".tx", md + ".input1X")
        cmds.container(con, edit=True, current=False)
        cmds.createNode("transform", name="outside")
        self.assertEqual(cmds.container(con, query=True, nodeList=True), [md])
        self.assertEqual(cmds.container(con, query=True, connectionList=True), [loc + ".translateX"])
        cmds.addAttr(con, longName="_x", attributeType="double")
        cmds.container(con, edit=True, publishAndBind=[con + "._x", "x"])
        cmds.setAttr(con + ".x", 3)
        self.assertEqual(cmds.getAttr(con + "._x"), 3.0)


class AngleBetween(Case):
    def test_mayas_plug_names(self):
        n = cmds.createNode("angleBetween")
        cmds.setAttr(n + ".vector1X", 1)
        cmds.setAttr(n + ".vector2", 0, 1, 0)
        self.assertAlmostEqual(cmds.getAttr(n + ".angle"), 90.0)


class UpAxis(Case):
    def tearDown(self):
        import _lila

        _lila.set_pref("general", "/scene/upAxis", "y", False)
        _lila.math.set_up_axis("y")

    def test_up_axis_is_the_preference(self):
        cmds.upAxis(axis="z")
        self.assertEqual(cmds.upAxis(query=True, axis=True), "z")
        cmds.upAxis(axis="y")
        self.assertEqual(cmds.upAxis(query=True, axis=True), "y")


class KeyframeOptions(Case):
    def test_respect_keyable_and_a_one_frame_range(self):
        cmds.createNode("transform", name="t")
        cmds.addAttr("t", longName="fixed", attributeType="double")
        cmds.setKeyframe("t.fixed", value=2, respectKeyable=True)
        self.assertIsNone(cmds.keyframe("t.fixed", query=True))
        cmds.setKeyframe("t.tx", value=2, time=(4, 4))
        self.assertEqual(cmds.keyframe("t.tx", query=True, timeChange=True), [4.0])
        with self.assertRaises(maya.LilaUnsupportedError):
            cmds.setKeyframe("t.tx", value=2, time=(4, 8))


class DoNotWrite(Case):
    def test_a_dag_node_that_is_not_written_takes_its_children_out_of_the_save(self):
        from maya.api import OpenMaya as om
        import lila.ops

        group = cmds.createNode("transform", name="temp")
        cmds.createNode("transform", name="kid", parent=group)
        cmds.createNode("transform", name="keep")
        sel = om.MSelectionList()
        sel.add(group)
        om.MFnDependencyNode(sel.getDependNode(0)).setDoNotWrite(True)
        path = os.path.join(tempfile.mkdtemp(), "s.lila")
        lila.ops.saveScene(path)
        lila.ops.openScene(path, force=True)
        self.assertEqual(cmds.ls(type="transform"), ["keep"])


class JointReparent(Case):
    def test_a_joint_keeps_its_rotate_and_orient_takes_the_rest(self):
        cmds.select(clear=True)
        cmds.joint(name="a")
        cmds.joint(name="b", position=(3, 1, 0))
        cmds.joint("a", edit=True, orientJoint="xyz", secondaryAxisOrient="yup", children=True)
        cmds.setAttr("b.rotate", 10, 20, 30)
        world = cmds.xform("b", query=True, worldSpace=True, matrix=True)
        c = cmds.parent(cmds.createNode("joint", name="c", parent="b"), "a")[0]
        self.near(cmds.xform(c, query=True, worldSpace=True, matrix=True), world, 5)
        self.assertEqual(cmds.getAttr(c + ".rotate"), [(0.0, 0.0, 0.0)])


class ImportedShapeNames(Case):
    def test_a_shape_keeps_its_name_from_the_file(self):
        path = os.path.join(tempfile.mkdtemp(), "box.ma")
        with open(path, "w") as f:
            f.write('//Maya ASCII 2022 scene\nrequires maya "2022";\ncreateNode transform -n "c";\ncreateNode mesh -n "myMesh" -p "c";\n'
                    'createNode polyCube -n "pc";\nconnectAttr "pc.out" "myMesh.i";\n')
        cmds.file(path, i=True)
        self.assertEqual(cmds.listRelatives("c", shapes=True), ["myMesh"])
        cmds.file(path, i=True, namespace="two")
        self.assertEqual(cmds.listRelatives("two:c", shapes=True), ["two:myMesh"])


class InertPolySplit(Case):
    def test_an_unconnected_poly_split_is_a_node(self):
        node = cmds.createNode("polySplit")
        self.assertEqual((node, cmds.nodeType(node)), ("polySplit1", "polySplit"))


class MayaModules(Case):
    def test_a_module_file_sets_paths_and_runs_its_user_setup(self):
        from maya import _modules

        root = tempfile.mkdtemp()
        os.makedirs(os.path.join(root, "mods"))
        os.makedirs(os.path.join(root, "tool", "scripts"))
        with open(os.path.join(root, "mods", "tool.mod"), "w") as f:
            f.write("+ MAYAVERSION:2018 tool 1.0 ../tool\nTOOL_OLD := .\n\n+ MAYAVERSION:%s tool 1.0 ../tool\nTOOL_ROOT := .\nTOOL_FLAG = yes\n" % _modules.VERSION)
        with open(os.path.join(root, "tool", "scripts", "userSetup.py"), "w") as f:
            f.write("import os\nos.environ['TOOL_SETUP_RAN'] = '1'\n")
        saved_path, saved_env = list(sys.path), dict(os.environ)
        try:
            os.environ["MAYA_MODULE_PATH"] = os.path.join(root, "mods")
            _modules.load()
            scripts = os.path.join(root, "tool", "scripts").replace("\\", "/")
            self.assertIn(scripts, sys.path)
            self.assertEqual((os.environ.get("TOOL_FLAG"), os.environ.get("TOOL_OLD")), ("yes", None))
            self.assertEqual(os.path.normpath(os.environ["TOOL_ROOT"]), os.path.normpath(os.path.join(root, "tool")))
            _modules.run_user_setup()
            self.assertEqual(os.environ.get("TOOL_SETUP_RAN"), "1")
        finally:
            sys.path[:] = saved_path
            os.environ.clear()
            os.environ.update(saved_env)
            _modules.loaded.clear()


class PrimitiveNodeAttributes(Case):
    def test_primitive_nodes_use_mayas_attribute_names(self):
        cube, node = cmds.polyCube()
        cmds.setAttr(node + ".subdivisionsWidth", 2)
        cmds.setAttr(node + ".sh", 3)
        self.assertEqual((cmds.polyCube(node, query=True, subdivisionsX=True), cmds.getAttr(node + ".subdivisionsHeight")), (2, 3))
        plane, pnode = cmds.polyPlane(height=4)
        self.assertEqual(cmds.getAttr(pnode + ".height"), 4)


class PrimitiveAxis(Case):
    def test_an_x_or_z_axis_keeps_history(self):
        cube, node = cmds.polyCylinder(axis=(1, 0, 0), height=4)
        self.near(cmds.exactWorldBoundingBox(cube)[0::3], [-2, 2], 5)
        cmds.setAttr(node + ".height", 6)
        self.near(cmds.exactWorldBoundingBox(cube)[0::3], [-3, 3], 5)
        self.assertEqual(cmds.polyCylinder(axis=(0, 0, 1))[1], "polyCylinder2")


class ExpressionNoise(Case):
    def test_noise_is_unsupported(self):
        cmds.createNode("transform", name="t")
        with self.assertRaises(maya.LilaUnsupportedError):
            cmds.expression(string="t.tx = noise(time);")


class InertShapes(Case):
    def test_a_render_sphere_holds_data_and_draws_nothing(self):
        shape = cmds.createNode("renderSphere")
        cmds.setAttr(shape + ".radius", 0)
        node = cmds.rename(cmds.listRelatives(shape, parent=True)[0], "holder")
        cmds.addAttr(node, longName="data", dataType="string")
        cmds.setAttr(node + ".data", "x", type="string")
        self.assertEqual((cmds.nodeType(node), cmds.nodeType(cmds.listRelatives(node, shapes=True)[0])), ("transform", "renderSphere"))
        self.assertEqual(cmds.ls(type="renderSphere"), ["holderShape"])
        self.assertEqual(cmds.getAttr(node + ".data"), "x")


class BoxOfDependencyNodes(Case):
    def test_nodes_outside_the_hierarchy_add_nothing(self):
        cmds.polyCube(name="box")
        net = cmds.createNode("network")
        self.near(cmds.exactWorldBoundingBox(["box", net]), [-0.5, -0.5, -0.5, 0.5, 0.5, 0.5], 5)


class MixedSelection(Case):
    def test_objects_and_components_in_one_select(self):
        loc = cmds.spaceLocator(name="loc")[0]
        cmds.polyCube(name="body")
        cmds.select([loc, "body.f[0]"])
        self.assertEqual(cmds.ls(selection=True), ["loc", "body.f[0]"])
        cmds.select([loc, "body.f[1]"], deselect=True)
        self.assertEqual(cmds.ls(selection=True), ["body.f[0]"])


class UndoableTime(Case):
    def test_current_time_is_an_undo_step(self):
        cmds.currentTime(5)
        cmds.currentTime(7)
        cmds.undo()
        self.assertEqual(cmds.currentTime(query=True), 5)
        cmds.redo()
        self.assertEqual(cmds.currentTime(query=True), 7)


class LsOfNothing(Case):
    def test_an_empty_list_names_nothing(self):
        cmds.polyCube()
        self.assertEqual(cmds.ls([]), [])
        self.assertTrue(cmds.ls())


class ConnectIntoComputed(Case):
    def test_connecting_into_shear_or_weights_is_unsupported(self):
        d = cmds.createNode("decomposeMatrix")
        cmds.createNode("transform", name="t")
        with self.assertRaises(maya.LilaUnsupportedError):
            cmds.connectAttr(d + ".outputShear", "t.shear", force=True)
        cmds.polySphere(name="ball")
        node = cmds.cluster("ball")[0]
        cmds.addAttr("t", longName="w", attributeType="double")
        with self.assertRaises(maya.LilaUnsupportedError):
            cmds.connectAttr("t.w", node + ".weightList[0].weights[0]")


class DeformerNames(Case):
    def test_deformers_take_mayas_default_names(self):
        cmds.polySphere(name="ball")
        self.assertEqual(cmds.deltaMush("ball"), ["deltaMush1"])
        self.assertEqual(cmds.nonLinear("ball", type="bend"), ["bend1", "bend1Handle"])
        self.assertEqual(cmds.softMod("ball"), ["softMod1", "softMod1Handle"])
        self.assertEqual(cmds.nonLinear("ball", type="twist", name="spin"), ["spin", "spinHandle"])
        self.assertEqual(cmds.deformer("ball", type="deltaMush"), ["deltaMush2"])


class DeformerWeightList(Case):
    def test_weight_list_reads_and_writes_the_weight_map(self):
        cmds.polySphere(name="ball")
        node = cmds.cluster("ball")[0]
        self.assertEqual(cmds.getAttr(node + ".weightList[0].weights[3]"), 1.0)
        cmds.setAttr(node + ".weightList[0].weights[3]", 0.25)
        cmds.setAttr(node + ".weightList[0].weights[0:2]", 0.5, 0.5, 0.5, size=3)
        self.near(cmds.getAttr(node + ".wl[0].w[0:4]"), [0.5, 0.5, 0.5, 0.25, 1.0], 5)
        import lila.ops

        self.near(lila.ops.deformerWeights(node)[:4], [0.5, 0.5, 0.5, 0.25], 5)
        with self.assertRaises(RuntimeError):
            cmds.getAttr(node + ".weightList[1].weights[0]")


class ClusterRelative(Case):
    def test_clusters_are_not_relative(self):
        cmds.polySphere(name="ball")
        node = cmds.cluster("ball")[0]
        self.assertFalse(cmds.getAttr(node + ".relative"))
        cmds.setAttr(node + ".relative", False)
        with self.assertRaises(maya.LilaUnsupportedError):
            cmds.setAttr(node + ".relative", True)


class ReorderDeformers(Case):
    def test_the_second_deforms_just_before_the_first(self):
        cmds.polySphere(name="ball")
        for name in ("one", "two", "three"):
            cmds.cluster("ball", name=name)
        history = lambda: [h for h in cmds.listHistory("ball", pruneDagObjects=True) if h in ("one", "two", "three")]
        self.assertEqual(history(), ["three", "two", "one"])
        cmds.reorderDeformers("three", "one", "ball")
        self.assertEqual(history(), ["three", "one", "two"])
        cmds.reorderDeformers("two", "three", "ball")
        self.assertEqual(history(), ["one", "two", "three"])
        cmds.undo()
        self.assertEqual(history(), ["three", "one", "two"])


class NoProxies(Case):
    def test_used_as_proxy_is_false(self):
        cmds.createNode("transform", name="src")
        cmds.addAttr("src", longName="blink", attributeType="double")
        self.assertFalse(cmds.addAttr("src.blink", query=True, usedAsProxy=True))


class LayerMembers(Case):
    def test_edit_attribute_adds_a_plug_through_a_blend(self):
        cmds.createNode("transform", name="node")
        cmds.setKeyframe("node", attribute="tx", time=1, value=1)
        layer = cmds.animLayer("layer1")
        cmds.animLayer(layer, edit=True, attribute="node.tx")
        blend, out = cmds.listConnections("node.tx", source=True, plugs=True)[0].split(".")
        self.assertIn("animBlendNodeBase", cmds.nodeType(blend, inherited=True))
        base = f"{blend}.inputA{out[len('output'):]}"
        self.assertTrue(cmds.nodeType(cmds.listConnections(base, source=True)[0]).startswith("animCurve"))


class UniqueNamesReturned(Case):
    def test_parent_and_duplicate_name_what_they_return_uniquely(self):
        for group in ("grpA", "grpB"):
            cmds.createNode("transform", name=group)
            mesh = cmds.polyPlane(name="body", constructionHistory=False)[0]
            moved = cmds.parent(mesh, group)[0]
        self.assertEqual(moved, "grpB|body")
        self.assertEqual(cmds.duplicate("grpA|body", fullPath=True)[0], "|grpA|body1")


class PlaybackSpeed(Case):
    def tearDown(self):
        cmds.playbackOptions(playbackSpeed=1, maxPlaybackSpeed=0)

    def test_maya_speed_numbers(self):
        for speed, cap in ((0, 0), (0, 1), (1, 0), (0.25, 0), (2, 0)):
            cmds.playbackOptions(playbackSpeed=speed, maxPlaybackSpeed=cap)
            self.assertEqual((cmds.playbackOptions(query=True, playbackSpeed=True), cmds.playbackOptions(query=True, maxPlaybackSpeed=True)), (speed, cap))
        with self.assertRaises(maya.LilaUnsupportedError):
            cmds.playbackOptions(maxPlaybackSpeed=2)


class HistoryLevels(Case):
    def test_levels_counts_steps_upstream_of_the_node(self):
        cmds.polyCube(name="box")
        node = cmds.deltaMush("box")[0]
        shape = cmds.listRelatives("box", shapes=True)[0]
        self.assertEqual(cmds.listHistory(shape, levels=1), [shape, node])
        self.assertIn("polyCube1", cmds.listHistory(shape, levels=2))


class Aliases(Case):
    def test_an_alias_names_its_plug(self):
        cmds.createNode("transform", name="ctl")
        cmds.aliasAttr("slide", "ctl.translateX")
        cmds.setAttr("ctl.slide", 5.0)
        self.assertEqual(cmds.getAttr("ctl.translateX"), 5.0)
        self.assertEqual(cmds.aliasAttr("ctl", query=True), ["slide", "translateX"])
        self.assertTrue(cmds.attributeQuery("slide", node="ctl", exists=True))
        cmds.aliasAttr("ctl.slide", remove=True)
        with self.assertRaises(RuntimeError):
            cmds.getAttr("ctl.slide")


class CurrentNamespace(Case):
    def tearDown(self):
        cmds.namespace(set=":")

    def test_new_nodes_go_into_the_current_namespace(self):
        cmds.namespace(add="char01")
        cmds.namespace(set="char01")
        npo = cmds.createNode("transform", name="arm_npo")
        ctl = cmds.createNode("transform", name="arm_ctl", parent=npo)
        box = cmds.polyCube(name="box")
        rooted = cmds.createNode("transform", name=":rooted")
        self.assertEqual((npo, ctl, box[0], rooted), ("char01:arm_npo", "char01:arm_ctl", "char01:box", "rooted"))
        self.assertEqual(cmds.listRelatives(box[0], shapes=True), ["char01:boxShape"])
        self.assertEqual(mel.eval('createNode "transform" -n "fromMel"'), "char01:fromMel")
        cmds.undo()
        self.assertFalse(cmds.objExists("char01:fromMel") or cmds.objExists("fromMel"))
        cmds.namespace(set=":")
        self.assertEqual(cmds.createNode("transform", name="later"), "later")


class RecursiveLs(Case):
    def test_a_plain_name_is_found_in_namespaces(self):
        cmds.namespace(add="char")
        cmds.createNode("transform", name="char:head")
        cmds.createNode("transform", name="head")
        self.assertEqual(sorted(cmds.ls("head", recursive=True, long=True)), ["|char:head", "|head"])
        self.assertEqual(cmds.ls("head", long=True), ["|head"])

    def test_an_attribute_pattern_is_found_in_namespaces(self):
        cmds.namespace(add="ns")
        for name in ("holder", "ns:other", "ns:bare"):
            cmds.createNode("network", name=name)
        for name in ("holder", "ns:other"):
            cmds.addAttr(name, longName="tag", dataType="string")
        self.assertEqual(sorted(cmds.ls("*.tag", objectsOnly=True, recursive=True)), ["holder", "ns:other"])
        self.assertEqual(cmds.ls("*.tag"), ["holder.tag"])


class NamespacesGo(Case):
    def test_a_new_scene_has_none_of_the_last_ones(self):
        import lila.ops as ops

        cmds.namespace(add="chrA")
        cmds.file(new=True, force=True)
        self.assertFalse(cmds.namespace(exists="chrA"))
        cmds.namespace(add="chrA")
        ops.newScene()
        self.assertFalse(cmds.namespace(exists="chrA"))


class SelectedKeys(Case):
    def test_keyframe_without_objects_moves_the_selected_keys(self):
        cmds.createNode("transform", name="ctl")
        for t in (1, 5, 10):
            cmds.setKeyframe("ctl", attribute="tx", time=t, value=t)
        cmds.selectKey("ctl.translateX", time=(5, 5))
        self.assertEqual(cmds.keyframe(query=True, selected=True, name=True), ["ctl_translateX"])
        self.assertEqual(cmds.keyframe(edit=True, relative=True, timeChange=2, option="over"), 1)
        self.assertEqual(cmds.keyframe("ctl.translateX", query=True, timeChange=True), [1.0, 7.0, 10.0])
        self.assertEqual(cmds.keyframe("ctl.translateX", query=True, selected=True), [7.0])


class UndoInChunks(Case):
    def test_undo_inside_an_open_chunk(self):
        cmds.polyCube(name="box")
        cmds.setAttr("box.tx", 1)
        cmds.undoInfo(openChunk=True)
        cmds.undoInfo(openChunk=True)
        cmds.setAttr("box.tx", 5)
        cmds.setAttr("box.ty", 2)
        cmds.undoInfo(closeChunk=True)
        cmds.undo()
        cmds.undoInfo(closeChunk=True)
        self.assertEqual(cmds.getAttr("box.t"), [(1.0, 0.0, 0.0)])

    def test_nothing_to_undo_warns(self):
        cmds.flushUndo()
        self.assertIsNone(cmds.undo())
        self.assertIsNone(cmds.redo())


class PythonPlugins(Case):
    SOURCE = """
import maya.api.OpenMaya as om
from maya import cmds


def maya_useNewAPI():
    pass


class Bump(om.MPxCommand):
    def doIt(self, args):
        db = om.MArgDatabase(self.syntax(), args)
        node = db.getObjectStrings()[0]
        by = db.flagArgumentDouble("by", 0) if db.isFlagSet("by") else 1.0
        cmds.setAttr(node + ".tx", cmds.getAttr(node + ".tx") + by)
        self.setResult(cmds.getAttr(node + ".tx"))

    def isUndoable(self):
        return True


def syntax():
    s = om.MSyntax()
    s.addFlag("-b", "-by", om.MSyntax.kDouble)
    return s


def initializePlugin(plugin):
    om.MFnPlugin(plugin, "Studio", "1.2").registerCommand("bump", Bump, syntax)


def uninitializePlugin(plugin):
    om.MFnPlugin(plugin).deregisterCommand("bump")
"""

    def test_a_command_from_a_python_plugin(self):
        path = os.path.join(tempfile.mkdtemp(), "bumper.py")
        with open(path, "w") as f:
            f.write(self.SOURCE)
        self.assertEqual(cmds.loadPlugin(path), ["bumper"])
        try:
            self.assertEqual((cmds.pluginInfo("bumper", query=True, version=True), cmds.pluginInfo("bumper", query=True, command=True)), ("1.2", ["bump"]))
            cmds.createNode("transform", name="t")
            self.assertEqual(cmds.bump("t", by=2.5), 2.5)
            cmds.undo()
            self.assertEqual(cmds.getAttr("t.tx"), 0.0)
            cmds.redo()
            self.assertEqual(cmds.getAttr("t.tx"), 2.5)
        finally:
            cmds.unloadPlugin("bumper")
        self.assertFalse(hasattr(cmds, "bump") or cmds.pluginInfo("bumper", query=True, loaded=True))

    def test_a_compiled_plugin_is_unsupported(self):
        with self.assertRaises(maya.LilaUnsupportedError):
            cmds.loadPlugin("mgear_solvers")


class UndoState(Case):
    def test_state_off_empties_the_queue(self):
        cmds.createNode("transform", name="t")
        cmds.undoInfo(state=False)
        cmds.undoInfo(state=True)
        cmds.undo()
        self.assertTrue(cmds.objExists("t"))

    def test_undoing_past_what_was_done_with_recording_off(self):
        cmds.createNode("transform", name="t")
        cmds.rename("t", "u")
        cmds.undoInfo(stateWithoutFlush=False)
        cmds.delete("u")
        cmds.undoInfo(stateWithoutFlush=True)
        cmds.undo()
        cmds.undo()
        cmds.redo()
        self.assertFalse(cmds.objExists("u"))


class CurveFiles(Case):
    def keyed(self):
        cmds.polyCube(name="c")
        for t, v in ((1, 0), (5, 2), (9, -1)):
            cmds.setKeyframe("c", attribute=["tx", "rx", "sx"], time=t, value=v)
        cmds.keyTangent("c", attribute="tx", time=(5, 5), inTangentType="linear", outTangentType="step")
        cmds.keyTangent("c", attribute="rx", time=(5, 5), inAngle=20, outAngle=-35)
        cmds.setInfinity("c", attribute="tx", postInfinite="cycle", preInfinite="oscillate")
        return cmds.listConnections("c", type="animCurve")

    def test_infinity_numbers_are_mayas(self):
        curve = self.keyed()[0]
        self.assertEqual(cmds.getAttr(curve + ".pst"), 3)
        self.assertEqual(cmds.getAttr(curve + ".preInfinity"), 5)
        self.assertEqual(cmds.getAttr(curve + ".postInfinity", asString=True), "cycle")
        cmds.setAttr(curve + ".postInfinity", 4)
        self.assertEqual(cmds.setInfinity("c", attribute="tx", query=True, postInfinite=True), ["cycleRelative"])
        with self.assertRaises(RuntimeError):
            cmds.setAttr(curve + ".postInfinity", 2)

    def test_curves_that_drive_nothing_import(self):
        path = os.path.join(tempfile.mkdtemp(), "anim.ma")
        with open(path, "w") as f:
            f.write('currentUnit -l centimeter -a degree -t film;\ncreateNode animCurveTL -n "CURVE1";\n\tsetAttr -s 2 ".ktv[0:1]"  1 0 10 5;\n'
                    '\tsetAttr ".pst" 3;\n')
        made = cmds.file(path, i=True, groupLocator=True, returnNewNodes=True, namespace="IMP")
        self.assertEqual(made, ["IMP:CURVE1"])
        self.assertEqual(cmds.keyframe("IMP:CURVE1", query=True, valueChange=True), [0.0, 5.0])
        self.assertEqual(cmds.getAttr("IMP:CURVE1.postInfinity"), 3)

    def test_ma_isnt_written(self):
        self.keyed()
        cmds.select(cmds.listConnections("c", type="animCurve"))
        with self.assertRaises(maya.LilaUnsupportedError):
            cmds.file(os.path.join(tempfile.mkdtemp(), "a.ma"), force=True, type="mayaAscii", exportSelected=True)


class QuatAndMathNodes(Case):
    def quat(self, node, attr="outputQuat"):
        return [cmds.getAttr(f"{node}.{attr}{c}") for c in "XYZW"]

    def test_euler_to_quat_composes_axes_like_maya(self):
        e = cmds.createNode("eulerToQuat")
        cmds.setAttr(e + ".inputRotate", 270, 0, 0)
        self.near(self.quat(e), [math.sqrt(0.5), 0, 0, -math.sqrt(0.5)])
        cmds.setAttr(e + ".inputRotate", 10, 20, 30)
        cmds.setAttr(e + ".inputRotateOrder", 2)
        back = cmds.createNode("quatToEuler")
        cmds.connectAttr(e + ".outputQuat", back + ".inputQuat")
        cmds.setAttr(back + ".inputRotateOrder", 2)
        self.near(cmds.getAttr(back + ".outputRotate")[0], [10, 20, 30])

    def test_product_rotates_by_the_first_then_the_second(self):
        a = cmds.createNode("eulerToQuat")
        cmds.setAttr(a + ".inputRotateX", 90)
        b = cmds.createNode("eulerToQuat")
        cmds.setAttr(b + ".inputRotateY", 90)
        p = cmds.createNode("quatProd")
        cmds.connectAttr(a + ".outputQuat", p + ".input1Quat")
        cmds.connectAttr(b + ".outputQuat", p + ".input2Quat")
        both = cmds.createNode("eulerToQuat")
        cmds.setAttr(both + ".inputRotate", 90, 90, 0)
        self.near(self.quat(p), self.quat(both))
        inv = cmds.createNode("quatInvert")
        cmds.connectAttr(p + ".outputQuat.outputQuatW", inv + ".inputQuat.inputQuatW")
        self.assertEqual(cmds.listConnections(inv + ".inputQuatW", plugs=True), [p + ".outputQuatW"])

    def test_quat_slerp_has_mayas_plugs(self):
        s = cmds.createNode("quatSlerp")
        self.assertEqual(cmds.nodeType(s), "quatSlerp")
        a = cmds.createNode("eulerToQuat")
        cmds.setAttr(a + ".inputRotateX", 90)
        cmds.connectAttr(a + ".outputQuat", s + ".input2Quat")
        cmds.setAttr(s + ".inputT", 0.5)
        self.near(self.quat(s), [math.sin(math.radians(22.5)), 0, 0, math.cos(math.radians(22.5))])

    def test_math_nodes(self):
        f = cmds.createNode("floatMath")
        cmds.setAttr(f + ".floatB", 0.25)
        cmds.setAttr(f + ".operation", 1)
        self.assertAlmostEqual(cmds.getAttr(f + ".outFloat"), 0.75)
        k = cmds.createNode("floatConstant")
        cmds.setAttr(k + ".inFloat", 3)
        m = cmds.createNode("multiply")
        cmds.connectAttr(k + ".outFloat", m + ".input[0]")
        cmds.setAttr(m + ".input[1]", 4)
        total = cmds.createNode("sum")
        cmds.connectAttr(m + ".output", total + ".input[0]")
        cmds.setAttr(total + ".input[1]", 2)
        self.assertAlmostEqual(cmds.getAttr(total + ".output"), 14)
        d = cmds.createNode("divide")
        cmds.setAttr(d + ".input1", 3)
        cmds.setAttr(d + ".input2", 4)
        self.assertAlmostEqual(cmds.getAttr(d + ".output"), 0.75)
        cmds.createNode("transform", name="t")
        cmds.setAttr("t.translate", 1, 2, 3)
        row = cmds.createNode("rowFromMatrix")
        cmds.connectAttr("t.worldMatrix[0]", row + ".matrix")
        cmds.setAttr(row + ".input", 3)
        self.near(cmds.getAttr(row + ".output")[0], [1, 2, 3, 1])
        col = cmds.createNode("columnFromMatrix")
        cmds.connectAttr("t.worldMatrix[0]", col + ".matrix")
        cmds.setAttr(col + ".input", 3)
        self.near(cmds.getAttr(col + ".output")[0], [0, 0, 0, 1])


class Follicles(Case):
    def follicle(self):
        cmds.polyPlane(name="skin", width=10, height=10, subdivisionsX=4, subdivisionsY=4)
        cmds.setAttr("skin.translateY", 2)
        shape = cmds.createNode("follicle", name="a_FOLShape")
        fol = cmds.listRelatives(shape, parent=True)[0]
        cmds.connectAttr(shape + ".outTranslate", fol + ".translate")
        cmds.connectAttr(shape + ".outRotate", fol + ".rotate")
        cmds.connectAttr("skinShape.outMesh", shape + ".inputMesh")
        cmds.connectAttr("skinShape.worldMatrix[0]", shape + ".inputWorldMatrix")
        cmds.setAttr(shape + ".parameterU", 0.25)
        cmds.setAttr(shape + ".parameterV", 0.75)
        return shape, fol

    def test_a_follicle_follows_its_mesh_at_a_uv(self):
        shape, fol = self.follicle()
        self.assertEqual((fol, cmds.nodeType(shape)), ("a_FOL", "follicle"))
        self.assertEqual(cmds.ls(type="follicle"), [shape])
        self.near(cmds.xform(fol, query=True, worldSpace=True, translation=True), [-2.5, 2, -2.5])
        cmds.setAttr("skin.translateX", 3)
        self.near(cmds.xform(fol, query=True, worldSpace=True, translation=True), [0.5, 2, -2.5])
        self.assertEqual(cmds.listConnections(shape, source=False, destination=True, plugs=True),
                         [fol + ".translate", fol + ".rotate"])
        self.assertEqual(cmds.listConnections(shape + ".inputMesh", plugs=True), ["skinShape.outMesh"])

    def test_hair_plugs_are_unsupported_and_delete_takes_the_pin(self):
        shape, fol = self.follicle()
        with self.assertRaises(maya.LilaUnsupportedError):
            cmds.getAttr(shape + ".outHair")
        before = set(cmds.ls())
        cmds.delete(fol)
        self.assertEqual(before - set(cmds.ls()), {fol, shape})


class DefaultCameras(Case):
    def test_persp_is_the_perspective_view_and_the_others_stand_still(self):
        self.near(cmds.getAttr("persp.rotate"), [-27.938, 45, 0], 2)
        cmds.setAttr("persp.translate", 0, 10, 50)
        cmds.setAttr("persp.rotateX", -10)
        self.near(cmds.xform("persp", query=True, worldSpace=True, translation=True), [0, 10, 50])
        self.near(cmds.getAttr("persp.rotate"), [-10, 45, 0])
        self.near(cmds.getAttr("persp.worldMatrix[0]")[12:], [0, 10, 50, 1])
        self.near(cmds.getAttr("top.translate"), [0, 1000.1, 0])
        self.assertTrue(cmds.getAttr("sideShape.orthographic"))
        for unsupported in (lambda: cmds.setAttr("top.translateX", 1), lambda: cmds.setAttr("persp.rotateZ", 5)):
            with self.assertRaises(maya.LilaUnsupportedError):
                unsupported()

    def test_listing_moving_and_a_new_scene(self):
        self.assertEqual(cmds.ls(type="camera"), ["perspShape", "topShape", "frontShape", "sideShape"])
        self.assertNotIn("persp", cmds.ls())
        self.assertEqual(cmds.listRelatives("persp", shapes=True), ["perspShape"])
        cmds.xform("persp", worldSpace=True, translation=(1, 2, 3), rotation=(-20, 30, 0))
        cmds.xform("persp", relative=True, translation=(1, 0, 0))
        self.near(cmds.camera("persp", query=True, position=True), [2, 2, 3])
        cmds.camera("persp", edit=True, position=(0, 5, 20))
        self.near(cmds.getAttr("persp.translate"), [0, 5, 20])
        with self.assertRaises(maya.LilaUnsupportedError):
            cmds.setAttr("perspShape.focalLength", 50)
        cmds.file(new=True, force=True)
        self.near(cmds.getAttr("persp.translate"), [28, 21, 28])


class MoreMathNodes(Case):
    def value(self, kind, out="output", **values):
        n = cmds.createNode(kind)
        for k, v in values.items():
            cmds.setAttr(f"{n}.{k}", *v) if isinstance(v, tuple) else cmds.setAttr(f"{n}.{k}", v)
        return cmds.getAttr(f"{n}.{out}")

    def test_scalar_nodes(self):
        self.assertEqual(self.value("negate", input=3), -3)
        self.assertEqual(self.value("power", input=2, exponent=3), 8)
        self.assertEqual((self.value("floor", input=-1.5), self.value("ceil", input=-1.5)), (-2, -1))
        self.assertEqual((self.value("round", input=2.5), self.value("truncate", input=-2.7)), (3, -2))
        self.assertEqual(self.value("modulo", input=-7, modulus=3), 2)
        self.assertEqual(self.value("clampRange", input=5, minimum=0, maximum=1), 1)
        l = cmds.createNode("lerp")
        self.assertEqual(cmds.nodeType(l), "lerp")
        cmds.setAttr(l + ".input2", 10)
        cmds.setAttr(l + ".weight", 0.25)
        self.assertEqual(cmds.getAttr(l + ".output"), 2.5)
        for kind, want in (("min", -2), ("max", 8), ("average", 3)):
            n = cmds.createNode(kind)
            for i, v in enumerate((3, -2, 8)):
                cmds.setAttr(f"{n}.input[{i}]", v)
            self.assertEqual(cmds.getAttr(n + ".output"), want)
        self.assertTrue(self.value("lessThan", input1=1, input2=2))
        self.assertFalse(self.value("and", input1=True, input2=False))
        self.assertTrue(self.value("not"))
        self.assertEqual(self.value("length", input=(3, 4, 0)), 5)

    def test_matrix_nodes(self):
        cmds.createNode("transform", name="t")
        cmds.setAttr("t.translate", 5, 6, 7)
        cmds.setAttr("t.scaleY", 2)
        out = {}
        for kind in ("multiplyPointByMatrix", "multiplyVectorByMatrix", "translationFromMatrix", "determinant"):
            n = cmds.createNode(kind)
            cmds.connectAttr("t.worldMatrix[0]", n + (".input" if kind in ("translationFromMatrix", "determinant") else ".matrix"))
            if kind.startswith("multiply"):
                cmds.setAttr(n + ".input", 1, 1, 1)
            out[kind] = cmds.getAttr(n + ".output")
        self.near(out["multiplyPointByMatrix"], [6, 8, 8])
        self.near(out["multiplyVectorByMatrix"], [1, 2, 1])
        self.near(out["translationFromMatrix"], [5, 6, 7])
        self.assertAlmostEqual(out["determinant"], 2)

    def test_names_lila_uses_for_its_own_nodes_are_unsupported(self):
        for kind in ("sin", "atan2", "rotateVector", "morph"):
            with self.assertRaises(maya.LilaUnsupportedError):
                cmds.createNode(kind)
        self.assertNotIn("sin", cmds.allNodeTypes())
        self.assertNotIn("mayaLerp", cmds.allNodeTypes())


if __name__ == "__main__":
    only = sys.argv[1:]
    loader = unittest.defaultTestLoader
    module = sys.modules["__main__"]
    suite = loader.loadTestsFromNames(only, module) if only else unittest.TestSuite(
        loader.loadTestsFromTestCase(v) for v in list(vars(module).values()) if isinstance(v, type) and issubclass(v, Case) and v is not Case)
    result = unittest.TextTestRunner(stream=sys.stdout, verbosity=1).run(suite)
    if not result.wasSuccessful():
        raise SystemExit(1)
