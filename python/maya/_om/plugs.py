"""MPlug, over getAttr, setAttr and listConnections, with values in the API's units (centimetres, radians, seconds)."""

import re

from .attrs import _WORLD_SPACE, attr_object, info_of
from .consts import MFn
from .core import Api, cmds, strings, unsupported
from .nodes import NodeRef, dead, id_of, make_object, node_ref
from .units import MAngle, MDistance, MTime, angle_ui, distance_ui

_ANGLES = ("doubleAngle", "floatAngle")
_LINEAR = ("doubleLinear", "floatLinear")
# The evaluation context MDGContext.makeCurrent set; None is the current time.
current_context = [None]


def _scalar(v):
    while isinstance(v, (list, tuple)) and len(v) == 1:
        v = v[0]
    return v


class MPlug(Api):
    kAll, kNonDefault, kChanged, kLastAttrSelector = range(4)
    kFreeToChange, kNotFreeToChange, kChildrenNotFreeToChange = range(3)

    def __init__(self, *args):
        self._r, self._segs = None, []
        if len(args) == 1:
            self._r, self._segs = args[0]._r, list(args[0]._segs)
        elif len(args) == 2:
            node, attr = args
            d = attr._p
            if d is None or d.kind != "attr":
                raise ValueError("(kInvalidParameter): The second object is not an attribute")
            self._r = node_ref(node)
            self._segs = chain(self._r, d.long)

    def _make(self, ref, segs, ns=None):
        p = object.__new__((ns or self._ns).MPlug)
        p._r, p._segs = ref, list(segs)
        return p

    def _copy(self, ns=None):
        return self._make(self._r, self._segs, ns)

    def copy(self, other):
        self._r, self._segs = other._r, list(other._segs)
        return self

    def __copy__(self):
        return self._copy()

    def _need(self):
        if self._r is None:
            raise RuntimeError("(kInvalidParameter): The plug is null")
        return self._r

    def _info(self, k=-1):
        i = info_of(self._need(), self._segs[k][0])
        if i is None:
            raise dead()
        return i

    def _attr_path(self, short=False, full=False, instanced=True):
        segs = self._segs
        start = 0
        if not full:
            # A child's name is unique on its node, so only an indexed ancestor has to be spelled out.
            start = next((k for k in range(len(segs) - 1) if segs[k][1] is not None), len(segs) - 1)
        out = []
        for name, index in segs[start:]:
            if short:
                name = info_of(self._r, name).short
            if index is not None and (instanced or name not in _WORLD_SPACE and name not in _WORLD_SHORT):
                name = f"{name}[{index}]"
            out.append(name)
        return ".".join(out)

    def _path(self):
        """The plug as commands take it, unambiguous."""
        return f"{self._need().name(True)}.{self._attr_path()}"

    def _key(self):
        return (self._r.key() if self._r else None, tuple(self._segs))

    def __eq__(self, o):
        if isinstance(o, MPlug):
            return self._key() == o._key()
        if hasattr(o, "_p"):
            return self._r is not None and o._p is not None and o._p.kind == "attr" and self.attribute() == o
        return NotImplemented

    def __ne__(self, o):
        r = self.__eq__(o)
        return r if r is NotImplemented else not r

    def __hash__(self):
        return hash(self._key())

    # Names

    def name(self):
        return f"{self._need().name(False)}.{self._attr_path()}" if self._r else ""

    @property
    def info(self):
        return self.name()

    def partialName(
        self, includeNodeName=False, includeNonMandatoryIndices=False, includeInstancedIndices=False, useAlias=False,
        useFullAttributePath=False, useLongNames=False,
    ):  # fmt: skip
        self._need()
        path = None
        if useAlias:
            path = cmds.aliasAttr(self._path(), query=True) or None
        if path is None:
            path = self._attr_path(not useLongNames, useFullAttributePath, includeInstancedIndices or includeNonMandatoryIndices)
        return f"{self._r.name(False)}.{path}" if includeNodeName else path

    def __str__(self):
        return self.name()

    def __repr__(self):
        return f"<OpenMaya.MPlug {self.name()}>"

    # Structure

    def node(self):
        return make_object(self._ns, self._need())

    def attribute(self):
        self._need()
        return attr_object(self._ns, self._r, self._segs[-1][0])

    def setAttribute(self, obj):
        self._segs = chain(self._need(), obj._p.long)
        return self

    @property
    def isNull(self):
        return self._r is None

    @property
    def isArray(self):
        return self._r is not None and self._segs[-1][1] is None and self._info().multi

    @property
    def isElement(self):
        return self._r is not None and self._segs[-1][1] is not None

    @property
    def isCompound(self):
        return self._r is not None and bool(self._info().children)

    @property
    def isChild(self):
        return self._r is not None and len(self._segs) > 1

    @property
    def isDynamic(self):
        return self._info().user

    def numChildren(self):
        kids = self._info().children
        if not kids:
            raise TypeError("(kFailure): Plug is not a compound")
        return len(kids)

    def child(self, which):
        kids = self._info().children
        if not kids:
            raise TypeError("(kFailure): Plug is not a compound")
        if isinstance(which, int):
            if not 0 <= which < len(kids):
                raise IndexError("(kInvalidParameter): Argument is out of range")
            name = kids[which]
        else:
            name = which._p.long
            if name not in kids:
                raise ValueError("(kInvalidParameter): Not a child of the plug")
        info = info_of(self._r, name)
        if info is None:
            raise dead()
        return self._make(self._r, self._segs + [(info.long, None)])

    def parent(self):
        if len(self._segs) < 2:
            raise TypeError("(kFailure): Plug is not a child")
        return self._make(self._r, self._segs[:-1])

    def array(self):
        if not self.isElement:
            raise TypeError("(kFailure): Plug is not an array element")
        return self._make(self._r, self._segs[:-1] + [(self._segs[-1][0], None)])

    def elementByLogicalIndex(self, i):
        if not self.isArray:
            raise TypeError("(kFailure): Plug is not an array")
        return self._make(self._r, self._segs[:-1] + [(self._segs[-1][0], int(i))])

    def _indices(self):
        if not self.isArray:
            raise TypeError("(kFailure): Plug is not an array")
        return [int(i) for i in strings(cmds.getAttr(self._path(), multiIndices=True))]

    def elementByPhysicalIndex(self, i):
        idx = self._indices()
        if not 0 <= i < len(idx):
            if i == 0 and self._segs[-1][0] in _WORLD_SPACE:
                return self.elementByLogicalIndex(0)
            raise IndexError("(kInvalidParameter): Argument is out of range")
        return self.elementByLogicalIndex(idx[i])

    def getExistingArrayAttributeIndices(self, context=None):
        return self._ns.MIntArray(self._indices())

    def numElements(self):
        return len(self._indices())

    def evaluateNumElements(self, context=None):
        n = len(self._indices())
        return 1 if n == 0 and self._segs[-1][0] in _WORLD_SPACE else n

    def setNumElements(self, n):
        cmds.setAttr(self._path(), size=n)
        return self

    def logicalIndex(self):
        if not self.isElement:
            raise TypeError("(kFailure): Plug is not an array element")
        return self._segs[-1][1]

    def selectAncestorLogicalIndex(self, i, attr=None):
        name = attr._p.long if attr is not None and attr._p is not None else self._segs[-1][0]
        self._segs = [(n, int(i) if n == name else k) for n, k in self._segs]
        return self

    # Connections

    def _connections(self, source, skip):
        """The plugs at the other end of this exact plug's connections."""
        pairs = strings(
            cmds.listConnections(
                self._path(), plugs=True, connections=True, source=source, destination=not source, skipConversionNodes=skip
            )
        )
        out = []
        for mine, other in zip(pairs[::2], pairs[1::2]):
            if plug_named(self._ns, mine)._segs == self._segs:
                p = plug_named(self._ns, other)
                if p.isArray and p._segs[-1][0] in _WORLD_SPACE:
                    p = p.elementByLogicalIndex(0)
                out.append(p)
        return out

    def connectedTo(self, asDst, asSrc):
        out = self._ns.MPlugArray()
        if asDst:
            out._a += self._connections(True, False)
        if asSrc:
            out._a += self._connections(False, False)
        return out

    def _source(self, skip):
        got = self._connections(True, skip)
        return got[0] if got else self._ns.MPlug()

    def source(self):
        return self._source(True)

    def sourceWithConversion(self):
        return self._source(False)

    def destinations(self):
        out = self._ns.MPlugArray()
        out._a += self._connections(False, True)
        return out

    def destinationsWithConversions(self):
        out = self._ns.MPlugArray()
        out._a += self._connections(False, False)
        return out

    @property
    def isSource(self):
        return bool(self._connections(False, False))

    @property
    def isDestination(self):
        return bool(self._connections(True, False))

    @property
    def isNetworked(self):
        return self._r is not None and (self.isConnected or self.isLocked)

    @property
    def isConnected(self):
        return self._r is not None and (self.isDestination or self.isSource)

    def _kids(self):
        if self.isArray:
            return [self.elementByLogicalIndex(i) for i in self._indices()]
        return [self.child(i) for i in range(len(self._info().children))]

    def _touched(self):
        """Connected itself or through anything below it."""
        return bool(strings(cmds.listConnections(self._path(), plugs=True)))

    def numConnectedElements(self):
        return len(self._connected_elements())

    def _connected_elements(self):
        if not self.isArray:
            raise TypeError("(kFailure): Plug is not an array")
        return [p for p in self._kids() if p._touched()]

    def connectionByPhysicalIndex(self, i):
        got = self._connected_elements()
        if not 0 <= i < len(got):
            raise IndexError("(kInvalidParameter): Argument is out of range")
        return got[i]

    def numConnectedChildren(self):
        return sum(p._touched() for p in self._kids())

    # State

    @property
    def isLocked(self):
        return bool(cmds.getAttr(self._path(), lock=True))

    @isLocked.setter
    def isLocked(self, on):
        cmds.setAttr(self._path(), lock=bool(on))

    @property
    def isKeyable(self):
        return bool(cmds.getAttr(self._path(), keyable=True))

    @isKeyable.setter
    def isKeyable(self, on):
        cmds.setAttr(self._path(), keyable=bool(on))

    @property
    def isChannelBox(self):
        return bool(cmds.getAttr(self._path(), channelBox=True))

    @isChannelBox.setter
    def isChannelBox(self, on):
        cmds.setAttr(self._path(), channelBox=bool(on))

    @property
    def isFromReferencedFile(self):
        return bool(cmds.referenceQuery(self._path(), isNodeReferenced=True)) and not self.isDynamic

    def isFreeToChange(self, checkParents=True, checkChildren=True):
        p = self
        while True:
            if p.isLocked or p.isDestination:
                return self.kNotFreeToChange
            if not checkParents or len(p._segs) < 2:
                break
            p = p.parent()
        if checkChildren and not self.isArray and self._info().children:
            for c in self._kids():
                if c.isFreeToChange(False, True) != self.kFreeToChange:
                    return self.kChildrenNotFreeToChange
        return self.kFreeToChange

    def isDefaultValue(self):
        i = self._info()
        if i.children:
            return all(c.isDefaultValue() for c in self._kids())
        want = strings(cmds.attributeQuery(i.long, node=self._r.name(True), listDefault=True))
        have = cmds.getAttr(self._path())
        if isinstance(have, (int, float)) and want:
            return abs(have - want[0]) < 1e-12
        return not have if not want else have == want[0]

    # Values

    def _get(self, context=None, **flags):
        c = context if context is not None else current_context[0]
        if c is not None and not c.isNormal():
            flags["time"] = c.getTime().asUnits(MTime.uiUnit())
        return cmds.getAttr(self._path(), **flags)

    def _number(self, context=None):
        v = _scalar(self._get(context))
        if v is None or isinstance(v, (str, list, tuple)):
            raise RuntimeError("(kFailure): Unexpected Internal Failure")
        t = self._info().type
        if t in _ANGLES:
            return v * angle_ui()
        if t in _LINEAR:
            return v * distance_ui()
        if t == "time":
            return MTime(v, MTime.uiUnit()).asUnits(MTime.kSeconds)
        return v

    def asDouble(self, context=None):
        return float(self._number(context))

    def asFloat(self, context=None):
        return float(self._number(context))

    def asInt(self, context=None):
        return int(self._number(context))

    def asShort(self, context=None):
        return int(self._number(context))

    def asInt64(self, context=None):
        return int(self._number(context))

    def asChar(self, context=None):
        return int(self._number(context))

    def asBool(self, context=None):
        return bool(self._number(context))

    def asString(self, context=None):
        if self._info().type == "enum":
            return str(self._get(context, asString=True))
        v = self._get(context)
        if v is not None and not isinstance(v, str):
            raise RuntimeError("(kFailure): Unexpected Internal Failure")
        return v or ""

    def asMAngle(self, context=None):
        return self._ns.MAngle(self.asDouble(context), MAngle.kRadians)

    def asMDistance(self, context=None):
        return self._ns.MDistance(self.asDouble(context), MDistance.kCentimeters)

    def asMTime(self, context=None):
        v = self._number(context)
        if self._info().type != "time":
            return self._ns.MTime(v, MTime.kSeconds)
        t = self._ns.MTime(v, MTime.kSeconds)
        u = MTime.uiUnit()
        return self._ns.MTime(t.asUnits(u), u)

    def asMObject(self, context=None):
        return value_object(self, context)

    def asMDataHandle(self, context=None):
        raise unsupported("MPlug.asMDataHandle")

    def _set(self, v, **flags):
        cmds.setAttr(self._path(), *(v if isinstance(v, (list, tuple)) and "type" in flags and flags["type"] != "matrix" else (v,)), **flags)
        return self

    def _put(self, v):
        t = self._info().type
        if t in _ANGLES:
            v = v / angle_ui()
        elif t in _LINEAR:
            v = v / distance_ui()
        elif t == "time":
            v = MTime(v, MTime.kSeconds).asUnits(MTime.uiUnit())
        return self._set(v)

    def setDouble(self, v):
        return self._put(float(v))

    def setFloat(self, v):
        return self._put(float(v))

    def setInt(self, v):
        return self._put(int(v))

    def setShort(self, v):
        return self._put(int(v))

    def setInt64(self, v):
        return self._put(int(v))

    def setChar(self, v):
        return self._put(int(v))

    def setBool(self, v):
        return self._put(bool(v))

    def setString(self, v):
        if not isinstance(v, str):
            raise TypeError("a string is required")
        return self._set(v, type="string") if self._info().type != "enum" else self._set(v)

    def setMAngle(self, v):
        return self._put(v.asRadians())

    def setMDistance(self, v):
        return self._put(v.asCentimeters())

    def setMTime(self, v):
        if self._info().type != "time":
            return self._put(v.asUnits(MTime.kSeconds))
        return self._set(v.asUnits(MTime.uiUnit()))

    def setMObject(self, obj):
        set_object(self, obj)
        return self

    def setMDataHandle(self, handle):
        raise unsupported("MPlug.setMDataHandle")

    def setMPxData(self, data):
        raise unsupported("MPlug.setMPxData")


