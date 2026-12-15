"""OpenMaya's values: vectors, matrices, rotations, colours, units and arrays. Needs no scene."""

import copy
import math
import pickle
import random
import unittest

import om_harness  # noqa: F401
from maya import LilaUnsupportedError
from maya import OpenMaya as om1
from maya.api import OpenMaya as om

ORDERS = range(6)


def close(test, a, b, places=9):
    a, b = list(a), list(b)
    test.assertEqual(len(a), len(b))
    for x, y in zip(a, b):
        test.assertAlmostEqual(x, y, places)


class Vectors(unittest.TestCase):
    def test_make(self):
        self.assertEqual(list(om.MVector()), [0, 0, 0])
        self.assertEqual(list(om.MVector(1, 2, 3)), [1, 2, 3])
        self.assertEqual(list(om.MVector((1, 2, 3))), [1, 2, 3])
        self.assertEqual(list(om.MVector(om.MPoint(1, 2, 3, 1))), [1, 2, 3])
        self.assertEqual(list(om.MPoint((1, 2, 3))), [1, 2, 3, 1])
        self.assertEqual(list(om.MFloatVector(om.MVector(1, 2, 3))), [1, 2, 3])
        self.assertRaises(TypeError, om.MVector, 1, 2, 3, 4)

    def test_operators(self):
        a, b = om.MVector(1, 2, 3), om.MVector(4, -5, 6)
        self.assertEqual(a * b, 4 - 10 + 18)
        self.assertEqual(a ^ b, om.MVector(27, 6, -13))
        self.assertEqual(a + b, om.MVector(5, -3, 9))
        self.assertEqual(a - b, om.MVector(-3, 7, -3))
        self.assertEqual(a * 2, om.MVector(2, 4, 6))
        self.assertEqual(2 * a, om.MVector(2, 4, 6))
        self.assertEqual(a / 2, om.MVector(0.5, 1, 1.5))
        self.assertEqual(-a, om.MVector(-1, -2, -3))
        self.assertEqual(a, (1, 2, 3))
        self.assertNotEqual(a, b)
        a += b
        self.assertEqual(a, (5, -3, 9))
        self.assertIsInstance(om.MPoint(1, 2, 3) - om.MPoint(0, 1, 0), om.MVector)
        self.assertIsInstance(om.MPoint(1, 2, 3) + om.MVector(0, 1, 0), om.MPoint)
        self.assertEqual(a[1], -3)
        a[1] = 7
        self.assertEqual(a.y, 7)
        self.assertRaises(IndexError, lambda: a[3])
        self.assertEqual(len(a), 3)
        self.assertEqual(len(om.MPoint()), 4)

    def test_lengths(self):
        v = om.MVector(3, 4, 0)
        self.assertEqual(v.length(), 5)
        close(self, v.normal(), (0.6, 0.8, 0))
        self.assertIs(v.normalize(), v)
        self.assertAlmostEqual(v.length(), 1)
        self.assertAlmostEqual(om.MVector(1, 0, 0).angle(om.MVector(0, 2, 0)), math.pi / 2)
        self.assertTrue(om.MVector(1, 0, 0).isParallel(om.MVector(-3, 0, 0)))
        self.assertFalse(om.MVector(1, 0, 0).isParallel(om.MVector(1, 1, 0)))
        self.assertTrue(om.MVector(1, 0, 0).isEquivalent(om.MVector(1, 1e-4, 0), 1e-3))
        self.assertEqual(om.MPoint(1, 2, 3).distanceTo(om.MPoint(1, 2, 5)), 2)

    def test_constants(self):
        self.assertEqual(om.MVector.kXaxisVector, (1, 0, 0))
        self.assertEqual(om.MVector.kZnegAxisVector, (0, 0, -1))
        self.assertEqual(om.MPoint.kOrigin, (0, 0, 0, 1))
        self.assertEqual(om1.MVector.yAxis.y, 1)

    def test_copies(self):
        v = om.MVector(1, 2, 3)
        for c in (copy.copy(v), copy.deepcopy(v), pickle.loads(pickle.dumps(v))):
            self.assertEqual(c, v)
            self.assertIsNot(c, v)
        m = om.MMatrix(range(16))
        self.assertEqual(copy.deepcopy(m), m)
        self.assertEqual(pickle.loads(pickle.dumps(m)), m)
        e = om.MEulerRotation(1, 2, 3, 4)
        self.assertEqual(pickle.loads(pickle.dumps(e)), e)

    def test_subclass(self):
        class Vector(om.MVector):
            def __init__(self, *args):
                super().__init__(*args)
                self.tag = "kept"

            def __getitem__(self, i):
                return "shadowed"

        v = Vector(3, 4, 0)
        self.assertEqual(v.length(), 5)
        self.assertEqual(v + om.MVector(1, 0, 0), om.MVector(4, 4, 0))
        self.assertEqual(om.MVector(v), (3, 4, 0))

        class Quaternion(om.MQuaternion):
            pass

        q = Quaternion(0, 0, 0, 2)
        q.tag = "kept"
        q.normalizeIt()
        self.assertEqual((q.w, q.tag), (1, "kept"))

    def test_unknown_members(self):
        self.assertFalse(hasattr(om.MVector, "noSuchThing"))
        # Plain, as Maya's classes are: libraries give subclasses metaclasses of their own.
        self.assertIs(type(om.MVector), type)
        self.assertRaises(AttributeError, lambda: om.MVector.noSuchThing)
        with self.assertRaises(LilaUnsupportedError) as e:
            om.MVector().noSuchThing
        self.assertIn("MVector.noSuchThing", str(e.exception))
        self.assertRaises(AttributeError, lambda: om.MVector().noSuchThing)


