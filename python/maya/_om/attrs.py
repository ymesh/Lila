"""Attributes and data: what MFn*Attribute and MFn*Data describe, whether on a node already or waiting for addAttribute."""

from .consts import MFn
from .core import Api, cmds, is_number, strings, unsupported
from .math3d import MMatrix, MTransformationMatrix
from .nodes import MObject, MTypeId, NodeRef, dead, make_object
from .units import MAngle, MDistance, MTime, angle_ui, distance_ui


class MFnData(Api):
    (kInvalid, kNumeric, kPlugin, kPluginGeometry, kString, kMatrix, kStringArray, kDoubleArray, kFloatArray, kIntArray, kPointArray,
     kVectorArray, kComponentList, kMesh, kLattice, kNurbsCurve, kNurbsSurface, kSphere, kDynArrayAttrs, kDynSweptGeometry, kSubdSurface,
     kNObject, kNId, kMatrixArray, kAny, kLast, kFalloffFunction, kBezierCurve, kFloatVectorArray, kFloatMatrixArray, kInt64Array,
     kUInt64Array, kUintArray) = range(33)  # fmt: skip

    def __init__(self, obj=None):
        self._obj = None
        if obj is not None:
            self.setObject(obj)

    def setObject(self, obj):
        if not self.hasObj(obj):
            raise ValueError("(kInvalidParameter): Object is incompatible with this method")
        self._obj = obj
        return self

    def hasObj(self, obj):
        return isinstance(obj, MObject) and obj._p is not None and obj._p.kind == "data" and self._accepts(obj._p)

    def _accepts(self, data):
        return True

    def object(self):
        return self._obj

    def type(self):
        return self.kAny if self._obj is None else MFn.kData

    def _make(self, fn, value):
        self._obj = make_object(self._ns, Data(fn, value))
        return self._obj

    @property
    def _d(self):
        if self._obj is None:
            raise RuntimeError("(kFailure): Function set is not attached to an object")
        return self._obj._p


class Data:
    kind = "data"

    def __init__(self, fn, value):
        self._fn, self.value = fn, value

    def fn(self):
        return self._fn

    def fns(self):
        return frozenset((MFn.kBase, MFn.kData, getattr(MFn, self._fn)))

    def alive(self):
        return True

    def key(self):
        return ("data", id(self))


class MFnNumericData(MFnData):
    kInvalid, kBoolean, kByte, kChar, kShort, k2Short, k3Short, kLong, k2Long, k3Long = range(10)
    kInt, k2Int, k3Int = 7, 8, 9
    kInt64, kFloat, k2Float, k3Float, kDouble, k2Double, k3Double, k4Double, kAddr, kLast = range(10, 20)

    def _accepts(self, data):
        return data.fn().startswith(("kData2", "kData3", "kData4", "kNumericData"))

    def create(self, dtype):
        name, n = _DATA_FN[dtype]
        return self._make(name, [dtype, [0] * n])

    def numericType(self):
        return self._d.value[0]

    def getData(self):
        return list(self._d.value[1])

    def setData(self, *values):
        values = list(values[0]) if len(values) == 1 and not is_number(values[0]) else list(values)
        self._d.value[1] = values
        return self


_N = MFnNumericData
_DATA_FN = {
    _N.k2Short: ("kData2Short", 2), _N.k3Short: ("kData3Short", 3), _N.k2Long: ("kData2Long", 2), _N.k3Long: ("kData3Long", 3),
    _N.k2Float: ("kData2Float", 2), _N.k3Float: ("kData3Float", 3), _N.k2Double: ("kData2Double", 2), _N.k3Double: ("kData3Double", 3),
    _N.k4Double: ("kData4Double", 4),
}  # fmt: skip


class _Value(MFnData):
    _fn = ""

    def _accepts(self, data):
        return data.fn() == self._fn

    def create(self, *value):
        return self._make(self._fn, self._cast(*value))


class MFnStringData(_Value):
    _fn = "kStringData"

    def _cast(self, text=""):
        return str(text)

    def string(self):
        return self._d.value

    def set(self, text):
        self._d.value = str(text)
        return self


class MFnMatrixData(_Value):
    _fn = "kMatrixData"

    def _cast(self, m=None):
        if isinstance(m, MTransformationMatrix):
            return m._matrix()
        return list(MMatrix()._m if m is None else m._m if hasattr(m, "_m") else MMatrix(m)._m)

    def matrix(self):
        m = self._ns.MMatrix()
        m._m = list(self._d.value)
        return m

    def transformation(self):
        return self._ns.MTransformationMatrix(self.matrix())

    def isTransformation(self):
        return False

    def set(self, m):
        self._d.value = self._cast(m)
        return self


