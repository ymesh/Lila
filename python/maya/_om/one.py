"""The 1.0 classes: the 2.0 ones with methods for properties, out-parameters, and MScriptUtil pointers.

Each 1.0 method takes the 2.0 form too, as the shared code calls it.
"""

import math
import sys

import _lila

from . import anim, arrays, attrs, comps, consts, curves, fn, iters, math3d, mesh, messages, mods, nodes, plugs, state, stubs, units  # noqa: F401
from .core import Api, cmds, ns1, ns2, unsupported


class _CallInt(int):
    """A property's value that can also be called for it, as 1.0 spells it."""

    def __call__(self):
        return int(self)


class _CallBool(int):
    def __call__(self):
        return bool(self)


class _CallFloat(float):
    def __call__(self):
        return float(self)


class _CallStr(str):
    def __call__(self):
        return str(self)


class _Call:
    def __init__(self, value):
        self._value = value

    def __call__(self):
        return self._value

    def __getattr__(self, name):
        return getattr(self._value, name)


def _callable(v):
    if isinstance(v, bool):
        return _CallBool(v)
    for base, kind in ((int, _CallInt), (float, _CallFloat), (str, _CallStr)):
        if isinstance(v, base):
            return kind(v)
    return _Call(v)


def _as_method(prop):
    return property(lambda self: _callable(prop.fget(self)), prop.fset)


class _One:
    _ns = ns1


def one(cls):
    """Finishes a 1.0 class: what its 2.0 base has as properties become methods, setX included."""
    for base in reversed(cls.__mro__):
        for name, prop in list(vars(base).items()):
            if not isinstance(prop, property) or name.startswith("_") or name in vars(cls):
                continue
            setattr(cls, name, _as_method(prop))
            setter = "set" + (name[2:] if name.startswith("is") else name[0].upper() + name[1:])
            if prop.fset and not any(setter in vars(b) for b in cls.__mro__):
                setattr(cls, setter, _setter(prop))
    return cls


def _setter(prop):
    def put(self, v):
        prop.fset(self, v)
        return self

    return put


def make(name, body=None):
    """The 1.0 version of a 2.0 class."""
    base = getattr(ns2, name)
    d = {"__module__": __name__, "_ns": ns1}
    d.update(body or {})
    return one(type(base)(name, (_One, base), d))


# Pointers


class Ptr:
    """What MScriptUtil's as*Ptr gives: storage shared with the util."""

    def __init__(self, data, at=0, width=1):
        self.data, self.at, self.width = data, at, width

    def _need(self, i):
        while len(self.data) <= i:
            self.data.append(0)

    def get(self, i=0):
        self._need(self.at + i)
        return self.data[self.at + i]

    def set(self, v, i=0):
        self._need(self.at + i)
        self.data[self.at + i] = v

    def row(self, r):
        return Ptr(self.data, self.at + r * self.width)

    def __getitem__(self, i):
        return self.row(i) if self.width > 1 else self.get(i)

    def __setitem__(self, i, v):
        self.set(v, i)


class _Row(Ptr):
    """A row of a matrix."""

    def __init__(self, m, r):
        super().__init__(m, r * 4)


class MScriptUtil(Api):
    _ns = ns1

    def __init__(self, value=None):
        self._d = [0]
        if isinstance(value, Ptr):
            self._d, self._at = value.data, value.at
        else:
            self._at = 0
            if value is not None:
                self._d = list(value) if isinstance(value, (list, tuple)) else [value]

    def createFromInt(self, *v):
        self._d[:] = [int(x) for x in v]
        return True

    def createFromDouble(self, *v):
        self._d[:] = [float(x) for x in v]
        return True

    def createFromList(self, values, n):
        if len(values) < n:
            raise RuntimeError("(kInvalidParameter): The list is too short")
        self._d[:] = list(values)[:n]
        return True

    def _ptr(self, width=1):
        return Ptr(self._d, self._at, width)

    def _first(self):
        return self._ptr().get()

    def asInt(self):
        return int(self._first())

    asUint = asShort = asUshort = asInt

    def asDouble(self):
        return float(self._first())

    asFloat = asDouble

    def asBool(self):
        return bool(self._first())

    @staticmethod
    def createMatrixFromList(values, m):
        v = list(values)
        if len(v) == 4:
            v = [x for row in v for x in row]
        if len(v) != 16:
            raise RuntimeError("(kInvalidParameter): Sixteen numbers are needed")
        m._m = [float(x) for x in v]
        return True

    createFloatMatrixFromList = createMatrixFromList

    @staticmethod
    def createIntArrayFromList(values, out):
        out._a = [int(v) for v in values]
        return True

    @staticmethod
    def createFloatArrayFromList(values, out):
        out._a = [float(v) for v in values]
        return True


def _script_util():
    def ptr(width):
        return lambda self: self._ptr(width)

    for kind in ("Int", "Uint", "Short", "Ushort", "Double", "Float", "Bool", "Char", "Uchar", "Int64"):
        setattr(MScriptUtil, f"as{kind}Ptr", ptr(1))
        for n in (2, 3, 4):
            setattr(MScriptUtil, f"as{kind}{n}Ptr", ptr(n))
        cast = bool if kind == "Bool" else float if kind in ("Double", "Float") else int
        setattr(MScriptUtil, f"get{kind}", staticmethod(lambda p, c=cast: c(p.get())))
        setattr(MScriptUtil, f"set{kind}", staticmethod(lambda p, v, c=cast: p.set(c(v))))
        setattr(MScriptUtil, f"get{kind}ArrayItem", staticmethod(lambda p, i, c=cast: c(p.get(i))))
        setattr(MScriptUtil, f"set{kind}Array", staticmethod(lambda p, i, v, c=cast: p.set(c(v), i)))
        for n in (2, 3, 4):
            setattr(MScriptUtil, f"get{kind}{n}ArrayItem", staticmethod(lambda p, r, i, c=cast, n=n: c(p.get(r * n + i))))
            setattr(MScriptUtil, f"set{kind}{n}ArrayItem", staticmethod(lambda p, r, i, v, c=cast, n=n: p.set(c(v), r * n + i)))


_script_util()


# Out-parameters


def fill(out, value):
    """Puts a result into what the caller gave for it."""
    if out is None:
        return
    if isinstance(out, Ptr):
        if isinstance(value, (list, tuple)):
            for i, v in enumerate(value):
                out.set(v, i)
        else:
            out.set(value)
    elif isinstance(out, MScriptUtil):
        fill(out._ptr(), value)
    elif isinstance(out, arrays._Array):
        out._a = out._from(value)
    elif isinstance(out, list):
        out[:] = list(value)
    elif isinstance(out, math3d._Tuple):
        n = len(out._f)
        out._set((list(value) + [1.0] * n)[:n])
        if isinstance(value, math3d.MEulerRotation) and isinstance(out, math3d.MEulerRotation):
            out.order = value.order
    elif isinstance(out, math3d._Mat):
        out._m = list(value._m)
    elif isinstance(out, nodes.MSelectionList):
        out._items = list(value._items)
    elif isinstance(out, Api):
        out._assign(value)
    else:
        raise TypeError(f"cannot fill a {type(out).__name__}")


