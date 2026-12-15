"""The M*Array classes: lists that convert what they hold."""

import array

from .core import Api, is_number


class _Array(Api):
    _item = None  # the held class, when it is one of ours

    def _cast(self, v):
        c = getattr(self._ns, self._item)
        return v if isinstance(v, c) else c(v)

    def _blank(self):
        return getattr(self._ns, self._item)()

    def __init__(self, *args):
        self._a = []
        if not args:
            return
        a = args[0]
        if isinstance(a, int) and not isinstance(a, bool) and not self._is_item(a, len(args)):
            fill = [args[1] if len(args) > 1 else None] * a
            self._a = [self._blank() if v is None else self._copy_item(self._cast(v)) for v in fill]
        elif len(args) == 1:
            self._a = self._from(a)
        else:
            self._a = [self._cast(v) for v in args]

    def _is_item(self, value, count):
        return False

    def _from(self, values):
        if isinstance(values, _Array) and type(values)._item == self._item:
            return [self._copy_item(v) for v in values._a]
        return [self._cast(v) for v in values]

    def _copy_item(self, v):
        return v.__copy__() if hasattr(type(v), "__copy__") else v

    def __len__(self):
        return len(self._a)

    def __iter__(self):
        return iter(self._a)

    def __getitem__(self, i):
        if isinstance(i, slice):
            return self._new(self._a[i])
        if i >= len(self._a) or i < -len(self._a):
            raise IndexError("array index out of range")
        return self._a[i]

    def __setitem__(self, i, v):
        if isinstance(i, slice):
            self._a[i] = [self._cast(x) for x in v]
        else:
            self._a[i] = self._cast(v)

    def __delitem__(self, i):
        del self._a[i]

    def __contains__(self, v):
        return any(v == x for x in self._a)

    def _new(self, items):
        r = type(self).__new__(type(self))
        r.__dict__.update(self.__dict__)
        r._a = list(items)
        return r

    def __add__(self, o):
        return self._new(self._a + self._from(o))

    def __iadd__(self, o):
        self._a += self._from(o)
        return self

    def __mul__(self, n):
        return self._new(self._a * n)

    __rmul__ = __mul__

    def __imul__(self, n):
        self._a *= n
        return self

    def __eq__(self, o):
        if isinstance(o, _Array):
            o = o._a
        if not isinstance(o, (list, tuple)):
            return NotImplemented
        return len(o) == len(self._a) and all(a == b for a, b in zip(self._a, o))

    __hash__ = object.__hash__

    def __repr__(self):
        return f"maya.api.OpenMaya.{type(self).__name__}({self._a!r})"

    def __str__(self):
        return "[" + ", ".join(str(v) for v in self._a) + "]"

    def __copy__(self):
        return self._new([self._copy_item(v) for v in self._a])

    def __deepcopy__(self, memo):
        return self.__copy__()

    def append(self, *v):
        self._a.append(self._cast(v[0] if len(v) == 1 else v))
        return self

    def extend(self, values):
        self._a += self._from(values)
        return self

    def insert(self, v, i):
        self._a.insert(i, self._cast(v))
        return self

    def remove(self, i):
        if i >= len(self._a) or i < -len(self._a):
            raise IndexError("array index out of range")
        del self._a[i]
        return self

    def clear(self):
        self._a = []
        return self

    def copy(self, src):
        self._a = self._from(src)
        return self

    def setLength(self, n):
        self._a = self._a[:n] + [self._blank() for _ in range(n - len(self._a))]
        return self

    @property
    def sizeIncrement(self):
        return self.__dict__.get("_grow", 64)

    @sizeIncrement.setter
    def sizeIncrement(self, n):
        self._grow = n


class _Numbers(_Array):
    _type = float
    _code = "d"

    def _cast(self, v):
        if not is_number(v):
            raise TypeError(f"a number is required, not {type(v).__name__}")
        return self._type(v)

    def _blank(self):
        return self._type(0)

    def _from(self, values):
        if isinstance(values, _Numbers) and values._type is self._type:
            return list(values._a)
        if hasattr(values, "tolist"):
            values = values.tolist()
        return [self._cast(v) for v in values]

    def _copy_item(self, v):
        return v

    def __buffer__(self, flags):
        return memoryview(array.array(self._code, self._a))


