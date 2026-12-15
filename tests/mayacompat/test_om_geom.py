"""MFnMesh, the mesh iterators, MFnNurbsCurve and components on data objects. Needs no scene."""

import math
import unittest

import numpy as np

import om_harness  # noqa: F401
from maya import OpenMaya as om1
from maya._om import geom
from maya.api import OpenMaya as om
from maya.api import OpenMayaAnim as oma  # noqa: F401

# A unit cube, its faces wound outwards.
P = [(x, y, z) for z in (0, 1) for y in (0, 1) for x in (0, 1)]
QUADS = [(0, 2, 3, 1), (4, 5, 7, 6), (0, 1, 5, 4), (2, 6, 7, 3), (0, 4, 6, 2), (1, 3, 7, 5)]
COUNTS = [4] * 6
CORNERS = [v for q in QUADS for v in q]


def cube(points=P):
    data = om.MFnMeshData().create()
    fn = om.MFnMesh()
    fn.create([om.MPoint(*p) for p in points], COUNTS, CORNERS, parent=data)
    return fn, data


def plane(n=2):
    """An n by n grid of unit quads facing +z."""
    pts = [(x, y, 0) for y in range(n + 1) for x in range(n + 1)]
    quads = [(y * (n + 1) + x, y * (n + 1) + x + 1, (y + 1) * (n + 1) + x + 1, (y + 1) * (n + 1) + x) for y in range(n) for x in range(n)]
    data = om.MFnMeshData().create()
    fn = om.MFnMesh()
    fn.create(pts, [4] * len(quads), [v for q in quads for v in q], parent=data)
    return fn, data