def _is_out(v):
    return isinstance(v, (Api, Ptr, list))


def out(method, at, *wanted, result=None):
    """A 1.0 form of a 2.0 method: the arguments from `at` on are filled with the result's parts.

    `wanted` gives the part of the result each out-argument takes (0 alone for the whole). `result` makes the return value.
    """
    count = max(1, len(wanted))
    plain = not wanted

    def call(self, *args, **kw):
        if len(args) <= at or not _is_out(args[at]) and args[at] is not None:
            return method(self, *args, **kw)
        n = count
        outs = args[at : at + n]
        value = method(self, *args[:at], *args[at + n :], **kw)
        for k, o in enumerate(outs):
            fill(o, value if plain else value[wanted[k]])
        return result(value) if result else None

    call.__name__ = getattr(method, "__name__", "call")
    return call


def _count(v):
    return len(v)


# Values

_VEC = {
    "__call__": lambda self, i: self[i],
    "asMFVector": lambda self: ns1.MFloatVector(self.x, self.y, self.z),
    "assign": lambda self, v: self._assign(v),
    "get": lambda self, p: fill(p, [self.x, self.y, self.z]),
}
make("MVector", _VEC)
make("MFloatVector", _VEC)
_PT = {
    "__call__": lambda self, i: self[i],
    "asMFPoint": lambda self: ns1.MFloatPoint(self.x, self.y, self.z, self.w),
    "assign": lambda self, v: self._assign(v),
    "get": lambda self, p: fill(p, [self.x, self.y, self.z, self.w]),
}
make("MPoint", _PT)
make("MFloatPoint", _PT)


def _matrix(name):
    def get(self, p):
        for i, v in enumerate(self._m):
            p.set(v, i)

    make(
        name,
        {
            "__call__": lambda self, r, c: self._m[r * 4 + c],
            "__getitem__": lambda self, r: _Row(self._m, r),
            "get": get,
            "assign": lambda self, m: self._assign(m),
        },
    )


_matrix("MMatrix")
_matrix("MFloatMatrix")


def _asAxisAngle(self, axis=None, angle=None):
    a, v = math3d.MQuaternion.asAxisAngle(self)
    if axis is None:
        return a, v
    fill(axis, a)
    fill(angle, v)
    return True


make(
    "MQuaternion",
    {
        "__call__": lambda self, i: self[i],
        "getAxisAngle": _asAxisAngle,
        "asAxisAngle": _asAxisAngle,
        "setAxisAngle": lambda self, axis, angle: self._assign(ns1.MQuaternion(angle, axis)),
        "assign": lambda self, q: self._assign(q),
        "scaleIt": lambda self, k: self._assign(self * k),
    },
)
make(
    "MEulerRotation",
    {
        "__call__": lambda self, i: self[i],
        "assign": lambda self, e: self._assign(e),
        "decompose": staticmethod(lambda m, order: math3d.MEulerRotation.decompose.__func__(ns1.MEulerRotation, m, order)),
    },
)


class MTransformationMatrix1(_One, math3d.MTransformationMatrix):
    """1.0's rotation() is a quaternion and eulerRotation() the angles; its getters take pointers."""

    __qualname__ = "MTransformationMatrix"

    def rotation(self, asQuaternion=True):
        return super().rotation(True) if asQuaternion in (True,) else super().rotation(False)

    def eulerRotation(self):
        return super().rotation(False)

    def getTranslation(self, space):
        return super().translation(space)

    def getRotation(self, p, order=None, *space):
        fill(p, list(self._e))
        if order is not None:
            fill(order, self._order + 1)
        return True

    def setRotation(self, r, order=None, *space):
        if isinstance(r, Ptr):
            self._e, self._order = [r.get(i) for i in range(3)], (order or 1) - 1
            return self
        return super().setRotation(r)

    def getRotationQuaternion(self, x, y, z, w, *space):
        for p, v in zip((x, y, z, w), self._quat()):
            fill(p, v)
        return True

    def setRotationQuaternion(self, x, y, z, w, *space):
        self._set_quat((x, y, z, w))
        return self

    def rotateTo(self, r):
        return super().setRotation(r)

    def rotateBy(self, r, *space):
        return super().rotateBy(r, space[0] if space else 1)

    def addRotation(self, p, order, space):
        return super().rotateBy(ns1.MEulerRotation(p.get(0), p.get(1), p.get(2), order - 1), space)

    def addTranslation(self, v, space):
        return super().translateBy(v, space)

    def getScale(self, p, space):
        fill(p, list(self._s))
        return True

    def setScale(self, s, space):
        return super().setScale([s.get(i) for i in range(3)] if isinstance(s, Ptr) else s, space)

    def addScale(self, s, space):
        return super().scaleBy([s.get(i) for i in range(3)] if isinstance(s, Ptr) else s, space)

    def getShear(self, p, space):
        fill(p, list(self._sh))
        return True

    def setShear(self, s, space):
        return super().setShear([s.get(i) for i in range(3)] if isinstance(s, Ptr) else s, space)

    def addShear(self, s, space):
        return super().shearBy([s.get(i) for i in range(3)] if isinstance(s, Ptr) else s, space)

    def assign(self, other):
        self._become(other if isinstance(other, math3d.MTransformationMatrix) else math3d.MTransformationMatrix(other))
        return self


MTransformationMatrix1.__name__ = "MTransformationMatrix"
ns1.MTransformationMatrix = MTransformationMatrix1
del ns1.MTransformationMatrix1


def _color_get(self, *args):
    if args and isinstance(args[0], int):
        c = self.getColor(args[0])
        for p, v in zip(args[1:], c):
            fill(p, v)
        return True
    if len(args) == 1:
        fill(args[0], list(self))
    else:
        for p, v in zip(args, list(self)):
            fill(p, v)
    return True


make(
    "MColor",
    {
        "__init__": lambda self, *a: math3d.MColor.__init__(self, *_color_args(a)),
        "__call__": lambda self, i: self[i],
        "get": _color_get,
        "set": lambda self, model, *c: self.setColor(list(c), model),
    },
)


def _color_args(a):
    # 1.0 also takes the colour model first: MColor(MColor.kHSV, h, s, v[, a]).
    if len(a) >= 4 and isinstance(a[0], int) and not isinstance(a[0], bool) and (len(a) == 5 or any(isinstance(x, float) for x in a[1:4])):
        return (list(a[1:]), a[0])
    return a


make("MBoundingBox", {"assign": lambda self, b: self._assign(b)})


# Units


def _unit(name, extra=None):
    body = {
        "setValue": lambda self, v: setattr(self, "value", float(v)) or self,
        "setUnit": lambda self, u: setattr(self, "unit", int(u)) or self,
        "value": property(lambda self: _CallFloat(self._value), lambda self, v: self.__dict__.__setitem__("_value", float(v))),
        "unit": property(lambda self: _CallInt(self._unit), lambda self, v: self.__dict__.__setitem__("_unit", int(v))),
        "as": lambda self, u: self.asUnits(u),
        "assign": lambda self, t: self._assign(t),
        "uiUnit": classmethod(lambda cls: getattr(ns2, name).uiUnit()),
    }
    body.update(extra or {})
    make(name, body)


