"""Vectors, points, matrices, rotations, colours and bounding boxes. Matrices take row vectors: p * M, and A * B applies A first."""

import math

from .core import Api, clamp, close, is_number


class _Tuple(Api):
    """Values held as attributes named by _f, read as a sequence."""

    _f = ()
    kTolerance = 1e-10

    def _set(self, values):
        for f, v in zip(self._f, values):
            self.__dict__[f] = float(v)

    def _get(self):
        # Off the instance: subclasses define members of the same names in terms of these.
        d = self.__dict__
        return [d[f] for f in self._f]

    def _assign(self, other):
        # Values only: subclasses keep attributes of their own on the instance.
        self._set(other._get())
        if "order" in other.__dict__:
            self.order = other.order
        return self

    def __len__(self):
        return len(self._f)

    def __iter__(self):
        return iter(self._get())

    def _key(self, i):
        n = len(self._f)
        if i < -n or i >= n:
            raise IndexError("index out of range")
        return self._f[i]

    def __getitem__(self, i):
        if isinstance(i, slice):
            return self._get()[i]
        return self.__dict__[self._key(i)]

    def __setitem__(self, i, v):
        if isinstance(i, slice):
            values = self._get()
            values[i] = list(v)
            self._set(values)
        else:
            self.__dict__[self._key(i)] = float(v)

    def __repr__(self):
        return f"maya.api.OpenMaya.{type(self).__name__}({', '.join(repr(v) for v in self._get())})"

    def __str__(self):
        return f"({', '.join(str(v) for v in self._get())})"

    def __eq__(self, other):
        try:
            o = list(other)
        except TypeError:
            return NotImplemented
        return len(o) == len(self._f) and all(a == b for a, b in zip(self._get(), o))

    def __ne__(self, other):
        r = self.__eq__(other)
        return r if r is NotImplemented else not r

    __hash__ = object.__hash__

    def __copy__(self):
        return self._make(self._get())

    def __deepcopy__(self, memo):
        return self._make(self._get())

    def __reduce__(self):
        return (type(self), (tuple(self._get()),))

    def _make(self, values):
        r = type(self).__new__(type(self))
        r._set(values)
        return r


def _parts(a):
    """A value's numbers, read off its members: a subclass may iterate by making another of itself."""
    if isinstance(a, _Tuple):
        return a._get()
    return list(a)


def _xyz(v):
    return v.x, v.y, v.z


class _Vec(_Tuple):
    _f = ("x", "y", "z")
    kXaxis, kYaxis, kZaxis, kWaxis = 0, 1, 2, 3

    @property
    def _V(self):
        return getattr(self._ns, type(self)._vname)

    def __init__(self, *args):
        if not args:
            self._set((0.0, 0.0, 0.0))
        elif len(args) == 1 and not is_number(args[0]):
            a = _parts(args[0])
            if len(a) == 2:
                a.append(0.0)
            if len(a) not in (3, 4):
                raise ValueError("expected three numbers")
            self._set(a[:3])
        else:
            if len(args) > 3:
                raise TypeError("expected three numbers")
            self._set(list(args) + [0.0] * (3 - len(args)))

    def _v(self, x, y, z):
        v = object.__new__(self._V)
        v.x, v.y, v.z = x, y, z
        return v

    def __add__(self, o):
        if isinstance(o, _Pt):
            return o + self
        if not isinstance(o, _Vec):
            return NotImplemented
        return self._v(self.x + o.x, self.y + o.y, self.z + o.z)

    def __sub__(self, o):
        if not isinstance(o, (_Vec, _Pt)):
            return NotImplemented
        return self._v(self.x - o.x, self.y - o.y, self.z - o.z)

    def __neg__(self):
        return self._v(-self.x, -self.y, -self.z)

    def __mul__(self, o):
        if isinstance(o, (_Vec, _Pt)):
            return self.x * o.x + self.y * o.y + self.z * o.z
        if isinstance(o, _Mat):
            return self._v(*_rotate_row(_xyz(self), o._m))
        if is_number(o):
            return self._v(self.x * o, self.y * o, self.z * o)
        return NotImplemented

    def __rmul__(self, o):
        return self._v(self.x * o, self.y * o, self.z * o) if is_number(o) else NotImplemented

    def __truediv__(self, o):
        return self._v(self.x / o, self.y / o, self.z / o) if is_number(o) else NotImplemented

    def __xor__(self, o):
        if not isinstance(o, _Vec):
            return NotImplemented
        return self._v(self.y * o.z - self.z * o.y, self.z * o.x - self.x * o.z, self.x * o.y - self.y * o.x)

    def __iadd__(self, o):
        self.x, self.y, self.z = self.x + o.x, self.y + o.y, self.z + o.z
        return self

    def __isub__(self, o):
        self.x, self.y, self.z = self.x - o.x, self.y - o.y, self.z - o.z
        return self

    def __imul__(self, o):
        r = self * o
        if not isinstance(r, _Vec):
            return r
        self.x, self.y, self.z = r.x, r.y, r.z
        return self

    def __itruediv__(self, o):
        self.x, self.y, self.z = self.x / o, self.y / o, self.z / o
        return self

    def length(self):
        return math.sqrt(self.x * self.x + self.y * self.y + self.z * self.z)

    def normal(self):
        n = self.length()
        return self._v(self.x / n, self.y / n, self.z / n) if n else self._v(0.0, 0.0, 0.0)

    def normalize(self):
        n = self.length()
        if n:
            self.x, self.y, self.z = self.x / n, self.y / n, self.z / n
        return self

    def angle(self, other):
        n = self.length() * other.length()
        return math.acos(clamp((self * other) / n, -1.0, 1.0)) if n else 0.0

    def isEquivalent(self, other, tolerance=None):
        return close(self, list(other)[:3], self.kTolerance if tolerance is None else tolerance)

    def isParallel(self, other, tolerance=None):
        tolerance = self.kTolerance if tolerance is None else tolerance
        n = self.length() * other.length()
        return n == 0.0 or abs(1.0 - abs(self * other) / n) <= tolerance

    def transformAsNormal(self, matrix):
        return self._v(*_rotate_row(_xyz(self), _transpose(_inverse(matrix._m))))

    def rotateBy(self, *args):
        """A quaternion, a euler rotation, or an axis and an angle."""
        if len(args) == 2:
            axis, angle = args
            unit = {0: (1, 0, 0), 1: (0, 1, 0), 2: (0, 0, 1)}[axis] if isinstance(axis, int) else _xyz(axis)
            q = _axis_quat(unit, angle)
        else:
            q = tuple(args[0]) if isinstance(args[0], MQuaternion) else args[0]._quat()
        return self._v(*_rotate_row(_xyz(self), _quat_matrix(q)))

    def rotateTo(self, target):
        return self._ns.MQuaternion(self, target)


