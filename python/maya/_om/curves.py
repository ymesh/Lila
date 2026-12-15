"""MFnNurbsCurve and its cv iterator: NURBS evaluation in numpy on the cvs and knots Lila gives."""

import numpy as np

from .arrays import fast_numbers, points_np, rows, vec
from .attrs import Data
from .consts import MFn
from .core import Api, cmds, prim, strings, unsupported
from .fn import MFnDagNode
from .mesh import _moved, _world_of
from .nodes import Component, MDagPath, MObject, NodeRef, id_of, make_object, node_ref, ref_of

_GAUSS = np.polynomial.legendre.leggauss(16)


class Nurbs:
    """A curve: cvs with weights, Maya's knots (one fewer at each end than textbooks), degree and form."""

    def __init__(self, form, degree, cvs, knots):
        self.form, self.degree = int(form), int(degree)
        self.cvs = np.array(cvs, dtype=np.float64)
        if self.cvs.shape[1] == 3:
            self.cvs = np.concatenate((self.cvs, np.ones((len(self.cvs), 1))), axis=1)
        self.knots = np.array(knots, dtype=np.float64)
        self._u = np.concatenate((self.knots[:1], self.knots, self.knots[-1:]))

    @property
    def spans(self):
        return len(self.cvs) - self.degree

    @property
    def domain(self):
        return float(self.knots[self.degree - 1]), float(self.knots[len(self.knots) - self.degree])

    def breaks(self):
        lo, hi = self.domain
        k = np.unique(self.knots)
        return k[(k >= lo) & (k <= hi)]

    def moved(self, matrix):
        if matrix is None:
            return self
        c = self.cvs.copy()
        c[:, :3] = _moved(c[:, :3], matrix)
        return Nurbs(self.form, self.degree, c, self.knots)

    def _basis(self, u, p, knots, n):
        """Values of the n basis functions of degree p at each u: (len(u), n)."""
        u = np.asarray(u, dtype=np.float64)
        lo, hi = knots[p], knots[n]
        at = np.searchsorted(knots, u, side="right") - 1
        last = np.nonzero(knots[:n + 1] < hi)[0]
        at = np.clip(at, p, last[-1] if len(last) else p)
        out = np.zeros((len(u), n + p + 1))
        out[np.arange(len(u)), at] = 1.0
        for d in range(1, p + 1):
            new = np.zeros_like(out)
            for i in range(n + p - d):
                if i + d >= len(knots):
                    break
                a = knots[i + d] - knots[i]
                if a > 0:
                    new[:, i] += (u - knots[i]) / a * out[:, i]
                if i + d + 1 < len(knots):
                    b = knots[i + d + 1] - knots[i + 1]
                    if b > 0:
                        new[:, i] += (knots[i + d + 1] - u) / b * out[:, i + 1]
            out = new
        return out[:, :n]

    def _homogeneous(self):
        h = self.cvs.copy()
        h[:, :3] *= h[:, 3:4]
        return h

    def derivatives(self, u, order=1):
        """Position and derivatives at each u, as (len(u), 3) arrays."""
        u = np.atleast_1d(np.asarray(u, dtype=np.float64))
        ctrl, knots, p = self._homogeneous(), self._u, self.degree
        raw = []
        for _ in range(order + 1):
            n = len(ctrl)
            raw.append(self._basis(u, p, knots, n) @ ctrl if n and p >= 0 else np.zeros((len(u), 4)))
            if p == 0:
                ctrl, knots = np.zeros((0, 4)), knots
                p = -1
                continue
            if p < 0:
                continue
            gaps = knots[p + 1 : p + n] - knots[1:n]
            ctrl = np.divide((ctrl[1:] - ctrl[:-1]) * p, gaps[:, None], out=np.zeros((n - 1, 4)), where=gaps[:, None] > 0)
            knots, p = knots[1:-1], p - 1
        w = raw[0][:, 3:4]
        out = [raw[0][:, :3] / w]
        if order >= 1:
            out.append((raw[1][:, :3] - raw[1][:, 3:4] * out[0]) / w)
        if order >= 2:
            out.append((raw[2][:, :3] - 2 * raw[1][:, 3:4] * out[1] - raw[2][:, 3:4] * out[0]) / w)
        return out

    def point(self, u):
        return self.derivatives([u], 0)[0][0]

    def _segment(self, a, b, depth=0):
        x, w = _GAUSS

        def gauss(lo, hi):
            u = (hi - lo) / 2 * x + (hi + lo) / 2
            return float((np.linalg.norm(self.derivatives(u, 1)[1], axis=1) * w).sum() * (hi - lo) / 2)

        whole = gauss(a, b)
        m = (a + b) / 2
        halves = gauss(a, m) + gauss(m, b)
        if depth >= 12 or abs(whole - halves) <= 1e-10 * max(1.0, abs(halves)):
            return halves
        return self._segment(a, m, depth + 1) + self._segment(m, b, depth + 1)

    def length(self, u=None):
        """Arc length from the start to u, or all of it."""
        k = self.breaks()
        total = 0.0
        for a, b in zip(k[:-1], k[1:]):
            if u is not None and u <= a:
                break
            total += self._segment(a, b if u is None else min(b, u))
        return total

    def param_at(self, length):
        lo, hi = self.domain
        if length <= 0:
            return lo
        k, total = self.breaks(), 0.0
        for a, b in zip(k[:-1], k[1:]):
            seg = self._segment(a, b)
            if total + seg >= length:
                want, x, y, u = length - total, a, b, a + (b - a) * (length - total) / seg
                for _ in range(60):
                    err = self._segment(a, u) - want
                    if abs(err) < 1e-10 * max(1.0, length):
                        break
                    if err > 0:
                        y = u
                    else:
                        x = u
                    speed = float(np.linalg.norm(self.derivatives([u], 1)[1][0]))
                    step = u - err / speed if speed > 0 else (x + y) / 2
                    u = step if x < step < y else (x + y) / 2
                return float(u)
            total += seg
        return hi

    def closest(self, p):
        """(u, position) of the nearest point."""
        k = self.breaks()
        n = max(16, 4 * self.degree)
        us = np.unique(np.concatenate([np.linspace(a, b, n + 1) for a, b in zip(k[:-1], k[1:])]))
        d = ((self.derivatives(us, 0)[0] - p) ** 2).sum(axis=1)
        best = None
        for i in np.argsort(d, kind="stable")[:6].tolist():
            x, y, u = us[max(i - 1, 0)], us[min(i + 1, len(us) - 1)], us[i]
            for _ in range(40):
                c, d1, d2 = (v[0] for v in self.derivatives([u], 2))
                f = float(d1 @ (c - p))
                if f > 0:
                    y = u
                else:
                    x = u
                g = float(d1 @ d1 + d2 @ (c - p))
                new = u - f / g if g > 0 else (x + y) / 2
                new = new if x <= new <= y else (x + y) / 2
                if abs(new - u) < 1e-14 * max(1.0, abs(u)):
                    break
                u = new
            for v in (u, us[i]):
                c = self.point(v)
                dist = float(((c - p) ** 2).sum())
                if best is None or dist < best[0] - 1e-18:
                    best = (dist, float(v), c)
        return best[1], best[2]