_unit("MTime")
_unit("MAngle")
_unit("MDistance")


# Arrays


def _array_set(self, *args):
    """set(value, index); set(index, x, y, z[, w]) for points and vectors."""
    if len(args) == 2:
        v, i = args
        if isinstance(i, Api) and isinstance(v, int):
            v, i = i, v
        self[i] = v
    else:
        self[args[0]] = getattr(ns1, self._item)(*args[1:])
    return True


def _array_insert(self, v, i):
    self._a.insert(i, self._cast(v))
    return True


def _array_get(self, out):
    for i, v in enumerate(self._a):
        if isinstance(out, Ptr):
            if hasattr(v, "__len__"):
                for k, x in enumerate(v):
                    out.set(x, i * len(v) + k)
            else:
                out.set(v, i)
        else:
            out[i] = v


for _c in list(vars(arrays).values()):
    if isinstance(_c, type) and issubclass(_c, arrays._Array) and not _c.__name__.startswith("_"):
        make(
            _c.__name__,
            {
                "length": lambda self: len(self._a),
                "set": _array_set,
                "insert": _array_insert,
                "get": _array_get,
                "assign": lambda self, other: self.copy(other),
            },
        )


# Objects

make("MObject", {"kNullObj": None, "assign": lambda self, o: self._assign(o)})
ns1.MObject.kNullObj = ns1.MObject()
make("MObjectHandle", {"objectRef": lambda self: self.object()})
make("MTypeId")
make("MUuid")


def _getAPathTo(obj, path=None):
    d = nodes.MDagPath.getAPathTo.__func__(ns1.MDagPath, obj)
    if path is None:
        return d
    path._assign(d)
    return True


def _getAllPathsTo(obj, out=None):
    v = nodes.MDagPath.getAllPathsTo.__func__(ns1.MDagPath, obj)
    if out is None:
        return v
    fill(out, v)
    return True


D = nodes.MDagPath
make(
    "MDagPath",
    {
        "getAPathTo": staticmethod(_getAPathTo),
        "getAllPathsTo": staticmethod(_getAllPathsTo),
        "numberOfShapesDirectlyBelow": out(D.numberOfShapesDirectlyBelow, 0),
        "getPath": out(D.getPath, 0),
        "assign": lambda self, other: self.set(other),
        "isEmpty": lambda self: self._r is None,
    },
)

S = nodes.MSelectionList


def _sel_add(self, item, *rest):
    if isinstance(item, nodes.MDagPath) and rest and isinstance(rest[0], nodes.MObject):
        return S.add(self, (item, rest[0]) if not rest[0].isNull() else item, rest[1] if len(rest) > 1 else False)
    return S.add(self, item, *rest)


def _sel_dag(self, i, path=None, comp=None):
    d = S.getDagPath(self, i)
    if path is None:
        return d
    path._assign(d)
    if comp is not None:
        comp._assign(S.getComponent(self, i)[1])


def _sel_strings(self, *args):
    if args and isinstance(args[-1], list):
        args[-1][:] = S.getSelectionStrings(self, *args[:-1])
        return None
    return S.getSelectionStrings(self, *args)


make(
    "MSelectionList",
    {
        "add": _sel_add,
        "getDagPath": _sel_dag,
        "getDependNode": out(S.getDependNode, 1),
        "getPlug": out(S.getPlug, 1),
        "getSelectionStrings": _sel_strings,
        "assign": lambda self, other: self.copy(other),
    },
)


# Plugs

P = plugs.MPlug


def _connectedTo(self, *args):
    if args and isinstance(args[0], arrays._Array):
        v = P.connectedTo(self, args[1], args[2])
        fill(args[0], v)
        return len(v) > 0
    return P.connectedTo(self, *args)


def _set_value(self, v):
    if isinstance(v, bool):
        return self.setBool(v)
    if isinstance(v, int):
        return self.setInt(v)
    if isinstance(v, float):
        return self.setDouble(v)
    if isinstance(v, str):
        return self.setString(v)
    if isinstance(v, units.MAngle):
        return self.setMAngle(v)
    if isinstance(v, units.MDistance):
        return self.setMDistance(v)
    if isinstance(v, units.MTime):
        return self.setMTime(v)
    return self.setMObject(v)


def _get_value(method):
    def call(self, *args):
        outs = [a for a in args if isinstance(a, (Ptr, nodes.MObject)) or isinstance(a, units._Unit)]
        rest = [a for a in args if not any(a is o for o in outs)]
        v = method(self, *rest)
        if outs:
            fill(outs[0], v)
            return True
        return v

    return call


make(
    "MPlug",
    {
        "connectedTo": _connectedTo,
        "destinations": out(P.destinations, 0, result=lambda v: len(v) > 0),
        "destinationsWithConversions": out(P.destinationsWithConversions, 0, result=lambda v: len(v) > 0),
        "getExistingArrayAttributeIndices": out(P.getExistingArrayAttributeIndices, 0, result=_count),
        "setValue": _set_value,
        "setLocked": lambda self, on: P.isLocked.fset(self, on),
        "setKeyable": lambda self, on: P.isKeyable.fset(self, on),
        "setChannelBox": lambda self, on: P.isChannelBox.fset(self, on),
        "isChannelBoxFlagSet": lambda self: P.isChannelBox.fget(self),
        "assign": lambda self, other: self.copy(other),
        **{n: _get_value(getattr(P, n)) for n in (
            "asMObject", "asMAngle", "asMDistance", "asMTime")},
    },
)  # fmt: skip


# Function sets: attributes and data


def _limit(name):
    base = {}

    def call(self, p=None):
        v = base["fn"](self)
        if p is None:
            return v
        fill(p, v)
        return True

    base["fn"] = getattr(attrs._Ranged, name)
    return call


_A = attrs.MFnAttribute
make("MFnData")
for _n in (
    "MFnNumericData MFnStringData MFnDoubleArrayData MFnFloatArrayData MFnIntArrayData MFnUintArrayData MFnPointArrayData "
    "MFnVectorArrayData MFnMatrixArrayData MFnStringArrayData MFnComponentListData MFnGeometryData MFnMeshData MFnNurbsCurveData "
    "MFnNurbsSurfaceData MFnMatrixData MFnAttribute MFnTypedAttribute MFnMatrixAttribute MFnMessageAttribute MFnGenericAttribute "
    "MFnLightDataAttribute MFnCompoundAttribute"
).split():
    make(_n)

N = attrs.MFnNumericData
for _k in ("2Short", "3Short", "2Int", "3Int", "2Float", "3Float", "2Double", "3Double", "4Double"):
    def _getter(self, *ptrs):
        v = N.getData(self)
        for p, x in zip(ptrs, v):
            fill(p, x)
        return v

    setattr(ns1.MFnNumericData, "getData" + _k, _getter)
    setattr(ns1.MFnNumericData, "setData" + _k, lambda self, *v: N.setData(self, *v))


def _attr_methods(name, extra=None):
    body = {}
    for n in ("getMin", "getMax", "getSoftMin", "getSoftMax"):
        body[n] = out(getattr(getattr(ns2, name), n), 0)
    body["getDefault"] = lambda self, *p: [fill(q, v) for q, v in zip(p, _many(getattr(ns2, name).default.fget(self)))]
    body["setDefault"] = lambda self, *v: getattr(ns2, name).default.fset(self, v[0] if len(v) == 1 else v)
    body.update(extra or {})
    make(name, body)