class Meshes(unittest.TestCase):
    def test_counts(self):
        fn, data = cube()
        self.assertTrue(data.hasFn(om.MFn.kMeshData))
        self.assertEqual((fn.numVertices, fn.numEdges, fn.numPolygons, fn.numFaceVertices), (8, 12, 6, 24))
        counts, ids = fn.getVertices()
        self.assertEqual((list(counts), list(ids)), (COUNTS, CORNERS))
        self.assertEqual(list(fn.getPolygonVertices(2)), [0, 1, 5, 4])
        self.assertRaises(IndexError, fn.getPolygonVertices, 6)
        self.assertEqual(sorted(tuple(sorted(fn.getEdgeVertices(e))) for e in range(12))[0], (0, 1))

    def test_points(self):
        fn, _ = cube()
        self.assertEqual([tuple(p)[:3] for p in fn.getPoints()], P)
        fn.setPoint(3, om.MPoint(9, 9, 9))
        self.assertEqual(fn.getPoint(3), (9, 9, 9, 1))
        pts = fn.getPoints()
        pts[0] = om.MPoint(-1, 0, 0)
        fn.setPoints(pts)
        self.assertEqual(fn.getPoint(0).x, -1)
        self.assertRaises(RuntimeError, fn.setPoints, pts[:3])
        self.assertRaises(RuntimeError, fn.getPoints, om.MSpace.kWorld)

    def test_normals(self):
        fn, _ = cube()
        self.assertEqual(fn.getPolygonNormal(0), (0, 0, -1))
        self.assertEqual(fn.getPolygonNormal(5), (1, 0, 0))
        self.assertEqual(len(fn.getNormals()), 24)
        counts, ids = fn.getNormalIds()
        self.assertEqual(list(counts), COUNTS)
        self.assertEqual(fn.getNormals()[ids[0]], (0, 0, -1))
        n = fn.getVertexNormal(7, True)
        for c in n:
            self.assertAlmostEqual(c, 1 / math.sqrt(3))

    def test_triangles(self):
        fn, _ = cube()
        counts, ids = fn.getTriangles()
        self.assertEqual(list(counts), [2] * 6)
        self.assertEqual(list(ids)[:6], [0, 2, 3, 0, 3, 1])
        # A dart: the reflex corner decides the diagonal.
        t = geom.Topology([4], [0, 1, 2, 3], np.zeros((0, 2)), 4)
        pts = np.array([(0, 0, 0), (2, 1, 0), (0, 2, 0), (0.5, 1, 0)], dtype=float)
        tris, _ = geom.triangulate(t, pts)
        self.assertTrue(all(3 in t for t in tris.tolist()))

    def test_concave_ngon(self):
        ring = np.array([(0, 0, 0), (4, 0, 0), (4, 4, 0), (2, 1, 0), (0, 4, 0)], dtype=float)
        ears = geom._ears(ring)
        self.assertEqual(len(ears), 3)
        area = sum(np.linalg.norm(np.cross(ring[b] - ring[a], ring[c] - ring[a])) / 2 for a, b, c in ears)
        self.assertAlmostEqual(area, 10.0)

    def test_closest(self):
        fn, _ = cube()
        p, f = fn.getClosestPoint(om.MPoint(0.25, 0.5, 5))
        self.assertEqual(p, (0.25, 0.5, 1, 1))
        self.assertEqual(f, 1)
        p, _ = fn.getClosestPoint(om.MPoint(5, 5, 5))
        self.assertEqual(p, (1, 1, 1, 1))
        n, f = fn.getClosestNormal(om.MPoint(0.5, 0.5, 5))
        self.assertEqual(n, (0, 0, 1))
        it = om.MMeshIntersector()
        it.create(cube()[1], om.MMatrix([1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 10, 0, 0, 1]))
        hit = it.getClosestPoint(om.MPoint(0, 0.3, 0.6))
        self.assertTrue(om.MPoint(hit.point).isEquivalent(om.MPoint(10, 0.3, 0.6), 1e-6))
        self.assertEqual(hit.face, 4)

    def test_rays(self):
        fn, _ = cube()
        src, d = om.MFloatPoint(0.3, 0.4, -5), om.MFloatVector(0, 0, 1)
        p, t, f, tri, b1, b2 = fn.closestIntersection(src, d, om.MSpace.kObject, 100, False)
        self.assertEqual((f, round(t, 9)), (0, 5))
        self.assertEqual(fn.closestIntersection(src, d, om.MSpace.kObject, 2, False)[2], -1)
        back = fn.closestIntersection(om.MFloatPoint(0.3, 0.4, 5), d, om.MSpace.kObject, 100, False)
        self.assertEqual(back[2], -1)
        pts, ts, fs, *_ = fn.allIntersections(src, d, om.MSpace.kObject, 100, False, sortHits=True)
        self.assertEqual(list(fs), [0, 1])
        self.assertEqual([round(x, 9) for x in ts], [5, 6])
        both = fn.allIntersections(om.MFloatPoint(0.3, 0.4, 0.5), d, om.MSpace.kObject, 100, True)
        self.assertEqual(len(both[0]), 2)
        only = fn.allIntersections(src, d, om.MSpace.kObject, 100, False, faceIds=[1])
        self.assertEqual(list(only[2]), [1])

    def test_barycentrics_place_the_hit(self):
        fn, _ = cube()
        p, t, f, tri, b1, b2 = fn.closestIntersection(om.MFloatPoint(0.3, 0.1, -5), om.MFloatVector(0, 0, 1), om.MSpace.kObject, 100, False)
        ids = fn.getPolygonTriangleVertices(f, tri)
        a, b, c = (om.MVector(fn.getPoint(i)) for i in ids)
        self.assertTrue(om.MVector(p).isEquivalent(a * b1 + b * b2 + c * (1 - b1 - b2), 1e-6))

    def test_uvs(self):
        fn, data = plane(2)
        src = data._p.value
        pts = src.points()[src.topology().corners]
        src.set_uvs("map1", pts[:, :2] / 2)
        self.assertEqual(fn.getUVSetNames(), ["map1"])
        self.assertEqual(fn.numUVs(), 9)
        u, v = fn.getUVs()
        self.assertEqual((u[0], v[0]), (0, 0))
        counts, ids = fn.getAssignedUVs()
        self.assertEqual(list(counts), [4] * 4)
        self.assertEqual((u[ids[6]], v[ids[6]]), fn.getPolygonUV(1, 2))
        self.assertEqual(fn.getUvShellsIds()[0], 1)
        # Cut the first face off.
        uv = src.uvs("map1").copy()
        uv[:4] += 5
        src.set_uvs("map1", uv)
        n, shell = fn.getUvShellsIds()
        self.assertEqual((n, len(shell)), (2, 12))
        u, v, f = fn.getUVAtPoint(om.MPoint(1.5, 0.5, 3))
        self.assertEqual((round(u, 9), round(v, 9), f), (0.75, 0.25, 1))
        fn.setUVs([0, 1, 1, 0], [0, 0, 1, 1])
        fn.assignUVs([4] * 4, [0, 1, 2, 3] * 4)
        self.assertEqual(fn.getPolygonUV(3, 2), (1, 1))

    def test_vertex_iterator(self):
        _, data = cube()
        it = om.MItMeshVertex(data)
        seen = []
        while not it.isDone():
            seen.append(it.index())
            self.assertEqual(len(it.getConnectedVertices()), 3)
            self.assertEqual(len(it.getConnectedFaces()), 3)
            self.assertFalse(it.onBoundary())
            it.next()
        self.assertEqual(seen, list(range(8)))
        it.reset()
        it.setIndex(7)
        self.assertEqual(it.position(), (1, 1, 1, 1))
        self.assertEqual(sorted(it.getConnectedVertices()), [3, 5, 6])
        self.assertTrue(it.currentItem().hasFn(om.MFn.kMeshVertComponent))
        self.assertEqual([v.index() for v in om.MItMeshVertex(data)], list(range(8)))

    def test_component_filter(self):
        _, data = cube()
        fn = om.MFnSingleIndexedComponent()
        comp = fn.create(om.MFn.kMeshVertComponent)
        fn.addElements([5, 2, 5])
        self.assertEqual(list(fn.getElements()), [2, 5])
        it = om.MItMeshVertex(data, comp)
        self.assertEqual([v.index() for v in it], [2, 5])
        self.assertRaises(ValueError, om.MItMeshEdge, data, comp)

    def test_edge_iterator(self):
        _, data = cube()
        it = om.MItMeshEdge(data)
        self.assertEqual(it.count(), 12)
        for e in it:
            self.assertEqual(len(e.getConnectedFaces()), 2)
            self.assertEqual(e.length(), 1)
            self.assertFalse(e.onBoundary())
            self.assertEqual(len(e.getConnectedEdges()), 4)
        _, data = plane(2)
        self.assertEqual(sum(e.onBoundary() for e in om.MItMeshEdge(data)), 8)

    def test_polygon_iterator(self):
        _, data = plane(3)
        it = om.MItMeshPolygon(data)
        self.assertEqual(it.count(), 9)
        it.setIndex(4)
        self.assertEqual(sorted(it.getConnectedFaces()), [1, 3, 5, 7])
        self.assertEqual(it.getArea(), 1)
        self.assertEqual(it.center(), (1.5, 1.5, 0, 1))
        self.assertEqual(it.getNormal(), (0, 0, 1))
        self.assertTrue(it.isConvex() and it.isPlanar() and not it.onBoundary())
        pts, ids = it.getTriangles()
        self.assertEqual((len(pts), len(ids), it.numTriangles()), (6, 6, 2))
        self.assertEqual(len(it.getEdges()), 4)
        self.assertEqual(len(it.getConnectedVertices()), 8)

    def test_face_vertex_iterator(self):
        _, data = cube()
        it = om.MItMeshFaceVertex(data)
        got = [(i.faceId(), i.vertexId()) for i in it]
        self.assertEqual(got, [(f, v) for f, q in enumerate(QUADS) for v in q])

    def test_components(self):
        c = om.MFnDoubleIndexedComponent()
        o = c.create(om.MFn.kSurfaceCVComponent)
        c.addElement(1, 2)
        self.assertEqual(c.getElements(), [(1, 2)])
        self.assertTrue(o.hasFn(om.MFn.kDoubleIndexedComponent))
        s = om.MFnSingleIndexedComponent()
        s.create(om.MFn.kMeshPolygonComponent)
        s.setCompleteData(6)
        self.assertEqual((s.elementCount, s.isComplete), (6, True))
        self.assertRaises(ValueError, s.create, om.MFn.kSurfaceCVComponent)