class MVector(_Vec):
    _vname = "MVector"


class MFloatVector(_Vec):
    _vname = "MFloatVector"
    kTolerance = 1e-5


class _Pt(_Tuple):
    _f = ("x", "y", "z", "w")

    @property
    def _P(self):
        return getattr(self._ns, type(self)._pname)

    @property
    def _V(self):
        return getattr(self._ns, type(self)._vname)

    def __init__(self, *args):
        if len(args) == 1 and not is_number(args[0]):
            a = _parts(args[0])
            if len(a) not in (2, 3, 4):
                raise ValueError("expected three or four numbers")
        else:
            a = list(args)
            if len(a) > 4:
                raise TypeError("expected three or four numbers")
        self._set(a + [0.0, 0.0, 0.0, 1.0][len(a) :])

    def _p(self, x, y, z, w=1.0):
        p = object.__new__(self._P)
        p.x, p.y, p.z, p.w = x, y, z, w
        return p

    def __add__(self, o):
        if not isinstance(o, (_Vec, _Pt)):
            return NotImplemented
        return self._p(self.x + o.x, self.y + o.y, self.z + o.z, self.w)

    def __sub__(self, o):
        if isinstance(o, _Pt):
            v = object.__new__(self._V)
            v.x, v.y, v.z = self.x - o.x, self.y - o.y, self.z - o.z
            return v
        if isinstance(o, _Vec):
            return self._p(self.x - o.x, self.y - o.y, self.z - o.z, self.w)
        return NotImplemented

    def __neg__(self):
        return self._p(-self.x, -self.y, -self.z, self.w)

    def __mul__(self, o):
        if isinstance(o, _Mat):
            return self._p(*_point_row((self.x, self.y, self.z, self.w), o._m))
        if is_number(o):
            return self._p(self.x * o, self.y * o, self.z * o, self.w)
        return NotImplemented

    def __rmul__(self, o):
        return self * o if is_number(o) else NotImplemented

    def __truediv__(self, o):
        return self._p(self.x / o, self.y / o, self.z / o, self.w) if is_number(o) else NotImplemented

    def __iadd__(self, o):
        self.x, self.y, self.z = self.x + o.x, self.y + o.y, self.z + o.z
        return self

    def __isub__(self, o):
        if isinstance(o, _Pt):
            return self - o
        self.x, self.y, self.z = self.x - o.x, self.y - o.y, self.z - o.z
        return self

    def __imul__(self, o):
        r = self * o
        self.x, self.y, self.z, self.w = r.x, r.y, r.z, r.w
        return self

    def __itruediv__(self, o):
        self.x, self.y, self.z = self.x / o, self.y / o, self.z / o
        return self

    def distanceTo(self, o):
        return math.sqrt((self.x - o.x) ** 2 + (self.y - o.y) ** 2 + (self.z - o.z) ** 2)

    def isEquivalent(self, o, tolerance=None):
        return close(_xyz(self), _xyz(o), self.kTolerance if tolerance is None else tolerance)

    def cartesianize(self):
        if self.w:
            self.x, self.y, self.z, self.w = self.x / self.w, self.y / self.w, self.z / self.w, 1.0
        return self

    def rationalize(self):
        if self.w:
            self.x, self.y, self.z = self.x / self.w, self.y / self.w, self.z / self.w
        return self

    def homogenize(self):
        self.x, self.y, self.z = self.x * self.w, self.y * self.w, self.z * self.w
        return self


class MPoint(_Pt):
    _pname, _vname = "MPoint", "MVector"


class MFloatPoint(_Pt):
    _pname, _vname = "MFloatPoint", "MFloatVector"
    kTolerance = 1e-5


def _rotate_row(v, m):
    x, y, z = v
    return (
        x * m[0] + y * m[4] + z * m[8],
        x * m[1] + y * m[5] + z * m[9],
        x * m[2] + y * m[6] + z * m[10],
    )


def _point_row(p, m):
    x, y, z, w = p
    return tuple(x * m[c] + y * m[4 + c] + z * m[8 + c] + w * m[12 + c] for c in range(4))


def _transpose(m):
    return [m[c * 4 + r] for r in range(4) for c in range(4)]


def _mul(a, b):
    out = []
    for r in range(0, 16, 4):
        a0, a1, a2, a3 = a[r : r + 4]
        for c in range(4):
            out.append(a0 * b[c] + a1 * b[4 + c] + a2 * b[8 + c] + a3 * b[12 + c])
    return out


def _cofactors(m):
    s0 = m[0] * m[5] - m[4] * m[1]
    s1 = m[0] * m[6] - m[4] * m[2]
    s2 = m[0] * m[7] - m[4] * m[3]
    s3 = m[1] * m[6] - m[5] * m[2]
    s4 = m[1] * m[7] - m[5] * m[3]
    s5 = m[2] * m[7] - m[6] * m[3]
    c5 = m[10] * m[15] - m[14] * m[11]
    c4 = m[9] * m[15] - m[13] * m[11]
    c3 = m[9] * m[14] - m[13] * m[10]
    c2 = m[8] * m[15] - m[12] * m[11]
    c1 = m[8] * m[14] - m[12] * m[10]
    c0 = m[8] * m[13] - m[12] * m[9]
    det = s0 * c5 - s1 * c4 + s2 * c3 + s3 * c2 - s4 * c1 + s5 * c0
    adj = [
        m[5] * c5 - m[6] * c4 + m[7] * c3,
        -m[1] * c5 + m[2] * c4 - m[3] * c3,
        m[13] * s5 - m[14] * s4 + m[15] * s3,
        -m[9] * s5 + m[10] * s4 - m[11] * s3,
        -m[4] * c5 + m[6] * c2 - m[7] * c1,
        m[0] * c5 - m[2] * c2 + m[3] * c1,
        -m[12] * s5 + m[14] * s2 - m[15] * s1,
        m[8] * s5 - m[10] * s2 + m[11] * s1,
        m[4] * c4 - m[5] * c2 + m[7] * c0,
        -m[0] * c4 + m[1] * c2 - m[3] * c0,
        m[12] * s4 - m[13] * s2 + m[15] * s0,
        -m[8] * s4 + m[9] * s2 - m[11] * s0,
        -m[4] * c3 + m[5] * c1 - m[6] * c0,
        m[0] * c3 - m[1] * c1 + m[2] * c0,
        -m[12] * s3 + m[13] * s1 - m[14] * s0,
        m[8] * s3 - m[9] * s1 + m[10] * s0,
    ]
    return det, adj