def _many(v):
    return v if isinstance(v, (list, tuple)) else (v,)


_attr_methods("MFnNumericAttribute", {"unitType": lambda self: self.numericType()})
_attr_methods("MFnUnitAttribute")
_attr_methods(
    "MFnEnumAttribute",
    {"fieldIndex": attrs.MFnEnumAttribute.fieldValue, "defaultValue": lambda self: attrs.MFnEnumAttribute.default.fget(self)},
)


# Function sets: nodes

N_ = fn.MFnDependencyNode


def _findPlug(self, which, want=True):
    return N_.findPlug(self, which, want)


def _strings_out(method):
    def call(self, *args):
        outs = [a for a in args if isinstance(a, list)]
        v = method(self, *[a for a in args if not isinstance(a, list)])
        if outs:
            outs[0][:] = list(v)
            return len(v) > 0
        return v

    return call


_NODE = {
    "findPlug": _findPlug,
    "getConnections": out(N_.getConnections, 0, result=lambda v: len(v) > 0),
    "getAffectedAttributes": out(N_.getAffectedAttributes, 1),
    "getAffectedByAttributes": out(N_.getAffectedByAttributes, 1),
    "getAliasList": _strings_out(lambda self: [x for pair in N_.getAliasList(self) for x in pair]),
}


def _parent_paths(self, out=None):
    v = fn.MFnDagNode.getAllPaths(self)
    if out is None:
        return v
    fill(out, v)
    return True


def _dag_create(self, kind, *rest):
    """create(type[, parent]) or create(type, name[, parent])."""
    name = rest[0] if rest and isinstance(rest[0], str) else None
    parent = next((r for r in rest if isinstance(r, nodes.MObject)), None)
    return fn.MFnDagNode.create(self, kind, name, parent)


_DAG = {
    **_NODE,
    "getPath": out(fn.MFnDagNode.getPath, 0),
    "getAllPaths": _parent_paths,
    "create": _dag_create,
    "setIntermediateObject": lambda self, on: fn.MFnDagNode.isIntermediateObject.fset(self, on),
}

make("MFnBase")
make("MFnDependencyNode", _NODE)
make("MFnDagNode", _DAG)

T = fn.MFnTransform


def _ptr_values(v, n=3):
    return [v.get(i) for i in range(n)] if isinstance(v, Ptr) else v


def _t_getRotation(self, target, *rest):
    space = rest[-1] if rest and isinstance(rest[-1], int) else 1
    if isinstance(target, Ptr):
        e = T.rotation(self, 1)
        fill(target, e._get())
        if rest and isinstance(rest[0], (Ptr, MScriptUtil)):
            fill(rest[0], e.order + 1)
    elif isinstance(target, math3d.MQuaternion):
        fill(target, list(T.rotation(self, space, True)))
    else:
        fill(target, T.rotation(self, 1))
    return True


def _t_setRotation(self, r, *rest):
    if isinstance(r, Ptr):
        return T.setRotation(self, ns1.MEulerRotation(r.get(0), r.get(1), r.get(2), rest[0] - 1), 1)
    return T.setRotation(self, r, *rest)


def _t_getRotationQuaternion(self, x, y, z, w, space=1):
    for p, v in zip((x, y, z, w), T.rotation(self, space, True)):
        fill(p, v)
    return True


make(
    "MFnTransform",
    {
        **_DAG,
        "create": lambda self, *a: _dag_create(self, "transform", *a),
        "getTranslation": lambda self, space: T.translation(self, space),
        "getRotation": _t_getRotation,
        "setRotation": _t_setRotation,
        "getRotationQuaternion": _t_getRotationQuaternion,
        "setRotationQuaternion": lambda self, x, y, z, w, space=1: T.setRotation(self, ns1.MQuaternion(x, y, z, w), space),
        "rotateByQuaternion": lambda self, x, y, z, w, space=1: T.rotateBy(self, ns1.MQuaternion(x, y, z, w), space),
        "rotateBy": lambda self, r, space=1: T.rotateBy(self, r, space),
        "getScale": out(T.scale, 0),
        "setScale": lambda self, s: T.setScale(self, _ptr_values(s)),
        "scaleBy": lambda self, s: T.scaleBy(self, _ptr_values(s)),
        "getShear": out(T.shear, 0),
        "setShear": lambda self, s: T.setShear(self, _ptr_values(s)),
        "translation": T.translation,
    },
)
make("MFnCamera", _DAG)
make("MFnReference", {**_NODE, "nodes": out(fn.MFnReference.nodes, 0)})
make("MFnContainerNode", {**_NODE, "getMembers": out(fn.MFnContainerNode.getMembers, 0)})


def _set_create(self, members, restriction=0, *rest):
    return fn.MFnSet.create(self, members, restriction if not isinstance(restriction, bool) else 0)


make("MFnSet", {**_NODE, "getMembers": out(fn.MFnSet.getMembers, 0), "create": _set_create})

C = comps.MFnSingleIndexedComponent
for _n in ("MFnComponent", "MFnDoubleIndexedComponent", "MFnTripleIndexedComponent"):
    make(_n)


def _double_elements(self, *outs):
    v = [tuple(e) for e in self._c.items()]
    if not outs:
        return v
    for k, o in enumerate(outs):
        fill(o, [e[k] for e in v])


def _element(self, i, *ptrs):
    e = tuple(self._c.items()[i])
    if not ptrs:
        return e
    for p, v in zip(ptrs, e):
        fill(p, v)


for _n in ("MFnDoubleIndexedComponent", "MFnTripleIndexedComponent"):
    getattr(ns1, _n).getElements = _double_elements
    getattr(ns1, _n).getElement = _element


def _single_elements(self, o=None):
    if o is None:
        return C.getElements(self)
    fill(o, list(self._c.items()))


make("MFnSingleIndexedComponent", {"getElements": _single_elements, "getCompleteData": out(C.getCompleteData, 0)})


class MWeight1(_One, comps.MWeight):
    influence = property(lambda self: _CallFloat(self._i), lambda self, v: self.__dict__.__setitem__("_i", float(v)))
    seam = property(lambda self: _CallFloat(self._s), lambda self, v: self.__dict__.__setitem__("_s", float(v)))

    def setInfluence(self, v):
        self._i = float(v)
        return self

    def setSeam(self, v):
        self._s = float(v)
        return self


MWeight1.__name__ = "MWeight"
ns1.MWeight = MWeight1
del ns1.MWeight1


# Meshes

M = mesh.MFnMesh


def _m_getPoint(self, i, p, space=2):
    if isinstance(p, int):
        return M.getPoint(self, i, p)
    fill(p, M.getPoint(self, i, space))


def _m_vertexNormal(self, v, *args):
    args = list(args)
    weighted = args.pop(0) if isinstance(args[0], bool) else True
    if args and isinstance(args[0], Api):
        n = M.getVertexNormal(self, v, weighted, args[1] if len(args) > 1 else 2)
        fill(args[0], n)
        return True
    return M.getVertexNormal(self, v, weighted, *args)


