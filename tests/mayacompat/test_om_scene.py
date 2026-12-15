"""OpenMaya on a scene: handles, paths, plugs, function sets, modifiers, iterators, meshes, skins, curves, animation, callbacks."""

import math
import os
import tempfile
import unittest

import om_harness
from maya import OpenMaya as om1
from maya import OpenMayaAnim as oma1
from maya.api import OpenMaya as om
from maya.api import OpenMayaAnim as oma

if om_harness.SCENE:
    from maya import cmds


def obj(name):
    return om.MSelectionList().add(name).getDependNode(0)


def path(name):
    return om.MSelectionList().add(name).getDagPath(0)


def plug(name):
    return om.MSelectionList().add(name).getPlug(0)


@unittest.skipUnless(om_harness.SCENE, "needs lilabatch")
class Scene(unittest.TestCase):
    def setUp(self):
        cmds.file(new=True, force=True)

    def close(self, a, b, places=6):
        a, b = list(a), list(b)
        self.assertEqual(len(a), len(b))
        for x, y in zip(a, b):
            self.assertAlmostEqual(x, y, places)


class Images(unittest.TestCase):
    def test_base_function_set_object_from_a_path(self):
        from maya import cmds

        cmds.createNode("transform", name="fnb")
        sel = om.MSelectionList()
        sel.add("fnb")
        fn = om.MFnBase(sel.getDagPath(0)) if om.MFnBase(sel.getDependNode(0)) else None
        self.assertTrue(fn.object().hasFn(om.MFn.kTransform))

    def test_negative_indices_are_out_of_range(self):
        from maya import cmds

        cmds.polyCube(name="neg")
        cmds.curve(name="negc", p=[(0, 0, 0), (1, 1, 0), (2, 0, 0), (3, 1, 0)])
        sel = om.MSelectionList()
        sel.add("neg")
        sel.add("negc")
        mesh, curve = om.MFnMesh(sel.getDagPath(0)), om.MFnNurbsCurve(sel.getDagPath(1))
        for call in (lambda: mesh.isEdgeSmooth(-1), lambda: mesh.getPolygonTriangleVertices(0, -1), lambda: mesh.getVertexNormal(-1, True),
                     lambda: curve.knot(-1), lambda: mesh.getFaceVertexTangents(99)):
            with self.assertRaises(IndexError):
                call()

    def test_image_files(self):
        import os
        import tempfile

        from maya.api import OpenMaya as om2

        image = om2.MImage()
        image.create(40, 20)
        self.assertEqual(image.getSize(), [40, 20])
        with tempfile.TemporaryDirectory() as folder:
            path = os.path.join(folder, "a.png")
            image.writeToFile(path, "png")
            again = om2.MImage()
            again.readFromFile(path)
            again.resize(20, 20, True)
            self.assertEqual(again.getSize(), [20, 10])
            with self.assertRaises(RuntimeError):
                again.readFromFile(os.path.join(folder, "missing.png"))


class CommandResults(Scene):
    def test_a_result_is_typed_as_mel_typed_it(self):
        r = om1.MCommandResult()
        R = om1.MCommandResult
        for command, kind in (("int $a = 3; $a", R.kInt), ("string $s[] = {}; $s", R.kStringArray), ("float $f[] = {1.5}; $f", R.kDoubleArray),
                              ("<<1, 2, 3>>", R.kVector), ("vector $v[] = {<<1, 2, 3>>}; $v", R.kVectorArray)):
            om1.MGlobal.executeCommand(command, r)
            self.assertEqual(r.resultType(), kind, command)
        v = om1.MVector()
        om1.MGlobal.executeCommand("<<1, 2, 3>>", r)
        r.getResult(v)
        self.assertEqual((v.x, v.y, v.z), (1, 2, 3))


class CommandOutput(Scene):
    def test_output_warnings_and_errors_reach_the_callback(self):
        from maya import cmds, mel

        heard = []
        cb = om1.MCommandMessage.addCommandOutputCallback(lambda text, kind, data: heard.append((kind, text)), None)
        cmds.warning("careful")
        try:
            mel.eval('error "bad"')
        except RuntimeError:
            pass
        om1.MMessage.removeCallback(cb)
        cmds.warning("after")
        self.assertIn((om1.MCommandMessage.kWarning, "careful"), heard)
        self.assertTrue(any(k == om1.MCommandMessage.kError and "bad" in t for k, t in heard))
        self.assertFalse(any("after" in t for k, t in heard))


class Handles(Scene):
    def test_types(self):
        t, s = cmds.polyCube(constructionHistory=False)[0], "pCubeShape1"
        a, b = obj(t), obj(s)
        self.assertEqual((a.apiType(), a.apiTypeStr), (om.MFn.kTransform, "kTransform"))
        self.assertEqual((b.apiType(), b.apiTypeStr), (om.MFn.kMesh, "kMesh"))
        for f in (om.MFn.kDagNode, om.MFn.kDependencyNode, om.MFn.kTransform):
            self.assertTrue(a.hasFn(f))
        for f in (om.MFn.kDagNode, om.MFn.kShape, om.MFn.kMesh):
            self.assertTrue(b.hasFn(f))
        self.assertFalse(b.hasFn(om.MFn.kTransform))
        self.assertNotEqual(a, b)
        self.assertEqual(a, obj("|" + t))
        self.assertTrue(om.MObject().isNull())
        self.assertEqual(om.MObject.kNullObj, om.MObject())
        j = obj(cmds.createNode("joint"))
        self.assertTrue(j.hasFn(om.MFn.kJoint) and j.hasFn(om.MFn.kTransform))

    def test_missing(self):
        self.assertRaises(RuntimeError, om.MSelectionList().add, "nothingHere")
        self.assertRaises(RuntimeError, om.MSelectionList().add, "nothingHere.tx")

    def test_rename_and_delete(self):
        t = cmds.createNode("transform", name="a")
        o, h = obj(t), om.MObjectHandle(obj(t))
        cmds.rename(t, "b")
        self.assertEqual(om.MFnDependencyNode(o).name(), "b")
        self.assertTrue(h.isValid() and h.isAlive())
        self.assertEqual(h.hashCode(), om.MObjectHandle(obj("b")).hashCode())
        cmds.delete("b")
        self.assertFalse(h.isValid())
        self.assertRaises(RuntimeError, om.MFnDependencyNode(o).name)
        cmds.undo()
        self.assertTrue(h.isValid())
        cmds.file(new=True, force=True)
        for _ in range(3):
            cmds.createNode("transform")
        self.assertFalse(h.isAlive())

    def test_reparent(self):
        cmds.createNode("transform", name="a")
        cmds.createNode("transform", name="b")
        d = path("b")
        self.assertEqual(d.fullPathName(), "|b")
        cmds.parent("b", "a")
        self.assertEqual(d.fullPathName(), "|a|b")
        self.assertEqual(d.partialPathName(), "b")

    def test_uuid(self):
        t = cmds.createNode("transform")
        u = om.MFnDependencyNode(obj(t)).uuid()
        self.assertTrue(u.valid())
        self.assertEqual(u.asString(), cmds.ls(t, uuid=True)[0])
        self.assertEqual(om.MSelectionList().add(u).getDependNode(0), obj(t))