ARC = math.sqrt(0.5)


class Curves(unittest.TestCase):
    def curve(self, points, knots, degree, form=om.MFnNurbsCurve.kOpen, rational=False):
        data = om.MFnNurbsCurveData().create()
        fn = om.MFnNurbsCurve()
        fn.create(points, knots, degree, form, False, rational, data)
        return fn, data

    def test_line(self):
        fn, data = self.curve([(0, 0, 0), (3, 0, 0), (3, 4, 0)], [0, 1, 2], 1)
        self.assertEqual((fn.numCVs, fn.numSpans, fn.degree, fn.form), (3, 2, 1, 1))
        self.assertEqual(fn.knotDomain, (0, 2))
        self.assertAlmostEqual(fn.length(), 7)
        self.assertEqual(fn.getPointAtParam(0.5), (1.5, 0, 0, 1))
        self.assertEqual(fn.tangent(1.5), (0, 1, 0))
        self.assertAlmostEqual(fn.findParamFromLength(5), 1.5)
        self.assertAlmostEqual(fn.findLengthFromParam(1.5), 5)
        p, u = fn.closestPoint(om.MPoint(10, 1, 0))
        self.assertTrue(p.isEquivalent(om.MPoint(3, 1, 0), 1e-8))
        self.assertAlmostEqual(u, 1.25)
        self.assertAlmostEqual(fn.getParamAtPoint(om.MPoint(1.5, 0, 0)), 0.5)
        self.assertRaises(RuntimeError, fn.getParamAtPoint, om.MPoint(9, 9, 9))
        self.assertRaises(RuntimeError, fn.getPointAtParam, 3)

    def test_bezier(self):
        cv = [(0, 0, 0), (0, 2, 0), (4, 2, 0), (4, 0, 0)]
        fn, _ = self.curve(cv, [0, 0, 0, 1, 1, 1], 3)
        for u in (0, 0.25, 0.7, 1):
            w = [(1 - u) ** 3, 3 * u * (1 - u) ** 2, 3 * u * u * (1 - u), u**3]
            want = [sum(a * c[k] for a, c in zip(w, cv)) for k in range(3)]
            self.assertTrue(fn.getPointAtParam(u).isEquivalent(om.MPoint(want), 1e-12))
        self.assertTrue(fn.getDerivativesAtParam(0)[1].isEquivalent(om.MVector(0, 6, 0), 1e-9))
        _, d, dd = fn.getDerivativesAtParam(0.5, om.MSpace.kObject, True)
        h = 1e-4
        a, b, c = (om.MVector(fn.getPointAtParam(0.5 + k * h)) for k in (-1, 0, 1))
        self.assertTrue(d.isEquivalent((c - a) / (2 * h), 1e-5))
        self.assertTrue(dd.isEquivalent((a + c - b * 2) / (h * h), 1e-4))
        n = 20000
        pts = [om.MVector(fn.getPointAtParam(i / n)) for i in range(0, n + 1, 10)]
        self.assertAlmostEqual(fn.length(), sum((q - p).length() for p, q in zip(pts, pts[1:])), 4)

    def test_uniform_cubic(self):
        cv = [(0, 0, 0), (1, 2, 0), (3, 2, 1), (4, 0, 0), (6, 1, 0), (7, 3, 0)]
        fn, _ = self.curve(cv, [0, 0, 0, 1, 2, 3, 3, 3], 3)
        self.assertEqual(fn.knotDomain, (0, 3))
        self.assertEqual(fn.getPointAtParam(0), (0, 0, 0, 1))
        self.assertTrue(fn.getPointAtParam(3).isEquivalent(om.MPoint(7, 3, 0), 1e-12))
        for u in (0.3, 1.0, 1.7, 2.9):
            p = fn.getPointAtParam(u)
            q, v = fn.closestPoint(p)
            self.assertTrue(p.isEquivalent(q, 1e-7))
            self.assertAlmostEqual(u, v, 5)
            self.assertAlmostEqual(fn.findParamFromLength(fn.findLengthFromParam(u)), u, 6)

    def test_circle(self):
        # A quarter circle, rational.
        fn, _ = self.curve([om.MPoint(1, 0, 0, 1), om.MPoint(1, 1, 0, ARC), om.MPoint(0, 1, 0, 1)], [0, 0, 1, 1], 2, rational=True)
        for u in (0, 0.2, 0.5, 0.9, 1):
            self.assertAlmostEqual(om.MVector(fn.getPointAtParam(u)).length(), 1, 9)
        self.assertAlmostEqual(fn.length(), math.pi / 2, 9)
        self.assertTrue(fn.normal(0.5).isEquivalent(om.MVector(-ARC, -ARC, 0), 1e-9))

    def test_periodic(self):
        ring = [(math.cos(a), math.sin(a), 0) for a in [k * math.pi / 4 for k in range(8)]]
        fn, _ = self.curve(ring + ring[:3], list(range(-2, 11)), 3, om.MFnNurbsCurve.kPeriodic)
        self.assertEqual(fn.knotDomain, (0, 8))
        self.assertTrue(fn.getPointAtParam(0).isEquivalent(fn.getPointAtParam(8), 1e-12))
        self.assertTrue(fn.tangent(0).isEquivalent(fn.tangent(8), 1e-9))

    def test_bad_knots(self):
        self.assertRaises(RuntimeError, self.curve, [(0, 0, 0), (1, 0, 0)], [0, 1, 2], 1)


