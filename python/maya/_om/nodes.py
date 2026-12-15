"""Object handles: MObject, its handles and ids, DAG paths and selection lists. An MObject holds a node's id, never its name."""

import re

from .consts import MFn, fn_name, node_fn, node_fns, type_id
from .core import Api, cmds, has_prim, ns1, prim, strings, unsupported
from .math3d import _inverse

_chains = {}


def dead():
    return RuntimeError("(kInvalidParameter): Object does not exist")


def id_of(name):
    """(id, is_shape) of a name, or None when it names nothing or several things."""
    found = prim("id")(name)
    return None if not found or not found[0] else (int(found[0]), bool(found[1]))


def chain_of(name, type_name):
    c = _chains.get(type_name)
    if c is None:
        c = _chains[type_name] = strings(cmds.nodeType(name, inherited=True))
    return c


def scene_serial():
    return prim("scene_serial")() if has_prim("scene_serial") else 0


class NodeRef:
    """A node by id. Modifiers re-point a ref when they make its node again, so handles given out stay good."""

    kind = "node"

    def __init__(self, id, shape):
        self.id, self.shape, self._type = id, bool(shape), None
        self._scene = scene_serial()

    def _name(self, full):
        # An opened file can bring back ids already handed out: an id is only good in the scene it came from.
        return prim("name")(self.id, self.shape, full) if self._scene == scene_serial() else ""

    def name(self, full=False):
        n = self._name(full)
        if not n:
            raise dead()
        return n

    def alive(self):
        return bool(self._name(False))

    def type(self):
        if self._type is None:
            name = self.name(True)
            self._type = cmds.nodeType(name)
            chain_of(name, self._type)
        return self._type

    def chain(self):
        t = self.type()
        return _chains[t]

    def fn(self):
        return node_fn(self.type(), self.chain())

    def fns(self):
        return node_fns(self.type(), self.chain())

    def key(self):
        return ("node", self.id, self.shape, self._scene)


def ref_of(name):
    found = id_of(name)
    if not found:
        raise dead()
    return NodeRef(*found)


class WorldRef:
    kind = "world"

    def name(self, full=False):
        return "" if full else "world"

    def alive(self):
        return True

    def type(self):
        return "dagNode"

    def fn(self):
        return "kWorld"

    def fns(self):
        return frozenset((MFn.kBase, MFn.kNamedObject, MFn.kDependencyNode, MFn.kDagNode, MFn.kWorld))

    def key(self):
        return ("world",)


class DeformerSetRef:
    """The set of what a deformer deforms. Lila has none: it stands for one, with all of each shape as its members."""

    kind = "set"

    def __init__(self, deformer):
        self.deformer = deformer

    def name(self, full=False):
        return self.deformer.name(False) + "Set"

    def alive(self):
        return self.deformer.alive()

    def type(self):
        return "objectSet"

    def fn(self):
        return "kSet"

    def fns(self):
        return frozenset((MFn.kBase, MFn.kNamedObject, MFn.kDependencyNode, MFn.kSet, MFn.kObjectSet, MFn.kEntity))

    def key(self):
        return ("set", self.deformer.key())

    def members(self, ns):
        """A selection list of each deformed shape with all its points."""
        out = ns.MSelectionList()
        for id, shape in prim("skin_geometry")(self.deformer.id):
            ref = NodeRef(id, shape)
            if MFn.kMesh in ref.fns():
                import _lila

                c = Component(MFn.kMeshVertComponent)
                c.complete = int(_lila.mesh_counts(_lila.node_full_path(id))[0])
            elif MFn.kNurbsCurve in ref.fns():
                c = Component(MFn.kCurveCVComponent)
                c.complete = len(prim("curve_get")(id)[2])
            else:
                raise unsupported(f"the deformer set of a {ref.type()}")
            out._items.append(_Item(ref, None, c))
        return out