def _inverse(m):
    det, adj = _cofactors(m)
    if det == 0.0:
        return list(m)
    return [v / det for v in adj]


_IDENTITY = [1.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 1.0]


class _Mat(Api):
    kTolerance = 1e-10

    def __init__(self, *args):
        if not args:
            self._m = list(_IDENTITY)
            return
        a = args[0] if len(args) == 1 else args
        if isinstance(a, _Mat):
            self._m = list(a._m)
            return
        if isinstance(a, MTransformationMatrix):
            self._m = a._matrix()
            return
        a = _parts(a)
        if len(a) == 4:
            a = [v for row in a for v in row]
        if len(a) != 16:
            raise ValueError("expected sixteen numbers")
        self._m = [float(v) for v in a]

    def _mk(self, values):
        m = object.__new__(getattr(self._ns, type(self)._mname))
        m._m = values
        return m

    def __len__(self):
        return 16

    def __iter__(self):
        return iter(list(self._m))

    def __getitem__(self, i):
        return self._m[i]

    def __setitem__(self, i, v):
        self._m[i] = float(v)

    def __repr__(self):
        return f"maya.api.OpenMaya.{type(self).__name__}({self._rows(repr)})"

    def __str__(self):
        return self._rows(str)

    def _assign(self, other):
        self._m = list(other._m)
        return self

    def _rows(self, text):
        return "(" + ", ".join("(" + ", ".join(text(v) for v in self._m[r : r + 4]) + ")" for r in range(0, 16, 4)) + ")"

    def __eq__(self, o):
        return self._m == o._m if isinstance(o, _Mat) else NotImplemented

    def __ne__(self, o):
        return self._m != o._m if isinstance(o, _Mat) else NotImplemented

    __hash__ = object.__hash__

    def __copy__(self):
        r = type(self).__new__(type(self))
        r._m = list(self._m)
        return r

    def __deepcopy__(self, memo):
        return self.__copy__()

    def __reduce__(self):
        return (type(self), (tuple(self._m),))

    def __add__(self, o):
        return self._mk([a + b for a, b in zip(self._m, o._m)]) if isinstance(o, _Mat) else NotImplemented

    def __sub__(self, o):
        return self._mk([a - b for a, b in zip(self._m, o._m)]) if isinstance(o, _Mat) else NotImplemented

    def __mul__(self, o):
        if isinstance(o, _Mat):
            return self._mk(_mul(self._m, o._m))
        if isinstance(o, MTransformationMatrix):
            return self._mk(_mul(self._m, o._matrix()))
        if isinstance(o, (_Vec, _Pt)):
            t = _transpose(self._m)
            return o._v(*_rotate_row(_xyz(o), t)) if isinstance(o, _Vec) else o._p(*_point_row(tuple(o), t))
        if is_number(o):
            return self._mk([a * o for a in self._m])
        return NotImplemented

    def __rmul__(self, o):
        return self._mk([a * o for a in self._m]) if is_number(o) else NotImplemented

    def __imul__(self, o):
        self._m = (self * o)._m
        return self

    def __iadd__(self, o):
        self._m = (self + o)._m
        return self

    def __isub__(self, o):
        self._m = (self - o)._m
        return self

    def getElement(self, r, c):
        self._check(r, c)
        return self._m[r * 4 + c]

    def setElement(self, r, c, v):
        self._check(r, c)
        self._m[r * 4 + c] = float(v)
        return self

    @staticmethod
    def _check(r, c):
        if not (0 <= r < 4 and 0 <= c < 4):
            raise IndexError("index out of range")

    def transpose(self):
        return self._mk(_transpose(self._m))

    def inverse(self):
        return self._mk(_inverse(self._m))

    def adjoint(self):
        return self._mk(_cofactors(self._m)[1])

    def homogenize(self):
        m = list(self._m)
        for r in range(4):
            w = m[r * 4 + 3]
            if w:
                for c in range(4):
                    m[r * 4 + c] /= w
        return self._mk(m)

    def det4x4(self):
        return _cofactors(self._m)[0]

    def det3x3(self):
        m = self._m
        return m[0] * (m[5] * m[10] - m[6] * m[9]) - m[1] * (m[4] * m[10] - m[6] * m[8]) + m[2] * (m[4] * m[9] - m[5] * m[8])

    def isSingular(self):
        return self.det4x4() == 0.0

    def isEquivalent(self, o, tolerance=None):
        return close(self._m, o._m, self.kTolerance if tolerance is None else tolerance)

    def setToIdentity(self):
        self._m = list(_IDENTITY)
        return self

    def setToProduct(self, a, b):
        self._m = _mul(a._m, b._m)
        return self


class MMatrix(_Mat):
    _mname = "MMatrix"


class MFloatMatrix(_Mat):
    _mname = "MFloatMatrix"
    kTolerance = 1e-5


# Quaternions are (x, y, z, w). A rotation matrix's rows are the rotated axes.


def _axis_quat(axis, angle):
    x, y, z = axis
    n = math.sqrt(x * x + y * y + z * z)
    if n == 0.0:
        return (0.0, 0.0, 0.0, 1.0)
    s = math.sin(angle / 2) / n
    return (x * s, y * s, z * s, math.cos(angle / 2))


def _quat_matrix(q):
    x, y, z, w = q
    n = x * x + y * y + z * z + w * w
    s = 2.0 / n if n else 0.0
    return [
        1 - s * (y * y + z * z), s * (x * y + w * z), s * (x * z - w * y), 0.0,
        s * (x * y - w * z), 1 - s * (x * x + z * z), s * (y * z + w * x), 0.0,
        s * (x * z + w * y), s * (y * z - w * x), 1 - s * (x * x + y * y), 0.0,
        0.0, 0.0, 0.0, 1.0,
    ]  # fmt: skip


def _matrix_quat(m):
    m00, m01, m02, m10, m11, m12, m20, m21, m22 = m[0], m[1], m[2], m[4], m[5], m[6], m[8], m[9], m[10]
    t = m00 + m11 + m22
    if t > 0:
        s = math.sqrt(t + 1.0) * 2
        return ((m12 - m21) / s, (m20 - m02) / s, (m01 - m10) / s, 0.25 * s)
    if m00 > m11 and m00 > m22:
        s = math.sqrt(1.0 + m00 - m11 - m22) * 2
        return (0.25 * s, (m01 + m10) / s, (m20 + m02) / s, (m12 - m21) / s)
    if m11 > m22:
        s = math.sqrt(1.0 + m11 - m00 - m22) * 2
        return ((m01 + m10) / s, 0.25 * s, (m12 + m21) / s, (m20 - m02) / s)
    s = math.sqrt(1.0 + m22 - m00 - m11) * 2
    return ((m20 + m02) / s, (m12 + m21) / s, 0.25 * s, (m01 - m10) / s)