class Old(unittest.TestCase):
    """The 1.0 API's forms."""

    def test_script_util(self):
        u = om1.MScriptUtil()
        u.createFromInt(3)
        p = u.asIntPtr()
        self.assertEqual(om1.MScriptUtil.getInt(p), 3)
        om1.MScriptUtil.setInt(p, 8)
        self.assertEqual((u.asInt(), om1.MScriptUtil(p).asInt()), (8, 8))
        u = om1.MScriptUtil()
        u.createFromList([1, 2, 3], 3)
        p = u.asDoublePtr()
        om1.MScriptUtil.setDoubleArray(p, 1, 5)
        self.assertEqual([om1.MScriptUtil.getDoubleArrayItem(p, i) for i in range(3)], [1, 5, 3])
        m = om1.MMatrix()
        om1.MScriptUtil.createMatrixFromList(list(range(16)), m)
        self.assertEqual(m(1, 2), 6)
        om1.MScriptUtil.setDoubleArray(m[3], 0, 99)
        self.assertEqual((m(3, 0), om1.MScriptUtil.getDoubleArrayItem(m[3], 0)), (99, 99))
        self.assertEqual(om1.MScriptUtil().asUintPtr().get(), 0)

    def test_values(self):
        v = om1.MVector(1, 2, 3)
        self.assertEqual((v(0), v[1], v.z), (1, 2, 3))
        self.assertIsInstance(v + v, om1.MVector)
        self.assertIsInstance(om1.MPoint(1, 2, 3) - om1.MPoint(), om1.MVector)
        self.assertIsInstance(v.asMFVector(), om1.MFloatVector)
        t = om1.MTime(5, om1.MTime.kFilm)
        self.assertEqual((t.value(), t.unit()), (5, om1.MTime.kFilm))
        t.setValue(7)
        self.assertEqual(t.value(), 7)
        self.assertAlmostEqual(om1.MAngle(180, om1.MAngle.kDegrees).asRadians(), math.pi)
        a = om1.MIntArray()
        a.append(4)
        a.set(9, 0)
        self.assertEqual((a.length(), a[0]), (1, 9))
        p = om1.MPointArray()
        p.append(om1.MPoint(1, 2, 3))
        p.append(4, 5, 6)
        self.assertEqual((p.length(), p[1].y), (2, 5))
        p.set(0, 7, 8, 9)
        self.assertEqual(p[0].z, 9)
        b = om1.MBoundingBox(om1.MPoint(0, 0, 0), om1.MPoint(1, 2, 3))
        self.assertEqual((b.width(), b.max().y), (1, 2))
        self.assertEqual(tuple(om1.MColor(1, 0.5, 0)), (1, 0.5, 0, 1))

    def test_transformation(self):
        t = om1.MTransformationMatrix()
        t.setTranslation(om1.MVector(1, 2, 3), om1.MSpace.kWorld)
        t.rotateTo(om1.MEulerRotation(0.1, 0.2, 0.3))
        u = om1.MScriptUtil()
        u.createFromDouble(2, 3, 4)
        t.setScale(u.asDoublePtr(), om1.MSpace.kWorld)
        self.assertEqual(t.getTranslation(om1.MSpace.kWorld).y, 2)
        self.assertIsInstance(t.rotation(), om1.MQuaternion)
        self.assertAlmostEqual(t.eulerRotation().x, 0.1)
        out = om1.MScriptUtil()
        out.createFromDouble(0, 0, 0)
        p = out.asDoublePtr()
        t.getScale(p, om1.MSpace.kWorld)
        self.assertEqual(om1.MScriptUtil.getDoubleArrayItem(p, 2), 4)
        self.assertIsInstance(t.asMatrix(), om1.MMatrix)

    def test_mesh(self):
        data = om1.MFnMeshData().create()
        fn = om1.MFnMesh()
        pts = om1.MFloatPointArray()
        for p in P:
            pts.append(om1.MFloatPoint(*p))
        counts, ids = om1.MIntArray(), om1.MIntArray()
        for c in COUNTS:
            counts.append(c)
        for c in CORNERS:
            ids.append(c)
        fn.create(8, 6, pts, counts, ids, data)
        self.assertEqual((fn.numVertices(), fn.numPolygons()), (8, 6))
        got = om1.MPointArray()
        fn.getPoints(got, om1.MSpace.kObject)
        self.assertEqual(got.length(), 8)
        face = om1.MIntArray()
        fn.getPolygonVertices(2, face)
        self.assertEqual(list(face), [0, 1, 5, 4])
        n = om1.MVector()
        fn.getPolygonNormal(0, n, om1.MSpace.kObject)
        self.assertEqual(n.z, -1)
        at, f = om1.MPoint(), om1.MScriptUtil()
        ptr = f.asIntPtr()
        fn.getClosestPoint(om1.MPoint(0.5, 0.5, 9), at, om1.MSpace.kObject, ptr)
        self.assertEqual((at.z, om1.MScriptUtil(ptr).asInt()), (1, 1))
        hit = om1.MFloatPoint()
        face_p = om1.MScriptUtil()
        fp = face_p.asIntPtr()
        ok = fn.closestIntersection(
            om1.MFloatPoint(0.5, 0.4, -5), om1.MFloatVector(0, 0, 1), None, None, False, om1.MSpace.kObject, 100, False, None, hit, None, fp, None,
            None, None)  # fmt: skip
        self.assertTrue(ok)
        self.assertEqual((hit.z, om1.MScriptUtil.getInt(fp)), (0, 0))
        c, t = om1.MIntArray(), om1.MIntArray()
        fn.getTriangles(c, t)
        self.assertEqual((c.length(), t.length()), (6, 36))

    def test_iterators(self):
        data = om1.MFnMeshData().create()
        om1.MFnMesh().create(8, 6, P, COUNTS, CORNERS, data)
        it = om1.MItMeshPolygon(data)
        area = om1.MScriptUtil()
        ptr = area.asDoublePtr()
        total, n = 0, om1.MVector()
        while not it.isDone():
            it.getArea(ptr, om1.MSpace.kObject)
            total += om1.MScriptUtil(ptr).asDouble()
            it.getNormal(n)
            ids = om1.MIntArray()
            it.getVertices(ids)
            self.assertEqual(ids.length(), 4)
            tri, at = om1.MPointArray(), om1.MIntArray()
            it.getTriangle(0, tri, at, om1.MSpace.kObject)
            self.assertEqual((tri.length(), at.length()), (3, 3))
            it.next()
        self.assertEqual(total, 6)
        v = om1.MItMeshVertex(data)
        ring = om1.MIntArray()
        v.getConnectedVertices(ring)
        self.assertEqual(ring.length(), 3)
        e = om1.MItMeshEdge(data)
        self.assertEqual({e.index(0), e.index(1)}, set(om.MFnMesh(data).getEdgeVertices(0)))

    def test_curve(self):
        data = om1.MFnNurbsCurveData().create()
        fn = om1.MFnNurbsCurve()
        pts, knots = om1.MPointArray(), om1.MDoubleArray()
        for p in ((0, 0, 0), (2, 0, 0)):
            pts.append(om1.MPoint(*p))
        for k in (0, 1):
            knots.append(k)
        fn.create(pts, knots, 1, om1.MFnNurbsCurve.kOpen, False, False, data)
        self.assertEqual((fn.numCVs(), fn.degree(), fn.length()), (2, 1, 2))
        at = om1.MPoint()
        fn.getPointAtParam(0.25, at, om1.MSpace.kObject)
        self.assertEqual(at.x, 0.5)
        u = om1.MScriptUtil()
        u.createFromDouble(0)
        p = u.asDoublePtr()
        close = fn.closestPoint(om1.MPoint(1.5, 3, 0), p, 0.001, om1.MSpace.kObject)
        self.assertAlmostEqual(close.x, 1.5)
        self.assertAlmostEqual(om1.MScriptUtil.getDouble(p), 0.75)
        fn.getParamAtPoint(close, p, 0.001, om1.MSpace.kObject)
        self.assertAlmostEqual(om1.MScriptUtil.getDouble(p), 0.75)

    def test_components(self):
        fn = om1.MFnSingleIndexedComponent()
        fn.create(om1.MFn.kMeshVertComponent)
        fn.addElement(4)
        out = om1.MIntArray()
        fn.getElements(out)
        self.assertEqual((list(out), fn.elementCount()), ([4], 1))
        self.assertEqual(fn.weight(0).influence(), 1.0)

    def test_statics(self):
        om1.MGlobal_displayInfo("from a test")
        self.assertTrue(hasattr(om1, "MDagPath_getAPathTo"))