_WORLD_SHORT = frozenset(("wm", "wim", "pm", "pim", "w", "ws", "wp"))


def chain(ref, name):
    """An attribute's segments from its root down, no indices."""
    out = []
    while name:
        i = info_of(ref, name)
        if i is None:
            raise RuntimeError("(kInvalidParameter): Cannot find item of required type")
        out.insert(0, (i.long, None))
        name = i.parent
    return out


_TOKEN = re.compile(r"^([\w:]+)((?:\[-?\d+\])*)$")


def plug_path(ref, path):
    """The segments of "weightList[0].weights[2]"; long, short and alias names."""
    segs = []
    for text in path.split("."):
        m = _TOKEN.match(text)
        if not m:
            raise RuntimeError("(kInvalidParameter): Cannot find item of required type")
        name, index = m.group(1), m.group(2)
        info = info_of(ref, name)
        if info is None:
            alias = strings(cmds.aliasAttr(ref.name(True), query=True)) if not segs else []
            real = dict(zip(alias[::2], alias[1::2])).get(name)
            if real is None:
                raise RuntimeError("(kInvalidParameter): Cannot find item of required type")
            segs = plug_path(ref, real)
            continue
        new = chain(ref, info.long)
        # Indices already given for ancestors carry over.
        for k, (n, i) in enumerate(segs):
            if k < len(new) and new[k][0] == n:
                new[k] = (n, i)
        if index:
            new[-1] = (new[-1][0], int(index.rstrip("]").rsplit("[", 1)[1]))
        segs = new
    return segs