def _quat_mul(a, b):
    """Applies a, then b."""
    ax, ay, az, aw = a
    bx, by, bz, bw = b
    return (
        bw * ax + bx * aw + by * az - bz * ay,
        bw * ay - bx * az + by * aw + bz * ax,
        bw * az + bx * ay - by * ax + bz * aw,
        bw * aw - bx * ax - by * ay - bz * az,
    )


# Axis indices in the order each rotation order applies them.
_ORDERS = [(0, 1, 2), (1, 2, 0), (2, 0, 1), (0, 2, 1), (1, 0, 2), (2, 1, 0)]


def _axis_matrix(axis, a):
    s, c = math.sin(a), math.cos(a)
    m = list(_IDENTITY)
    j, k = (axis + 1) % 3, (axis + 2) % 3
    m[j * 4 + j], m[j * 4 + k] = c, s
    m[k * 4 + j], m[k * 4 + k] = -s, c
    return m


def _euler_matrix(angles, order):
    i, j, k = _ORDERS[order]
    return _mul(_mul(_axis_matrix(i, angles[i]), _axis_matrix(j, angles[j])), _axis_matrix(k, angles[k]))


def _euler_quat(angles, order):
    q = (0.0, 0.0, 0.0, 1.0)
    for axis in _ORDERS[order]:
        unit = [0.0, 0.0, 0.0]
        unit[axis] = 1.0
        q = _quat_mul(q, _axis_quat(unit, angles[axis]))
    return q


def _matrix_euler(m, order):
    i, j, k = _ORDERS[order]
    parity = 1.0 if (j - i) % 3 == 1 else -1.0

    def e(r, c):
        return m[r * 4 + c]

    out = [0.0, 0.0, 0.0]
    cy = math.hypot(e(i, i), e(i, j))
    out[j] = math.atan2(-parity * e(i, k), cy)
    if cy > 1e-14:
        out[i] = math.atan2(parity * e(j, k), e(k, k))
        out[k] = math.atan2(parity * e(i, j), e(i, i))
    else:
        out[i] = math.atan2(-parity * e(k, j), e(j, j))
    return out


class MEulerRotation(_Tuple):
    _f = ("x", "y", "z")
    kXYZ, kYZX, kZXY, kXZY, kYXZ, kZYX = range(6)

    def __init__(self, *args):
        self.order = 0
        self.x = self.y = self.z = 0.0
        if args:
            self.setValue(*args)

    def setValue(self, *args):
        a = args[0]
        if is_number(a):
            n = list(args)
            self._set((n + [0.0, 0.0])[:3])
            if len(n) > 3:
                self.order = int(n[3])
            return self
        order = int(args[1]) if len(args) > 1 else None
        if isinstance(a, MEulerRotation):
            self._set(a._get())
            self.order = a.order
        elif isinstance(a, MQuaternion):
            self._set(_matrix_euler(_quat_matrix(a), self.order if order is None else order))
        elif isinstance(a, _Mat):
            self._set(_matrix_euler(MTransformationMatrix(a)._rot_m(), self.order if order is None else order))
        else:
            a = _parts(a)
            self._set(a[:3])
            if len(a) > 3:
                self.order = int(a[3])
        if order is not None:
            self.order = order
        return self

    def _e(self, x, y, z, order=None):
        e = object.__new__(self._ns.MEulerRotation)
        e.x, e.y, e.z, e.order = x, y, z, self.order if order is None else order
        return e

    def _make(self, values):
        r = type(self).__new__(type(self))
        r._set(values)
        r.order = self.order
        return r

    def __reduce__(self):
        return (type(self), (tuple(self._get()) + (self.order,),))

    def __repr__(self):
        return f"maya.api.OpenMaya.{type(self).__name__}({self.x!r}, {self.y!r}, {self.z!r}, {self.order})"

    def __str__(self):
        return f"({self.x}, {self.y}, {self.z}, k{'XYZ YZX ZXY XZY YXZ ZYX'.split()[self.order]})"

    def __eq__(self, o):
        if isinstance(o, MEulerRotation):
            return self._get() == o._get() and self.order == o.order
        return super().__eq__(o)

    __hash__ = object.__hash__

    def _same_order(self, o):
        return o.reorder(self.order) if isinstance(o, MEulerRotation) and o.order != self.order else o

    def __add__(self, o):
        o = self._same_order(o)
        return self._e(self.x + o.x, self.y + o.y, self.z + o.z)

    def __sub__(self, o):
        o = self._same_order(o)
        return self._e(self.x - o.x, self.y - o.y, self.z - o.z)

    def __neg__(self):
        return self._e(-self.x, -self.y, -self.z)

    def __mul__(self, o):
        if isinstance(o, (MEulerRotation, MQuaternion)):
            q = o._quat() if isinstance(o, MEulerRotation) else tuple(o)
            return self._e(*_matrix_euler(_quat_matrix(_quat_mul(self._quat(), q)), self.order))
        if is_number(o):
            return self._e(self.x * o, self.y * o, self.z * o)
        return NotImplemented

    def __rmul__(self, o):
        return self * o if is_number(o) else NotImplemented

    def __iadd__(self, o):
        return self._assign(self + o)

    def __isub__(self, o):
        return self._assign(self - o)

    def __imul__(self, o):
        return self._assign(self * o)

    def _quat(self):
        return _euler_quat(self._get(), self.order)

    def asQuaternion(self):
        q = self._ns.MQuaternion()
        q._set(self._quat())
        return q

    def asMatrix(self):
        return self._ns.MMatrix(_euler_matrix(self._get(), self.order))

    def asVector(self):
        return self._ns.MVector(self.x, self.y, self.z)

    def isZero(self, tolerance=None):
        return close(self, (0, 0, 0), self.kTolerance if tolerance is None else tolerance)

    def isEquivalent(self, o, tolerance=None):
        return getattr(o, "order", self.order) == self.order and close(self, o, self.kTolerance if tolerance is None else tolerance)

    def incrementalRotateBy(self, axis, angle):
        return self._assign(self._e(*_matrix_euler(_quat_matrix(_quat_mul(self._quat(), _axis_quat(_xyz(axis), angle))), self.order)))

    def inverse(self):
        return self._e(-self.x, -self.y, -self.z, {0: 5, 5: 0, 1: 3, 3: 1, 2: 4, 4: 2}[self.order])

    def invertIt(self):
        return self._assign(self.inverse())

    def reorder(self, order):
        if order == self.order:
            return self._e(self.x, self.y, self.z)
        return self._e(*_matrix_euler(_euler_matrix(self._get(), self.order), order), order=order)

    def reorderIt(self, order):
        return self._assign(self.reorder(order))

    def bound(self):
        return self._e(*[_wrap(v) for v in self._get()])

    def boundIt(self):
        return self._assign(self.bound())

    def alternateSolution(self):
        i, j, k = _ORDERS[self.order]
        v = self._get()
        out = [0.0, 0.0, 0.0]
        out[i] = v[i] + (math.pi if v[i] <= 0 else -math.pi)
        out[j] = (math.pi if v[j] >= 0 else -math.pi) - v[j]
        out[k] = v[k] + (math.pi if v[k] <= 0 else -math.pi)
        return self._e(*out)

    def setToAlternateSolution(self, *other):
        return self._assign((other[0] if other else self).alternateSolution())

    def closestCut(self, dst):
        dst = self._same_order(dst)
        return self._e(*[s + 2 * math.pi * round((d - s) / (2 * math.pi)) for s, d in zip(self._get(), dst._get())])

    def setToClosestCut(self, *rot):
        src, dst = rot if len(rot) == 2 else (self, rot[0])
        return self._assign(src.closestCut(dst))

    def closestSolution(self, dst):
        dst = self._same_order(dst)
        a, b = self.closestCut(dst), self.alternateSolution().closestCut(dst)
        da = sum(abs(x - y) for x, y in zip(a._get(), dst._get()))
        db = sum(abs(x - y) for x, y in zip(b._get(), dst._get()))
        return a if da <= db else b

    def setToClosestSolution(self, *rot):
        src, dst = rot if len(rot) == 2 else (self, rot[0])
        return self._assign(src.closestSolution(dst))

    @classmethod
    def decompose(cls, matrix, order):
        e = cls._ns.MEulerRotation()
        e.setValue(matrix, order)
        return e

    @classmethod
    def computeAlternateSolution(cls, e):
        return e.alternateSolution()

    @classmethod
    def computeBound(cls, e):
        return e.bound()

    @classmethod
    def computeClosestCut(cls, src, dst):
        return src.closestCut(dst)

    @classmethod
    def computeClosestSolution(cls, src, dst):
        return src.closestSolution(dst)