class SceneCurve:
    def __init__(self, ref):
        self.ref = ref

    def get(self):
        return Nurbs(*prim("curve_get")(self.ref.id))

    def set(self, cvs):
        prim("curve_set")(self.ref.id, np.ascontiguousarray(cvs, dtype=np.float64))


class DataCurve:
    def __init__(self, curve=None):
        self.curve = curve

    def get(self):
        return self.curve

    def set(self, cvs):
        self.curve = Nurbs(self.curve.form, self.curve.degree, cvs, self.curve.knots)


def curve_data(plug):
    ref = plug._need()
    if MFn.kNurbsCurve not in ref.fns():
        raise unsupported(f"MPlug.asMObject of {plug.name()}")
    c = SceneCurve(ref).get()
    if plug._segs[0][0] == "worldSpace":
        c = c.moved(MDagPath.getAPathTo(make_object(plug._ns, ref)).inclusiveMatrix())
    return make_object(plug._ns, Data("kNurbsCurveData", DataCurve(c)))


def write_data(plug, data):
    ref = plug._need()
    if MFn.kNurbsCurve not in ref.fns():
        raise unsupported(f"MPlug.setMObject with curve data on {plug.name()}")
    here = SceneCurve(ref)
    now, new = here.get(), data.get()
    if now.degree != new.degree or now.form != new.form or len(now.cvs) != len(new.cvs):
        raise unsupported("MPlug.setMObject with a curve of another shape")
    here.set(new.cvs)