def plug_named(ns, text):
    node, _, path = text.partition(".")
    found = id_of(node)
    if not found:
        raise dead()
    ref = NodeRef(*found)
    p = object.__new__(ns.MPlug)
    p._r, p._segs = ref, plug_path(ref, path)
    return p


_NUMERIC_DATA = {
    "short2": "k2Short", "short3": "k3Short", "long2": "k2Long", "long3": "k3Long", "float2": "k2Float", "float3": "k3Float",
    "double2": "k2Double", "double3": "k3Double", "double4": "k4Double",
}  # fmt: skip


def value_object(plug, context=None):
    """A plug's value as a data object."""
    i, ns = plug._info(), plug._ns
    t = i.data or i.type
    if t in ("matrix", "fltMatrix"):
        v = plug._get(context)
        m = ns.MMatrix()
        if v:
            m._m = [float(x) for x in (v if len(v) == 16 else v[0])]
        return ns.MFnMatrixData().create(m)
    if t == "string":
        return ns.MFnStringData().create(plug._get(context) or "")
    if t in _NUMERIC_DATA:
        fn = ns.MFnNumericData()
        o = fn.create(getattr(fn, _NUMERIC_DATA[t]))
        fn.setData([c._number(context) for c in plug._kids()])
        return o
    if t in ("doubleArray", "floatArray", "Int32Array", "intArray"):
        fn = {"doubleArray": ns.MFnDoubleArrayData, "floatArray": ns.MFnFloatArrayData}.get(t, ns.MFnIntArrayData)()
        return fn.create(plug._get(context) or [])
    if t in ("pointArray", "vectorArray"):
        fn = ns.MFnPointArrayData() if t == "pointArray" else ns.MFnVectorArrayData()
        return fn.create(plug._get(context) or [])
    if t == "stringArray":
        return ns.MFnStringArrayData().create(plug._get(context) or [])
    if t == "componentList":
        return _component_list(plug, context)
    if t == "mesh":
        from .mesh import mesh_data

        return mesh_data(plug)
    if t in ("nurbsCurve", "bezierCurve"):
        from .curves import curve_data

        return curve_data(plug)
    raise unsupported(f"MPlug.asMObject of a {t} attribute")