class Matrices(unittest.TestCase):
    def test_row_vectors(self):
        t = om.MMatrix([1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 5, 6, 7, 1])
        s = om.MMatrix([2, 0, 0, 0, 0, 3, 0, 0, 0, 0, 4, 0, 0, 0, 0, 1])
        p = om.MPoint(1, 1, 1)
        self.assertEqual(p * t, (6, 7, 8, 1))
        # Scale first, then translate.
        self.assertEqual(p * (s * t), (7, 9, 11, 1))
        self.assertEqual(p * (t * s), (12, 21, 32, 1))
        self.assertEqual(om.MVector(1, 1, 1) * t, (1, 1, 1))

    def test_elements(self):
        m = om.MMatrix(range(16))
        self.assertEqual(m.getElement(1, 2), 6)
        m.setElement(1, 2, 60)
        self.assertEqual(m[6], 60)
        self.assertEqual(len(m), 16)
        self.assertEqual(list(m)[:3], [0, 1, 2])
        rows = om.MMatrix([[1, 2, 3, 4], [5, 6, 7, 8], [9, 10, 11, 12], [13, 14, 15, 16]])
        self.assertEqual(rows[4], 5)
        self.assertEqual(rows.transpose()[1], 5)
        self.assertRaises(IndexError, m.getElement, 4, 0)
        self.assertRaises(ValueError, om.MMatrix, [1, 2, 3])

    def test_inverse(self):
        r = random.Random(1)
        for _ in range(20):
            m = om.MMatrix([r.uniform(-2, 2) for _ in range(16)])
            self.assertTrue((m * m.inverse()).isEquivalent(om.MMatrix(), 1e-7))
            self.assertTrue((m * m.adjoint()).isEquivalent(om.MMatrix() * m.det4x4(), 1e-7))
            self.assertAlmostEqual(m.transpose().det4x4(), m.det4x4(), 9)
        self.assertTrue(om.MMatrix([0] * 16).isSingular())
        self.assertEqual(om.MMatrix.kIdentity, om.MMatrix())
        self.assertEqual(om.MMatrix([2, 0, 0, 0, 0, 3, 0, 0, 0, 0, 4, 0, 9, 9, 9, 1]).det3x3(), 24)