class _ArrayData(_Value):
    _array = ""

    def _cast(self, values=()):
        return getattr(self._ns, self._array)(values)

    def array(self):
        return self._d.value

    def copyTo(self, out):
        out.copy(self._d.value)
        return out

    def set(self, values):
        self._d.value = self._cast(values)
        return self

    def length(self):
        return len(self._d.value)

    def __len__(self):
        return len(self._d.value)

    def __getitem__(self, i):
        return self._d.value[i]


class MFnDoubleArrayData(_ArrayData):
    _fn, _array = "kDoubleArrayData", "MDoubleArray"


class MFnFloatArrayData(_ArrayData):
    _fn, _array = "kFloatArrayData", "MFloatArray"


class MFnIntArrayData(_ArrayData):
    _fn, _array = "kIntArrayData", "MIntArray"


class MFnUintArrayData(_ArrayData):
    _fn, _array = "kUintArrayData", "MUintArray"


class MFnPointArrayData(_ArrayData):
    _fn, _array = "kPointArrayData", "MPointArray"


class MFnVectorArrayData(_ArrayData):
    _fn, _array = "kVectorArrayData", "MVectorArray"


class MFnMatrixArrayData(_ArrayData):
    _fn, _array = "kMatrixArrayData", "MMatrixArray"


class MFnStringArrayData(_Value):
    _fn = "kStringArrayData"

    def _cast(self, values=()):
        return list(values)

    def array(self):
        return list(self._d.value)

    def set(self, values):
        self._d.value = list(values)
        return self

    def length(self):
        return len(self._d.value)


class MFnComponentListData(_Value):
    _fn = "kComponentListData"

    def _cast(self):
        return []

    def add(self, comp):
        self._d.value.append(comp)
        return self

    def get(self, i):
        return self._d.value[i]

    def has(self, comp):
        return comp in self._d.value

    def remove(self, comp):
        if isinstance(comp, int):
            del self._d.value[comp]
        else:
            self._d.value.remove(comp)
        return self

    def clear(self):
        self._d.value.clear()
        return self

    def length(self):
        return len(self._d.value)


class MFnGeometryData(MFnData):
    def _accepts(self, data):
        return data.fn() in ("kMeshData", "kNurbsCurveData", "kNurbsSurfaceData", "kLatticeData")

    @property
    def matrix(self):
        return self._ns.MMatrix()


class MFnMeshData(MFnGeometryData):
    def _accepts(self, data):
        return data.fn() == "kMeshData"

    def create(self):
        return self._make("kMeshData", None)


class MFnNurbsCurveData(MFnGeometryData):
    def _accepts(self, data):
        return data.fn() == "kNurbsCurveData"

    def create(self):
        return self._make("kNurbsCurveData", None)


class MFnNurbsSurfaceData(MFnGeometryData):
    def _accepts(self, data):
        return data.fn() == "kNurbsSurfaceData"

    def create(self):
        raise unsupported("MFnNurbsSurfaceData.create")


# Attribute types: the command's name, the function set type, and the numeric type.
_TYPES = {
    "bool": ("kNumericAttribute", _N.kBoolean), "byte": ("kNumericAttribute", _N.kByte), "char": ("kNumericAttribute", _N.kChar),
    "short": ("kNumericAttribute", _N.kShort), "long": ("kNumericAttribute", _N.kLong), "float": ("kNumericAttribute", _N.kFloat),
    "double": ("kNumericAttribute", _N.kDouble), "addr": ("kNumericAttribute", _N.kAddr), "int64": ("kNumericAttribute", _N.kInt64),
    "doubleLinear": ("kDoubleLinearAttribute", None), "floatLinear": ("kFloatLinearAttribute", None),
    "doubleAngle": ("kDoubleAngleAttribute", None), "floatAngle": ("kFloatAngleAttribute", None), "time": ("kTimeAttribute", None),
    "enum": ("kEnumAttribute", None), "message": ("kMessageAttribute", None), "fltMatrix": ("kFloatMatrixAttribute", None),
    "short2": ("kAttribute2Short", _N.k2Short), "short3": ("kAttribute3Short", _N.k3Short), "long2": ("kAttribute2Long", _N.k2Long),
    "long3": ("kAttribute3Long", _N.k3Long), "float2": ("kAttribute2Float", _N.k2Float), "float3": ("kAttribute3Float", _N.k3Float),
    "double2": ("kAttribute2Double", _N.k2Double), "double3": ("kAttribute3Double", _N.k3Double),
    "double4": ("kAttribute4Double", _N.k4Double), "compound": ("kCompoundAttribute", None), "TdataCompound": ("kCompoundAttribute", None),
    "generic": ("kGenericAttribute", None), "lightData": ("kLightDataAttribute", None), "reflectance": ("kAttribute3Float", _N.k3Float),
    "spectrum": ("kAttribute3Float", _N.k3Float),
}  # fmt: skip
_DATA = {
    "string": MFnData.kString, "matrix": MFnData.kMatrix, "stringArray": MFnData.kStringArray, "doubleArray": MFnData.kDoubleArray,
    "floatArray": MFnData.kFloatArray, "Int32Array": MFnData.kIntArray, "intArray": MFnData.kIntArray,
    "pointArray": MFnData.kPointArray, "vectorArray": MFnData.kVectorArray, "componentList": MFnData.kComponentList,
    "mesh": MFnData.kMesh, "nurbsCurve": MFnData.kNurbsCurve, "nurbsSurface": MFnData.kNurbsSurface, "lattice": MFnData.kLattice,
    "matrixArray": MFnData.kMatrixArray, "polyFaces": MFnData.kAny, "any": MFnData.kAny,
}  # fmt: skip
_DATA_NAME = {v: k for k, v in reversed(list(_DATA.items()))}
_NUMERIC_NAME = {v[1]: k for k, v in reversed(list(_TYPES.items())) if v[1] is not None and k not in ("reflectance", "spectrum")}