def _m_getUVs(self, *args):
    if len(args) >= 2 and isinstance(args[0], arrays._Array):
        u, v = M.getUVs(self, args[2] or "" if len(args) > 2 else "")
        fill(args[0], u)
        fill(args[1], v)
        return True
    return M.getUVs(self, *args)


def _set_name(args, k):
    return (args[k] if len(args) > k and isinstance(args[k], str) else "") or ""


def _m_getUV(self, i, u=None, v=None, name=""):
    if not isinstance(u, Ptr):
        return M.getUV(self, i, u or "")
    a, b = M.getUV(self, i, name or "")
    fill(u, a)
    fill(v, b)
    return True


def _m_polyUV(self, f, k, *args):
    if args and isinstance(args[0], Ptr):
        if len(args) > 1 and isinstance(args[1], Ptr):
            u, v = M.getPolygonUV(self, f, k, _set_name(args, 2))
            fill(args[0], u)
            fill(args[1], v)
        else:
            fill(args[0], M.getPolygonUV(self, f, k, _set_name(args, 1)))
        return True
    return M.getPolygonUV(self, f, k, *args)


def _m_shells(self, *args):
    if args and isinstance(args[0], arrays._Array):
        n, ids = M.getUvShellsIds(self, _set_name(args, 2))
        fill(args[0], ids)
        fill(args[1], n)
        return True
    return M.getUvShellsIds(self, *args)


def _m_closest(self, p, o=None, space=2, face=None, accel=None):
    if not isinstance(o, math3d._Pt):
        return M.getClosestPoint(self, p, *([] if o is None else [o]))
    at, f = M.getClosestPoint(self, p, space)
    fill(o, at)
    fill(face, f)
    return True


def _m_closestNormal(self, p, o=None, space=2, face=None, accel=None):
    if not isinstance(o, math3d._Vec):
        return M.getClosestNormal(self, p, *([] if o is None else [o]))
    n, f = M.getClosestNormal(self, p, space)
    fill(o, n)
    fill(face, f)
    return True


def _m_closestBoth(self, p, o=None, n=None, space=2, face=None, accel=None):
    if not isinstance(o, math3d._Pt):
        return M.getClosestPointAndNormal(self, p, *([] if o is None else [o]))
    at, v, f = M.getClosestPointAndNormal(self, p, space)
    fill(o, at)
    fill(n, v)
    fill(face, f)
    return True


def _ids(v):
    return None if v is None or isinstance(v, arrays._Array) and not len(v) else v


def _m_closestHit(self, src, direction, *args):
    """(faceIds, triIds, sorted, space, maxParam, both, accel, hitPoint, param, face, tri, bary1, bary2[, tolerance])."""
    if len(args) < 12:
        return M.closestIntersection(self, src, direction, *args)
    faces, tris, _, space, far, both, _, hit, t, f, tri, b1, b2 = args[:13]
    tol = args[13] if len(args) > 13 else 1e-6
    p, param, face, ti, x, y = M.closestIntersection(self, src, direction, space, far, both, _ids(faces), _ids(tris), tolerance=tol)
    if face < 0:
        return False
    for o, v in ((hit, p), (t, param), (f, face), (tri, ti), (b1, x), (b2, y)):
        fill(o, v)
    return True


def _m_allHits(self, src, direction, *args):
    """(faceIds, triIds, sorted, space, maxParam, both, accel, sortHits, points, params, faces, tris, bary1, bary2[, tolerance])."""
    if len(args) < 13:
        return M.allIntersections(self, src, direction, *args)
    faces, tris, _, space, far, both, _, order = args[:8]
    outs = args[8:14]
    tol = args[14] if len(args) > 14 else 1e-6
    got = M.allIntersections(
        self, src, direction, space, far, both, _ids(faces), _ids(tris), sortHits=order, tolerance=1e-6 if tol is None else tol
    )
    for o, v in zip(outs, got):
        fill(o, v)
    return len(got[0]) > 0


def _m_intersect(self, p, d, points, tolerance=1e-10, space=2):
    if not isinstance(points, arrays._Array):
        return M.intersect(self, p, d, points)
    try:
        fill(points, M.intersect(self, p, d, space))
    except RuntimeError:
        return False
    return True


def _m_create(self, *args):
    """create(numVertices, numPolygons, points, counts, connects[, u, v][, parent])."""
    if not isinstance(args[0], int):
        return M.create(self, *args)
    points, counts, connects = args[2:5]
    rest = list(args[5:])
    parent = next((r for r in rest if isinstance(r, nodes.MObject)), None)
    uv = [r for r in rest if isinstance(r, arrays._Array)]
    return M.create(self, points, counts, connects, *(uv if len(uv) == 2 else (None, None)), parent)


make(
    "MFnMesh",
    {
        **_DAG,
        "create": _m_create,
        "getPoints": out(M.getPoints, 0),
        "getPoint": _m_getPoint,
        "getVertices": out(M.getVertices, 0, 0, 1),
        "getPolygonVertices": out(M.getPolygonVertices, 1),
        "getPolygonNormal": out(M.getPolygonNormal, 1),
        "getVertexNormal": _m_vertexNormal,
        "getVertexNormals": out(M.getVertexNormals, 1),
        "getNormals": out(M.getNormals, 0),
        "getNormalIds": out(M.getNormalIds, 0, 0, 1),
        "getFaceNormalIds": out(M.getFaceNormalIds, 1),
        "getFaceVertexNormal": out(M.getFaceVertexNormal, 2),
        "getFaceVertexNormals": out(M.getFaceVertexNormals, 1),
        "getTangents": out(M.getTangents, 0),
        "getBinormals": out(M.getBinormals, 0),
        "getFaceVertexTangent": out(M.getFaceVertexTangent, 2),
        "getFaceVertexTangents": out(M.getFaceVertexTangents, 1),
        "getTriangles": out(M.getTriangles, 0, 0, 1),
        "getTriangleOffsets": out(M.getTriangleOffsets, 0, 0, 1),
        "getPolygonTriangleVertices": out(M.getPolygonTriangleVertices, 2),
        "getEdgeVertices": out(M.getEdgeVertices, 1),
        "getUVs": _m_getUVs,
        "getUV": _m_getUV,
        "getAssignedUVs": out(M.getAssignedUVs, 0, 0, 1),
        "getPolygonUV": _m_polyUV,
        "getPolygonUVid": out(M.getPolygonUVid, 2),
        "getUVSetNames": _strings_out(M.getUVSetNames),
        "getFaceUVSetNames": _strings_out(M.getFaceUVSetNames),
        "getColorSetNames": _strings_out(M.getColorSetNames),
        "getUvShellsIds": _m_shells,
        "getUVAtPoint": lambda self, p, *a: _m_uvAtPoint(self, p, *a),
        "getVertexColors": out(M.getVertexColors, 0),
        "getFaceVertexColors": out(M.getFaceVertexColors, 0),
        "getClosestPoint": _m_closest,
        "getClosestNormal": _m_closestNormal,
        "getClosestPointAndNormal": _m_closestBoth,
        "closestIntersection": _m_closestHit,
        "anyIntersection": _m_closestHit,
        "allIntersections": _m_allHits,
        "intersect": _m_intersect,
        "getConnectedShaders": out(M.getConnectedShaders, 1, 0, 1),
        "getConnectedSetsAndMembers": lambda self, i, sets, members=None, renderable=False: _m_sets(self, i, sets, members, renderable),
    },
)