class Component:
    """Elements of a geometry: ints, or tuples for two and three index kinds. `complete` is the size when it is all of it."""

    kind = "comp"

    def __init__(self, fn):
        self._fn = fn
        self.elements = []
        self.complete = None
        self.weights = {}

    def fn(self):
        return fn_name(self._fn)

    def width(self):
        if self._fn in (MFn.kMeshVtxFaceComponent, MFn.kMeshFaceVertComponent, MFn.kSurfaceCVComponent):
            return 2
        return 3 if self._fn == MFn.kLatticeComponent else 1

    def fns(self):
        base = {1: MFn.kSingleIndexedComponent, 2: MFn.kDoubleIndexedComponent, 3: MFn.kTripleIndexedComponent}[self.width()]
        return frozenset((MFn.kBase, MFn.kComponent, base, self._fn))

    def alive(self):
        return True

    def key(self):
        return ("comp", id(self))

    def items(self):
        if self.complete is None:
            return self.elements
        if isinstance(self.complete, int):
            return range(self.complete)
        out = [()]
        for n in self.complete:
            out = [e + (i,) for e in out for i in range(n)]
        return out

    def add(self, items):
        """Adds elements, keeping them unique and in ascending order as Maya does."""
        have = set(self.items())
        self.complete = None
        have.update(items)
        self.elements = sorted(have)


_COMP = {
    "vtx": MFn.kMeshVertComponent, "e": MFn.kMeshEdgeComponent, "f": MFn.kMeshPolygonComponent, "map": MFn.kMeshMapComponent,
    "vtxFace": MFn.kMeshVtxFaceComponent, "cv": MFn.kCurveCVComponent, "ep": MFn.kCurveEPComponent, "pt": MFn.kLatticeComponent,
}  # fmt: skip
_PREFIX = {v: k for k, v in _COMP.items()}
_PREFIX[MFn.kSurfaceCVComponent] = "cv"


def runs(values):
    """Consecutive ints as (first, last) pairs."""
    out = []
    for v in values:
        if out and out[-1][1] == v - 1:
            out[-1][1] = v
        else:
            out.append([v, v])
    return out


def component_strings(node, comp):
    """A component as names: "pCube1.vtx[0:3]"."""
    prefix = _PREFIX.get(comp._fn)
    if prefix is None:
        raise unsupported(f"components of type {comp.fn()}")

    def span(a, b):
        return f"[{a}]" if a == b else f"[{a}:{b}]"

    if comp.width() == 1:
        return [f"{node}.{prefix}{span(a, b)}" for a, b in runs(comp.items())]
    if comp._fn == MFn.kSurfaceCVComponent:
        return [f"{node}.{prefix}[{u}][{v}]" for u, v in comp.items()]
    return [f"{node}.{prefix}" + "".join(f"[{i}]" for i in e) for e in comp.items()]


def component_of(name, part, ref):
    """The component "vtx[0:3]" of a shape, None when `part` is an attribute."""
    m = re.match(r"^(\w+)((?:\[[^\]]*\])+)$", part)
    if not m or m.group(1) not in _COMP:
        return None
    kind = _COMP[m.group(1)]
    if m.group(1) == "cv" and MFn.kNurbsSurface in ref.fns():
        kind = MFn.kSurfaceCVComponent
    if m.group(1) == "pt" and MFn.kLattice not in ref.fns():
        kind = MFn.kMeshVertComponent
    c = Component(kind)
    texts = strings(cmds.ls(f"{name}.{part}", flatten=True))
    if not texts:
        raise dead()
    items = []
    for t in texts:
        nums = [int(x) for x in re.findall(r"\[(\d+)\]", t.rsplit(".", 1)[1])]
        items.append(nums[0] if c.width() == 1 else tuple(nums[: c.width()]))
    c.add(items)
    if part == f"{m.group(1)}[*]" and c.width() == 1:
        c.complete = len(c.elements)
    return c