class Info:
    """What the scene says of one attribute of one node."""

    __slots__ = ("long", "short", "type", "data", "multi", "children", "parent", "user")


_static = {}
_info = {}


def _statics(ref):
    """The attributes a node type always has: what may be remembered about them."""
    t = ref.type()
    s = _static.get(t)
    if s is None:
        name = ref.name(True)
        # A multi compound's children are listed as "parent.child".
        own = {a.rsplit(".", 1)[-1] for a in strings(cmds.listAttr(name, userDefined=True))}
        s = _static[t] = frozenset({a.rsplit(".", 1)[-1] for a in strings(cmds.listAttr(name))} - own)
    return s


def info_of(ref, name):
    """Info for an attribute by long or short name; None when the node has none by that name."""
    key = (ref.type(), ref.shape, name)
    i = _info.get(key)
    if i is not None:
        return i
    node = ref.name(True)
    if not cmds.attributeQuery(name, node=node, exists=True):
        return None

    def q(**flag):
        return cmds.attributeQuery(name, node=node, **flag)

    i = Info()
    i.long, i.short = q(longName=True), q(shortName=True)
    i.type = q(attributeType=True)
    i.data = None
    i.multi = bool(q(multi=True))
    i.children = strings(q(listChildren=True))
    parent = strings(q(listParent=True))
    i.parent = parent[0] if parent else None
    i.user = i.long not in _statics(ref)
    if i.type == "typed":
        i.data = cmds.getAttr(f"{node}.{i.long}" + ("[0]" if i.multi else ""), type=True) if not i.parent or not _multi_above(ref, i) else "any"
    if not i.user:
        _info[key] = i
    return i


def _multi_above(ref, i):
    while i.parent:
        i = info_of(ref, i.parent)
        if i.multi:
            return True
    return False