def _wrap(a):
    a = math.fmod(a, 2 * math.pi)
    if a > math.pi:
        a -= 2 * math.pi
    elif a <= -math.pi:
        a += 2 * math.pi
    return a


class MQuaternion(_Tuple):
    _f = ("x", "y", "z", "w")

    def __init__(self, *args):
        self.x = self.y = self.z = 0.0
        self.w = 1.0
        if args:
            self.setValue(*args)

    def setValue(self, *args):
        a = args[0]
        if len(args) == 4:
            self._set(args)
        elif len(args) >= 2 and is_number(a):
            self._set(_axis_quat(list(args[1])[:3], a))
        elif len(args) >= 2 and is_number(args[1]):
            self._set(_axis_quat(list(a)[:3], args[1]))
        elif len(args) >= 2:
            self._set(_between(a, args[1], args[2] if len(args) > 2 else 1.0))
        elif isinstance(a, MEulerRotation):
            self._set(a._quat())
        elif isinstance(a, _Mat):
            self._set(_matrix_quat(MTransformationMatrix(a)._rot_m()))
        elif isinstance(a, MTransformationMatrix):
            self._set(_matrix_quat(a._rot_m()))
        else:
            a = _parts(a)
            if len(a) != 4:
                raise ValueError("expected four numbers")
            self._set(a)
        return self

    def _q(self, values):
        q = object.__new__(self._ns.MQuaternion)
        q.x, q.y, q.z, q.w = values
        return q

    def __mul__(self, o):
        if isinstance(o, MQuaternion):
            return self._q(_quat_mul(tuple(self), tuple(o)))
        if isinstance(o, MEulerRotation):
            return self._q(_quat_mul(tuple(self), o._quat()))
        if is_number(o):
            return self._q([v * o for v in self])
        return NotImplemented

    def __rmul__(self, o):
        return self._q([v * o for v in self]) if is_number(o) else NotImplemented

    def __imul__(self, o):
        return self._assign(self * o)

    def __add__(self, o):
        return self._q([a + b for a, b in zip(self, o)])

    def __sub__(self, o):
        return self._q([a - b for a, b in zip(self, o)])

    def __neg__(self):
        return self._q([-v for v in self])

    def _len(self):
        return math.sqrt(sum(v * v for v in self))

    def asMatrix(self):
        return self._ns.MMatrix(_quat_matrix(self))

    def asEulerRotation(self):
        e = self._ns.MEulerRotation()
        e._set(_matrix_euler(_quat_matrix(self), 0))
        return e

    def asAxisAngle(self):
        q = self.normal()
        s = math.sqrt(q.x * q.x + q.y * q.y + q.z * q.z)
        axis = (q.x / s, q.y / s, q.z / s) if s > 1e-15 else (0.0, 0.0, 1.0)
        return self._ns.MVector(*axis), 2 * math.atan2(s, q.w)

    def setToXAxis(self, angle):
        self._set(_axis_quat((1, 0, 0), angle))
        return self

    def setToYAxis(self, angle):
        self._set(_axis_quat((0, 1, 0), angle))
        return self

    def setToZAxis(self, angle):
        self._set(_axis_quat((0, 0, 1), angle))
        return self

    def conjugate(self):
        return self._q((-self.x, -self.y, -self.z, self.w))

    def conjugateIt(self):
        return self._assign(self.conjugate())

    def inverse(self):
        n = sum(v * v for v in self)
        return self._q((-self.x / n, -self.y / n, -self.z / n, self.w / n)) if n else self._q(tuple(self))

    def invertIt(self):
        return self._assign(self.inverse())

    def normal(self):
        n = self._len()
        return self._q([v / n for v in self]) if n else self._q(tuple(self))

    def normalizeIt(self):
        return self._assign(self.normal())

    def negateIt(self):
        return self._assign(-self)

    def exp(self):
        a = math.sqrt(self.x**2 + self.y**2 + self.z**2)
        k = math.sin(a) / a if a > 1e-15 else 1.0
        return self._q((self.x * k, self.y * k, self.z * k, math.cos(a)))

    def log(self):
        q = self.normal()
        s = math.sqrt(q.x**2 + q.y**2 + q.z**2)
        k = math.atan2(s, q.w) / s if s > 1e-15 else 1.0
        return self._q((q.x * k, q.y * k, q.z * k, 0.0))

    def isEquivalent(self, o, tolerance=None):
        return close(self, o, self.kTolerance if tolerance is None else tolerance)

    @classmethod
    def slerp(cls, p, q, t, spin=0):
        out = cls._ns.MQuaternion()
        out._set(_slerp(tuple(p), tuple(q), t, spin))
        return out

    @classmethod
    def squad(cls, p, a, b, q, t, spin=0):
        return cls.slerp(cls.slerp(p, q, t, spin), cls.slerp(a, b, t, spin), 2 * t * (1 - t))

    @classmethod
    def squadPt(cls, q0, q1, q2):
        inv = q1.inverse()
        return q1 * (((inv * q0).log() + (inv * q2).log()) * -0.25).exp()