class MTypeId(Api):
    def __init__(self, *args):
        if not args:
            self._id = 0
        elif isinstance(args[0], MTypeId):
            self._id = args[0]._id
        elif len(args) == 2:
            self._id = (args[0] << 8) | args[1]
        else:
            self._id = int(args[0])

    def id(self):
        return self._id

    def __eq__(self, o):
        if isinstance(o, MTypeId):
            return self._id == o._id
        return self._id == o if isinstance(o, int) else NotImplemented

    def __ne__(self, o):
        r = self.__eq__(o)
        return r if r is NotImplemented else not r

    def __hash__(self):
        return hash(self._id)

    def __repr__(self):
        return f"maya.api.OpenMaya.MTypeId(0x{self._id:x})"

    def __str__(self):
        return hex(self._id)


class MUuid(Api):
    def __init__(self, value=None):
        if isinstance(value, MUuid):
            self._u = value._u
        elif isinstance(value, (bytes, bytearray)):
            h = bytes(value).hex().upper()
            self._u = f"{h[:8]}-{h[8:12]}-{h[12:16]}-{h[16:20]}-{h[20:]}"
        else:
            self._u = value.upper() if value else "00000000-0000-0000-0000-000000000000"

    def asString(self):
        return self._u

    def valid(self):
        return bool(re.fullmatch(r"[0-9A-F]{8}(-[0-9A-F]{4}){3}-[0-9A-F]{12}", self._u)) and self._u.strip("0-") != ""

    def generate(self):
        import uuid

        self._u = str(uuid.uuid4()).upper()
        return self

    def copy(self, other):
        self._u = other._u
        return self

    def get(self):
        return bytes.fromhex(self._u.replace("-", ""))

    def __eq__(self, o):
        if isinstance(o, MUuid):
            return self._u == o._u
        return self._u == o.upper() if isinstance(o, str) else NotImplemented

    def __ne__(self, o):
        r = self.__eq__(o)
        return r if r is NotImplemented else not r

    def __lt__(self, o):
        return self._u < o._u

    def __hash__(self):
        return hash(self._u)

    def __str__(self):
        return self._u

    def __repr__(self):
        return f"maya.api.OpenMaya.MUuid('{self._u}')"


class MObject(Api):
    """A node, an attribute, a component or data, by identity. _p holds which; None is the null object."""

    def __init__(self, other=None):
        self._p = other._p if other is not None else None

    def _of(self, payload):
        o = object.__new__(self._ns.MObject)
        o._p = payload
        return o

    @property
    def apiTypeStr(self):
        return self._p.fn() if self._p else "kInvalid"

    def apiType(self):
        return getattr(MFn, self._p.fn()) if self._p else MFn.kInvalid

    def hasFn(self, fn):
        if not self._p:
            return fn == MFn.kInvalid
        return fn == getattr(MFn, self._p.fn()) or fn in self._p.fns()

    def isNull(self):
        return self._p is None

    def __eq__(self, o):
        if not isinstance(o, MObject):
            return NotImplemented
        if self._p is None or o._p is None:
            return self._p is o._p
        return self._p.key() == o._p.key()

    def __ne__(self, o):
        r = self.__eq__(o)
        return r if r is NotImplemented else not r

    def __hash__(self):
        return hash(self._p.key()) if self._p else 0

    def __repr__(self):
        return f"<OpenMaya.MObject {self.apiTypeStr}>"


MObject.kNullObj = MObject()


def make_object(ns, payload):
    o = object.__new__(ns.MObject)
    o._p = payload
    return o


def null(ns):
    return make_object(ns, None)


def node_object(ns, name):
    """The MObject a name means. Raises as Maya does when there is none."""
    found = id_of(name)
    if not found:
        names = strings(cmds.ls(name, long=True))
        found = id_of(names[0]) if len(names) == 1 else None
        if not found:
            raise dead()
    return make_object(ns, NodeRef(*found))