class Paths(Scene):
    def setUp(self):
        super().setUp()
        cmds.createNode("transform", name="a")
        cmds.createNode("transform", name="b", parent="a")
        cmds.polyCube(name="c", constructionHistory=False)
        cmds.parent("c", "b")

    def test_walk(self):
        d = path("c")
        self.assertEqual((d.fullPathName(), d.length()), ("|a|b|c", 3))
        self.assertEqual(d.childCount(), 1)
        self.assertTrue(d.child(0).hasFn(om.MFn.kMesh))
        self.assertEqual(d.numberOfShapesDirectlyBelow(), 1)
        e = om.MDagPath(d).extendToShape()
        self.assertEqual(e.fullPathName(), "|a|b|c|cShape")
        self.assertEqual(e.apiType(), om.MFn.kMesh)
        self.assertEqual(e.transform(), d.node())
        e.pop()
        self.assertEqual(e, d)
        e.pop(2)
        self.assertEqual(e.fullPathName(), "|a")
        self.assertRaises(RuntimeError, path("a").extendToShape)
        self.assertEqual(om.MDagPath.getAPathTo(obj("b")).fullPathName(), "|a|b")
        self.assertFalse(om.MDagPath().isValid())
        e.pop()
        self.assertEqual((e.length(), e.node().apiType()), (0, om.MFn.kWorld))

    def test_matrices(self):
        cmds.setAttr("a.translate", 1, 2, 3)
        cmds.setAttr("b.rotateZ", 90)
        cmds.setAttr("c.translateX", 5)
        d = path("c")
        self.close(om.MPoint() * d.inclusiveMatrix(), (1, 7, 3, 1))
        self.close(om.MPoint(5, 0, 0) * d.exclusiveMatrix(), (1, 7, 3, 1))
        self.assertTrue((d.inclusiveMatrix() * d.inclusiveMatrixInverse()).isEquivalent(om.MMatrix(), 1e-9))
        self.assertTrue(path("a").exclusiveMatrix().isEquivalent(om.MMatrix()))
        shape = path("cShape")
        self.assertTrue(shape.inclusiveMatrix().isEquivalent(d.inclusiveMatrix(), 1e-9))

    def test_visibility(self):
        self.assertTrue(path("c").isVisible())
        cmds.setAttr("a.visibility", False)
        self.assertFalse(path("c").isVisible())

    def test_dag_iterator(self):
        it = om.MItDag(om.MItDag.kDepthFirst, om.MFn.kInvalid)
        it.reset(obj("a"), om.MItDag.kDepthFirst, om.MFn.kInvalid)
        got = []
        while not it.isDone():
            got.append((it.fullPathName(), it.depth()))
            it.next()
        self.assertEqual(got, [("|a", 0), ("|a|b", 1), ("|a|b|c", 2), ("|a|b|c|cShape", 3)])
        it.reset(obj("a"), om.MItDag.kDepthFirst, om.MFn.kMesh)
        self.assertEqual(it.getPath().fullPathName(), "|a|b|c|cShape")
        it.next()
        self.assertTrue(it.isDone())
        it.reset(path("a"), om.MItDag.kBreadthFirst)
        it.next()
        it.prune()
        it.next()
        self.assertTrue(it.isDone())
        whole = om.MItDag()
        self.assertEqual(whole.currentItem().apiType(), om.MFn.kWorld)
        seen = []
        while not whole.isDone():
            seen.append(whole.fullPathName())
            whole.next()
        self.assertIn("|a|b|c", seen)

    def test_dag_fn(self):
        fn = om.MFnDagNode(path("b"))
        self.assertEqual((fn.name(), fn.fullPathName(), fn.partialPathName()), ("b", "|a|b", "b"))
        self.assertEqual((fn.parentCount(), fn.childCount()), (1, 1))
        self.assertEqual(fn.parent(0), obj("a"))
        self.assertEqual(fn.child(0), obj("c"))
        self.assertEqual(om.MFnDagNode(obj("a")).parent(0).apiType(), om.MFn.kWorld)
        self.assertTrue(fn.hasChild(obj("c")) and fn.hasParent(obj("a")))
        self.assertTrue(om.MFnDagNode(obj("c")).isChildOf(obj("a")))
        self.assertTrue(om.MFnDagNode(obj("a")).isParentOf(obj("c")))
        self.assertEqual(fn.dagPath(), path("b"))
        self.assertRaises(RuntimeError, om.MFnDagNode(obj("b")).dagPath)
        self.assertFalse(om.MFnDagNode(obj("cShape")).isIntermediateObject)
        box = om.MFnDagNode(path("cShape")).boundingBox
        self.close(box.max, (0.5, 0.5, 0.5, 1))
        cmds.setAttr("c.translateX", 10)
        self.assertAlmostEqual(om.MFnDagNode(path("b")).boundingBox.center.x, 10)

    def test_dag_create(self):
        fn = om.MFnDagNode()
        o = fn.create("transform", "made", obj("a"))
        self.assertEqual(om.MFnDagNode(o).fullPathName(), "|a|made")
        self.assertTrue(cmds.objExists("|a|made"))
        fn.setName("renamed")
        self.assertEqual(fn.name(), "renamed")


class Selections(Scene):
    def test_items(self):
        cmds.polyCube(constructionHistory=False)
        sel = om.MSelectionList()
        sel.add("pCube1").add("pCube1.tx").add("pCube1.vtx[0:3]").add("time1")
        self.assertEqual(sel.length(), 4)
        self.assertEqual(sel.getDagPath(0).fullPathName(), "|pCube1")
        self.assertTrue(sel.getComponent(0)[1].isNull())
        self.assertEqual(sel.getPlug(1).name(), "pCube1.translateX")
        d, c = sel.getComponent(2)
        self.assertEqual(d.apiType(), om.MFn.kMesh)
        self.assertEqual(list(om.MFnSingleIndexedComponent(c).getElements()), [0, 1, 2, 3])
        self.assertRaises(TypeError, sel.getDagPath, 3)
        self.assertRaises(TypeError, sel.getPlug, 0)
        self.assertRaises(IndexError, sel.getDependNode, 4)
        self.assertEqual(sel.getDependNode(3), obj("time1"))
        sel.remove(0)
        self.assertEqual(sel.length(), 3)

    def test_strings(self):
        cmds.polyCube(constructionHistory=False)
        sel = om.MSelectionList().add("pCube1").add("pCube1.f[1:2]").add("pCube1.ry")
        s = sel.getSelectionStrings()
        self.assertEqual((s[0], s[2]), ("pCube1", "pCube1.rotateY"))
        self.assertIn(s[1], ("pCube1.f[1:2]", "pCubeShape1.f[1:2]"))

    def test_wildcards(self):
        for n in ("x1", "x2", "y1"):
            cmds.createNode("transform", name=n)
        self.assertEqual(om.MSelectionList().add("x*").length(), 2)

    def test_merge(self):
        cmds.polyCube(constructionHistory=False)
        a = om.MSelectionList().add("pCube1.vtx[0:3]")
        a.merge(om.MSelectionList().add("pCube1.vtx[2:5]"))
        self.assertEqual(list(om.MFnSingleIndexedComponent(a.getComponent(0)[1]).getElements()), [0, 1, 2, 3, 4, 5])
        a.merge(om.MSelectionList().add("pCube1.vtx[0:1]"), om.MSelectionList.kRemoveFromList)
        self.assertEqual(om.MFnSingleIndexedComponent(a.getComponent(0)[1]).elementCount, 4)
        b = om.MSelectionList().add("pCube1")
        b.add(path("pCube1"), True)
        self.assertEqual(b.length(), 1)
        self.assertTrue(b.hasItem(path("pCube1")))

    def test_active(self):
        cmds.polyCube(constructionHistory=False)
        cmds.createNode("transform", name="t")
        cmds.select("pCube1", "t")
        sel = om.MGlobal.getActiveSelectionList()
        self.assertEqual(sel.getSelectionStrings(), ("pCube1", "t"))
        om.MGlobal.setActiveSelectionList(om.MSelectionList().add("t"))
        self.assertEqual(cmds.ls(selection=True), ["t"])
        om.MGlobal.setActiveSelectionList(om.MSelectionList().add("pCube1.vtx[3]"))
        self.assertEqual(cmds.ls(selection=True), ["pCube1.vtx[3]"])
        c = om.MGlobal.getActiveSelectionList().getComponent(0)[1]
        self.assertEqual(list(om.MFnSingleIndexedComponent(c).getElements()), [3])
        om.MGlobal.clearSelectionList()
        self.assertTrue(om.MGlobal.getActiveSelectionList().isEmpty())
        om.MGlobal.selectByName("t")
        self.assertEqual(cmds.ls(selection=True), ["t"])

    def test_iterator(self):
        cmds.polyCube(constructionHistory=False)
        sel = om.MSelectionList().add("pCube1").add("pCube1.vtx[0]").add("time1")
        it = om.MItSelectionList(sel, om.MFn.kMeshVertComponent)
        self.assertTrue(it.hasComponents())
        it.next()
        self.assertTrue(it.isDone())
        it = om.MItSelectionList(sel, om.MFn.kTransform)
        self.assertEqual(it.getDagPath().fullPathName(), "|pCube1")
        it = om.MItSelectionList(sel)
        n = 0
        while not it.isDone():
            n += 1
            it.next()
        self.assertEqual(n, 3)