def _between(a, b, factor=1.0):
    a, b = MVector(a).normal(), MVector(b).normal()
    dot = clamp(a * b, -1.0, 1.0)
    axis = a ^ b
    if axis.length() < 1e-12:
        if dot > 0:
            return (0.0, 0.0, 0.0, 1.0)
        axis = a ^ (MVector(1, 0, 0) if abs(a.x) < 0.9 else MVector(0, 1, 0))
    return _axis_quat(_xyz(axis), math.acos(dot) * factor)


def _slerp(p, q, t, spin=0):
    dot = sum(a * b for a, b in zip(p, q))
    sign = 1.0
    if dot < 0:
        dot, sign = -dot, -1.0
    theta = math.acos(clamp(dot, -1.0, 1.0))
    s = math.sin(theta)
    if s < 1e-10:
        a, b = 1.0 - t, t
    else:
        phi = theta + spin * math.pi
        a, b = math.sin(theta - t * phi) / s, math.sin(t * phi) / s
    return [a * x + b * sign * y for x, y in zip(p, q)]


class MTransformationMatrix(Api):
    """[Sp-1][S][Sh][Sp][Spt][Rp-1][Ro][R][Rp][Rpt][T]."""

    kInvalid, kXYZ, kYZX, kZXY, kXZY, kYXZ, kZYX, kLast = range(8)
    kTolerance = 1e-10

    def __init__(self, matrix=None):
        self._t = [0.0, 0.0, 0.0]
        self._s = [1.0, 1.0, 1.0]
        self._sh = [0.0, 0.0, 0.0]
        self._e = [0.0, 0.0, 0.0]
        self._order = 0
        self._ro = [0.0, 0.0, 0.0, 1.0]
        self._sp = [0.0, 0.0, 0.0]
        self._spt = [0.0, 0.0, 0.0]
        self._rp = [0.0, 0.0, 0.0]
        self._rpt = [0.0, 0.0, 0.0]
        if isinstance(matrix, MTransformationMatrix):
            self._become(matrix)
        elif matrix is not None:
            self._decompose(matrix._m if isinstance(matrix, _Mat) else MMatrix(matrix)._m)

    def _become(self, other):
        for k in ("_t", "_s", "_sh", "_e", "_ro", "_sp", "_spt", "_rp", "_rpt"):
            self.__dict__[k] = list(other.__dict__[k])
        self._order = other._order

    def _assign(self, other):
        self._become(other)
        return self

    def _decompose(self, m):
        rows = [list(m[r * 4 : r * 4 + 3]) for r in range(3)]

        def dot(a, b):
            return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]

        def cross(a, b):
            return [a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]]

        def unit(v):
            n = math.sqrt(dot(v, v))
            return n, ([c / n for c in v] if n else [0.0, 0.0, 0.0])

        sx, r0 = unit(rows[0])
        d = dot(rows[1], r0)
        sy, r1 = unit([a - d * b for a, b in zip(rows[1], r0)])
        a2, b2 = dot(rows[2], r0), dot(rows[2], r1)
        sz, r2 = unit([v - a2 * x - b2 * y for v, x, y in zip(rows[2], r0, r1)])
        if sx and sy and sz:
            if dot(cross(r0, r1), r2) < 0:
                sz, r2 = -sz, [-v for v in r2]
        # A collapsed axis has no direction of its own: complete the frame from the others.
        elif sx and sy:
            r2 = cross(r0, r1)
        elif sx and sz:
            r1 = cross(r2, r0)
        elif sy and sz:
            r0 = cross(r1, r2)
        else:
            r0, r1, r2 = _complete(r0 if sx else None, r1 if sy else None, r2 if sz else None)
        self._s = [sx, sy, sz]
        self._sh = [d / sy if sy else 0.0, a2 / sz if sz else 0.0, b2 / sz if sz else 0.0]
        self._e = _matrix_euler(r0 + [0.0] + r1 + [0.0] + r2 + [0.0, 0.0, 0.0, 0.0, 1.0], self._order)
        self._t = list(m[12:15])

    @staticmethod
    def _tm(v, sign=1.0):
        m = list(_IDENTITY)
        m[12:15] = [sign * c for c in v]
        return m

    def _scale_m(self):
        m = list(_IDENTITY)
        m[0], m[5], m[10] = self._s
        m[4], m[8], m[9] = self._sh[0] * self._s[1], self._sh[1] * self._s[2], self._sh[2] * self._s[2]
        return m

    def _rot_m(self):
        r = _euler_matrix(self._e, self._order)
        return r if self._ro == [0.0, 0.0, 0.0, 1.0] else _mul(_quat_matrix(self._ro), r)

    def _matrix(self):
        m = _mul(self._tm(self._sp, -1), self._scale_m())
        m = _mul(m, self._tm([a + b - c for a, b, c in zip(self._sp, self._spt, self._rp)]))
        m = _mul(m, self._rot_m())
        return _mul(m, self._tm([a + b + c for a, b, c in zip(self._rp, self._rpt, self._t)]))

    def asMatrix(self, percent=1.0):
        if percent == 1.0:
            return self._ns.MMatrix(self._matrix())
        t = MTransformationMatrix(self)
        t._t, t._sh, t._rpt, t._spt = ([v * percent for v in x] for x in (self._t, self._sh, self._rpt, self._spt))
        t._s = [1 + (v - 1) * percent for v in self._s]
        t._set_quat(_slerp((0.0, 0.0, 0.0, 1.0), self._quat(), percent))
        return self._ns.MMatrix(t._matrix())

    def asMatrixInverse(self):
        return self._ns.MMatrix(_inverse(self._matrix()))

    def asScaleMatrix(self):
        return self._ns.MMatrix(self._scale_m())

    def asRotateMatrix(self):
        return self._ns.MMatrix(self._rot_m())

    def __copy__(self):
        r = type(self).__new__(type(self))
        r._become(self)
        return r

    def __deepcopy__(self, memo):
        return self.__copy__()

    def __mul__(self, o):
        if isinstance(o, MTransformationMatrix):
            return self._ns.MTransformationMatrix(MMatrix(_mul(self._matrix(), o._matrix())))
        if isinstance(o, _Mat):
            return self._ns.MMatrix(_mul(self._matrix(), o._m))
        return NotImplemented

    def __eq__(self, o):
        return self._matrix() == o._matrix() if isinstance(o, MTransformationMatrix) else NotImplemented

    def __ne__(self, o):
        r = self.__eq__(o)
        return r if r is NotImplemented else not r

    __hash__ = object.__hash__

    def isEquivalent(self, o, tolerance=None):
        return close(self._matrix(), o._matrix(), self.kTolerance if tolerance is None else tolerance)

    def _vector_in(self, v, space):
        """A vector given in `space` as one in the translation's space."""
        v = [float(c) for c in list(v)[:3]]
        if space == 2:  # kObject, kPreTransform: before this matrix
            return list(_rotate_row(v, _mul(self._scale_m(), self._rot_m())))
        if space in (1, 3, 4):
            return v
        raise ValueError("invalid transform space")

    def translation(self, space):
        if space == 2:
            return self._ns.MVector(*_rotate_row(self._t, _inverse(_mul(self._scale_m(), self._rot_m()))))
        if space in (1, 3, 4):
            return self._ns.MVector(*self._t)
        raise ValueError("invalid transform space")

    def setTranslation(self, v, space):
        self._t = self._vector_in(v, space)
        return self

    def translateBy(self, v, space):
        self._t = [a + b for a, b in zip(self._t, self._vector_in(v, space))]
        return self

    def _quat(self):
        return _euler_quat(self._e, self._order)

    def _set_quat(self, q):
        self._e = _matrix_euler(_quat_matrix(q), self._order)

    def rotation(self, asQuaternion=False):
        if asQuaternion:
            q = self._ns.MQuaternion()
            q._set(self._quat())
            return q
        e = self._ns.MEulerRotation()
        e._set(self._e)
        e.order = self._order
        return e

    def setRotation(self, r):
        if isinstance(r, MQuaternion):
            self._set_quat(tuple(r))
        elif isinstance(r, MEulerRotation):
            self._e, self._order = r._get(), r.order
        else:
            self._e = [float(v) for v in list(r)[:3]]
        return self

    def rotateBy(self, r, space):
        q = tuple(r) if isinstance(r, MQuaternion) else r._quat()
        mine = self._quat()
        self._set_quat(_quat_mul(q, mine) if space == 2 else _quat_mul(mine, q))
        return self

    def rotationComponents(self, asQuaternion=False):
        return list(self._quat()) if asQuaternion else list(self._e) + [self._order + 1]

    def setRotationComponents(self, values, asQuaternion=False):
        values = list(values)
        if asQuaternion:
            self._set_quat(values[:4])
        else:
            self._e = [float(v) for v in values[:3]]
            if len(values) > 3:
                self._order = int(values[3]) - 1
        return self

    def setToRotationAxis(self, axis, angle):
        self._set_quat(_axis_quat(list(axis)[:3], angle))
        return self

    def rotationOrder(self):
        return self._order + 1

    def reorderRotation(self, order):
        self._e = _matrix_euler(_euler_matrix(self._e, self._order), order - 1)
        self._order = order - 1
        return self

    def setRotationOrder(self, order, reorder=True):
        if reorder:
            return self.reorderRotation(order)
        self._order = order - 1
        return self

    def rotationOrientation(self):
        return self._ns.MQuaternion(*self._ro)

    def setRotationOrientation(self, q):
        self._ro = list(q)
        return self

    rotateOrientation = rotationOrientation
    setRotateOrientation = setRotationOrientation

    def scale(self, space):
        return list(self._s)

    def setScale(self, s, space):
        self._s = [float(v) for v in s]
        return self

    def scaleBy(self, s, space):
        self._s = [a * b for a, b in zip(self._s, s)]
        return self

    def shear(self, space):
        return list(self._sh)

    def setShear(self, s, space):
        self._sh = [float(v) for v in s]
        return self

    def shearBy(self, s, space):
        self._sh = [a + b for a, b in zip(self._sh, s)]
        return self

    def _pivot(self, p, space, inverse):
        if space == 2:
            return list(p)
        m = self._matrix()
        return list(_point_row(list(p) + [1.0], _inverse(m) if inverse else m))[:3]

    def rotatePivot(self, space):
        return self._ns.MPoint(*self._pivot(self._rp, space, False))

    def scalePivot(self, space):
        return self._ns.MPoint(*self._pivot(self._sp, space, False))

    def setRotatePivot(self, p, space, balance):
        before = self._matrix()
        self._rp = self._pivot([float(v) for v in list(p)[:3]], space, True)
        if balance:
            after = self._matrix()
            self._rpt = [v + before[12 + i] - after[12 + i] for i, v in enumerate(self._rpt)]
        return self

    def setScalePivot(self, p, space, balance):
        before = self._matrix()
        self._sp = self._pivot([float(v) for v in list(p)[:3]], space, True)
        if balance:
            after = self._matrix()
            off = [before[12 + i] - after[12 + i] for i in range(3)]
            self._spt = [a + b for a, b in zip(self._spt, _rotate_row(off, _transpose(self._rot_m())))]
        return self

    def rotatePivotTranslation(self, space):
        return self._ns.MVector(*self._rpt)

    def setRotatePivotTranslation(self, v, space):
        self._rpt = [float(c) for c in list(v)[:3]]
        return self

    def scalePivotTranslation(self, space):
        return self._ns.MVector(*self._spt)

    def setScalePivotTranslation(self, v, space):
        self._spt = [float(c) for c in list(v)[:3]]
        return self