def node_ref(obj):
    """The NodeRef in an MObject or an MDagPath, or the one a name means."""
    if isinstance(obj, str):
        found = id_of(obj)
        if not found:
            raise dead()
        return NodeRef(*found)
    p = obj._r if isinstance(obj, MDagPath) else getattr(obj, "_p", None)
    if p is None or p.kind not in ("node", "world", "set"):
        raise ValueError("(kInvalidParameter): Object is incompatible with this method")
    return p


class MObjectHandle(Api):
    def __init__(self, obj=None):
        self._o = obj._o if isinstance(obj, MObjectHandle) else MObject(obj)

    def assign(self, obj):
        self._o = MObject(obj._o if isinstance(obj, MObjectHandle) else obj)
        return self

    def object(self):
        if not self.isAlive():
            raise RuntimeError("(kInvalidParameter): Object is no longer valid")
        return make_object(self._ns, self._o._p)

    def objectRef(self):
        return self.object()

    def isAlive(self):
        return self._o._p is not None and self._o._p.alive()

    def isValid(self):
        return self.isAlive()

    def hashCode(self):
        p = self._o._p
        if p is None:
            return 0
        if p.kind == "node":
            return (p.id * 2 + p.shape + (p._scene << 20)) & 0xFFFFFFFF
        return hash(p.key()) & 0xFFFFFFFF

    def __eq__(self, o):
        if isinstance(o, MObjectHandle):
            return self._o == o._o
        return self._o == o if isinstance(o, MObject) else NotImplemented

    def __ne__(self, o):
        r = self.__eq__(o)
        return r if r is NotImplemented else not r

    def __hash__(self):
        return self.hashCode()