class Descriptions(unittest.TestCase):
    def test_numeric(self):
        fn = om.MFnNumericAttribute()
        o = fn.create("weight", "w", om.MFnNumericData.kDouble, 0.5)
        fn.setMin(0)
        fn.setMax(1)
        fn.keyable = True
        self.assertEqual(o.apiType(), om.MFn.kNumericAttribute)
        self.assertEqual((fn.name, fn.shortName, fn.default, fn.getMax(), fn.hasSoftMax()), ("weight", "w", 0.5, 1, False))
        self.assertEqual(
            o._p.flags(),
            {"longName": "weight", "shortName": "w", "attributeType": "double", "keyable": True, "defaultValue": 0.5, "minValue": 0, "maxValue": 1},
        )
        self.assertEqual(fn.getAddAttrCmd(), 'addAttr -ln "weight" -sn "w" -at "double" -k -dv 0.5 -min 0 -max 1;')

    def test_point(self):
        fn = om.MFnNumericAttribute()
        o = fn.createPoint("aim", "am")
        self.assertEqual(o.apiType(), om.MFn.kAttribute3Float)
        self.assertEqual(o._p.flags(), {"longName": "aim", "shortName": "am", "attributeType": "float3", "numberOfChildren": 3})
        self.assertEqual(om.MFnNumericAttribute(fn.child(1)).name, "aimY")
        self.assertEqual(o._p.children[0].flags()["parent"], "aim")

    def test_units(self):
        fn = om.MFnUnitAttribute()
        # addAttr takes an angle's default in radians.
        o = fn.create("twist", "tw", om.MFnUnitAttribute.kAngle, math.pi)
        self.assertAlmostEqual(o._p.flags()["defaultValue"], math.pi)
        o = fn.create("turn", "tn", om.MAngle(90, om.MAngle.kDegrees))
        self.assertAlmostEqual(o._p.flags()["defaultValue"], math.pi / 2)
        self.assertAlmostEqual(fn.default.asDegrees(), 90)

    def test_enum_and_compound(self):
        fn = om.MFnEnumAttribute()
        e = fn.create("mode", "m", 1)
        fn.addField("a", 0).addField("b", 1)
        self.assertEqual((fn.fieldName(1), fn.fieldValue("a"), fn.getMax()), ("b", 0, 1))
        self.assertEqual(e._p.flags()["enumName"], "a=0:b=1")
        c = om.MFnCompoundAttribute()
        o = c.create("group", "g")
        c.addChild(e)
        c.array = True
        self.assertEqual(c.numChildren(), 1)
        self.assertEqual(o._p.flags()["numberOfChildren"], 1)
        self.assertTrue(o._p.flags()["multi"])
        self.assertEqual(om.MFnEnumAttribute(c.child(0)).pathName(), "group.mode")

    def test_data(self):
        o = om.MFnMatrixData().create(om.MMatrix(range(16)))
        self.assertEqual(om.MFnMatrixData(o).matrix()[6], 6)
        s = om.MFnStringData().create("hi")
        self.assertEqual(om.MFnStringData(s).string(), "hi")
        self.assertRaises(ValueError, om.MFnMatrixData, s)
        n = om.MFnNumericData()
        n.create(om.MFnNumericData.k3Double)
        n.setData([1, 2, 3])
        self.assertEqual(n.getData(), [1, 2, 3])


if __name__ == "__main__":
    unittest.main()