class AttrDef:
    """An attribute object: of a node (owner set), or only described, until addAttribute makes it one's."""

    kind = "attr"

    def __init__(self, owner=None, long=None, fn=None, short=None, **spec):
        self.owner, self.long, self.short, self._fn = owner, long, short, fn
        self.spec = spec
        self.children = []
        self.parent = None

    def info(self):
        i = info_of(self.owner, self.long) if self.owner is not None else None
        if i is None:
            raise dead()
        return i

    def fn(self):
        if self.owner is None:
            return self._fn
        i = self.info()
        if i.type in _TYPES:
            return _TYPES[i.type][0]
        if i.type == "matrix":
            return "kMatrixAttribute" if i.user else "kTypedAttribute"
        return "kTypedAttribute"

    def fns(self):
        n = self.fn()
        out = {MFn.kBase, MFn.kAttribute, getattr(MFn, n)}
        if n in ("kDoubleLinearAttribute", "kFloatLinearAttribute", "kDoubleAngleAttribute", "kFloatAngleAttribute", "kTimeAttribute"):
            out.add(MFn.kUnitAttribute)
        if n.startswith(("kAttribute2", "kAttribute3", "kAttribute4")):
            out |= {MFn.kNumericAttribute, MFn.kCompoundAttribute}
        return frozenset(out)

    def numeric(self):
        if self.owner is None:
            return self.spec.get("numeric", _N.kInvalid)
        t = _TYPES.get(self.info().type)
        return t[1] if t and t[1] is not None else _N.kInvalid

    def data_type(self):
        if self.owner is None:
            return self.spec.get("data", MFnData.kInvalid)
        i = self.info()
        return _DATA.get(i.data or i.type, MFnData.kInvalid)

    def alive(self):
        return self.owner is None or (self.owner.alive() and info_of(self.owner, self.long) is not None)

    def key(self):
        if self.owner is None:
            return ("attrdef", id(self))
        return ("attr", self.owner.type() if not self.info().user else self.owner.key(), self.long)

    # Reading and writing what MFnAttribute shows

    def get(self, flag, default=None):
        if self.owner is None:
            return self.spec.get(flag, default)
        return cmds.attributeQuery(self.long, node=self.owner.name(True), **{flag: True})

    def plug_name(self):
        return f"{self.owner.name(True)}.{self.long}"

    def set(self, flag, value):
        if self.owner is None:
            self.spec[flag] = value
        elif flag in ("keyable", "channelBox"):
            cmds.setAttr(self.plug_name(), **{flag: bool(value)})
        else:
            cmds.addAttr(self.plug_name(), edit=True, **{flag: value})

    # addAttribute

    def flags(self):
        s = self.spec
        out = {"longName": self.long, "shortName": self.short or self.long}
        if "data" in s:
            out["dataType"] = _DATA_NAME.get(s["data"]) or _no_type(s["data"])
        else:
            out["attributeType"] = s["at"]
        for k in ("multi", "hidden", "usedAsColor", "usedAsFilename"):
            if s.get(k):
                out[k] = True
        for k in ("readable", "writable", "storable", "cachedInternally", "indexMatters"):
            if s.get(k) is False and (k != "indexMatters" or s.get("multi")):
                out[k] = False
        if s.get("keyable"):
            out["keyable"] = True
        if s.get("niceName"):
            out["niceName"] = s["niceName"]
        if s.get("enum"):
            out["enumName"] = ":".join(f"{n}={v}" for v, n in sorted(s["enum"].items()))
        if s.get("numeric") or s["at"] in ("double", "enum") or "unit" in s:
            for k in ("defaultValue", "minValue", "maxValue", "softMinValue", "softMaxValue"):
                if s.get(k) is not None and not self.children:
                    # addAttr takes an angle's default in radians, its internal unit, and the rest in the user's.
                    angle = k == "defaultValue" and s.get("unit") == MFnUnitAttribute.kAngle
                    out[k] = s[k] if angle else self.ui(s[k])
        if self.children:
            out["numberOfChildren"] = len(self.children)
        if self.parent is not None:
            out["parent"] = self.parent.long
        for k in ("disconnectBehavior",):
            if s.get(k) not in (None, 2):
                out[k] = s[k]
        return out

    def ui(self, v):
        """An internal value in the user's unit."""
        u = self.spec.get("unit")
        if u == MFnUnitAttribute.kAngle:
            return v / angle_ui()
        if u == MFnUnitAttribute.kDistance:
            return v / distance_ui()
        if u == MFnUnitAttribute.kTime:
            return MTime(v, MTime.kSeconds).asUnits(MTime.uiUnit())
        return v

    def add_to(self, ref):
        """Makes it an attribute of a node."""
        if self.parent is not None:
            raise RuntimeError("(kFailure): Add the compound the attribute belongs to")
        if info_of(ref, self.long) is not None or info_of(ref, self.short or self.long) is not None:
            raise RuntimeError("(kInvalidParameter): The node already has an attribute of that name")
        self._add(ref)
        self._finish(ref)

    def _add(self, ref):
        cmds.addAttr(ref.name(True), **self.flags())
        for c in self.children:
            c._add(ref)

    def _finish(self, ref):
        text = self.spec.get("default_data")
        channel = self.spec.get("channelBox")
        is_text = self.spec.get("data") == MFnData.kString
        self.owner = NodeRef(ref.id, ref.shape)
        self.owner.__dict__.update(ref.__dict__)
        if channel and not self.spec.get("keyable"):
            cmds.setAttr(self.plug_name(), channelBox=True)
        if text and is_text:
            cmds.setAttr(self.plug_name(), text, type="string")
        for c in self.children:
            c._finish(ref)


def _no_type(t):
    raise unsupported(f"MFnTypedAttribute type {t}")


def attr_object(ns, ref, long):
    return make_object(ns, AttrDef(owner=ref, long=long))