class MDagPath(Api):
    """A path to a DAG node. _r is the node (None when the path is invalid); _path is kept only for an instance's other paths."""

    kTransform, kNonTransform = 0, 1

    def __init__(self, other=None):
        self._r = self._path = None
        if other is not None:
            self._r, self._path = other._r, other._path

    def _make(self, ref, path=None):
        d = object.__new__(self._ns.MDagPath)
        d._r, d._path = ref, path
        return d

    @classmethod
    def _named(cls, ns, path):
        return dag_path(ns, path)

    def _need(self):
        if self._r is None:
            raise RuntimeError("(kInvalidParameter): The path is invalid")
        return self._r

    def _full(self):
        r = self._need()
        if r.kind == "world":
            return ""
        return self._path or r.name(True)

    def _ui_name(self):
        return self._path or self._need().name(True)

    @classmethod
    def getAPathTo(cls, obj):
        ref = node_ref(obj)
        if MFn.kDagNode not in ref.fns():
            raise RuntimeError("(kInvalidParameter): Object is not a DAG node")
        d = object.__new__(cls._ns.MDagPath)
        d._r, d._path = ref, None
        return d

    @classmethod
    def getAllPathsTo(cls, obj):
        ref = node_ref(obj)
        out = cls._ns.MDagPathArray()
        if ref.kind == "world":
            out.append(cls.getAPathTo(obj))
            return out
        for p in strings(cmds.ls(ref.name(True), allPaths=True, long=True)):
            out.append(dag_path(cls._ns, p))
        return out

    def isValid(self):
        return self._r is not None and self._r.alive()

    def set(self, other):
        self._r, self._path = other._r, other._path
        return self

    def node(self):
        return make_object(self._ns, self._need())

    def transform(self):
        d = self._make(self._r, self._path)
        while MFn.kTransform not in d._need().fns():
            if d.length() == 0:
                raise RuntimeError("(kInvalidParameter): No transform on the path")
            d.pop()
        return d.node()

    def apiType(self):
        return getattr(MFn, self._r.fn()) if self._r else MFn.kInvalid

    def hasFn(self, fn):
        return self._r is not None and MObject.hasFn(make_object(self._ns, self._r), fn)

    def fullPathName(self):
        return self._full()

    def partialPathName(self):
        r = self._need()
        if self._path:
            return strings(cmds.ls(self._path))[0]
        return "" if r.kind == "world" else r.name(False)

    def length(self):
        return self._full().count("|")

    def pathCount(self):
        self._need()
        return 1

    def child(self, i):
        kids = self._kids()
        if not 0 <= i < len(kids):
            raise IndexError("(kInvalidParameter): Argument is out of range")
        return make_object(self._ns, ref_of(kids[i]))

    def _kids(self):
        full = self._full()
        if not full:
            return strings(cmds.ls(assemblies=True, long=True))
        return strings(cmds.listRelatives(full, children=True, fullPath=True))

    def childCount(self):
        return len(self._kids())

    def _shapes(self):
        r = self._need()
        if r.kind == "world" or MFn.kShape in r.fns():
            return []
        return strings(cmds.listRelatives(self._full(), shapes=True, fullPath=True))

    def numberOfShapesDirectlyBelow(self):
        return len(self._shapes())

    def extendToShape(self, i=None):
        if MFn.kShape in self._need().fns():
            return self
        shapes = self._shapes()
        if not shapes or (i is None and len(shapes) > 1):
            raise RuntimeError("(kInvalidParameter): Object is incompatible with this method")
        return self._go(shapes, 0 if i is None else i)

    def extendToShapeDirectlyBelow(self, i):
        return self._go(self._shapes(), i)

    def _go(self, shapes, i):
        if not 0 <= i < len(shapes):
            raise RuntimeError("(kInvalidParameter): Argument is out of range")
        return self.set(dag_path(self._ns, shapes[i]))

    def push(self, obj):
        self.set(dag_path(self._ns, f"{self._full()}|{node_ref(obj).name(False).rsplit('|', 1)[-1]}"))
        return self

    def pop(self, count=1):
        full = self._full()
        for _ in range(count):
            if not full:
                raise RuntimeError("(kInvalidParameter): The path has no parent")
            full = full.rsplit("|", 1)[0]
        return self.set(dag_path(self._ns, full))

    def getPath(self, *args):
        return self._make(self._r, self._path)

    def instanceNumber(self):
        if not self._path:
            return 0
        return strings(cmds.ls(self._need().name(True), allPaths=True, long=True)).index(self._path)

    def isInstanced(self):
        r = self._need()
        return r.kind == "node" and len(strings(cmds.ls(r.name(True), allPaths=True, long=True))) > 1

    def isVisible(self):
        full = self._full()
        while full:
            if not cmds.getAttr(full + ".visibility"):
                return False
            full = full.rsplit("|", 1)[0]
        return True

    def isTemplated(self):
        full = self._full()
        return bool(full) and bool(cmds.getAttr(full + ".template"))

    def _matrix(self, attr):
        full = self._full()
        m = self._ns.MMatrix()
        if full:
            m._m = [float(v) for v in cmds.getAttr(f"{full}.{attr}[{self.instanceNumber()}]")]
        return m

    def inclusiveMatrix(self):
        return self._matrix("worldMatrix")

    def exclusiveMatrix(self):
        if not self._full():
            return self._ns.MMatrix()
        return self._make(self._r, self._path).pop()._matrix("worldMatrix")

    def inclusiveMatrixInverse(self):
        m = self.inclusiveMatrix()
        m._m = _inverse(m._m)
        return m

    def exclusiveMatrixInverse(self):
        m = self.exclusiveMatrix()
        m._m = _inverse(m._m)
        return m

    def __eq__(self, o):
        if not isinstance(o, MDagPath):
            return NotImplemented
        if self._r is None or o._r is None:
            return self._r is o._r
        return self._r.key() == o._r.key() and self._path == o._path

    def __ne__(self, o):
        r = self.__eq__(o)
        return r if r is NotImplemented else not r

    def __hash__(self):
        return hash((self._r.key() if self._r else None, self._path))

    def __copy__(self):
        return self._make(self._r, self._path)

    def __str__(self):
        return self.partialPathName() if self.isValid() else ""

    def __repr__(self):
        return f"<OpenMaya.MDagPath {self}>"


WORLD = WorldRef()