class Plugs(Scene):
    def setUp(self):
        super().setUp()
        cmds.createNode("transform", name="t")
        cmds.createNode("transform", name="u")

    def test_structure(self):
        fn = om.MFnDependencyNode(obj("t"))
        p = fn.findPlug("translate", False)
        self.assertTrue(p.isCompound and not p.isArray and not p.isChild)
        self.assertEqual(p.numChildren(), 3)
        x = p.child(0)
        self.assertEqual((x.name(), x.partialName(), x.partialName(useLongNames=True)), ("t.translateX", "tx", "translateX"))
        self.assertEqual(x.partialName(useFullAttributePath=True), "t.tx")
        self.assertEqual(x.partialName(includeNodeName=True), "t.tx")
        self.assertEqual(str(x), "t.translateX")
        self.assertTrue(x.isChild)
        self.assertEqual(x.parent(), p)
        self.assertEqual(fn.findPlug("tx", True), x)
        self.assertEqual(x.node(), obj("t"))
        self.assertEqual(om.MPlug(obj("t"), x.attribute()), x)
        self.assertEqual(p.child(x.attribute()), x)
        self.assertRaises(RuntimeError, fn.findPlug, "noSuchAttr", True)
        self.assertTrue(om.MPlug().isNull)
        w = fn.findPlug("worldMatrix", False)
        self.assertTrue(w.isArray)
        e = w.elementByLogicalIndex(0)
        self.assertEqual((e.name(), e.logicalIndex(), e.isElement), ("t.worldMatrix[0]", 0, True))
        self.assertEqual(e.array(), w)
        self.assertEqual(w.evaluateNumElements(), 1)

    def test_values(self):
        plug("t.tx").setDouble(3)
        self.assertEqual(cmds.getAttr("t.tx"), 3)
        self.assertEqual(plug("t.tx").asDouble(), 3)
        plug("t.rx").setDouble(math.pi / 2)
        self.assertAlmostEqual(cmds.getAttr("t.rx"), 90)
        self.assertAlmostEqual(plug("t.rx").asMAngle().asDegrees(), 90)
        plug("t.ry").setMAngle(om.MAngle(45, om.MAngle.kDegrees))
        self.assertAlmostEqual(cmds.getAttr("t.ry"), 45)
        plug("t.v").setBool(False)
        self.assertIs(plug("t.v").asBool(), False)
        plug("t.ro").setInt(2)
        self.assertEqual((plug("t.ro").asInt(), plug("t.ro").asShort()), (2, 2))
        cmds.addAttr("t", longName="note", dataType="string")
        plug("t.note").setString("hello")
        self.assertEqual(plug("t.note").asString(), "hello")
        m = om.MFnMatrixData(plug("t.worldMatrix[0]").asMObject()).matrix()
        self.assertEqual(m[12], 3)
        self.assertAlmostEqual(plug("time1.outTime").asMTime().value, cmds.currentTime(query=True))

    def test_units(self):
        try:
            cmds.currentUnit(linear="m")
        except om_harness.maya.LilaUnsupportedError as e:
            self.skipTest(str(e))
        try:
            plug("t.tx").setDouble(250)
            self.assertAlmostEqual(cmds.getAttr("t.tx"), 2.5)
            self.assertAlmostEqual(plug("t.tx").asDouble(), 250)
            self.assertAlmostEqual(plug("t.tx").asMDistance().asMeters(), 2.5)
        finally:
            cmds.currentUnit(linear="cm")

    def test_state(self):
        p = plug("t.tx")
        self.assertTrue(p.isKeyable)
        p.isKeyable = False
        self.assertFalse(cmds.getAttr("t.tx", keyable=True))
        p.isLocked = True
        self.assertTrue(cmds.getAttr("t.tx", lock=True))
        self.assertEqual(p.isFreeToChange(), om.MPlug.kNotFreeToChange)
        self.assertEqual(plug("t.t").isFreeToChange(), om.MPlug.kChildrenNotFreeToChange)
        self.assertEqual(plug("t.ry").isFreeToChange(), om.MPlug.kFreeToChange)
        p.isLocked = False
        self.assertFalse(p.isLocked)

    def test_connections(self):
        cmds.connectAttr("t.tx", "u.ty")
        a, b = plug("t.tx"), plug("u.ty")
        self.assertTrue(a.isSource and not a.isDestination and a.isConnected)
        self.assertTrue(b.isDestination and not b.isSource)
        self.assertEqual(b.source(), a)
        self.assertEqual([p.name() for p in a.destinations()], ["u.translateY"])
        self.assertEqual([p.name() for p in b.connectedTo(True, False)], ["t.translateX"])
        self.assertEqual(len(b.connectedTo(False, True)), 0)
        self.assertTrue(plug("t.ty").source().isNull)
        # A child's connection is not its parent's.
        self.assertFalse(plug("u.t").isConnected)
        self.assertEqual(plug("u.t").numConnectedChildren(), 1)
        names = [p.name() for p in om.MFnDependencyNode(obj("t")).getConnections()]
        self.assertIn("t.translateX", names)

    def test_arrays(self):
        cmds.addAttr("t", longName="items", attributeType="double", multi=True)
        cmds.setAttr("t.items[2]", 5)
        cmds.setAttr("t.items[7]", 6)
        p = plug("t.items")
        self.assertTrue(p.isArray and p.isDynamic)
        self.assertEqual(list(p.getExistingArrayAttributeIndices()), [2, 7])
        self.assertEqual(p.numElements(), 2)
        self.assertEqual(p.elementByPhysicalIndex(1).logicalIndex(), 7)
        self.assertEqual(p.elementByLogicalIndex(2).asDouble(), 5)
        self.assertRaises(IndexError, p.elementByPhysicalIndex, 2)
        cmds.connectAttr("u.tx", "t.items[7]", force=True)
        self.assertEqual(p.numConnectedElements(), 1)
        self.assertEqual(p.connectionByPhysicalIndex(0).name(), "t.items[7]")