class MFnAttribute(Api):
    kDelete, kReset, kNothing = range(3)

    def __init__(self, obj=None):
        self._obj = None
        if obj is not None:
            self.setObject(obj)

    @property
    def _d(self):
        if self._obj is None:
            raise RuntimeError("(kFailure): Function set is not attached to an object")
        return self._obj._p

    def _accepts(self, fns):
        return True

    def hasObj(self, obj):
        o = obj._p if isinstance(obj, MObject) else None
        return o is not None and o.kind == "attr" and self._accepts(o.fns())

    def setObject(self, obj):
        if not self.hasObj(obj):
            raise ValueError("(kInvalidParameter): Object is incompatible with this method")
        self._obj = obj
        return self

    def object(self):
        return self._obj if self._obj is not None else self._ns.MObject()

    def type(self):
        return MFn.kAttribute

    def _new(self, fn, long, short, **spec):
        self._obj = make_object(self._ns, AttrDef(None, long, fn, short, **spec))
        return self._obj

    @property
    def name(self):
        return self._d.info().long if self._d.owner is not None else self._d.long

    @property
    def shortName(self):
        return self._d.info().short if self._d.owner is not None else self._d.short

    @property
    def parent(self):
        d = self._d
        if d.owner is None:
            return make_object(self._ns, d.parent)
        p = d.info().parent
        return attr_object(self._ns, d.owner, p) if p else self._ns.MObject()

    @parent.setter
    def parent(self, obj):
        self._d.parent = obj._p

    @property
    def array(self):
        return self._d.info().multi if self._d.owner is not None else bool(self._d.spec.get("multi"))

    @array.setter
    def array(self, on):
        if self._d.owner is not None:
            raise unsupported("MFnAttribute.array on an added attribute")
        self._d.spec["multi"] = bool(on)

    @property
    def dynamic(self):
        return self._d.owner is not None and self._d.info().user

    @property
    def extension(self):
        return False

    @property
    def niceName(self):
        return self._d.get("niceName") or self.name

    def setNiceNameOverride(self, text):
        self._d.set("niceName", text)
        return self

    @property
    def disconnectBehavior(self):
        return self._d.spec.get("disconnectBehavior", self.kNothing)

    @disconnectBehavior.setter
    def disconnectBehavior(self, v):
        if self._d.owner is not None:
            raise unsupported("MFnAttribute.disconnectBehavior on an added attribute")
        self._d.spec["disconnectBehavior"] = v

    @property
    def worldSpace(self):
        if self._d.owner is None:
            return False
        return self._d.info().long in _WORLD_SPACE

    @property
    def isProxyAttribute(self):
        return False

    def accepts(self, kind, *rest):
        d = self._d
        fn = d.fn()
        if kind in (MFnData.kAny,):
            return True
        if rest or not fn == "kTypedAttribute":
            return d.numeric() == kind
        return d.data_type() == kind

    def acceptsAttribute(self, obj):
        return obj._p.fn() == self._d.fn()

    def pathName(self, *args, **kw):
        out, d = [], self._d
        while d is not None:
            out.insert(0, d.info().long if d.owner is not None else d.long)
            if d.owner is not None:
                p = d.info().parent
                d = AttrDef(owner=d.owner, long=p) if p else None
            else:
                d = d.parent
        return ".".join(out)

    def getAddAttrCmd(self, useLongNames=False):
        """The MEL that adds the attribute."""
        d = self._d
        if d.owner is not None:
            raise unsupported("MFnAttribute.getAddAttrCmd of an added attribute")
        names = [("longName", "ln"), ("shortName", "sn"), ("attributeType", "at"), ("dataType", "dt"), ("niceName", "nn"),
                 ("multi", "m"), ("hidden", "h"), ("keyable", "k"), ("usedAsColor", "uac"), ("readable", "r"), ("writable", "w"),
                 ("storable", "s"), ("indexMatters", "im"), ("cachedInternally", "ci"), ("enumName", "en"), ("defaultValue", "dv"),
                 ("minValue", "min"), ("maxValue", "max"), ("softMinValue", "smn"), ("softMaxValue", "smx"),
                 ("numberOfChildren", "nc"), ("parent", "p")]  # fmt: skip
        flags = d.flags()
        out = ["addAttr"]
        for long, short in names:
            if long in flags:
                v = flags[long]
                text = {True: "true", False: "false"}.get(v) if isinstance(v, bool) else f'"{v}"' if isinstance(v, str) else repr(v)
                out.append(f"-{long if useLongNames else short}" + ("" if v is True and short in ("m", "h", "k", "uac") else f" {text}"))
        return " ".join(out) + ";"


_WORLD_SPACE = frozenset(("worldMatrix", "worldInverseMatrix", "parentMatrix", "parentInverseMatrix", "worldMesh", "worldSpace", "worldPosition"))


def _flag(prop, flag, default):
    def get(self):
        return bool(self._d.get(flag, default))

    def put(self, on):
        self._d.set(flag, bool(on))

    setattr(MFnAttribute, prop, property(get, put))


for _p, _f, _d in (
    ("readable", "readable", True), ("writable", "writable", True), ("storable", "storable", True), ("keyable", "keyable", False),
    ("channelBox", "channelBox", False), ("hidden", "hidden", False), ("connectable", "connectable", True),
    ("usedAsColor", "usedAsColor", False), ("usedAsFilename", "usedAsFilename", False),
):  # fmt: skip
    _flag(_p, _f, _d)