def _complete(*axes):
    have = [i for i, a in enumerate(axes) if a]
    if not have:
        return [1.0, 0.0, 0.0], [0.0, 1.0, 0.0], [0.0, 0.0, 1.0]
    i = have[0]
    out = [None, None, None]
    out[i] = MVector(axes[i])
    seed = MVector(0, 0, 0)
    seed[(i + 1) % 3] = 1.0
    if abs(out[i] * seed) > 0.99:
        seed = MVector(0, 0, 0)
        seed[(i + 2) % 3] = 1.0
    out[(i + 2) % 3] = (out[i] ^ seed).normal()
    out[(i + 1) % 3] = (out[(i + 2) % 3] ^ out[i]).normal()
    return tuple(list(v) for v in out)


class MColor(_Tuple):
    _f = ("r", "g", "b", "a")
    kRGB, kHSV, kCMY, kCMYK = range(4)
    kByte, kShort, kFloat = 0, 1, 2
    kTolerance = 1e-5

    def __init__(self, *args, **kw):
        self.r = self.g = self.b = 0.0
        self.a = 1.0
        if args or kw:
            self.setColor(*args, **kw)

    def setColor(self, *args, **kw):
        model, dtype = kw.get("model", 0), kw.get("dataType", 2)
        if args and not is_number(args[0]):
            c = _parts(args[0])
            model = args[1] if len(args) > 1 else model
            dtype = args[2] if len(args) > 2 else dtype
        else:
            c = list(args)
        c = [c[0]] * 3 if len(c) == 1 else c + [0.0] * (3 - len(c))
        c = [v * {0: 1 / 255.0, 1: 1 / 65535.0, 2: 1.0}[dtype] for v in c]
        alpha = c[3] if len(c) > 3 else 1.0
        if model == self.kHSV:
            c = _hsv_rgb(*c[:3])
        elif model == self.kCMY:
            c = [1 - v for v in c[:3]]
        elif model == self.kCMYK:
            c, alpha = [(1 - v) * (1 - (c[3] if len(c) > 3 else 0.0)) for v in c[:3]], 1.0
        self._set([c[0], c[1], c[2], alpha])
        return self

    def getColor(self, model=0, dataType=2):
        if model == self.kHSV:
            c = _rgb_hsv(self.r, self.g, self.b) + [self.a]
        elif model == self.kCMY:
            c = [1 - self.r, 1 - self.g, 1 - self.b, self.a]
        elif model == self.kCMYK:
            k = 1 - max(self.r, self.g, self.b)
            c = [((1 - v - k) / (1 - k) if k < 1 else 0.0) for v in (self.r, self.g, self.b)] + [k]
        else:
            c = self._get()
        if dataType == 2:
            return tuple(c)
        return tuple(int(round(v * {0: 255.0, 1: 65535.0}[dataType])) for v in c)

    def _c(self, values):
        return self._ns.MColor(values)

    def __add__(self, o):
        return self._c([a + b for a, b in zip(self, o)])

    def __sub__(self, o):
        return self._c([a - b for a, b in zip(self, o)])

    def __neg__(self):
        return self._c([1 - self.r, 1 - self.g, 1 - self.b, self.a])

    def __mul__(self, o):
        if is_number(o):
            return self._c([v * o for v in self])
        return self._c([a * b for a, b in zip(self, o)])

    __rmul__ = __mul__

    def __truediv__(self, o):
        return self._c([v / o for v in self])

    def __iadd__(self, o):
        return self._assign(self + o)

    def __imul__(self, o):
        return self._assign(self * o)

    def __itruediv__(self, o):
        return self._assign(self / o)