def _m_sets(self, instance, sets, members, renderable):
    if members is None:
        return M.getConnectedSetsAndMembers(self, instance, sets)
    a, b = M.getConnectedSetsAndMembers(self, instance, renderable)
    fill(sets, a)
    fill(members, b)
    return True


def _m_uvAtPoint(self, p, *args):
    if args and isinstance(args[0], Ptr):
        space = args[1] if len(args) > 1 else 2
        u, v, f = M.getUVAtPoint(self, p, space, _set_name(args, 2))
        fill(args[0], [u, v])
        if len(args) > 3:
            fill(args[3], f)
        return True
    return M.getUVAtPoint(self, p, *args)


make("MPointOnMesh", {"faceIndex": lambda self: self._v[2], "triangleIndex": lambda self: self._v[3],
                      "getPoint": lambda self: self._v[0], "getNormal": lambda self: self._v[1],
                      "getBarycentricCoords": lambda self, u, v: fill(u, self._v[4][0]) or fill(v, self._v[4][1])})  # fmt: skip


def _isect_closest(self, p, target=None, maxDistance=float("inf")):
    if target is None or isinstance(target, (int, float)):
        return mesh.MMeshIntersector.getClosestPoint(self, p, *([] if target is None else [target]))
    try:
        target._assign(mesh.MMeshIntersector.getClosestPoint(self, p, maxDistance))
    except RuntimeError:
        return False
    return True


make("MMeshIntersector", {"getClosestPoint": _isect_closest})


def _setIndex(base):
    def call(self, i, *rest):
        v = base(self, i, *[r for r in rest if not isinstance(r, Ptr)])
        for r in rest:
            if isinstance(r, Ptr):
                fill(r, v if isinstance(v, int) else i)
        return v

    return call


def _it_uv(base, at):
    def call(self, *args):
        args = list(args)
        if len(args) > at and isinstance(args[at], Ptr):
            p = args.pop(at)
            args = [a for a in args if a is not None]
            fill(p, list(base(self, *args)))
            return True
        return base(self, *[a for a in args if a is not None])

    return call


V = mesh.MItMeshVertex
make(
    "MItMeshVertex",
    {
        "setIndex": _setIndex(V.setIndex),
        "getNormal": out(V.getNormal, 0),
        "getNormals": out(V.getNormals, 0),
        "getNormalIndices": out(V.getNormalIndices, 0),
        "getConnectedVertices": out(V.getConnectedVertices, 0, result=_count),
        "getConnectedEdges": out(V.getConnectedEdges, 0, result=_count),
        "getConnectedFaces": out(V.getConnectedFaces, 0, result=_count),
        "numConnectedVertices": out(V.numConnectedVertices, 0),
        "numConnectedEdges": out(V.numConnectedEdges, 0),
        "numConnectedFaces": out(V.numConnectedFaces, 0),
        "getUV": _it_uv(V.getUV, 0),
        "getUVs": out(V.getUVs, 0, 0, 1, 2),
        "getUVIndices": out(V.getUVIndices, 0),
        "getColor": out(V.getColor, 0),
        "getColors": out(V.getColors, 0),
        "getOppositeVertex": lambda self, *a: _opposite(self, *a),
        "vertex": V.currentItem,
    },
)


def _opposite(self, *args):
    if len(args) == 2:
        fill(args[0], V.getOppositeVertex(self, args[1]))
        return True
    return V.getOppositeVertex(self, *args)


E = mesh.MItMeshEdge


def _e_index(self, which=None):
    return E.index(self) if which is None else E.vertexId(self, which)


make(
    "MItMeshEdge",
    {
        "index": _e_index,
        "setIndex": _setIndex(E.setIndex),
        "getConnectedFaces": out(E.getConnectedFaces, 0, result=_count),
        "getConnectedEdges": out(E.getConnectedEdges, 0, result=_count),
        "numConnectedFaces": out(E.numConnectedFaces, 0),
        "numConnectedEdges": out(E.numConnectedEdges, 0),
        "length": out(E.length, 0),
        "getLength": out(E.length, 0),
        "edge": E.currentItem,
    },
)

F = mesh.MItMeshPolygon


def _f_normal(self, *args):
    outs = [a for a in args if isinstance(a, Api)]
    rest = [a for a in args if not isinstance(a, Api)]
    if outs and len(rest) == 1 and args[0] is not outs[0]:
        rest = [rest[0], 2]
    v = F.getNormal(self, *rest)
    if outs:
        fill(outs[0], v)
        return True
    return v


def _f_index(self, *args):
    if args:
        fill(args[0], F.index(self))
    return F.index(self)


def _f_area(self, p=None, space=2):
    if not isinstance(p, Ptr):
        return F.getArea(self, 2 if p is None else p)
    fill(p, F.getArea(self, space))
    return True


def _f_tri(self, k, *args):
    if args and isinstance(args[0], Api):
        pts, ids = F.getTriangle(self, k, args[2] if len(args) > 2 else 2)
        fill(args[0], pts)
        fill(args[1], ids)
        return True
    return F.getTriangle(self, k, *args)


def _f_uvIndex(self, k, *args):
    if args and isinstance(args[0], Ptr):
        fill(args[0], F.getUVIndex(self, k, _set_name(args, len(args) - 1)))
        if len(args) > 2 and isinstance(args[1], Ptr):
            u, v = F.getUV(self, k, _set_name(args, 3))
            fill(args[1], u)
            fill(args[2], v)
        return True
    return F.getUVIndex(self, k, *args)


make(
    "MItMeshPolygon",
    {
        "index": _f_index,
        "setIndex": _setIndex(F.setIndex),
        "getNormal": _f_normal,
        "getNormals": out(F.getNormals, 0),
        "getVertices": out(F.getVertices, 0),
        "getPoints": out(F.getPoints, 0),
        "getEdges": out(F.getEdges, 0),
        "getConnectedFaces": out(F.getConnectedFaces, 0, result=_count),
        "getConnectedEdges": out(F.getConnectedEdges, 0, result=_count),
        "getConnectedVertices": out(F.getConnectedVertices, 0, result=_count),
        "numConnectedFaces": out(F.numConnectedFaces, 0),
        "numConnectedEdges": out(F.numConnectedEdges, 0),
        "numTriangles": out(F.numTriangles, 0),
        "getArea": _f_area,
        "getTriangle": _f_tri,
        "getTriangles": out(F.getTriangles, 0, 0, 1),
        "getUV": _it_uv(F.getUV, 1),
        "getUVs": out(F.getUVs, 0, 0, 1),
        "getUVIndex": _f_uvIndex,
        "getUVArea": out(F.getUVArea, 0),
        "getUVAtPoint": _it_uv(F.getUVAtPoint, 1),
        "getColors": out(F.getColors, 0),
        "getColor": lambda self, *a: _f_color(self, *a),
        "polygon": F.currentItem,
        "zeroArea": F.zeroArea,
    },
)