def _quiet(prop, default):
    """A property only a plugin's own evaluation would notice: kept on a description, at its default on a node's attribute."""

    def get(self):
        return self._d.spec.get(prop, default)

    def put(self, v):
        if self._d.owner is not None and v != default:
            raise unsupported(f"MFnAttribute.{prop} on an added attribute")
        self._d.spec[prop] = v

    setattr(MFnAttribute, prop, property(get, put))


for _p, _v in (
    ("cached", True), ("affectsAppearance", False), ("affectsWorldSpace", False), ("indeterminant", False), ("internal", False),
    ("renderSource", False), ("usesArrayDataBuilder", False), ("indexMatters", True),
):  # fmt: skip
    _quiet(_p, _v)


class _Ranged(MFnAttribute):
    """Minimum, maximum and their soft versions."""

    def _in(self, v):
        return v

    def _out(self, v):
        return v

    def _has(self, flag):
        d = self._d
        return d.spec.get(_VALUE[flag]) is not None if d.owner is None else bool(d.get(flag + "Exists"))

    def _get(self, flag):
        d = self._d
        if not self._has(flag):
            raise RuntimeError("(kFailure): The attribute has no such limit")
        if d.owner is None:
            return self._out(d.spec[_VALUE[flag]])
        v = d.get(flag)
        return self._out(self._from_ui(v[0] if isinstance(v, (list, tuple)) else v))

    def _set(self, flag, v):
        d = self._d
        v = self._in(v)
        d.set(_VALUE[flag], v if d.owner is None else self._to_ui(v))
        return self

    def _from_ui(self, v):
        return v

    def _to_ui(self, v):
        return v

    def hasMin(self):
        return self._has("min")

    def hasMax(self):
        return self._has("max")

    def hasSoftMin(self):
        return self._has("softMin")

    def hasSoftMax(self):
        return self._has("softMax")

    def getMin(self):
        return self._get("min")

    def getMax(self):
        return self._get("max")

    def getSoftMin(self):
        return self._get("softMin")

    def getSoftMax(self):
        return self._get("softMax")

    def setMin(self, v):
        return self._set("min", v)

    def setMax(self, v):
        return self._set("max", v)

    def setSoftMin(self, v):
        return self._set("softMin", v)

    def setSoftMax(self, v):
        return self._set("softMax", v)

    @property
    def default(self):
        d = self._d
        if d.owner is None:
            if d.children:
                return tuple(c.spec.get("defaultValue", 0) for c in d.children)
            return self._out(d.spec.get("defaultValue", 0))
        v = strings(d.get("listDefault"))
        if len(v) > 1:
            return tuple(self._out(self._from_ui(x)) for x in v)
        return self._out(self._from_ui(v[0] if v else 0.0))

    @default.setter
    def default(self, v):
        d = self._d
        if d.owner is None and d.children:
            for c, x in zip(d.children, v):
                c.spec["defaultValue"] = x
        else:
            v = self._in(v)
            d.set("defaultValue", v if d.owner is None else self._to_ui(v))


_VALUE = {"min": "minValue", "max": "maxValue", "softMin": "softMinValue", "softMax": "softMaxValue"}