def _rgb_hsv(r, g, b):
    hi, lo = max(r, g, b), min(r, g, b)
    d = hi - lo
    if not d:
        h = 0.0
    elif hi == r:
        h = ((g - b) / d) % 6
    elif hi == g:
        h = (b - r) / d + 2
    else:
        h = (r - g) / d + 4
    return [h * 60.0, d / hi if hi else 0.0, hi]


def _hsv_rgb(h, s, v):
    h = (h % 360.0) / 60.0
    i = int(h)
    f = h - i
    p, q, t = v * (1 - s), v * (1 - s * f), v * (1 - s * (1 - f))
    return [(v, t, p), (q, v, p), (p, v, t), (p, q, v), (t, p, v), (v, p, q)][i]


class MBoundingBox(Api):
    def __init__(self, *args):
        self._lo = self._hi = None
        if len(args) == 1:
            self._lo, self._hi = args[0]._lo, args[0]._hi
        elif len(args) == 2:
            self.expand(args[0])
            self.expand(args[1])

    def _corner(self, c):
        return self._ns.MPoint(*c) if c else self._ns.MPoint()

    @property
    def min(self):
        return self._corner(self._lo)

    @property
    def max(self):
        return self._corner(self._hi)

    @property
    def center(self):
        return self._corner([(a + b) / 2 for a, b in zip(self._lo, self._hi)] if self._lo else None)

    def _size(self, i):
        return self._hi[i] - self._lo[i] if self._lo else 0.0

    @property
    def width(self):
        return self._size(0)

    @property
    def height(self):
        return self._size(1)

    @property
    def depth(self):
        return self._size(2)

    def clear(self):
        self._lo = self._hi = None
        return self

    def contains(self, p):
        return bool(self._lo) and all(lo <= v <= hi for lo, v, hi in zip(self._lo, _xyz(p), self._hi))

    def expand(self, o):
        if isinstance(o, MBoundingBox):
            if o._lo:
                self._grow(o._lo)
                self._grow(o._hi)
        else:
            self._grow(list(o)[:3])
        return self

    def _grow(self, p):
        if self._lo is None:
            self._lo = self._hi = tuple(p)
        self._lo = tuple(min(a, b) for a, b in zip(self._lo, p))
        self._hi = tuple(max(a, b) for a, b in zip(self._hi, p))

    def intersects(self, o, tol=0.0):
        if not self._lo or not o._lo:
            return False
        return all(a - tol <= d and c - tol <= b for a, b, c, d in zip(self._lo, self._hi, o._lo, o._hi))

    def transformUsing(self, matrix):
        if self._lo:
            lo, hi = self._lo, self._hi
            self._lo = self._hi = None
            for i in range(8):
                self._grow(_point_row([(hi if i >> k & 1 else lo)[k] for k in range(3)] + [1.0], matrix._m)[:3])
        return self


def constants(ns):
    """A family's constants: shared instances, as Maya's are."""
    for c in (ns.MVector, ns.MFloatVector):
        c.kZeroVector, c.kOneVector = c(0, 0, 0), c(1, 1, 1)
        c.kXaxisVector, c.kYaxisVector, c.kZaxisVector = c(1, 0, 0), c(0, 1, 0), c(0, 0, 1)
        c.kXnegAxisVector, c.kYnegAxisVector, c.kZnegAxisVector = c(-1, 0, 0), c(0, -1, 0), c(0, 0, -1)
        c.zero, c.one, c.xAxis, c.yAxis, c.zAxis = c(0, 0, 0), c(1, 1, 1), c(1, 0, 0), c(0, 1, 0), c(0, 0, 1)
        c.xNegAxis, c.yNegAxis, c.zNegAxis = c(-1, 0, 0), c(0, -1, 0), c(0, 0, -1)
    for c in (ns.MPoint, ns.MFloatPoint):
        c.kOrigin = c.origin = c(0, 0, 0)
    for c in (ns.MMatrix, ns.MFloatMatrix, ns.MQuaternion, ns.MEulerRotation, ns.MTransformationMatrix):
        c.kIdentity = c.identity = c()
    ns.MColor.kOpaqueBlack = ns.MColor(0, 0, 0, 1)