class Attributes(Scene):
    def setUp(self):
        super().setUp()
        cmds.createNode("transform", name="t")

    def test_kinds(self):
        f = om.MFnDependencyNode(obj("t"))

        def kind(n):
            return f.attribute(n).apiType()

        self.assertEqual(kind("tx"), om.MFn.kDoubleLinearAttribute)
        self.assertEqual(kind("rx"), om.MFn.kDoubleAngleAttribute)
        self.assertEqual(kind("sx"), om.MFn.kNumericAttribute)
        self.assertEqual(kind("t"), om.MFn.kAttribute3Double)
        self.assertEqual(kind("ro"), om.MFn.kEnumAttribute)
        self.assertEqual(kind("message"), om.MFn.kMessageAttribute)
        self.assertEqual(kind("worldMatrix"), om.MFn.kTypedAttribute)
        self.assertEqual(om.MFnTypedAttribute(f.attribute("worldMatrix")).attrType(), om.MFnData.kMatrix)
        self.assertEqual(om.MFnNumericAttribute(f.attribute("v")).numericType(), om.MFnNumericData.kBoolean)
        a = om.MFnAttribute(f.attribute("tx"))
        self.assertEqual((a.name, a.shortName, a.keyable, a.array, a.dynamic), ("translateX", "tx", True, False, False))
        self.assertEqual(om.MFnAttribute(a.parent).name, "translate")
        self.assertTrue(f.attribute("tx").hasFn(om.MFn.kUnitAttribute))
        self.assertTrue(f.attribute("nothing").isNull())
        self.assertEqual(om.MFnEnumAttribute(f.attribute("ro")).fieldName(0), "xyz")
        self.assertTrue(f.hasAttribute("tx") and not f.hasAttribute("bogus"))
        self.assertEqual(f.attributeClass("tx"), f.kNormalAttr)

    def test_add(self):
        f = om.MFnDependencyNode(obj("t"))
        n = om.MFnNumericAttribute()
        o = n.create("weight", "wgt", om.MFnNumericData.kDouble, 0.5)
        n.setMin(0)
        n.setMax(1)
        n.keyable = True
        f.addAttribute(o)
        self.assertAlmostEqual(cmds.getAttr("t.weight"), 0.5)
        self.assertTrue(cmds.getAttr("t.weight", keyable=True))
        self.assertEqual(f.findPlug("wgt", True).name(), "t.weight")
        self.assertTrue(om.MFnAttribute(o).dynamic)
        self.assertRaises(RuntimeError, f.addAttribute, om.MFnNumericAttribute().create("weight", "x", om.MFnNumericData.kDouble))
        self.assertEqual(f.attributeClass("weight"), f.kLocalDynamicAttr)
        f.removeAttribute(o)
        self.assertFalse(cmds.objExists("t.weight"))

    def test_add_kinds(self):
        f = om.MFnDependencyNode(obj("t"))
        e = om.MFnEnumAttribute()
        e.create("mode", "md", 1)
        e.addField("a", 0).addField("b", 1)
        f.addAttribute(e.object())
        self.assertEqual(cmds.getAttr("t.mode"), 1)
        self.assertEqual(plug("t.mode").asInt(), 1)
        self.assertEqual(om.MFnEnumAttribute(plug("t.mode").attribute()).fieldName(1), "b")
        s = om.MFnTypedAttribute()
        f.addAttribute(s.create("label", "lb", om.MFnData.kString, om.MFnStringData().create("hi")))
        self.assertEqual(plug("t.label").asString(), "hi")
        u = om.MFnUnitAttribute()
        f.addAttribute(u.create("turn", "tn", om.MAngle(90, om.MAngle.kDegrees)))
        self.assertAlmostEqual(plug("t.turn").asDouble(), math.pi / 2)
        m = om.MFnMessageAttribute()
        f.addAttribute(m.create("link", "lk"))
        self.assertEqual(plug("t.link").attribute().apiType(), om.MFn.kMessageAttribute)
        p = om.MFnNumericAttribute()
        f.addAttribute(p.createPoint("aim", "am"))
        self.assertEqual(plug("t.aim").numChildren(), 3)
        plug("t.aimY").setFloat(2)
        self.assertEqual(cmds.getAttr("t.aim")[0], (0, 2, 0))

    def test_compound(self):
        f = om.MFnDependencyNode(obj("t"))
        n, c = om.MFnNumericAttribute(), om.MFnCompoundAttribute()
        a, b = n.create("one", "on", om.MFnNumericData.kDouble, 1.0), n.create("two", "tw", om.MFnNumericData.kDouble, 2.0)
        o = c.create("both", "bt")
        c.addChild(a).addChild(b)
        f.addAttribute(o)
        p = plug("t.both")
        self.assertTrue(p.isCompound)
        self.assertEqual([p.child(i).asDouble() for i in range(2)], [1, 2])


class Transforms(Scene):
    def setUp(self):
        super().setUp()
        cmds.createNode("transform", name="p")
        cmds.createNode("transform", name="t", parent="p")
        cmds.setAttr("p.translate", 10, 0, 0)
        cmds.setAttr("p.rotateZ", 90)

    def test_translation(self):
        f = om.MFnTransform(path("t"))
        f.setTranslation(om.MVector(1, 2, 3), om.MSpace.kTransform)
        self.assertEqual(cmds.getAttr("t.translate")[0], (1, 2, 3))
        self.close(f.translation(om.MSpace.kWorld), (8, 1, 3))
        f.setTranslation(om.MVector(0, 0, 0), om.MSpace.kWorld)
        self.close(cmds.xform("t", query=True, worldSpace=True, translation=True), (0, 0, 0))
        f.translateBy(om.MVector(1, 0, 0), om.MSpace.kWorld)
        self.close(cmds.xform("t", query=True, worldSpace=True, translation=True), (1, 0, 0))
        self.assertRaises(RuntimeError, om.MFnTransform(obj("t")).translation, om.MSpace.kWorld)

    def test_rotation(self):
        f = om.MFnTransform(path("t"))
        f.setRotation(om.MEulerRotation(0.1, 0.2, 0.3), om.MSpace.kTransform)
        self.close([math.radians(v) for v in cmds.getAttr("t.rotate")[0]], (0.1, 0.2, 0.3))
        self.close(f.rotation(), (0.1, 0.2, 0.3))
        q = om.MQuaternion(0.7, om.MVector(1, 1, 0))
        f.setRotation(q, om.MSpace.kWorld)
        self.assertTrue(f.rotation(om.MSpace.kWorld, True).asMatrix().isEquivalent(q.asMatrix(), 1e-6))

    def test_scale_and_matrix(self):
        f = om.MFnTransform(path("t"))
        f.setScale([1, 2, 3])
        self.assertEqual(f.scale(), [1, 2, 3])
        t = om.MTransformationMatrix()
        t.setTranslation(om.MVector(4, 5, 6), om.MSpace.kTransform)
        t.setRotation(om.MEulerRotation(0.3, 0.2, 0.1))
        t.setScale([2, 2, 2], om.MSpace.kTransform)
        f.setTransformation(t)
        self.assertTrue(f.transformation().asMatrix().isEquivalent(t.asMatrix(), 1e-6))
        self.assertTrue(f.transformationMatrix().isEquivalent(t.asMatrix(), 1e-6))

    def test_joint(self):
        cmds.createNode("joint", name="j")
        cmds.setAttr("j.jointOrient", 0, 0, 45)
        f = om.MFnTransform(path("j"))
        m = om.MEulerRotation(0.2, 0.3, 0.1).asMatrix()
        f.setTransformation(om.MTransformationMatrix(m))
        self.assertTrue(om.MMatrix(cmds.getAttr("j.matrix")).isEquivalent(m, 1e-6))
        q = om.MQuaternion(0.5, om.MVector(0, 1, 0))
        f.setRotation(q, om.MSpace.kWorld)
        self.assertTrue(om.MMatrix(cmds.getAttr("j.worldMatrix[0]")).isEquivalent(q.asMatrix(), 1e-6))