class MFnNumericAttribute(_Ranged):
    def _accepts(self, fns):
        return MFn.kNumericAttribute in fns

    def create(self, long, short, *rest):
        if rest and isinstance(rest[0], MObject):
            kids = [o._p for o in rest]
            kind = kids[0].spec.get("numeric", _N.kDouble)
            n = len(kids)
            multi = {(_N.kDouble, 2): _N.k2Double, (_N.kDouble, 3): _N.k3Double, (_N.kDouble, 4): _N.k4Double,
                     (_N.kFloat, 2): _N.k2Float, (_N.kFloat, 3): _N.k3Float, (_N.kShort, 2): _N.k2Short, (_N.kShort, 3): _N.k3Short,
                     (_N.kLong, 2): _N.k2Long, (_N.kLong, 3): _N.k3Long}.get((kind, n))  # fmt: skip
            if multi is None and kids[0].spec.get("unit") is not None:
                multi = {2: _N.k2Double, 3: _N.k3Double, 4: _N.k4Double}[n]
            if multi is None:
                raise RuntimeError("(kInvalidParameter): Children of that type do not make a numeric attribute")
            return self._compound(long, short, multi, kids)
        kind = rest[0] if rest else _N.kFloat
        default = rest[1] if len(rest) > 1 else 0
        if kind in _DATA_FN:
            base = {_N.k2Short: _N.kShort, _N.k3Short: _N.kShort, _N.k2Long: _N.kLong, _N.k3Long: _N.kLong, _N.k2Float: _N.kFloat,
                    _N.k3Float: _N.kFloat}.get(kind, _N.kDouble)  # fmt: skip
            kids = [self._simple(f"{long}{i}", f"{short}{i}", base, default)._p for i in range(_DATA_FN[kind][1])]
            return self._compound(long, short, kind, kids)
        return self._simple(long, short, kind, default)

    def _simple(self, long, short, kind, default):
        if kind not in _NUMERIC_NAME:
            raise unsupported(f"MFnNumericAttribute type {kind}")
        return self._new("kNumericAttribute", long, short, at=_NUMERIC_NAME[kind], numeric=kind, defaultValue=default)

    def _compound(self, long, short, kind, kids):
        name = _NUMERIC_NAME[kind]
        o = self._new(_TYPES[name][0], long, short, at=name, numeric=kind)
        for k in kids:
            k.parent = o._p
        o._p.children = kids
        return o

    def createPoint(self, long, short):
        kids = [self._simple(f"{long}{a}", f"{short}{a.lower()}", _N.kFloat, 0.0)._p for a in "XYZ"]
        return self._compound(long, short, _N.k3Float, kids)

    def createColor(self, long, short):
        kids = [self._simple(f"{long}{a}", f"{short}{a.lower()}", _N.kFloat, 0.0)._p for a in "RGB"]
        o = self._compound(long, short, _N.k3Float, kids)
        o._p.spec["usedAsColor"] = True
        return o

    def createAddr(self, long, short, default=0):
        return self._simple(long, short, _N.kAddr, default)

    def numericType(self):
        return self._d.numeric()

    def child(self, i):
        return _child(self, i)


def _child(fn, i):
    d = fn._d
    if d.owner is None:
        return make_object(fn._ns, d.children[i])
    return attr_object(fn._ns, d.owner, d.info().children[i])


class MFnUnitAttribute(_Ranged):
    kInvalid, kAngle, kDistance, kTime, kLast = range(5)

    def _accepts(self, fns):
        return MFn.kUnitAttribute in fns

    def create(self, long, short, unit, default=0.0):
        if isinstance(unit, (MAngle, MDistance, MTime)):
            default, unit = unit, {MAngle: 1, MDistance: 2, MTime: 3}[type(unit)._family]
        at, fn = {1: ("doubleAngle", "kDoubleAngleAttribute"), 2: ("doubleLinear", "kDoubleLinearAttribute"),
                  3: ("time", "kTimeAttribute")}[unit]  # fmt: skip
        o = self._new(fn, long, short, at=at, unit=unit, defaultValue=0.0)
        o._p.spec["defaultValue"] = self._in(default)
        return o

    def unitType(self):
        d = self._d
        if d.owner is None:
            return d.spec["unit"]
        fn = d.fn()
        return self.kAngle if "Angle" in fn else self.kDistance if "Linear" in fn else self.kTime

    def _in(self, v):
        return {1: MAngle.asRadians, 2: MDistance.asCentimeters, 3: lambda t: t.asUnits(MTime.kSeconds)}[self.unitType()](v) if hasattr(
            v, "asUnits"
        ) else float(v)

    def _out(self, v):
        u = self.unitType()
        if u == 1:
            return self._ns.MAngle(v, MAngle.kRadians)
        if u == 2:
            return self._ns.MDistance(v, MDistance.kCentimeters)
        return self._ns.MTime(v, MTime.kSeconds)

    def _from_ui(self, v):
        u = self.unitType()
        return v * angle_ui() if u == 1 else v * distance_ui() if u == 2 else MTime(v, MTime.uiUnit()).asUnits(MTime.kSeconds)

    def _to_ui(self, v):
        u = self.unitType()
        return v / angle_ui() if u == 1 else v / distance_ui() if u == 2 else MTime(v, MTime.kSeconds).asUnits(MTime.uiUnit())


class MFnTypedAttribute(MFnAttribute):
    def _accepts(self, fns):
        return MFn.kTypedAttribute in fns

    def create(self, long, short, kind, *rest):
        if isinstance(kind, MTypeId):
            raise unsupported("MFnTypedAttribute.create with a plugin data type")
        default = next((r for r in rest if isinstance(r, MObject) and not r.isNull()), None)
        if kind not in _DATA_NAME:
            raise unsupported(f"MFnTypedAttribute type {kind}")
        value = default._p.value if default is not None else None
        return self._new("kTypedAttribute", long, short, data=kind, at="typed", default_data=value)

    def attrType(self):
        return self._d.data_type()

    @property
    def default(self):
        d = self._d
        if self.attrType() == MFnData.kString:
            return MFnStringData._ns.MFnStringData().create(d.spec.get("default_data") or "")
        return self._ns.MObject()

    @default.setter
    def default(self, obj):
        self._d.spec["default_data"] = obj._p.value if obj is not None and obj._p else None