class Rotations(unittest.TestCase):
    def test_right_handed(self):
        e = om.MEulerRotation(0, 0, math.pi / 2)
        close(self, om.MVector(1, 0, 0) * e.asMatrix(), (0, 1, 0))
        close(self, om.MVector(1, 0, 0).rotateBy(e), (0, 1, 0))
        close(self, om.MVector(1, 0, 0).rotateBy(e.asQuaternion()), (0, 1, 0))
        q = om.MQuaternion(math.pi / 2, om.MVector(0, 1, 0))
        close(self, om.MVector(0, 0, 1) * q.asMatrix(), (1, 0, 0))

    def test_orders(self):
        # kXYZ turns about x first.
        e = om.MEulerRotation(0.3, 0.5, 0.7, om.MEulerRotation.kXYZ)
        x, y, z = (om.MEulerRotation(*v).asMatrix() for v in ((0.3, 0, 0), (0, 0.5, 0), (0, 0, 0.7)))
        self.assertTrue(e.asMatrix().isEquivalent(x * y * z, 1e-12))
        e = om.MEulerRotation(0.3, 0.5, 0.7, om.MEulerRotation.kZXY)
        self.assertTrue(e.asMatrix().isEquivalent(z * x * y, 1e-12))

    def test_round_trips(self):
        r = random.Random(2)
        for order in ORDERS:
            for _ in range(30):
                e = om.MEulerRotation(r.uniform(-3, 3), r.uniform(-1.5, 1.5), r.uniform(-3, 3), order)
                m = e.asMatrix()
                self.assertTrue(e.asQuaternion().asMatrix().isEquivalent(m, 1e-9))
                for other in ORDERS:
                    self.assertTrue(e.reorder(other).asMatrix().isEquivalent(m, 1e-9))
                self.assertTrue(om.MEulerRotation.decompose(m, order).asMatrix().isEquivalent(m, 1e-9))
                self.assertTrue(e.alternateSolution().asMatrix().isEquivalent(m, 1e-9))
                self.assertTrue((e.inverse().asMatrix() * m).isEquivalent(om.MMatrix(), 1e-9))
                self.assertTrue(e.asQuaternion().asEulerRotation().asMatrix().isEquivalent(m, 1e-9))

    def test_gimbal(self):
        for order in ORDERS:
            for a in (math.pi / 2, -math.pi / 2):
                v = [0.4, 0.4, 0.4]
                v[(1, 2, 0, 2, 0, 1)[order]] = a
                m = om.MEulerRotation(*v, order).asMatrix()
                self.assertTrue(om.MEulerRotation.decompose(m, order).asMatrix().isEquivalent(m, 1e-7))

    def test_euler_values(self):
        e = om.MEulerRotation(0.1, 0.2, 0.3)
        self.assertEqual(list(om.MEulerRotation((1, 2, 3), 2)), [1, 2, 3])
        self.assertEqual(om.MEulerRotation((1, 2, 3), 2).order, 2)
        close(self, e + e, (0.2, 0.4, 0.6))
        close(self, e * 2, (0.2, 0.4, 0.6))
        close(self, om.MEulerRotation(7, 0, 0).bound(), (7 - 2 * math.pi, 0, 0))
        target = om.MEulerRotation(2 * math.pi + 0.1, 0.2, 0.3)
        close(self, e.closestSolution(target), target)
        self.assertTrue((e * e).asMatrix().isEquivalent(e.asMatrix() * e.asMatrix(), 1e-12))

    def test_quaternion_products(self):
        a, b = om.MQuaternion(0.4, om.MVector(1, 0, 0)), om.MQuaternion(0.9, om.MVector(0, 1, 0))
        self.assertTrue((a * b).asMatrix().isEquivalent(a.asMatrix() * b.asMatrix(), 1e-12))
        close(self, a * a.inverse(), (0, 0, 0, 1))
        close(self, a.conjugate(), a.inverse())
        axis, angle = b.asAxisAngle()
        self.assertAlmostEqual(angle, 0.9)
        close(self, axis, (0, 1, 0))
        close(self, (a.log()).exp(), a)
        close(self, om.MQuaternion.slerp(om.MQuaternion(), b, 0.5), om.MQuaternion(0.45, om.MVector(0, 1, 0)))

    def test_between(self):
        r = random.Random(3)
        for _ in range(20):
            a, b = (om.MVector(*[r.uniform(-1, 1) for _ in range(3)]).normal() for _ in range(2))
            close(self, a.rotateBy(om.MQuaternion(a, b)), b)
            close(self, a.rotateBy(a.rotateTo(b)), b)
        for v in (om.MVector(1, 0, 0), om.MVector(0, 1, 0)):
            close(self, v.rotateBy(om.MQuaternion(v, -v)), -v)

    def test_transformation(self):
        r = random.Random(4)
        for _ in range(30):
            t = om.MTransformationMatrix()
            t.setTranslation(om.MVector(*[r.uniform(-5, 5) for _ in range(3)]), om.MSpace.kTransform)
            t.setRotation(om.MEulerRotation(*[r.uniform(-1.4, 1.4) for _ in range(3)]))
            t.setScale([r.uniform(0.2, 3) for _ in range(3)], om.MSpace.kTransform)
            t.setShear([r.uniform(-0.5, 0.5) for _ in range(3)], om.MSpace.kTransform)
            u = om.MTransformationMatrix(t.asMatrix())
            close(self, u.translation(om.MSpace.kTransform), t.translation(om.MSpace.kTransform))
            close(self, u.scale(om.MSpace.kTransform), t.scale(om.MSpace.kTransform))
            close(self, u.shear(om.MSpace.kTransform), t.shear(om.MSpace.kTransform))
            close(self, u.rotation(), t.rotation())
            self.assertTrue(u.isEquivalent(t, 1e-9))
            self.assertTrue((t.asMatrix() * t.asMatrixInverse()).isEquivalent(om.MMatrix(), 1e-9))

    def test_mirrored(self):
        m = om.MMatrix([-1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1])
        self.assertTrue(om.MTransformationMatrix(m).asMatrix().isEquivalent(m, 1e-12))
        flat = om.MMatrix([1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1])
        self.assertTrue(om.MTransformationMatrix(flat).asMatrix().isEquivalent(flat, 1e-12))

    def test_pivots(self):
        t = om.MTransformationMatrix()
        t.setRotation(om.MEulerRotation(0, 0, math.pi / 2))
        t.setRotatePivot(om.MPoint(1, 0, 0), om.MSpace.kObject, False)
        close(self, om.MPoint(1, 0, 0) * t.asMatrix(), (1, 0, 0, 1))
        close(self, om.MPoint(2, 0, 0) * t.asMatrix(), (1, 1, 0, 1))
        before = t.asMatrix()
        t.setRotatePivot(om.MPoint(0, 5, 0), om.MSpace.kObject, True)
        self.assertTrue(t.asMatrix().isEquivalent(before, 1e-12))
        t.setScale([2, 3, 4], om.MSpace.kObject)
        before = t.asMatrix()
        t.setScalePivot(om.MPoint(1, 2, 3), om.MSpace.kObject, True)
        self.assertTrue(t.asMatrix().isEquivalent(before, 1e-12))

    def test_object_space_translation(self):
        t = om.MTransformationMatrix()
        t.setRotation(om.MEulerRotation(0, 0, math.pi / 2))
        t.translateBy(om.MVector(1, 0, 0), om.MSpace.kObject)
        close(self, t.translation(om.MSpace.kTransform), (0, 1, 0))
        close(self, t.translation(om.MSpace.kObject), (1, 0, 0))