def curve_of(obj):
    if isinstance(obj, MDagPath):
        d = obj._make(obj._r, obj._path)
        if MFn.kNurbsCurve not in d._need().fns():
            d.extendToShape()
        if MFn.kNurbsCurve not in d._need().fns():
            raise ValueError("(kInvalidParameter): Object is incompatible with this method")
        return SceneCurve(d._r), d
    p = obj._p
    if p is not None and p.kind == "data" and p.fn() == "kNurbsCurveData":
        if p.value is None:
            p.value = DataCurve()
        return p.value, None
    r = node_ref(obj)
    if MFn.kNurbsCurve not in r.fns():
        raise ValueError("(kInvalidParameter): Object is incompatible with this method")
    return SceneCurve(r), None


class MFnNurbsCurve(MFnDagNode):
    _type = "kNurbsCurve"
    kInvalid, kOpen, kClosed, kPeriodic, kLast = range(5)
    kPointTolerance = 1e-3

    def __init__(self, obj=None, *parts):
        self._src = None
        super().__init__(obj)

    def hasObj(self, obj):
        if isinstance(obj, MDagPath):
            return obj._r is not None and (MFn.kNurbsCurve in obj._r.fns() or any(
                MFn.kNurbsCurve in ref_of(s).fns() for s in obj._shapes()))  # fmt: skip
        if isinstance(obj, MObject) and obj._p is not None and obj._p.kind == "data":
            return obj._p.fn() == "kNurbsCurveData"
        return super().hasObj(obj)

    def setObject(self, obj):
        if not self.hasObj(obj):
            raise ValueError("(kInvalidParameter): Object is incompatible with this method")
        self._src, path = curve_of(obj)
        if isinstance(self._src, SceneCurve):
            self._r, self._path, self._dag = self._src.ref, path._path if path else None, path is not None
        else:
            self._r, self._data = None, obj
        return self

    def object(self):
        if isinstance(self._src, DataCurve):
            return self._data
        return super().object()

    def _curve(self, space=2):
        if self._src is None:
            raise RuntimeError("(kFailure): Function set is not attached to an object")
        c = self._src.get()
        return c if space == 2 else c.moved(self._matrix(space))

    def _matrix(self, space):
        return _world_of(self, space, self.getPath() if self.__dict__.get("_dag") else None)

    def create(self, points, knots, degree, form, create2D=False, createRational=False, parent=None):
        p = points_np(points)
        knots = [float(k) for k in knots]
        if len(knots) != len(p) + degree - 1:
            raise RuntimeError("(kInvalidParameter): A curve has as many knots as cvs plus its degree, less one")
        if isinstance(parent, MObject) and parent._p is not None and parent._p.kind == "data":
            weights = np.array([getattr(q, "w", 1.0) if createRational else 1.0 for q in points])[:, None]
            parent._p.value = DataCurve(Nurbs(form, degree, np.concatenate((p, weights), axis=1), knots))
            self._src, self._data, self._r = parent._p.value, parent, None
            return parent
        flags = {"point": [tuple(v) for v in p.tolist()], "knot": knots, "degree": degree}
        if form == self.kPeriodic:
            flags["periodic"] = True
        return self._place(cmds.curve(**flags), parent)

    def createWithEditPoints(self, points, degree, form, create2D=False, createRational=False, uniformParam=False, parent=None):
        if form != self.kOpen:
            raise unsupported("MFnNurbsCurve.createWithEditPoints of a closed curve")
        if degree == 1:
            return self.create(points, range(len(points)), 1, form, create2D, createRational, parent)
        if isinstance(parent, MObject) and parent._p is not None and parent._p.kind == "data":
            raise unsupported("MFnNurbsCurve.createWithEditPoints of a smooth curve into data")
        p = [tuple(v) for v in points_np(points).tolist()]
        return self._place(cmds.curve(editPoint=p, degree=degree), parent)

    def _place(self, transform, parent):
        shape = strings(cmds.listRelatives(transform, shapes=True, fullPath=True))[0]
        ref = ref_of(shape)
        over = None if parent is None or parent.isNull() else node_ref(parent)
        out = make_object(self._ns, ref_of(transform))
        if isinstance(over, NodeRef):
            moved = strings(cmds.parent(shape, over.name(True), shape=True, relative=True))
            ref = ref_of(moved[0]) if moved and id_of(moved[0]) else ref
            if out._p.alive() and not out._p.key() == ref.key():
                cmds.delete(out._p.name(True))
            out = make_object(self._ns, ref)
        self._src, self._r, self._path, self._dag = SceneCurve(ref), ref, None, False
        return out

    def copy(self, source, parent=None):
        c = curve_of(source)[0].get()
        return self.create([self._ns.MPoint(*v) for v in c.cvs], c.knots.tolist(), c.degree, c.form, False, True, parent)

    @property
    def numCVs(self):
        return len(self._curve().cvs)

    @property
    def numSpans(self):
        return self._curve().spans

    @property
    def numKnots(self):
        return len(self._curve().knots)

    @property
    def degree(self):
        return self._curve().degree

    @property
    def form(self):
        return self._curve().form

    @property
    def knotDomain(self):
        return self._curve().domain

    @property
    def isPlanar(self):
        p = self._curve().cvs[:, :3]
        s = np.linalg.svd(p - p.mean(axis=0), compute_uv=False)
        return len(s) < 3 or bool(s[2] < 1e-6)

    def knots(self):
        return fast_numbers(self._ns.MDoubleArray, self._curve().knots.tolist())

    def knot(self, i):
        knots = self._curve().knots
        if not 0 <= i < len(knots):
            raise IndexError("(kInvalidParameter): Argument is out of range")
        return float(knots[i])

    def cvPositions(self, space=2):
        c = self._curve(space)
        out = rows(self._ns, "MPoint", c.cvs[:, :3])
        for p, w in zip(out._a, c.cvs[:, 3].tolist()):
            p.w = w
        return out

    def cvPosition(self, i, space=2):
        c = self._curve(space).cvs
        if not 0 <= i < len(c):
            raise IndexError("(kInvalidParameter): Argument is out of range")
        return vec(self._ns, "MPoint", c[i])

    def setCVPositions(self, points, space=2):
        p = points_np(points)
        c = self._curve().cvs.copy()
        if len(p) != len(c):
            raise RuntimeError("(kInvalidParameter): Wrong number of points")
        m = self._matrix(space)
        c[:, :3] = p if m is None else _moved(p, m.inverse())
        self._src.set(c)
        return self

    def setCVPosition(self, i, point, space=2):
        c = self._curve().cvs.copy()
        p = points_np([point])
        m = self._matrix(space)
        c[i, :3] = (p if m is None else _moved(p, m.inverse()))[0]
        self._src.set(c)
        return self

    def cvs(self, first, last):
        c = Component(MFn.kCurveCVComponent)
        c.add(range(first, last + 1))
        return make_object(self._ns, c)

    cv = cvs

    def updateCurve(self):
        return self

    def length(self, tolerance=0.001):
        # A DAG path measures the curve in its own space, as a world length needs a matrix the caller did not ask for.
        return self._curve().length()

    def findParamFromLength(self, length):
        return self._curve().param_at(length)

    def findLengthFromParam(self, u):
        return self._curve().length(u)

    def _check(self, c, u):
        lo, hi = c.domain
        if not lo - 1e-9 <= u <= hi + 1e-9:
            raise RuntimeError("(kInvalidParameter): The parameter is outside the curve")
        return min(max(u, lo), hi)

    def getPointAtParam(self, u, space=2):
        c = self._curve(space)
        return vec(self._ns, "MPoint", c.point(self._check(c, u)))

    def isParamOnCurve(self, u):
        lo, hi = self._curve().domain
        return lo <= u <= hi

    def getDerivativesAtParam(self, u, space=2, dUU=False):
        c = self._curve(space)
        d = c.derivatives([self._check(c, u)], 2 if dUU else 1)
        out = (vec(self._ns, "MPoint", d[0][0]),) + tuple(vec(self._ns, "MVector", v[0]) for v in d[1:])
        return out

    def tangent(self, u, space=2):
        c = self._curve(space)
        return vec(self._ns, "MVector", c.derivatives([self._check(c, u)], 1)[1][0]).normalize()

    def normal(self, u, space=2):
        c = self._curve(space)
        _, d1, d2 = (v[0] for v in c.derivatives([self._check(c, u)], 2))
        t = d1 / np.linalg.norm(d1)
        n = d2 - t * (d2 @ t)
        size = np.linalg.norm(n)
        if size < 1e-12:
            return self._ns.MVector(0, 0, 0)
        return vec(self._ns, "MVector", n / size)

    def closestPoint(self, point, guess=None, tolerance=0.001, space=2):
        c = self._curve(space)
        u, p = c.closest(points_np([point])[0])
        return vec(self._ns, "MPoint", p), u

    def distanceToPoint(self, point, space=2):
        p = points_np([point])[0]
        return float(np.linalg.norm(self._curve(space).closest(p)[1] - p))

    def getParamAtPoint(self, point, tolerance=0.001, space=2):
        p = points_np([point])[0]
        u, at = self._curve(space).closest(p)
        if np.linalg.norm(at - p) > tolerance:
            raise RuntimeError("(kInvalidParameter): The point is not on the curve")
        return u

    def isPointOnCurve(self, point, tolerance=0.001, space=2):
        p = points_np([point])[0]
        return bool(np.linalg.norm(self._curve(space).closest(p)[1] - p) <= tolerance)

    def hasHistoryOnCreate(self):
        return bool(strings(cmds.listConnections(self._at("create"), source=True, destination=False)))