class Modifiers(Scene):
    def test_create(self):
        m = om.MDagModifier()
        a = m.createNode("transform")
        b = m.createNode("transform", a)
        m.renameNode(a, "head")
        m.renameNode(b, "kid")
        fa, fb = om.MFnDependencyNode(a), om.MFnDependencyNode(b)
        m.connect(fa.findPlug("tx", False), fb.findPlug("ty", False))
        m.newPlugValueDouble(fa.findPlug("tx", False), 4)
        m.doIt()
        self.assertTrue(cmds.objExists("|head|kid"))
        self.assertEqual(cmds.getAttr("kid.ty"), 4)
        m.undoIt()
        self.assertFalse(cmds.objExists("head") or cmds.objExists("kid"))
        m.redoIt()
        self.assertTrue(cmds.objExists("|head|kid"))
        self.assertEqual(om.MFnDependencyNode(a).name(), "head")
        self.assertEqual(cmds.getAttr("kid.ty"), 4)

    def test_values(self):
        cmds.createNode("transform", name="t")
        cmds.addAttr("t", longName="note", dataType="string")
        cmds.setAttr("t.note", "old", type="string")
        m = om.MDGModifier()
        m.newPlugValueMAngle(plug("t.rx"), om.MAngle(30, om.MAngle.kDegrees))
        m.newPlugValueString(plug("t.note"), "new")
        m.newPlugValueBool(plug("t.v"), False)
        self.assertEqual(cmds.getAttr("t.note"), "old")
        m.doIt()
        self.assertAlmostEqual(cmds.getAttr("t.rx"), 30)
        self.assertEqual((cmds.getAttr("t.note"), cmds.getAttr("t.v")), ("new", False))
        m.undoIt()
        self.assertEqual((cmds.getAttr("t.note"), cmds.getAttr("t.rx"), cmds.getAttr("t.v")), ("old", 0, True))

    def test_delete(self):
        cmds.createNode("transform", name="t")
        cmds.setAttr("t.tx", 9)
        m = om.MDagModifier()
        o = obj("t")
        m.deleteNode(o)
        m.doIt()
        self.assertFalse(cmds.objExists("t"))
        m.undoIt()
        self.assertEqual(cmds.getAttr("t.tx"), 9)
        self.assertEqual(obj("t"), o)

    def test_delete_in_chunk(self):
        cmds.createNode("transform", name="t")
        cmds.undoInfo(openChunk=True)
        m = om.MDGModifier()
        m.deleteNode(obj("t"))
        m.doIt()
        m.undoIt()
        cmds.undoInfo(closeChunk=True)
        self.assertTrue(cmds.objExists("t"))

    def test_attributes(self):
        cmds.createNode("transform", name="t")
        n = om.MFnNumericAttribute()
        o = n.create("extra", "ex", om.MFnNumericData.kDouble, 2.0)
        m = om.MDGModifier()
        m.addAttribute(obj("t"), o)
        m.doIt()
        self.assertEqual(cmds.getAttr("t.extra"), 2)
        m.undoIt()
        self.assertFalse(cmds.objExists("t.extra"))
        m.redoIt()
        self.assertEqual(cmds.getAttr("t.extra"), 2)

    def test_reparent(self):
        for n in ("a", "b"):
            cmds.createNode("transform", name=n)
        m = om.MDagModifier()
        m.reparentNode(obj("b"), obj("a"))
        m.doIt()
        self.assertTrue(cmds.objExists("|a|b"))
        m.reparentNode(obj("b"))
        m.doIt()
        self.assertTrue(cmds.objExists("|b"))
        m.undoIt()
        self.assertTrue(cmds.objExists("|b"))

    def test_one_undo_step(self):
        cmds.createNode("transform", name="t")
        m = om.MDGModifier()
        m.newPlugValueDouble(plug("t.tx"), 1)
        m.newPlugValueDouble(plug("t.ty"), 2)
        m.doIt()
        cmds.undo()
        self.assertEqual(cmds.getAttr("t.translate")[0], (0, 0, 0))
        cmds.redo()
        self.assertEqual(cmds.getAttr("t.translate")[0], (1, 2, 0))

    def test_failure(self):
        cmds.createNode("transform", name="t")
        m = om.MDGModifier()
        self.assertRaises((TypeError, RuntimeError), m.createNode, "noSuchType")
        m.connect(plug("t.tx"), plug("t.ty"))
        m.connect(plug("t.tz"), plug("t.ty"))
        self.assertRaises(RuntimeError, m.doIt)
        m.undoIt()
        self.assertFalse(plug("t.ty").isDestination)


class Graph(Scene):
    def test_nodes(self):
        cmds.polyCube(constructionHistory=False)
        cmds.createNode("joint")
        got = []
        it = om.MItDependencyNodes(om.MFn.kJoint)
        while not it.isDone():
            got.append(om.MFnDependencyNode(it.thisNode()).name())
            it.next()
        self.assertEqual(got, ["joint1"])
        it = om.MItDependencyNodes(om.MFn.kMesh)
        self.assertEqual(om.MFnDependencyNode(it.thisNode()).name(), "pCubeShape1")

    def test_graph(self):
        for n in ("a", "b", "c", "d"):
            cmds.createNode("transform", name=n)
        cmds.connectAttr("a.tx", "b.tx")
        cmds.connectAttr("b.ty", "c.ty")
        cmds.connectAttr("b.tz", "d.tz")

        def walk(*args):
            it, out = om.MItDependencyGraph(*args), []
            while not it.isDone():
                out.append(om.MFnDependencyNode(it.currentNode()).name())
                it.next()
            return out

        G = om.MItDependencyGraph
        self.assertEqual(walk(obj("a")), ["a", "b", "c", "d"])
        self.assertEqual(walk(obj("c"), om.MFn.kInvalid, G.kUpstream), ["c", "b", "a"])
        self.assertEqual(walk(plug("b.tz"), om.MFn.kInvalid, G.kDownstream), ["b", "d"])
        self.assertEqual(walk(obj("a"), om.MFn.kJoint), [])
        it = G(obj("a"))
        it.next()
        it.prune()
        it.next()
        self.assertTrue(it.isDone())

    def test_sets(self):
        for n in ("a", "b"):
            cmds.createNode("transform", name=n)
        s = cmds.sets("a", "b", name="grp")
        f = om.MFnSet(obj(s))
        self.assertEqual(sorted(f.getMembers(False).getSelectionStrings()), ["a", "b"])
        f.removeMember(obj("a"))
        self.assertFalse(f.isMember(obj("a")))
        f.addMember(path("a"))
        self.assertTrue(f.isMember(obj("a")))
        f.clear()
        self.assertEqual(f.getMembers(True).length(), 0)
        self.assertEqual(obj(s).apiType(), om.MFn.kSet)

    def test_namespaces(self):
        cmds.namespace(add="rig")
        cmds.namespace(add="sub", parent="rig")
        cmds.createNode("transform", name="rig:t")
        n = om.MNamespace
        self.assertTrue(n.namespaceExists(":rig"))
        self.assertIn("rig", [x.lstrip(":") for x in n.getNamespaces(":")])
        self.assertEqual([om.MFnDependencyNode(o).name() for o in n.getNamespaceObjects(":rig")], ["rig:t"])
        f = om.MFnDependencyNode(obj("rig:t"))
        self.assertEqual((f.name(), f.namespace, f.absoluteName()), ("rig:t", "rig", ":rig:t"))
        self.assertEqual(n.getNamespaceFromName("rig:sub:x"), "rig:sub")
        self.assertEqual(n.stripNamespaceFromName("rig:sub:x"), "x")

    def test_globals(self):
        self.assertTrue(om.MGlobal.isYAxisUp() or om.MGlobal.isZAxisUp())
        self.assertEqual(om.MGlobal.upAxis(), (0, 1, 0) if om.MGlobal.isYAxisUp() else (0, 0, 1))
        om.MGlobal.displayInfo("from a test")
        self.assertTrue(om.MGlobal.mayaVersion().isdigit())