class Others(unittest.TestCase):
    def test_spaces(self):
        s = om.MSpace
        self.assertEqual((s.kInvalid, s.kTransform, s.kPreTransform, s.kPostTransform, s.kWorld, s.kObject), (0, 1, 2, 3, 4, 2))

    def test_color(self):
        self.assertEqual(tuple(om.MColor()), (0, 0, 0, 1))
        self.assertEqual(tuple(om.MColor((1, 0.5, 0))), (1, 0.5, 0, 1))
        close(self, om.MColor((120.0, 1.0, 1.0), om.MColor.kHSV), (0, 1, 0, 1))
        close(self, om.MColor((0, 0, 1)).getColor(om.MColor.kHSV), (240, 1, 1, 1))
        self.assertEqual(tuple(om.MColor((255, 0, 0, 255), om.MColor.kRGB, om.MColor.kByte)), (1, 0, 0, 1))

    def test_box(self):
        b = om.MBoundingBox(om.MPoint(1, 2, 3), om.MPoint(-1, 0, 5))
        self.assertEqual((b.min, b.max), ((-1, 0, 3, 1), (1, 2, 5, 1)))
        self.assertEqual((b.width, b.height, b.depth), (2, 2, 2))
        self.assertEqual(b.center, (0, 1, 4, 1))
        self.assertTrue(b.contains(om.MPoint(0, 1, 4)))
        b.transformUsing(om.MMatrix([2, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 10, 0, 0, 1]))
        self.assertEqual((b.min.x, b.max.x), (8, 12))

    def test_units(self):
        self.assertAlmostEqual(om.MAngle(180, om.MAngle.kDegrees).asRadians(), math.pi)
        self.assertEqual(om.MAngle(1.0).unit, om.MAngle.kRadians)
        self.assertAlmostEqual(om.MDistance(1, om.MDistance.kMeters).asCentimeters(), 100)
        self.assertAlmostEqual(om.MDistance(1, om.MDistance.kInches).asMillimeters(), 25.4)
        t = om.MTime(48, om.MTime.kFilm)
        self.assertEqual(t.asUnits(om.MTime.kSeconds), 2)
        self.assertEqual(om.MTime(2, om.MTime.kSeconds), t)
        self.assertEqual((t + 1).value, 49)
        self.assertEqual((t - om.MTime(1, om.MTime.kSeconds)).value, 24)
        self.assertTrue(om.MTime(1, om.MTime.kSeconds) < t)
        self.assertEqual(om.MTime(7, om.MTime.kNTSCFrame).asUnits(om.MTime.kSeconds), 7 / 30)
        self.assertEqual(om.MTime.k24FPS if hasattr(om.MTime, "k24FPS") else om.MTime.kFilm, om.MTime.kFilm)
        self.assertEqual(om.MTime.kNTSCField, 11)
        self.assertEqual(om.MTime.ticksPerSecond(), 141120000)

    def test_mfn(self):
        f = om.MFn
        self.assertEqual(f.kInvalid, 0)
        self.assertEqual(len({f.kMesh, f.kTransform, f.kDagNode, f.kShape, f.kNurbsCurve, f.kJoint}), 6)
        # A type of object Lila has none of: a number nothing answers to.
        self.assertGreaterEqual(f.kNothingOfTheSort, 5000)

    def test_plugin_classes(self):
        class Node(om.MPxNode):
            kind = om.MPxNode.kLocatorNode

        with self.assertRaises(LilaUnsupportedError) as e:
            Node()
        self.assertIn("MPxNode", str(e.exception))
        # Only a plug-in's own object, which loadPlugin hands its initializePlugin, makes one.
        self.assertRaises(RuntimeError, om.MFnPlugin, None)

    def test_uuid_and_typeid(self):
        u = om.MUuid("1a2b3c4d-0000-4000-8000-00000000000f")
        self.assertEqual(u.asString(), "1A2B3C4D-0000-4000-8000-00000000000F")
        self.assertTrue(u.valid())
        self.assertFalse(om.MUuid().valid())
        self.assertEqual(om.MTypeId(0x5846524D), om.MTypeId(0x584652, 0x4D))
        self.assertEqual(om.MTypeId(5).id(), 5)