class MFnMatrixAttribute(MFnAttribute):
    kFloat, kDouble = range(2)

    def _accepts(self, fns):
        return MFn.kMatrixAttribute in fns or MFn.kFloatMatrixAttribute in fns

    def create(self, long, short, kind=1):
        fn, at = ("kMatrixAttribute", "matrix") if kind == 1 else ("kFloatMatrixAttribute", "fltMatrix")
        return self._new(fn, long, short, at=at)

    @property
    def default(self):
        m = self._ns.MMatrix()
        d = self._d
        if d.owner is None and d.spec.get("default_matrix"):
            m._m = list(d.spec["default_matrix"])
        return m

    @default.setter
    def default(self, m):
        if not MMatrix(m).isEquivalent(MMatrix()):
            raise unsupported("MFnMatrixAttribute.default other than identity")


class MFnMessageAttribute(MFnAttribute):
    def _accepts(self, fns):
        return MFn.kMessageAttribute in fns

    def create(self, long, short):
        return self._new("kMessageAttribute", long, short, at="message")


class MFnGenericAttribute(MFnAttribute):
    def _accepts(self, fns):
        return MFn.kGenericAttribute in fns

    def create(self, long, short):
        raise unsupported("MFnGenericAttribute.create")


class MFnLightDataAttribute(MFnAttribute):
    def _accepts(self, fns):
        return MFn.kLightDataAttribute in fns

    def create(self, *args):
        raise unsupported("MFnLightDataAttribute.create")


class MFnEnumAttribute(_Ranged):
    def _accepts(self, fns):
        return MFn.kEnumAttribute in fns

    def create(self, long, short, default=0):
        return self._new("kEnumAttribute", long, short, at="enum", enum={}, defaultValue=default)

    def _fields(self):
        d = self._d
        if d.owner is None:
            return d.spec["enum"]
        out, at = {}, 0
        for f in ":".join(strings(d.get("listEnum"))).split(":"):
            n, eq, v = f.partition("=")
            at = int(v) if eq else at
            if n:
                out[at] = n
            at += 1
        return out

    def addField(self, name, value):
        d = self._d
        fields = dict(self._fields())
        fields[value] = name
        if d.owner is None:
            d.spec["enum"] = fields
        else:
            d.set("enumName", ":".join(f"{n}={v}" for v, n in sorted(fields.items())))
        return self

    def fieldName(self, value):
        f = self._fields()
        if value not in f:
            raise RuntimeError("(kInvalidParameter): Argument is out of range")
        return f[value]

    def fieldValue(self, name):
        for v, n in self._fields().items():
            if n == name:
                return v
        raise RuntimeError("(kInvalidParameter): The enum has no such field")

    def getMin(self):
        return min(self._fields(), default=0)

    def getMax(self):
        return max(self._fields(), default=0)

    def hasMin(self):
        return bool(self._fields())

    def hasMax(self):
        return bool(self._fields())

    @property
    def default(self):
        d = self._d
        if d.owner is None:
            return int(d.spec["defaultValue"])
        v = strings(d.get("listDefault"))
        return int(v[0]) if v else 0

    @default.setter
    def default(self, v):
        if isinstance(v, str):
            v = self.fieldValue(v)
        self._d.set("defaultValue", int(v))

    def defaultName(self):
        return self.fieldName(self.default)


class MFnCompoundAttribute(MFnAttribute):
    def _accepts(self, fns):
        return MFn.kCompoundAttribute in fns

    def create(self, long, short):
        return self._new("kCompoundAttribute", long, short, at="compound")

    def addChild(self, obj):
        d = self._d
        if d.owner is not None:
            raise unsupported("MFnCompoundAttribute.addChild on an added attribute")
        obj._p.parent = d
        d.children.append(obj._p)
        return self

    def removeChild(self, obj):
        d = self._d
        d.children = [c for c in d.children if c is not obj._p]
        obj._p.parent = None
        return self

    def numChildren(self):
        d = self._d
        return len(d.children) if d.owner is None else len(d.info().children)

    def child(self, i):
        if not 0 <= i < self.numChildren():
            raise IndexError("(kInvalidParameter): Argument is out of range")
        return _child(self, i)

    def getAddAttrCmds(self, useLongNames=False):
        def each(d):
            yield d
            for c in d.children:
                yield from each(c)

        out = []
        for d in each(self._d):
            fn = self._ns.MFnAttribute()
            fn._obj = make_object(self._ns, d)
            out.append(fn.getAddAttrCmd(useLongNames))
        return out