def _f_color(self, *args):
    if args and isinstance(args[0], math3d.MColor):
        fill(args[0], F.getColor(self, *[a for a in args[1:] if isinstance(a, int)]))
        return True
    return F.getColor(self, *args)


W = mesh.MItMeshFaceVertex


def _fv_vert(self):
    return W.vertexId(self)


make(
    "MItMeshFaceVertex",
    {
        "vertId": _fv_vert,
        "getNormal": out(W.getNormal, 0),
        "getUV": _it_uv(W.getUV, 0),
        "getUVIndex": out(W.getUVIndex, 0),
        "getColor": out(W.getColor, 0),
        "faceVertex": W.currentItem,
        "faceVertId": W.faceVertexId,
    },
)

G = comps.MItGeometry
make("MItGeometry", {"allPositions": out(G.allPositions, 0)})


# Curves

K = curves.MFnNurbsCurve


def _c_closest(self, p, *args, **kw):
    """closestPoint(point[, param pointer[, tolerance[, space]]])."""
    if args and (isinstance(args[0], Ptr) or args[0] is None) or not args and not kw:
        space = args[2] if len(args) > 2 else 2
        at, u = K.closestPoint(self, p, None, 0.001, space)
        if args:
            fill(args[0], u)
        return at
    return K.closestPoint(self, p, *args, **kw)


def _c_param(self, p, *args, **kw):
    if args and isinstance(args[0], Ptr):
        rest = list(args[1:])
        tol = rest.pop(0) if rest and isinstance(rest[0], float) else 0.001
        fill(args[0], K.getParamAtPoint(self, p, tol, rest[0] if rest else 2))
        return True
    return K.getParamAtPoint(self, p, *args, **kw)


def _c_domain(self, a, b):
    lo, hi = K.knotDomain.fget(self)
    fill(a, lo)
    fill(b, hi)
    return True


def _c_derivatives(self, u, p, d, space=2, dd=None):
    v = K.getDerivativesAtParam(self, u, space, dd is not None)
    fill(p, v[0])
    fill(d, v[1])
    if dd is not None:
        fill(dd, v[2])
    return True


make(
    "MFnNurbsCurve",
    {
        **_DAG,
        "create": K.create,
        "getCVs": lambda self, o, space=2: fill(o, K.cvPositions(self, space)),
        "setCVs": lambda self, pts, space=2: K.setCVPositions(self, pts, space),
        "getCV": lambda self, i, p, space=2: fill(p, K.cvPosition(self, i, space)),
        "setCV": lambda self, i, p, space=2: K.setCVPosition(self, i, p, space),
        "getKnots": lambda self, o: fill(o, K.knots(self)),
        "getKnotDomain": _c_domain,
        "getPointAtParam": out(K.getPointAtParam, 1),
        "closestPoint": _c_closest,
        "getParamAtPoint": _c_param,
        "getDerivativesAtParm": _c_derivatives,
    },
)
make("MItCurveCV")


# Skin clusters and deformers

B = comps.MFnGeometryFilter
Z = comps.MFnSkinCluster
_FILTER = {
    **_NODE,
    "deformerSet": lambda self: B.deformerSet.fget(self),
    "getOutputGeometry": out(B.getOutputGeometry, 0),
    "getInputGeometry": out(B.getInputGeometry, 0),
    "getPathAtIndex": out(B.getPathAtIndex, 1),
}
make("MFnGeometryFilter", _FILTER)


def _s_getWeights(self, path, comp, *args):
    """(weights, count), (influence, weights) or (influences, weights)."""
    if args and isinstance(args[0], arrays.MDoubleArray):
        w, n = Z.getWeights(self, path, comp)
        fill(args[0], w)
        if len(args) > 1:
            fill(args[1], n)
        return True
    if len(args) == 2:
        fill(args[1], Z.getWeights(self, path, comp, args[0]))
        return True
    return Z.getWeights(self, path, comp, *args)


def _s_setWeights(self, path, comp, influences, weights, normalize=True, old=None):
    v = Z.setWeights(self, path, comp, influences, weights, normalize, old is not None)
    fill(old, v)
    return True


def _s_affected(self, path, sel, weights):
    s, w = Z.getPointsAffectedByInfluence(self, path)
    fill(sel, s)
    fill(weights, w)
    return True


make(
    "MFnSkinCluster",
    {
        **_FILTER,
        "influenceObjects": out(Z.influenceObjects, 0, result=_count),
        "getWeights": _s_getWeights,
        "setWeights": _s_setWeights,
        "getBlendWeights": out(Z.getBlendWeights, 2),
        "getPointsAffectedByInfluence": _s_affected,
    },
)


# Modifiers and iterators


def _dag_mod_create(self, kind, parent=None):
    return mods.MDagModifier.createNode(self, kind, parent)


make("MDGModifier")
make("MDagModifier", {"createNode": _dag_mod_create})
make("MItDependencyNodes", {"item": iters.MItDependencyNodes.thisNode})
I_ = iters.MItDependencyGraph
make(
    "MItDependencyGraph",
    {
        "currentItem": I_.currentNode,
        "thisPlug": I_.currentPlug,
        "thisNode": lambda self, *a: I_.currentNode(self),
        "getNodePath": out(I_.getNodePath, 0),
        "enablePruningOnFilter": lambda self: self.__dict__.__setitem__("pruningOnFilter", True),
        "disablePruningOnFilter": lambda self: self.__dict__.__setitem__("pruningOnFilter", False),
    },
)
make("MItDag", {"getPath": out(iters.MItDag.getPath, 0), "getAllPaths": out(iters.MItDag.getAllPaths, 0)})
L = iters.MItSelectionList


def _l_dag(self, path=None, comp=None):
    d = L.getDagPath(self)
    if path is None:
        return d
    path._assign(d)
    if comp is not None:
        comp._assign(L.getComponent(self)[1])


make(
    "MItSelectionList",
    {
        "getDagPath": _l_dag,
        "getDependNode": out(L.getDependNode, 0),
        "getPlug": out(L.getPlug, 0),
        "getStrings": _strings_out(L.getStrings),
    },
)
make("MIteratorType")
make("MSpace")
ns1.MFn = consts.MFn


# Animation

X = anim.MFnAnimCurve


def _x_find(self, at, p=None):
    i = X.find(self, at)
    if p is None:
        return i
    if i is not None:
        fill(p, i)
    return i is not None


make(
    "MFnAnimCurve",
    {
        **_NODE,
        "find": _x_find,
        "time": X.input,
        "unitlessInput": X.input,
        "setTime": X.setInput,
        "setUnitlessInput": X.setInput,
        "addKeyframe": X.addKey,
        "numKeyframes": lambda self: X.numKeys.fget(self),
    },
)
make("MAnimControl")
make("MAnimCurveChange")


def _findAnimation(plug, o=None):
    v = anim.MAnimUtil.findAnimation.__func__(ns1.MAnimUtil, plug)
    if o is None:
        return v
    fill(o, v)
    return len(v) > 0


def _findAnimatedPlugs(what, *args):
    outs = [a for a in args if isinstance(a, arrays._Array)]
    v = anim.MAnimUtil.findAnimatedPlugs.__func__(ns1.MAnimUtil, what, *[a for a in args if not isinstance(a, arrays._Array)])
    if outs:
        fill(outs[0], v)
        return len(v) > 0
    return v