class MItCurveCV(Api):
    def __init__(self, obj, comp=None):
        self.reset(obj, comp)

    def reset(self, *args):
        if args:
            self._src, self._dagp = curve_of(args[0])
            comp = args[1] if len(args) > 1 else None
            c = self._src.get()
            n = len(c.cvs) - (c.degree if c.form == 3 else 0)
            self._items = range(n) if comp is None or comp._p is None else list(comp._p.items())
        self._at = 0
        return self

    def isDone(self):
        return self._at >= len(self._items)

    def next(self):
        self._at += 1
        return self

    def index(self):
        if self.isDone():
            raise RuntimeError("(kFailure): The iterator is done")
        return self._items[self._at]

    def currentItem(self):
        c = Component(MFn.kCurveCVComponent)
        c.add([self.index()])
        return make_object(self._ns, c)

    cv = currentItem

    def _fn(self):
        fn = self._ns.MFnNurbsCurve()
        fn._src = self._src
        if isinstance(self._src, SceneCurve):
            fn._r, fn._path, fn._dag = self._src.ref, self._dagp._path if self._dagp else None, self._dagp is not None
        return fn

    def position(self, space=2):
        return self._fn().cvPosition(self.index(), space)

    def setPosition(self, p, space=2):
        self._fn().setCVPosition(self.index(), p, space)
        return self

    def translateBy(self, v, space=2):
        return self.setPosition(self.position(space) + self._ns.MVector(v), space)

    def updateCurve(self):
        return self

    def hasHistoryOnCreate(self):
        return self._fn().hasHistoryOnCreate()