class Arrays(unittest.TestCase):
    def test_numbers(self):
        a = om.MIntArray([1, 2, 3])
        a.append(4)
        self.assertEqual(list(a), [1, 2, 3, 4])
        self.assertEqual(a[-1], 4)
        self.assertEqual(list(a[1:3]), [2, 3])
        a.setLength(6)
        self.assertEqual(list(a), [1, 2, 3, 4, 0, 0])
        a.insert(9, 1)
        a.remove(0)
        self.assertEqual(a[0], 9)
        self.assertEqual(list(om.MDoubleArray(3, 0.5)), [0.5] * 3)
        self.assertEqual(list(om.MIntArray(2)), [0, 0])
        self.assertEqual(list(a + om.MIntArray([7]))[-1], 7)
        a += [1]
        self.assertEqual(len(a), 7)
        self.assertEqual(list(a.clear()), [])
        self.assertRaises(TypeError, a.append, "x")
        self.assertEqual(om.MIntArray([1, 2]), [1, 2])
        self.assertTrue(2 in om.MIntArray([1, 2]))

    def test_points(self):
        a = om.MPointArray([(1, 2, 3), om.MPoint(4, 5, 6)])
        self.assertIsInstance(a[0], om.MPoint)
        a[0] = (7, 8, 9)
        self.assertEqual(a[0], (7, 8, 9, 1))
        a[1].x = 40
        self.assertEqual(a[1].x, 40)
        b = om.MPointArray(a)
        b[1].x = 0
        self.assertEqual(a[1].x, 40)
        self.assertEqual(len(om.MPointArray(4)), 4)
        self.assertEqual(list(om.MVectorArray([a[0]])[0]), [7, 8, 9])
        a.append((1, 1, 1))
        self.assertEqual(len(a), 3)

    def test_numpy(self):
        import numpy as np

        self.assertEqual(np.array(om.MDoubleArray([1, 2])).tolist(), [1, 2])
        self.assertEqual(list(om.MIntArray(np.array([1, 2]))), [1, 2])
        self.assertEqual(np.array(om.MPointArray([(1, 2, 3)])).tolist(), [[1, 2, 3, 1]])

    def test_iteration_order(self):
        a = om.MIntArray(range(5))
        self.assertEqual([v for v in a], [0, 1, 2, 3, 4])
        self.assertEqual(sum(a), 10)


if __name__ == "__main__":
    unittest.main()