class MIntArray(_Numbers):
    _item, _type, _code = "int", int, "i"


class MUintArray(_Numbers):
    _item, _type, _code = "uint", int, "I"


class MInt64Array(_Numbers):
    _item, _type, _code = "int64", int, "q"


class MUint64Array(_Numbers):
    _item, _type, _code = "uint64", int, "Q"


class MCallbackIdArray(_Numbers):
    _item, _type, _code = "id", int, "Q"


class MDoubleArray(_Numbers):
    _item, _type, _code = "double", float, "d"


class MFloatArray(_Numbers):
    _item, _type, _code = "float", float, "f"


class _Tuples(_Array):
    """Vectors, points, colours and matrices: reading or writing one converts plain sequences."""

    def _flat_len(self):
        return 3

    def __buffer__(self, flags):
        flat = array.array(self._code, [c for v in self._a for c in v])
        n = len(next(iter(self._a), self._blank()))
        view = memoryview(flat).cast("B")
        return view.cast(self._code, (len(self._a), n)) if self._a else memoryview(flat)


class MVectorArray(_Tuples):
    _item, _code = "MVector", "d"


class MFloatVectorArray(_Tuples):
    _item, _code = "MFloatVector", "f"


class MPointArray(_Tuples):
    _item, _code = "MPoint", "d"


class MFloatPointArray(_Tuples):
    _item, _code = "MFloatPoint", "f"


class MColorArray(_Tuples):
    _item, _code = "MColor", "f"


class MMatrixArray(_Tuples):
    _item, _code = "MMatrix", "d"


class MQuaternionArray(_Tuples):
    _item, _code = "MQuaternion", "d"


class MEulerRotationArray(_Tuples):
    _item, _code = "MEulerRotation", "d"


class MTimeArray(_Array):
    _item = "MTime"


class MObjectArray(_Array):
    _item = "MObject"


class MDagPathArray(_Array):
    _item = "MDagPath"


class MPlugArray(_Array):
    _item = "MPlug"

    def _blank(self):
        return self._ns.MPlug()


class MAttributeSpecArray(_Array):
    _item = "MAttributeSpec"


class MUuidArray(_Array):
    _item = "MUuid"


class MStringArray(_Array):
    _item = "str"

    def _cast(self, v):
        if not isinstance(v, str):
            raise TypeError("a string is required")
        return v

    def _blank(self):
        return ""


class MBooleanArray(_Numbers):
    _item, _type, _code = "bool", bool, "b"


def fast_numbers(cls, values):
    """An array from a list of already converted numbers."""
    r = cls.__new__(cls)
    r._a = values
    return r


def rows(ns, kind, values):
    """A vector or point array from an (N, 3) or (N, 4) array."""
    cls = getattr(ns, kind + "Array")
    item = getattr(ns, kind)
    out = cls.__new__(cls)
    data = values.tolist() if hasattr(values, "tolist") else values
    items = []
    if kind in ("MPoint", "MFloatPoint"):
        for v in data:
            p = object.__new__(item)
            p.x, p.y, p.z, p.w = v[0], v[1], v[2], 1.0
            items.append(p)
    elif kind == "MColor":
        items = [item(v) for v in data]
    else:
        for v in data:
            p = object.__new__(item)
            p.x, p.y, p.z = v[0], v[1], v[2]
            items.append(p)
    out._a = items
    return out


def vec(ns, kind, v):
    return getattr(ns, kind)(*[float(c) for c in v])


def points_np(values):
    """(N, 3) float64 from any points: our arrays, vectors, tuples or numpy."""
    import numpy as np

    if isinstance(values, np.ndarray):
        return np.ascontiguousarray(values[:, :3], dtype=np.float64)
    out = []
    for v in values:
        if hasattr(v, "x"):
            out.append((v.x, v.y, v.z))
        else:
            out.append(tuple(v)[:3])
    return np.array(out, dtype=np.float64).reshape(-1, 3)