class Meshes(Scene):
    def setUp(self):
        super().setUp()
        cmds.polyCube(name="box", constructionHistory=False)
        self.fn = om.MFnMesh(path("boxShape"))

    def test_counts(self):
        f = self.fn
        self.assertEqual((f.numVertices, f.numEdges, f.numPolygons, f.numFaceVertices), (8, 12, 6, 24))
        self.assertEqual(f.name(), "boxShape")
        self.assertEqual(om.MFnMesh(path("box")).name(), "boxShape")

    def test_order_matches_commands(self):
        pts = self.fn.getPoints(om.MSpace.kObject)
        for i in range(8):
            self.close(list(pts[i])[:3], cmds.pointPosition(f"box.vtx[{i}]", local=True))
        for i in range(6):
            got = cmds.polyListComponentConversion(f"box.f[{i}]", fromFace=True, toVertex=True)
            mine = {f"box.vtx[{v}]" for v in self.fn.getPolygonVertices(i)}
            self.assertEqual(set(cmds.ls(got, flatten=True)), mine)
        for e in range(12):
            got = cmds.polyListComponentConversion(f"box.e[{e}]", fromEdge=True, toVertex=True)
            mine = {f"box.vtx[{v}]" for v in self.fn.getEdgeVertices(e)}
            self.assertEqual(set(cmds.ls(got, flatten=True)), mine)

    def test_world(self):
        cmds.setAttr("box.translate", 10, 0, 0)
        cmds.setAttr("box.rotateZ", 90)
        a, b = self.fn.getPoints(om.MSpace.kObject), self.fn.getPoints(om.MSpace.kWorld)
        m = path("box").inclusiveMatrix()
        for p, q in zip(a, b):
            self.close(p * m, q)
        self.close(self.fn.getPolygonNormal(0, om.MSpace.kWorld), self.fn.getPolygonNormal(0) * m)
        b[0] = om.MPoint(0, 0, 0)
        self.fn.setPoints(b, om.MSpace.kWorld)
        self.close(cmds.pointPosition("box.vtx[0]", world=True), (0, 0, 0))
        p, f = self.fn.getClosestPoint(om.MPoint(10, 0, 50), om.MSpace.kWorld)
        self.assertAlmostEqual(p.z, 0.5)

    def test_set_points_undo(self):
        before = self.fn.getPoint(0)
        self.fn.setPoint(0, om.MPoint(5, 5, 5))
        self.close(self.fn.getPoint(0), (5, 5, 5, 1))
        cmds.undo()
        self.close(self.fn.getPoint(0), before)

    def test_iterators(self):
        it = om.MItMeshPolygon(path("box"))
        self.assertEqual([i.index() for i in it], list(range(6)))
        it = om.MItMeshVertex(obj("boxShape"))
        self.assertEqual(it.count(), 8)
        sel = om.MSelectionList().add("box.f[2:3]")
        it = om.MItMeshPolygon(*sel.getComponent(0))
        self.assertEqual([i.index() for i in it], [2, 3])

    def test_create(self):
        f = om.MFnMesh()
        o = f.create([om.MPoint(0, 0, 0), om.MPoint(1, 0, 0), om.MPoint(0, 1, 0)], [3], [0, 1, 2])
        self.assertEqual(o.apiType(), om.MFn.kTransform)
        self.assertEqual(f.numPolygons, 1)
        t = om.MFnDagNode().create("transform", "holder")
        g = om.MFnMesh()
        o = g.create([(0, 0, 0), (1, 0, 0), (0, 1, 0)], [3], [0, 1, 2], parent=t)
        self.assertEqual(o.apiType(), om.MFn.kMesh)
        self.assertTrue(g.fullPathName().startswith("|holder|"))
        self.assertEqual(g.numVertices, 3)

    def test_data(self):
        o = plug("boxShape.outMesh").asMObject()
        f = om.MFnMesh(o)
        self.assertEqual(f.numVertices, 8)
        data = om.MFnMeshData().create()
        om.MFnMesh().copy(o, data)
        self.assertEqual(om.MFnMesh(data).numPolygons, 6)

    def test_uvs(self):
        f = self.fn
        name = f.currentUVSetName()
        self.assertIn(name, f.getUVSetNames())
        u, v = f.getUVs()
        self.assertEqual((len(u), f.numUVs()), (len(v), cmds.polyEvaluate("box", uvcoord=True)))
        counts, ids = f.getAssignedUVs()
        self.assertEqual((list(counts), len(ids)), ([4] * 6, 24))
        f.setUVs([x + 1 for x in u], v)
        self.close(f.getUVs()[0], [x + 1 for x in u], 5)

    def test_shading(self):
        shaders, ids = self.fn.getConnectedShaders(0)
        self.assertEqual(([om.MFnDependencyNode(s).name() for s in shaders], list(ids)), (["initialShadingGroup"], [0] * 6))
        red = cmds.shadingNode("lambert", asShader=True, name="red")
        sg = cmds.sets(renderable=True, noSurfaceShader=True, empty=True, name="redSG")
        cmds.connectAttr(red + ".outColor", sg + ".surfaceShader", force=True)
        cmds.sets("box", edit=True, forceElement=sg)
        shaders, ids = self.fn.getConnectedShaders(0)
        self.assertEqual([om.MFnDependencyNode(s).name() for s in shaders], ["redSG"])
        self.assertEqual(list(ids), [0] * 6)
        other = cmds.sets(renderable=True, noSurfaceShader=True, empty=True, name="blueSG")
        cmds.connectAttr(cmds.shadingNode("lambert", asShader=True, name="blue") + ".outColor", other + ".surfaceShader", force=True)
        cmds.sets("box.f[2:3]", edit=True, forceElement=other)
        shaders, ids = self.fn.getConnectedShaders(0)
        names = [om.MFnDependencyNode(s).name() for s in shaders]
        self.assertEqual([names[i] for i in ids], ["redSG"] * 2 + ["blueSG"] * 2 + ["redSG"] * 2)
        sets, comps = self.fn.getConnectedSetsAndMembers(0, True)
        faces = {om.MFnDependencyNode(s).name(): list(om.MFnSingleIndexedComponent(c).getElements()) for s, c in zip(sets, comps)}
        self.assertEqual(faces["blueSG"], [2, 3])

    def test_old(self):
        sel, d, o = om1.MSelectionList(), om1.MDagPath(), om1.MObject()
        sel.add("box")
        sel.getDagPath(0, d)
        sel.getDependNode(0, o)
        self.assertEqual((d.fullPathName(), o.apiTypeStr()), ("|box", "kTransform"))
        d.extendToShape()
        f = om1.MFnMesh(d)
        pts = om1.MPointArray()
        f.getPoints(pts, om1.MSpace.kWorld)
        self.assertEqual((f.numVertices(), pts.length()), (8, 8))
        sel = om1.MSelectionList()
        om1.MGlobal.selectByName("box.f[1]")
        om1.MGlobal.getActiveSelectionList(sel)
        it = om1.MItSelectionList(sel, om1.MFn.kMeshPolygonComponent)
        d, c = om1.MDagPath(), om1.MObject()
        it.getDagPath(d, c)
        poly = om1.MItMeshPolygon(d, c)
        self.assertEqual((poly.count(), poly.index()), (1, 1))
        n = om1.MFnDependencyNode(o)
        p = n.findPlug("translateX")
        p.setDouble(3)
        self.assertEqual((p.asDouble(), p.isKeyable(), n.typeName()), (3, True, "transform"))
        e = om1.MEulerRotation()
        om1.MFnTransform(o).getRotation(e)
        self.assertEqual(e.x, 0)