def dag_path(ns, path):
    """The MDagPath of a full path; "" is the world's."""
    d = object.__new__(ns.MDagPath)
    d._path = None
    if not path:
        d._r = WORLD
        return d
    found = id_of(path)
    if not found:
        raise dead()
    d._r = NodeRef(*found)
    if path.startswith("|") and d._r.name(True) != path:
        d._path = path
    return d


class _Item:
    def __init__(self, ref, path=None, comp=None, plug=None):
        self.ref, self.path, self.comp, self.plug = ref, path, comp, plug

    def key(self):
        return (self.ref.key(), self.path, self.plug and self.plug._attr_path())

    def texts(self, full=False):
        if self.plug is not None:
            return [self.plug.name()]
        if self.comp is not None:
            base = self.path or (self.ref.name(False))
            return component_strings(base, self.comp)
        if self.path:
            return [strings(cmds.ls(self.path))[0]]
        return [self.ref.name(False)]


class MSelectionList(Api):
    kMergeNormal, kXORWithList, kRemoveFromList = range(3)

    def __init__(self, other=None):
        self._items = list(other._items) if other is not None else []

    def _as_items(self, item, children=False):
        if isinstance(item, str):
            return self._named(item)
        if isinstance(item, MUuid):
            names = strings(cmds.ls(item.asString(), long=True))
            if not names:
                raise dead()
            return [i for n in names for i in self._named(n)]
        if isinstance(item, MDagPath):
            return [_Item(item._need(), item._path)]
        if isinstance(item, self._plug_class()):
            return [_Item(item._need(), plug=item)]
        if isinstance(item, MObject):
            return [_Item(node_ref(item))]
        if isinstance(item, tuple) and len(item) == 2:
            path, obj = item
            return [_Item(path._need(), path._path, obj._p if obj is not None else None)]
        raise TypeError(f"cannot add {type(item).__name__} to a selection list")

    @staticmethod
    def _plug_class():
        from .plugs import MPlug

        return MPlug

    def _named(self, text):
        node, _, part = text.partition(".")
        if not part:
            if not any(c in text for c in "*?["):
                found = id_of(text)
                if found:
                    ref = NodeRef(*found)
                    return [_Item(ref, text if text.startswith("|") and ref.name(True) != text else None)]
            names = strings(cmds.ls(text, long=True))
            if not names:
                raise dead()
            return [i for n in names for i in self._one(n)]
        found = id_of(node)
        if not found:
            names = strings(cmds.ls(text, long=True))
            if not names or any(id_of(n.partition(".")[0]) is None for n in names):
                raise dead()
            return [i for n in names for i in self._one(n)]
        return self._one(text)

    def _one(self, text):
        node, _, part = text.partition(".")
        found = id_of(node)
        if not found:
            raise dead()
        ref = NodeRef(*found)
        path = node if node.startswith("|") and ref.name(True) != node else None
        if not part:
            return [_Item(ref, path)]
        comp = component_of(node, part, ref)
        if comp is not None:
            if MFn.kTransform in ref.fns():
                shape = MDagPath._make(self._ns.MDagPath(), ref, path).extendToShapeDirectlyBelow(0)
                ref, path = shape._r, shape._path
            return [_Item(ref, path, comp)]
        from .plugs import plug_named

        return [_Item(ref, plug=plug_named(self._ns, text))]

    def add(self, item, flag=False):
        merge = flag and not isinstance(item, str)
        for i in self._as_items(item):
            same = next((x for x in self._items if x.key() == i.key()), None) if merge or i.comp is not None and flag else None
            if same is None:
                self._items.append(i)
            elif same.comp is not None and i.comp is not None and same.comp._fn == i.comp._fn:
                same.comp.add(i.comp.items())
        return self

    def _at(self, i):
        if not 0 <= i < len(self._items):
            raise IndexError("(kInvalidParameter): Argument is out of range")
        return self._items[i]

    def length(self):
        return len(self._items)

    def __len__(self):
        return len(self._items)

    def isEmpty(self):
        return not self._items

    def clear(self):
        self._items = []
        return self

    def copy(self, other):
        self._items = list(other._items)
        return self

    def remove(self, i):
        self._at(i)
        del self._items[i]
        return self

    def replace(self, i, item):
        self._at(i)
        self._items[i : i + 1] = self._as_items(item)
        return self

    def getDependNode(self, i):
        return make_object(self._ns, self._at(i).ref)

    def getDagPath(self, i):
        item = self._at(i)
        if item.plug is not None or MFn.kDagNode not in item.ref.fns():
            raise (RuntimeError if self._ns is ns1 else TypeError)("item is not a DAG path")
        return MDagPath._make(self._ns.MDagPath(), item.ref, item.path)

    def getComponent(self, i):
        return self.getDagPath(i), make_object(self._ns, self._at(i).comp)

    def getPlug(self, i):
        item = self._at(i)
        if item.plug is None:
            raise (RuntimeError if self._ns is ns1 else TypeError)("item is not a plug")
        return item.plug._copy(self._ns)

    def getSelectionStrings(self, i=None):
        items = self._items if i is None else [self._at(i)]
        return tuple(t for item in items for t in item.texts())

    def _find(self, item):
        want = self._as_items(item)[0]
        for x in self._items:
            if x.key() != want.key():
                continue
            if want.comp is None:
                if x.comp is None:
                    return x, True
            elif x.comp is not None and x.comp._fn == want.comp._fn:
                have, need = set(x.comp.items()), set(want.comp.items())
                if have & need:
                    return x, need <= have
        return None, False

    def hasItem(self, item):
        return self._find(item)[1]

    def hasItemPartly(self, *item):
        return self._find(item[0] if len(item) == 1 else tuple(item))[0] is not None

    def merge(self, *args):
        """Another list, or a path and component, by a merge strategy."""
        args = list(args)
        strategy = args.pop() if isinstance(args[-1], int) else 0
        items = args[0]._items if isinstance(args[0], MSelectionList) else self._as_items(args[0] if len(args) == 1 else tuple(args))
        for i in items:
            same = [x for x in self._items if x.key() == i.key() and (x.comp is None) == (i.comp is None)]
            same = [x for x in same if x.comp is None or x.comp._fn == i.comp._fn]
            if not same:
                if strategy != 2:
                    self._items.append(i)
                continue
            x = same[0]
            if i.comp is None:
                if strategy != 0:
                    self._items.remove(x)
                continue
            a, b = set(x.comp.items()), set(i.comp.items())
            out = a | b if strategy == 0 else a ^ b if strategy == 1 else a - b
            c = Component(x.comp._fn)
            c.add(out)
            self._items[self._items.index(x)] = _Item(x.ref, x.path, c)
            if not out:
                self._items = [y for y in self._items if y.comp is not c]
        return self

    def toggle(self, path, component):
        return self.merge(path, component, 1)

    def intersect(self, other, expandToLeaf=False):
        keep = []
        for x in self._items:
            for y in other._items:
                if x.key() != y.key():
                    continue
                if x.comp is None and y.comp is None:
                    keep.append(x)
                    break
                if x.comp is not None and y.comp is not None and x.comp._fn == y.comp._fn:
                    both = set(x.comp.items()) & set(y.comp.items())
                    if both:
                        c = Component(x.comp._fn)
                        c.add(both)
                        keep.append(_Item(x.ref, x.path, c))
                        break
        self._items = keep
        return self

    def __str__(self):
        return str(self.getSelectionStrings())

    def _select(self, mode="replace"):
        texts = []
        for i in self._items:
            texts += i.texts()
        if texts:
            cmds.select(texts, noExpand=True, **{mode: True})
        elif mode == "replace":
            cmds.select(clear=True)


def type_id_of(ref):
    t = ref.type()
    v = type_id(t)
    if v is None:
        raise unsupported(f"MFnDependencyNode.typeId of {t}")
    return v