make("MAnimUtil", {"findAnimation": staticmethod(_findAnimation), "findAnimatedPlugs": staticmethod(_findAnimatedPlugs)})


# State

Q = state.MGlobal


def _g_active(o=None, ordered=False):
    v = Q.getActiveSelectionList.__func__(ns1.MGlobal, ordered if o is None or isinstance(o, nodes.MSelectionList) else o)
    if not isinstance(o, nodes.MSelectionList):
        return v
    o._items = v._items


def _g_named(name, o=None):
    v = Q.getSelectionListByName.__func__(ns1.MGlobal, name)
    if o is None:
        return v
    o._items = v._items
    return True


def _g_rich(o=None, *rest):
    v = Q.getRichSelection.__func__(ns1.MGlobal)
    if o is None:
        return v
    o._sel = v._sel


def _g_execute(command, *args):
    """executeCommand(command[, result pointer or array][, display[, undo]])."""
    v = Q.executeCommand.__func__(ns1.MGlobal, command)
    for a in args:
        if isinstance(a, (Ptr, arrays._Array, MScriptUtil)):
            fill(a, v)
    return v


def _g_upAxis():
    return Q.upAxis.__func__(ns1.MGlobal)


make(
    "MGlobal",
    {
        "getActiveSelectionList": staticmethod(_g_active),
        "getSelectionListByName": staticmethod(_g_named),
        "getRichSelection": staticmethod(_g_rich),
        "executeCommand": staticmethod(_g_execute),
        "upAxis": staticmethod(_g_upAxis),
        "getFunctionSetList": staticmethod(lambda o, names: names.__setitem__(slice(None), Q.getFunctionSetList.__func__(Q, o))),
    },
)
make("MRichSelection", {"getSelection": out(state.MRichSelection.getSelection, 0), "getSymmetry": out(state.MRichSelection.getSymmetry, 0)})
make("MSelectionMask")
make("MDGContext", {"getTime": out(state.MDGContext.getTime, 0)})
ns1.MDGContext.fsNormal = ns1.MDGContext()
make("MDGContextGuard")


def _ns_list(method):
    def call(*args):
        outs = [a for a in args if isinstance(a, (list, arrays._Array))]
        v = method.__func__(ns1.MNamespace, *[a for a in args if not any(a is o for o in outs)])
        if outs:
            fill(outs[0], v)
            return None
        return v

    return staticmethod(call)


make(
    "MNamespace",
    {
        "getNamespaces": _ns_list(vars(state.MNamespace)["getNamespaces"]),
        "getNamespaceObjects": _ns_list(vars(state.MNamespace)["getNamespaceObjects"]),
    },
)
make("MFileObject")
make("MFileIO", {"getReferences": staticmethod(lambda *a: _references(*a))})


def _references(*args):
    v = state.MFileIO.getReferences()
    for a in args:
        if isinstance(a, list):
            a[:] = v
    return v


# Messages

for _n in (
    "MMessage MEventMessage MConditionMessage MModelMessage MSceneMessage MDGMessage MNodeMessage MTimerMessage MUserEventMessage "
    "MCommandMessage MDagMessage MPolyMessage MLockMessage MContainerMessage MObjectSetMessage MCameraSetMessage MAttributeSpecMessage "
    "MNurbsCurveMessage MPaintMessage"
).split():
    make(_n)


def _checked(token, fn_, data):
    # The callback answers through its first argument; leaving it alone means go ahead.
    answer = Ptr([1])
    messages._call(token, fn_, answer, data)
    return bool(answer.get())


ns1.MSceneMessage._checked = staticmethod(_checked)


def _nodeCallbacks(node, o=None):
    v = messages.MMessage.nodeCallbacks.__func__(ns1.MMessage, node)
    if o is None:
        return v
    fill(o, v)


ns1.MMessage.nodeCallbacks = staticmethod(_nodeCallbacks)

math3d.constants(ns2)
math3d.constants(ns1)

# 1.0 also has every static function as a module function: MQtUtil_mainWindow, MGlobal_displayInfo.
STATICS = {}
for _n, _c in list(vars(ns1).items()):
    if isinstance(_c, type):
        for _k in dir(_c):
            if not _k.startswith("_") and isinstance(next((vars(b)[_k] for b in _c.__mro__ if _k in vars(b)), None), (staticmethod, classmethod)):
                STATICS[f"{_n}_{_k}"] = getattr(_c, _k)


class MCommandResult:
    """What MGlobal.executeCommand returned, typed as MEL typed it."""

    (kInvalid, kInt, kInt64, kIntArray, kInt64Array, kDouble, kDoubleArray, kString, kStringArray, kVector, kVectorArray, kMatrix,
     kMatrixArray) = range(13)

    _KINDS = {"": kInvalid, "int": kInt, "float": kDouble, "string": kString, "vector": kVector, "matrix": kMatrix, "int[]": kIntArray,
              "float[]": kDoubleArray, "string[]": kStringArray, "vector[]": kVectorArray}

    def __init__(self):
        self._value = None
        self._type = ""

    def resultType(self):
        return self._KINDS.get(self._type, self.kInvalid)

    def stringResult(self):
        return "" if self._value is None else str(self._value)

    def getResult(self, out):
        kind = self.resultType()
        if kind == self.kInt:
            ns1.MScriptUtil.setInt(out, int(self._value))
        elif kind == self.kDouble:
            ns1.MScriptUtil.setDouble(out, float(self._value))
        elif kind in (self.kIntArray, self.kDoubleArray, self.kStringArray):
            for v in self._value:
                out.append(v)
        elif kind == self.kVector:
            out.x, out.y, out.z = (float(v) for v in self._value)
        elif kind == self.kVectorArray:
            for v in self._value:
                out.append(ns1.MVector(*v))
        else:
            raise unsupported("MCommandResult.getResult of a matrix")

ns1.MCommandResult = MCommandResult
_execute = ns1.MGlobal.executeCommand


def _execute_command(cls, command, *args):
    """executeCommand(cmd[, result][, display, undo])"""
    result = args[0] if args and not isinstance(args[0], (bool, int)) else None
    if result is None:
        return _execute(command)
    try:
        result._value, result._type = _lila.maya.mel_eval_typed(command)
    except RuntimeError as e:
        mel_error = sys.modules.get("maya._om.messages")
        if mel_error:
            mel_error.MCommandMessage._error(str(e))
        raise
    return None


ns1.MGlobal.executeCommand = classmethod(_execute_command)


class MFnIkJoint(ns1.MFnTransform):
    _type = "kJoint"
    _ns = ns1

    def getOrientation(self, out):
        o = cmds.getAttr(self.fullPathName() + ".jointOrient")[0]
        out._assign(ns1.MEulerRotation(*(math.radians(v) for v in o)))

    def setOrientation(self, rotation):
        e = rotation.asEulerRotation() if hasattr(rotation, "asEulerRotation") else rotation
        cmds.setAttr(self.fullPathName() + ".jointOrient", *(math.degrees(v) for v in (e.x, e.y, e.z)))


ns1.MFnIkJoint = MFnIkJoint