class Skins(Scene):
    def setUp(self):
        super().setUp()
        cmds.polyCube(name="box", constructionHistory=False)
        cmds.select(clear=True)
        for n, x in (("j1", -0.5), ("j2", 0.5)):
            cmds.createNode("joint", name=n)
            cmds.setAttr(n + ".tx", x)
        self.skin = cmds.skinCluster("j1", "j2", "box", toSelectedBones=True)[0]
        self.fn = oma.MFnSkinCluster(obj(self.skin))
        self.path = path("boxShape")

    def test_influences(self):
        self.assertEqual([d.partialPathName() for d in self.fn.influenceObjects()], ["j1", "j2"])
        self.assertEqual(self.fn.indexForInfluenceObject(path("j2")), 1)
        self.assertTrue(obj(self.skin).hasFn(om.MFn.kGeometryFilt))

    def comp(self, *ids):
        fn = om.MFnSingleIndexedComponent()
        c = fn.create(om.MFn.kMeshVertComponent)
        fn.addElements(ids)
        return c

    def test_round_trip(self):
        w, n = self.fn.getWeights(self.path, self.comp(*range(8)))
        self.assertEqual((n, len(w)), (2, 16))
        for i in range(8):
            self.close(cmds.skinPercent(self.skin, f"box.vtx[{i}]", query=True, value=True), w[i * 2 : i * 2 + 2])
            self.assertAlmostEqual(w[i * 2] + w[i * 2 + 1], 1)
        self.fn.setWeights(self.path, self.comp(3), om.MIntArray([0, 1]), om.MDoubleArray([0.25, 0.75]), False)
        self.close(cmds.skinPercent(self.skin, "box.vtx[3]", query=True, value=True), (0.25, 0.75))
        self.close(self.fn.getWeights(self.path, self.comp(2, 3), 1), (w[5], 0.75))
        cmds.undo()
        self.close(cmds.skinPercent(self.skin, "box.vtx[3]", query=True, value=True), w[6:8])

    def test_deformer_set(self):
        sel = om.MFnSet(self.fn.deformerSet).getMembers(False)
        d, c = sel.getComponent(0)
        f = om.MFnSingleIndexedComponent(c)
        self.assertEqual((d, f.elementCount, f.isComplete), (self.path, 8, True))
        o = om1.MObject()
        s = om1.MSelectionList()
        s.add(self.skin)
        s.getDependNode(0, o)
        got, p, c = om1.MSelectionList(), om1.MDagPath(), om1.MObject()
        om1.MFnSet(oma1.MFnSkinCluster(o).deformerSet()).getMembers(got, False)
        got.getDagPath(0, p, c)
        self.assertEqual((p.partialPathName(), c.apiType()), ("boxShape", om1.MFn.kMeshVertComponent))

    def test_affected(self):
        sel, w = self.fn.getPointsAffectedByInfluence(path("j1"))
        c = om.MFnSingleIndexedComponent(sel.getComponent(0)[1])
        self.assertEqual(c.elementCount, len(w))

    def test_old(self):
        o, d = om1.MObject(), om1.MDagPath()
        sel = om1.MSelectionList()
        sel.add(self.skin)
        sel.add("boxShape")
        sel.getDependNode(0, o)
        sel.getDagPath(1, d)
        f = oma1.MFnSkinCluster(o)
        infs = om1.MDagPathArray()
        self.assertEqual(f.influenceObjects(infs), 2)
        self.assertEqual(infs[1].partialPathName(), "j2")
        w, u = om1.MDoubleArray(), om1.MScriptUtil()
        u.createFromInt(0)
        p = u.asUintPtr()
        f.getWeights(d, om1.MObject(), w, p)
        self.assertEqual((w.length(), om1.MScriptUtil.getUint(p)), (16, 2))


class Curves(Scene):
    def test_scene_curve(self):
        c = cmds.curve(degree=1, point=[(0, 0, 0), (3, 0, 0), (3, 4, 0)])
        cmds.setAttr(c + ".translateX", 10)
        f = om.MFnNurbsCurve(path(c))
        self.assertEqual((f.numCVs, f.degree, f.form), (3, 1, om.MFnNurbsCurve.kOpen))
        self.assertAlmostEqual(f.length(), 7)
        self.close(f.cvPosition(0, om.MSpace.kWorld), (10, 0, 0, 1))
        p, u = f.closestPoint(om.MPoint(13, 2, 5), space=om.MSpace.kWorld)
        self.close(p, (13, 2, 0, 1))
        f.setCVPosition(0, om.MPoint(0, 0, 0), om.MSpace.kWorld)
        self.close(cmds.pointPosition(c + ".cv[0]", world=True), (0, 0, 0))
        it = om.MItCurveCV(path(c))
        n = 0
        while not it.isDone():
            n += 1
            it.next()
        self.assertEqual(n, 3)

    def test_cubic_matches_commands(self):
        c = cmds.curve(degree=3, point=[(0, 0, 0), (1, 2, 0), (3, 2, 1), (4, 0, 0), (6, 1, 0)])
        f = om.MFnNurbsCurve(path(c))
        self.assertEqual(f.degree, 3)
        lo, hi = f.knotDomain
        for k in range(5):
            u = lo + (hi - lo) * k / 4
            self.close(list(f.getPointAtParam(u))[:3], cmds.pointOnCurve(c, parameter=u, position=True), 4)

    def test_create(self):
        f = om.MFnNurbsCurve()
        o = f.create([(0, 0, 0), (1, 0, 0), (2, 1, 0)], [0, 1, 2], 1, om.MFnNurbsCurve.kOpen)
        self.assertEqual(o.apiType(), om.MFn.kTransform)
        self.assertEqual(f.numCVs, 3)
        t = om.MFnDagNode().create("transform", "holder")
        g = om.MFnNurbsCurve()
        o = g.create([(0, 0, 0), (1, 0, 0)], [0, 1], 1, om.MFnNurbsCurve.kOpen, False, False, t)
        self.assertEqual(om.MFnDagNode(o).parent(0), t)