def _component_list(plug, context):
    from .nodes import Component

    fn = plug._ns.MFnComponentListData()
    o = fn.create()
    kinds = {"vtx": MFn.kMeshVertComponent, "e": MFn.kMeshEdgeComponent, "f": MFn.kMeshPolygonComponent, "cv": MFn.kCurveCVComponent}
    for text in strings(plug._get(context)):
        m = re.match(r"^(\w+)\[(\d+)(?::(\d+))?\]$", text)
        if not m or m.group(1) not in kinds:
            raise unsupported(f"component lists holding '{text}'")
        c = Component(kinds[m.group(1)])
        c.add(range(int(m.group(2)), int(m.group(3) or m.group(2)) + 1))
        fn.add(make_object(plug._ns, c))
    return o


def set_object(plug, obj):
    d = obj._p
    if d is None or d.kind != "data":
        raise RuntimeError("(kInvalidParameter): The object is not data")
    fn, v = d.fn(), d.value
    if fn == "kMatrixData":
        cmds.setAttr(plug._path(), [float(x) for x in v], type="matrix")
    elif fn == "kStringData":
        cmds.setAttr(plug._path(), v, type="string")
    elif fn.startswith(("kData2", "kData3", "kData4")):
        for c, x in zip(plug._kids(), v[1]):
            c._put(x)
    elif fn in ("kDoubleArrayData", "kFloatArrayData", "kIntArrayData"):
        cmds.setAttr(plug._path(), list(v), type="Int32Array" if fn == "kIntArrayData" else "doubleArray")
    elif fn in ("kPointArrayData", "kVectorArrayData"):
        cmds.setAttr(plug._path(), len(v), *[tuple(x) for x in v], type="pointArray" if fn == "kPointArrayData" else "vectorArray")
    elif fn == "kStringArrayData":
        cmds.setAttr(plug._path(), len(v), *v, type="stringArray")
    elif fn == "kComponentListData":
        from .nodes import component_strings

        texts = [t[1:] for c in v for t in component_strings("", c._p)]
        cmds.setAttr(plug._path(), len(texts), *texts, type="componentList")
    elif fn == "kNurbsCurveData" and v is not None:
        from .curves import write_data

        write_data(plug, v)
    elif fn == "kMeshData" and v is not None:
        from .mesh import write_mesh_data

        write_mesh_data(plug, v)
    else:
        raise unsupported(f"MPlug.setMObject with {fn}")