class Animation(Scene):
    def setUp(self):
        super().setUp()
        cmds.createNode("transform", name="t")

    def test_read(self):
        for t, v in ((1, 0), (11, 10)):
            cmds.setKeyframe("t", attribute="tx", time=t, value=v)
        cmds.keyTangent("t", attribute="tx", inTangentType="linear", outTangentType="linear")
        self.assertTrue(oma.MAnimUtil.isAnimated(plug("t.tx")))
        self.assertFalse(oma.MAnimUtil.isAnimated(plug("t.ty")))
        f = oma.MFnAnimCurve(plug("t.tx"))
        self.assertEqual((f.numKeys, f.animCurveType), (2, f.kAnimCurveTL))
        self.assertEqual((f.input(1).value, f.value(1)), (11, 10))
        self.assertAlmostEqual(f.evaluate(om.MTime(6, om.MTime.uiUnit())), 5, 5)
        self.assertEqual(f.find(om.MTime(11, om.MTime.uiUnit())), 1)
        self.assertIsNone(f.find(om.MTime(5, om.MTime.uiUnit())))
        self.assertEqual(f.inTangentType(1), f.kTangentLinear)

    def test_write(self):
        f = oma.MFnAnimCurve()
        f.create(plug("t.rx"))
        u = om.MTime.uiUnit()
        f.addKey(om.MTime(1, u), 0.0)
        f.addKey(om.MTime(10, u), math.pi)
        self.assertEqual(f.animCurveType, f.kAnimCurveTA)
        self.assertAlmostEqual(f.value(1), math.pi)
        cmds.currentTime(10)
        self.assertAlmostEqual(cmds.getAttr("t.rx"), 180, 4)
        change = oma.MAnimCurveChange()
        f.setValue(1, 1.0, change)
        self.assertAlmostEqual(f.value(1), 1.0)
        change.undoIt()
        self.assertAlmostEqual(f.value(1), math.pi)
        f.remove(0)
        self.assertEqual(f.numKeys, 1)

    def test_control(self):
        u = om.MTime.uiUnit()
        oma.MAnimControl.setCurrentTime(om.MTime(5, u))
        self.assertEqual(cmds.currentTime(query=True), 5)
        self.assertEqual(oma.MAnimControl.currentTime().value, 5)
        oma.MAnimControl.setMinTime(om.MTime(2, u))
        self.assertEqual(cmds.playbackOptions(query=True, minTime=True), 2)

    def test_context(self):
        cmds.setKeyframe("t", attribute="tx", time=0, value=0)
        cmds.setKeyframe("t", attribute="tx", time=10, value=10)
        c = om.MDGContext(om.MTime(10, om.MTime.uiUnit()))
        cmds.currentTime(0)
        self.assertAlmostEqual(plug("t.tx").asDouble(c), 10, 5)
        self.assertAlmostEqual(plug("t.tx").asDouble(), 0, 5)
        before = c.makeCurrent()
        self.assertAlmostEqual(plug("t.tx").asDouble(), 10, 5)
        before.makeCurrent()
        self.assertAlmostEqual(plug("t.tx").asDouble(), 0, 5)


class Callbacks(Scene):
    def setUp(self):
        super().setUp()
        self.got, self.ids = [], []

    def tearDown(self):
        om.MMessage.removeCallbacks(self.ids)

    def note(self, *args):
        self.got.append(args)

    def test_nodes(self):
        self.ids.append(om.MDGMessage.addNodeAddedCallback(lambda o, d: self.got.append((om.MFnDependencyNode(o).name(), d)), "transform", "x"))
        cmds.createNode("transform", name="t")
        self.assertIn(("t", "x"), self.got)
        self.got.clear()
        self.ids.append(om.MDGMessage.addNodeRemovedCallback(lambda o, d: self.got.append(om.MFnDependencyNode(o).name()), "dependNode"))
        cmds.delete("t")
        self.assertIn("t", self.got)

    def test_attribute(self):
        cmds.createNode("transform", name="t")
        self.ids.append(
            om.MNodeMessage.addAttributeChangedCallback(obj("t"), lambda m, p, o, d: self.got.append((m, p.partialName())))
        )
        cmds.setAttr("t.tx", 5)
        self.assertTrue(any(m & om.MNodeMessage.kAttributeSet and n == "tx" for m, n in self.got))
        self.assertEqual(list(om.MMessage.nodeCallbacks(obj("t"))), self.ids)

    def test_name(self):
        cmds.createNode("transform", name="t")
        self.ids.append(om.MNodeMessage.addNameChangedCallback(obj("t"), lambda o, old, d: self.got.append(old)))
        cmds.rename("t", "u")
        self.assertEqual(self.got, ["t"])

    def test_remove(self):
        i = om.MDGMessage.addNodeAddedCallback(self.note, "dependNode")
        om.MMessage.removeCallback(i)
        cmds.createNode("transform")
        self.assertEqual(self.got, [])
        self.assertRaises(RuntimeError, om.MMessage.removeCallback, i)

    def test_a_callback_whose_owner_removes_others_as_it_goes(self):
        class Owner:
            def __init__(self):
                self.ids = []

            def __del__(self):
                for i in self.ids:
                    try:
                        om.MMessage.removeCallback(i)
                    except RuntimeError:
                        pass

            def hear(self, *args):
                pass

        owner = Owner()
        first = om.MDGMessage.addNodeAddedCallback(owner.hear)
        others = [om.MDGMessage.addNodeAddedCallback(lambda *a: None) for _ in range(20)]
        owner.ids = others
        del owner
        # The last reference to the owner goes with its first callback, and its __del__ removes the rest.
        om.MMessage.removeCallback(first)
        for i in others:
            self.assertRaises(RuntimeError, om.MMessage.removeCallback, i)

    def test_scene(self):
        self.ids.append(om.MSceneMessage.addCallback(om.MSceneMessage.kAfterNew, self.note, "data"))
        cmds.file(new=True, force=True)
        self.assertEqual(self.got, [("data",)])

    def test_time(self):
        self.ids.append(om.MDGMessage.addTimeChangeCallback(lambda t, d: self.got.append(t.value)))
        cmds.currentTime(7)
        self.assertIn(7, self.got)

    def test_selection_event(self):
        cmds.createNode("transform", name="t")
        self.ids.append(om.MModelMessage.addCallback(om.MModelMessage.kActiveListModified, self.note))
        cmds.select(clear=True)
        cmds.select("t")
        from maya import utils

        utils.processIdleEvents()
        self.assertTrue(self.got)

    def test_user(self):
        om.MUserEventMessage.registerUserEvent("omTest")
        self.ids.append(om.MUserEventMessage.addUserEventCallback("omTest", self.note, 3))
        om.MUserEventMessage.postUserEvent("omTest")
        self.assertEqual(self.got, [(3,)])
        om.MUserEventMessage.deregisterUserEvent("omTest")

    def test_exceptions_stay_inside(self):
        self.ids.append(om.MDGMessage.addNodeAddedCallback(lambda o, d: 1 / 0, "dependNode"))
        cmds.createNode("transform")


class Files(Scene):
    def test_file_object(self):
        f = om1.MFileObject()
        f.setRawFullName(tempfile.gettempdir())
        self.assertTrue(f.exists())
        self.assertEqual(f.rawName(), os.path.basename(tempfile.gettempdir()))

    def test_new(self):
        om1.MFileIO.newFile(True)
        self.assertFalse(om1.MFileIO.isNewingFile())


if __name__ == "__main__":
    unittest.main()
