"""Function sets for nodes: MFnDependencyNode, MFnDagNode, MFnTransform, MFnSet, MFnCamera, MFnReference and MFnContainerNode."""

import math

from .attrs import attr_object, info_of
from .consts import MFn
from .core import Api, cmds, prim, strings, unsupported
from .math3d import MEulerRotation, MQuaternion, MTransformationMatrix, MVector, _point_row, _quat_mul, _rotate_row
from .nodes import (
    DeformerSetRef,
    MDagPath,
    MObject,
    MTypeId,
    MUuid,
    NodeRef,
    WorldRef,
    dag_path,
    id_of,
    make_object,
    node_object,
    node_ref,
    null,
    ref_of,
    type_id_of,
)
from .plugs import chain, plug_path
from .units import angle_ui, distance_ui


class MFnBase(Api):
    _type = "kBase"

    def __init__(self, obj=None):
        self._obj = None
        if obj is not None:
            self.setObject(obj)

    def type(self):
        return getattr(MFn, self._type)

    def hasObj(self, obj):
        if isinstance(obj, int):
            return obj == self.type() or obj in (MFn.kBase,)
        o = obj.node() if isinstance(obj, MDagPath) else obj
        return isinstance(o, MObject) and o.hasFn(self.type())

    def setObject(self, obj):
        if not self.hasObj(obj):
            raise ValueError("(kInvalidParameter): Object is incompatible with this method")
        self._obj = obj
        return self

    def object(self):
        if self._obj is None:
            return null(self._ns)
        return make_object(self._ns, (self._obj.node() if isinstance(self._obj, MDagPath) else self._obj)._p)


class MFnDependencyNode(MFnBase):
    _type = "kDependencyNode"
    kLocalDynamicAttr, kNormalAttr, kExtensionAttr, kInvalidAttr = 1, 2, 3, 4
    kTimerOff, kTimerOn, kTimerUninitialized = 0, 1, 2

    def __init__(self, obj=None):
        self._r = None
        super().__init__(obj)

    def setObject(self, obj):
        if not self.hasObj(obj):
            raise ValueError("(kInvalidParameter): Object is incompatible with this method")
        self._r = node_ref(obj)
        return self

    def object(self):
        return make_object(self._ns, self._need())

    @property
    def _ref(self):
        return self._need()

    def _need(self):
        if self._r is None:
            raise RuntimeError("(kFailure): Function set is not attached to an object")
        return self._r

    def _cmd(self):
        """The node as commands take it."""
        return self._need().name(True)

    def _at(self, attr):
        return f"{self._cmd()}.{attr}"

    def name(self):
        r = self._need()
        return r.name(False).rsplit("|", 1)[-1]

    def absoluteName(self):
        return ":" + self.name().lstrip(":")

    def uniqueName(self):
        return self._need().name(False)

    def setName(self, name, createNamespace=False):
        r = self._need()
        if createNamespace and ":" in name:
            space = name.rsplit(":", 1)[0]
            if not cmds.namespace(exists=":" + space.lstrip(":")):
                cmds.namespace(addNamespace=":" + space.lstrip(":"))
        cmds.rename(r.name(True), name)
        return self.name()

    def hasUniqueName(self):
        return "|" not in self._need().name(False)

    @property
    def namespace(self):
        n = self.name()
        return n.rsplit(":", 1)[0] if ":" in n else ""

    @property
    def typeName(self):
        r = self._need()
        return r.type()

    @property
    def typeId(self):
        return self._ns.MTypeId(type_id_of(self._need()))

    @property
    def isLocked(self):
        return bool(strings(cmds.lockNode(self._cmd(), query=True, lock=True))[0])

    @isLocked.setter
    def isLocked(self, on):
        cmds.lockNode(self._cmd(), lock=bool(on))

    @property
    def isFromReferencedFile(self):
        return bool(cmds.referenceQuery(self._cmd(), isNodeReferenced=True))

    @property
    def isShared(self):
        return bool(strings(cmds.ls(self._cmd(), shared=True)))

    @property
    def isDefaultNode(self):
        return self._need().kind == "node" and self._need().id < 0

    @property
    def pluginName(self):
        return ""

    def userNode(self):
        return None

    def uuid(self):
        return self._ns.MUuid(prim("uuid")(self._need().id, self._need().shape))

    def setUuid(self, value):
        prim("set_uuid")(self._need().id, self._need().shape, str(MUuid(value)))
        return self

    def setDoNotWrite(self, on):
        prim("set_transient")(self._need().id, bool(on))

    def canBeWritten(self):
        return not prim("transient")(self._need().id)

    def create(self, kind, name=None):
        if isinstance(kind, (MTypeId, int)):
            kind = _type_named(kind)
        flags = {"skipSelect": True}
        if name:
            flags["name"] = name
        self._r = ref_of(cmds.createNode(kind, **flags))
        return self.object()

    @classmethod
    def classification(cls, type_name):
        return ":".join(strings(cmds.getClassification(type_name)))

    # Attributes

    def attributeCount(self):
        return len(strings(cmds.listAttr(self._cmd())))

    def attribute(self, which):
        r = self._need()
        if isinstance(which, int):
            names = strings(cmds.listAttr(self._cmd()))
            if not 0 <= which < len(names):
                raise IndexError("(kInvalidParameter): Argument is out of range")
            which = names[which].rsplit(".", 1)[-1]
        i = info_of(r, which)
        return attr_object(self._ns, r, i.long) if i is not None else null(self._ns)

    def reorderedAttribute(self, i):
        return self.attribute(i)

    def attributeClass(self, attr):
        i = info_of(self._need(), attr if isinstance(attr, str) else attr._p.long)
        return self.kInvalidAttr if i is None else self.kLocalDynamicAttr if i.user else self.kNormalAttr

    def hasAttribute(self, name):
        return info_of(self._need(), name) is not None

    def findPlug(self, which, wantNetworkedPlug=True):
        r = self._need()
        p = object.__new__(self._ns.MPlug)
        p._r = r
        p._segs = plug_path(r, which) if isinstance(which, str) else chain(r, which._p.long)
        return p

    def addAttribute(self, obj, kind=1):
        obj._p.add_to(self._need())
        return self

    def removeAttribute(self, obj, kind=1):
        cmds.deleteAttr(self._at(obj._p.long))
        return self

    def getConnections(self):
        out = self._ns.MPlugArray()
        pairs = strings(cmds.listConnections(self._cmd(), plugs=True, connections=True))
        seen = set()
        for mine in pairs[::2]:
            if mine not in seen:
                seen.add(mine)
                out.append(self.findPlug(mine.split(".", 1)[1], True))
        return out

    def getAliasList(self):
        a = strings(cmds.aliasAttr(self._cmd(), query=True))
        return list(zip(a[::2], a[1::2]))

    def getAliasAttr(self, force=False):
        return self.attribute("aliasList")

    def findAlias(self, alias):
        real = dict(self.getAliasList()).get(alias)
        return null(self._ns) if real is None else self.findPlug(real, True).attribute()

    def plugsAlias(self, plug):
        return cmds.aliasAttr(plug._path(), query=True) or ""

    def setAlias(self, alias, name, plug, add=True):
        if add:
            cmds.aliasAttr(alias, plug._path())
        else:
            cmds.aliasAttr(plug._path(), remove=True)
        return True

    def getAffectedAttributes(self, attr):
        return self._affects(attr, False)

    def getAffectedByAttributes(self, attr):
        return self._affects(attr, True)

    def _affects(self, attr, by):
        out = self._ns.MObjectArray()
        for n in strings(cmds.affects(attr._p.long, self._cmd(), by=by)):
            out.append(self.attribute(n))
        return out


def _type_named(type_id):
    from .consts import TYPE_IDS
    from .consts import type_id as number

    want = type_id.id() if isinstance(type_id, MTypeId) else type_id
    for n in TYPE_IDS:
        if number(n) == want:
            return n
    raise unsupported(f"node type id 0x{want:x}")


def _box_of(ns, path):
    """The box of what is below a DAG node, in its own space."""
    box = ns.MBoundingBox()
    d = dag_path(ns, path)
    if MFn.kShape in d._r.fns():
        u = distance_ui()
        for a in ("boundingBoxMin", "boundingBoxMax"):
            box._grow([c * u for c in cmds.getAttr(f"{path}.{a}")[0]])
        return box
    for kid in strings(cmds.listRelatives(path, children=True, fullPath=True)):
        ref = ref_of(kid)
        if MFn.kShape in ref.fns():
            if ref.fn() not in ("kMesh", "kNurbsCurve", "kBezierCurve", "kNurbsSurface", "kLocator", "kLattice"):
                continue
            if cmds.getAttr(kid + ".intermediateObject"):
                continue
            box.expand(_box_of(ns, kid))
        else:
            b = _box_of(ns, kid)
            m = ns.MMatrix()
            m._m = [float(v) for v in cmds.getAttr(kid + ".matrix")]
            box.expand(b.transformUsing(m))
    return box


class MFnDagNode(MFnDependencyNode):
    _type = "kDagNode"
    kNextPos = 0xFF

    def __init__(self, obj=None):
        self._path = None
        super().__init__(obj)

    def setObject(self, obj):
        super().setObject(obj)
        self._path = obj._path if isinstance(obj, MDagPath) else None
        self._dag = isinstance(obj, MDagPath)
        return self

    def _cmd(self):
        return self._path or self._need().name(True)

    def create(self, kind, name=None, parent=None):
        if isinstance(kind, (MTypeId, int)):
            kind = _type_named(kind)
        flags = {"skipSelect": True}
        if name:
            flags["name"] = name
        over = None if parent is None or parent.isNull() else node_ref(parent)
        if isinstance(over, NodeRef):
            flags["parent"] = over.name(True)
        ref = ref_of(cmds.createNode(kind, **flags))
        if over is None and MFn.kShape in ref.fns():
            top = strings(cmds.listRelatives(ref.name(True), parent=True, fullPath=True))
            ref = ref_of(top[0])
            if name:
                cmds.rename(ref.name(True), name)
        self._r, self._path, self._dag = ref, None, False
        return self.object()

    def fullPathName(self):
        return self._cmd()

    def partialPathName(self):
        return self._ns.MDagPath._named(self._ns, self._cmd()).partialPathName()

    def dagPath(self):
        if not self.__dict__.get("_dag"):
            raise RuntimeError("(kFailure): Function set is not attached to a DAG path")
        return self.getPath()

    def getPath(self):
        return dag_path(self._ns, self._cmd())

    def getAllPaths(self):
        return self._ns.MDagPath.getAllPathsTo(self.object())

    def dagRoot(self):
        return make_object(self._ns, WorldRef())

    def model(self):
        return self.dagRoot()

    @property
    def inModel(self):
        return True

    def _kids(self):
        return self.getPath()._kids()

    def childCount(self):
        return len(self._kids())

    def child(self, i):
        return self.getPath().child(i)

    def parentCount(self):
        if isinstance(self._need(), WorldRef):
            return 0
        return max(1, len(self._parents()))

    def _parents(self):
        out = []
        for p in strings(cmds.ls(self._need().name(True), allPaths=True, long=True)):
            up = p.rsplit("|", 1)[0]
            if up not in out:
                out.append(up)
        return out

    def parent(self, i):
        ups = self._parents()
        if not 0 <= i < len(ups):
            raise IndexError("(kInvalidParameter): Argument is out of range")
        return make_object(self._ns, WorldRef()) if not ups[i] else node_object(self._ns, ups[i])

    def hasChild(self, obj):
        key = node_ref(obj).key()
        return any(ref_of(k).key() == key for k in self._kids())

    def hasParent(self, obj):
        other = make_object(self._ns, node_ref(obj))
        return any(self.parent(i) == other for i in range(self.parentCount()))

    def isChildOf(self, obj):
        other = node_ref(obj)
        if isinstance(other, WorldRef):
            return True
        return self._cmd().startswith(other.name(True) + "|")

    def isParentOf(self, obj):
        return node_ref(obj).name(True).startswith(self._cmd() + "|")

    def addChild(self, obj, index=kNextPos, keepExistingParents=False):
        child = node_ref(obj).name(True)
        if MFn.kShape in node_ref(obj).fns():
            flags = {"addObject": True} if keepExistingParents else {}
            cmds.parent(child, self._cmd(), shape=True, relative=True, **flags)
        elif keepExistingParents:
            cmds.parent(child, self._cmd(), relative=True, addObject=True)
        else:
            cmds.parent(child, self._cmd(), relative=True)
        if index != self.kNextPos:
            kids = [ref_of(k).key() for k in self._kids()]
            at = kids.index(node_ref(obj).key())
            if at != index:
                cmds.reorder(node_ref(obj).name(True), relative=index - at)
        return self

    def removeChild(self, obj):
        cmds.parent(node_ref(obj).name(True), world=True, relative=True)
        return self

    def removeChildAt(self, i):
        return self.removeChild(self.child(i))

    def duplicate(self, instance=False, instanceLeaf=False):
        new = strings(cmds.instance(self._cmd()) if instance or instanceLeaf else cmds.duplicate(self._cmd()))
        return node_object(self._ns, new[0])

    def instanceCount(self, total=True):
        return len(strings(cmds.ls(self._need().name(True), allPaths=True, long=True)))

    def isInstanced(self, indirect=True):
        return self.instanceCount(indirect) > 1

    def isInstancedAttribute(self, attr):
        return attr._p.long in ("worldMatrix", "worldInverseMatrix", "parentMatrix", "parentInverseMatrix", "instObjGroups")

    @property
    def isInstanceable(self):
        return True

    @property
    def isIntermediateObject(self):
        r = self._need()
        if isinstance(r, WorldRef) or info_of(r, "intermediateObject") is None:
            return False
        return bool(cmds.getAttr(self._at("intermediateObject")))

    @isIntermediateObject.setter
    def isIntermediateObject(self, on):
        cmds.setAttr(self._at("intermediateObject"), bool(on))

    @property
    def inUnderWorld(self):
        return False

    @property
    def boundingBox(self):
        return _box_of(self._ns, self._cmd())

    def transformationMatrix(self):
        m = self._ns.MMatrix()
        if MFn.kTransform in self._need().fns():
            m._m = [float(v) for v in cmds.getAttr(self._at("matrix"))]
        return m


class MFnTransform(MFnDagNode):
    _type = "kTransform"
    (kScaleMinX, kScaleMaxX, kScaleMinY, kScaleMaxY, kScaleMinZ, kScaleMaxZ, kShearMinXY, kShearMaxXY, kShearMinXZ, kShearMaxXZ,
     kShearMinYZ, kShearMaxYZ, kRotateMinX, kRotateMaxX, kRotateMinY, kRotateMaxY, kRotateMinZ, kRotateMaxZ, kTranslateMinX,
     kTranslateMaxX, kTranslateMinY, kTranslateMaxY, kTranslateMinZ, kTranslateMaxZ) = range(24)  # fmt: skip
    kRotMatrix = 0

    def create(self, parent=None, name=None):
        return super().create("transform", name, parent)

    def _triple(self, attr, scale=1.0):
        return [c * scale for c in cmds.getAttr(self._at(attr))[0]]

    def _write(self, attr, values, scale=1.0):
        cmds.setAttr(self._at(attr), *[float(v) / scale for v in values])

    def _joint(self):
        return MFn.kJoint in self._need().fns()

    def _order(self):
        return _ORDER_ENUM[int(cmds.getAttr(self._at("rotateOrder")))]

    def _euler(self, attr="rotate", order=None):
        e = self._ns.MEulerRotation()
        e._set(self._triple(attr, angle_ui()))
        e.order = self._order() if order is None else order
        return e

    def _orient(self):
        """A joint's orient, as a quaternion; identity for other transforms."""
        return self._euler("jointOrient", 0)._quat() if self._joint() else (0.0, 0.0, 0.0, 1.0)

    def _exclusive(self):
        if not self.__dict__.get("_dag"):
            raise RuntimeError("(kInvalidParameter): World space needs the function set attached to a DAG path")
        return self.getPath().exclusiveMatrix()

    def transformation(self):
        t = self._ns.MTransformationMatrix()
        if self._joint():
            t = self._ns.MTransformationMatrix(self.transformationMatrix())
            t.reorderRotation(self._order() + 1)
            return t
        u = distance_ui()
        t._t = self._triple("translate", u)
        t._s = self._triple("scale")
        t._sh = self._triple("shear")
        t._e, t._order = self._triple("rotate", angle_ui()), self._order()
        ra = self._euler("rotateAxis", 0)
        t._ro = list(ra._quat()) if any(ra._get()) else [0.0, 0.0, 0.0, 1.0]
        t._sp, t._spt = self._triple("scalePivot", u), self._triple("scalePivotTranslate", u)
        t._rp, t._rpt = self._triple("rotatePivot", u), self._triple("rotatePivotTranslate", u)
        return t

    def setTransformation(self, t):
        u = distance_ui()
        if not isinstance(t, MTransformationMatrix):
            t = MTransformationMatrix(t)
        self._write("translate", t._t, u)
        if self._joint():
            q = _quat_mul(t._quat(), _conj(self._orient()))
            e = MQuaternion(*q).asEulerRotation().reorder(self._order())
            self._write("rotate", e._get(), angle_ui())
        else:
            e = MEulerRotation(*t._e, t._order).reorder(self._order())
            self._write("rotate", e._get(), angle_ui())
            for a, v in (("rotatePivot", t._rp), ("rotatePivotTranslate", t._rpt), ("scalePivot", t._sp), ("scalePivotTranslate", t._spt)):
                if any(abs(x - y) > 1e-12 for x, y in zip(self._triple(a, u), v)):
                    self._write(a, v, u)
            ra = MQuaternion(*t._ro).asEulerRotation()
            if any(abs(x - y) > 1e-12 for x, y in zip(self._triple("rotateAxis", angle_ui()), ra._get())):
                self._write("rotateAxis", ra._get(), angle_ui())
        self._write("scale", t._s)
        if any(abs(a - b) > 1e-15 for a, b in zip(self._triple("shear"), t._sh)):
            self._write("shear", t._sh)
        return self

    def set(self, t):
        return self.setTransformation(t)

    def translation(self, space):
        t = self._triple("translate", distance_ui())
        if space == 4:
            return self._ns.MVector(*_point_row(t + [1.0], self._exclusive()._m)[:3])
        if space == 2:
            return self.transformation().translation(2)
        return self._ns.MVector(*t)

    def setTranslation(self, v, space):
        v = [float(c) for c in list(v)[:3]]
        if space == 4:
            v = _point_row(v + [1.0], self._exclusive().inverse()._m)[:3]
        elif space == 2:
            v = self.transformation()._vector_in(v, 2)
        self._write("translate", v, distance_ui())
        return self

    def translateBy(self, v, space):
        v = list(v)[:3]
        if space == 4:
            v = _rotate_row(v, self._exclusive().inverse()._m)
        elif space == 2:
            v = self.transformation()._vector_in(v, 2)
        t = self._triple("translate", distance_ui())
        self._write("translate", [a + b for a, b in zip(t, v)], distance_ui())
        return self

    def rotation(self, space=1, asQuaternion=False):
        if space == 4:
            if not asQuaternion:
                raise ValueError("(kInvalidParameter): World space rotation is a quaternion")
            return self._ns.MTransformationMatrix(self._world()).rotation(True)
        e = self._euler()
        return e.asQuaternion() if asQuaternion else e

    def _world(self):
        self._exclusive()
        return self.getPath().inclusiveMatrix()

    def setRotation(self, r, space=1):
        if isinstance(r, MQuaternion):
            q = tuple(r)
            if space == 4:
                parent = MTransformationMatrix(self._exclusive())._quat()
                q = _quat_mul(_quat_mul(q, _conj(parent)), _conj(self._orient()))
                q = _quat_mul(_conj(self._euler("rotateAxis", 0)._quat()), q)
            e = MQuaternion(*q).asEulerRotation().reorder(self._order())
            self._write("rotate", e._get(), angle_ui())
            return self
        if space == 4:
            return self.setRotation(r.asQuaternion(), space)
        if r.order != self._order():
            # The rotation keeps its own order, as Maya's does.
            cmds.setAttr(self._at("rotateOrder"), _ORDER_ENUM.index(r.order))
        self._write("rotate", r._get(), angle_ui())
        return self

    def rotateBy(self, r, space):
        q = tuple(r) if isinstance(r, MQuaternion) else r._quat()
        mine = self._euler()._quat()
        if space == 4:
            world = tuple(self.rotation(4, True))
            return self.setRotation(MQuaternion(*_quat_mul(world, q)), 4)
        q = _quat_mul(q, mine) if space == 2 else _quat_mul(mine, q)
        return self.setRotation(MQuaternion(*q), 1)

    def rotationComponents(self, space=1, asQuaternion=False):
        if asQuaternion:
            return list(self.rotation(space, True))
        e = self.rotation(space)
        return e._get() + [e.order + 1]

    def setRotationComponents(self, values, space=1, asQuaternion=False):
        v = list(values)
        if asQuaternion:
            return self.setRotation(MQuaternion(*v[:4]), space)
        return self.setRotation(MEulerRotation(v[0], v[1], v[2], int(v[3]) - 1 if len(v) > 3 else self._order()), space)

    def rotationOrder(self):
        return self._order() + 1

    def setRotationOrder(self, order, reorder):
        e = self._euler()
        cmds.setAttr(self._at("rotateOrder"), _ORDER_ENUM.index(order - 1))
        if reorder:
            self._write("rotate", e.reorder(order - 1)._get(), angle_ui())
        return self

    def rotateOrientation(self, space):
        return self._euler("rotateAxis", 0).asQuaternion()

    def setRotateOrientation(self, q, space, balance):
        if balance:
            raise unsupported("MFnTransform.setRotateOrientation with balance")
        self._write("rotateAxis", q.asEulerRotation()._get(), angle_ui())
        return self

    def scale(self):
        return self._triple("scale")

    def setScale(self, s):
        self._write("scale", s)
        return self

    def scaleBy(self, s):
        return self.setScale([a * b for a, b in zip(self.scale(), s)])

    def shear(self):
        return self._triple("shear")

    def setShear(self, s):
        self._write("shear", s)
        return self

    def shearBy(self, s):
        return self.setShear([a + b for a, b in zip(self.shear(), s)])

    def _pivot_of(self, attr, space):
        p = self._triple(attr, distance_ui())
        if space == 4:
            p = _point_row(p + [1.0], self._world()._m)[:3]
        elif space in (1, 3):
            p = _point_row(p + [1.0], self.transformation()._matrix())[:3]
        return self._ns.MPoint(*p)

    def rotatePivot(self, space):
        return self._pivot_of("rotatePivot", space)

    def scalePivot(self, space):
        return self._pivot_of("scalePivot", space)

    def _set_pivot(self, which, p, space, balance):
        p = list(p)[:3]
        if space == 4:
            p = _point_row(p + [1.0], self._world().inverse()._m)[:3]
        elif space in (1, 3):
            p = _point_row(p + [1.0], self.transformation().asMatrixInverse()._m)[:3]
        t = self.transformation()
        (t.setRotatePivot if which == "rotate" else t.setScalePivot)(p, 2, balance)
        u = distance_ui()
        self._write(which + "Pivot", t._rp if which == "rotate" else t._sp, u)
        if balance:
            self._write(which + "PivotTranslate", t._rpt if which == "rotate" else t._spt, u)
        return self

    def setRotatePivot(self, p, space, balance):
        return self._set_pivot("rotate", p, space, balance)

    def setScalePivot(self, p, space, balance):
        return self._set_pivot("scale", p, space, balance)

    def rotatePivotTranslation(self, space):
        return self._ns.MVector(*self._triple("rotatePivotTranslate", distance_ui()))

    def setRotatePivotTranslation(self, v, space):
        self._write("rotatePivotTranslate", list(v)[:3], distance_ui())
        return self

    def scalePivotTranslation(self, space):
        return self._ns.MVector(*self._triple("scalePivotTranslate", distance_ui()))

    def setScalePivotTranslation(self, v, space):
        self._write("scalePivotTranslate", list(v)[:3], distance_ui())
        return self

    def _limit(self, kind):
        group = ("Scale", "Shear", "Rot", "Trans")[kind // 6]
        end = "Max" if kind % 2 else "Min"
        axis = "XYZ"[kind % 6 // 2]
        if group == "Shear":
            raise unsupported("MFnTransform shear limits")
        unit = {"Rot": angle_ui, "Trans": distance_ui}.get(group, lambda: 1.0)()
        return f"{end.lower()}{group}{axis}Limit", unit

    def isLimited(self, kind):
        return bool(cmds.getAttr(self._at(self._limit(kind)[0] + "Enable")))

    def enableLimit(self, kind, on):
        cmds.setAttr(self._at(self._limit(kind)[0] + "Enable"), bool(on))
        return self

    def limitValue(self, kind):
        a, u = self._limit(kind)
        return cmds.getAttr(self._at(a)) * u

    def setLimit(self, kind, value):
        a, u = self._limit(kind)
        cmds.setAttr(self._at(a), value / u)
        return self.enableLimit(kind, True)


# rotateOrder's enum, as MEulerRotation's orders.
_ORDER_ENUM = [0, 1, 2, 3, 4, 5]


def _conj(q):
    return (-q[0], -q[1], -q[2], q[3])


class MFnSet(MFnDependencyNode):
    _type = "kSet"
    kNone, kVerticesOnly, kEdgesOnly, kFacetsOnly, kEditPointsOnly, kRenderableOnly, kDifferentComponents = range(7)

    def create(self, members, restriction=0, *args, **kw):
        flags = {0: {}, 1: {"vertices": True}, 2: {"edges": True}, 3: {"facets": True}, 4: {"editPoints": True}, 5: {"renderable": True}}[
            restriction
        ]
        items = [t for i in members._items for t in i.texts()]
        name = cmds.sets(*items, **flags) if items else cmds.sets(empty=True, **flags)
        self._r = ref_of(name)
        return self.object()

    def _cmd(self):
        if isinstance(self._need(), DeformerSetRef):
            raise unsupported("editing or asking a deformer set for more than its members")
        return super()._cmd()

    def getMembers(self, flatten):
        if isinstance(self._need(), DeformerSetRef):
            return self._need().members(self._ns)
        out = self._ns.MSelectionList()
        todo, seen = strings(cmds.sets(self._cmd(), query=True)), set()
        while todo:
            name = todo.pop(0)
            found = id_of(name.partition(".")[0])
            if flatten and found and MFn.kSet in NodeRef(*found).fns():
                if found not in seen:
                    seen.add(found)
                    todo = strings(cmds.sets(name, query=True)) + todo
                continue
            out.add(name)
        return out

    def _texts(self, *what):
        sel = self._ns.MSelectionList()
        if len(what) == 2:
            sel.add((what[0], what[1]))
        elif what[0].__class__.__name__ == "MSelectionList":
            sel = what[0]
        else:
            sel.add(what[0])
        return [t for i in sel._items for t in i.texts()]

    def addMember(self, *what):
        cmds.sets(*self._texts(*what), edit=True, forceElement=self._cmd())
        return self

    def addMembers(self, items):
        return self.addMember(items)

    def removeMember(self, *what):
        texts = self._texts(*what)
        if texts:
            cmds.sets(*texts, edit=True, remove=self._cmd())
        return self

    def removeMembers(self, items):
        return self.removeMember(items)

    def isMember(self, *what):
        return all(cmds.sets(t, isMember=self._cmd()) for t in self._texts(*what))

    def clear(self):
        cmds.sets(edit=True, clear=self._cmd())
        return self

    @property
    def annotation(self):
        return cmds.sets(self._cmd(), query=True, text=True) or ""

    @annotation.setter
    def annotation(self, text):
        cmds.sets(self._cmd(), edit=True, text=text)

    def restriction(self):
        for value, flag in ((1, "vertices"), (2, "edges"), (3, "facets"), (4, "editPoints"), (5, "renderable")):
            if cmds.sets(self._cmd(), query=True, **{flag: True}):
                return value
        return 0

    def hasRestrictions(self):
        return self.restriction() != 0


class MFnCamera(MFnDagNode):
    _type = "kCamera"
    kFillFilmFit, kHorizontalFilmFit, kVerticalFilmFit, kOverscanFilmFit, kInvalid = range(5)

    def _num(self, attr, scale=1.0):
        return cmds.getAttr(self._at(attr)) * scale

    def _axis(self, v, space):
        v = MVector(*v)
        if space == 4:
            v = self._ns.MVector(*_rotate_row(list(v), self.getPath().inclusiveMatrix()._m)).normal()
        return self._ns.MVector(v)

    def viewDirection(self, space=2):
        return self._axis((0, 0, -1), space)

    def upDirection(self, space=2):
        return self._axis((0, 1, 0), space)

    def rightDirection(self, space=2):
        return self._axis((1, 0, 0), space)

    def eyePoint(self, space=2):
        p = [0.0, 0.0, 0.0, 1.0]
        return self._ns.MPoint(*(_point_row(p, self.getPath().inclusiveMatrix()._m)[:3] if space == 4 else p[:3]))

    def centerOfInterestPoint(self, space=2):
        p = [0.0, 0.0, -self._num("centerOfInterest", distance_ui()), 1.0]
        return self._ns.MPoint(*(_point_row(p, self.getPath().inclusiveMatrix()._m)[:3] if space == 4 else p[:3]))

    def horizontalFieldOfView(self):
        a = self._num("horizontalFilmAperture") * self._num("lensSqueezeRatio")
        return 2 * math.atan(a * 25.4 / (2 * self._num("focalLength")))

    def verticalFieldOfView(self):
        return 2 * math.atan(self._num("verticalFilmAperture") * 25.4 / (2 * self._num("focalLength")))

    def aspectRatio(self):
        return self._num("horizontalFilmAperture") / self._num("verticalFilmAperture") * self._num("lensSqueezeRatio")

    def setAspectRatio(self, r):
        cmds.setAttr(self._at("horizontalFilmAperture"), r * self._num("verticalFilmAperture") / self._num("lensSqueezeRatio"))
        return self

    def isOrtho(self):
        return bool(cmds.getAttr(self._at("orthographic")))

    def setIsOrtho(self, on):
        cmds.setAttr(self._at("orthographic"), bool(on))
        return self


def _camera(name, attr=None, unit=False):
    attr = attr or name

    def get(self):
        v = cmds.getAttr(self._at(attr))
        return v * distance_ui() if unit else v

    def put(self, v):
        cmds.setAttr(self._at(attr), v / distance_ui() if unit else v)

    setattr(MFnCamera, name, property(get, put))


for _n, _a, _u in (
    ("focalLength", None, False), ("nearClippingPlane", "nearClipPlane", True), ("farClippingPlane", "farClipPlane", True),
    ("horizontalFilmAperture", None, False), ("verticalFilmAperture", None, False), ("horizontalFilmOffset", None, False),
    ("verticalFilmOffset", None, False), ("lensSqueezeRatio", None, False), ("orthoWidth", "orthographicWidth", True),
    ("centerOfInterest", None, True), ("filmFit", None, False), ("overscan", None, False), ("cameraScale", None, False),
    ("fStop", None, False), ("focusDistance", None, True), ("shutterAngle", None, False), ("isDepthOfField", "depthOfField", False),
    ("nearFocusDistance", None, True), ("farFocusDistance", None, True), ("filmFitOffset", None, False), ("preScale", None, False),
    ("postScale", None, False), ("shakeEnabled", None, False), ("horizontalShake", None, False), ("verticalShake", None, False),
    ("isDisplayFilmGate", "displayFilmGate", False), ("isDisplayGateMask", "displayGateMask", False),
    ("panZoomEnabled", None, False), ("horizontalPan", None, False), ("verticalPan", None, False), ("zoom", None, False),
):  # fmt: skip
    _camera(_n, _a, _u)


class MFnReference(MFnDependencyNode):
    _type = "kReference"

    def isValidReference(self):
        try:
            return bool(cmds.referenceQuery(self._cmd(), filename=True))
        except RuntimeError:
            return False

    def fileName(self, resolvedName, includePath, includeCopyNumber):
        return cmds.referenceQuery(
            self._cmd(), filename=True, unresolvedName=not resolvedName, shortName=not includePath, withoutCopyNumber=not includeCopyNumber
        )

    def isLoaded(self):
        return bool(cmds.referenceQuery(self._cmd(), isLoaded=True))

    def isLocked(self):
        return bool(strings(cmds.lockNode(self._cmd(), query=True, lock=True))[0])

    def nodes(self):
        out = self._ns.MObjectArray()
        for n in strings(cmds.referenceQuery(self._cmd(), nodes=True, dagPath=True)):
            out.append(node_object(self._ns, n))
        return out

    def associatedNamespace(self, shortName):
        ns = cmds.referenceQuery(self._cmd(), namespace=True) or ""
        return ns.rsplit(":", 1)[-1] if shortName else ns

    def parentReference(self):
        up = cmds.referenceQuery(self._cmd(), referenceNode=True, parent=True)
        return node_object(self._ns, up) if up else null(self._ns)

    def parentAssembly(self):
        return null(self._ns)


class MFnContainerNode(MFnDependencyNode):
    _type = "kContainerBase"
    kNone, kBeginAfter, kEndBefore = range(3)

    def hasObj(self, obj):
        return isinstance(obj, MObject) and (obj.hasFn(MFn.kContainer) or obj.hasFn(MFn.kDagContainer))

    def getMembers(self):
        out = self._ns.MObjectArray()
        for n in strings(cmds.container(self._cmd(), query=True, nodeList=True)):
            out.append(node_object(self._ns, n))
        return out

    def isCurrent(self):
        return cmds.container(query=True, current=True) == self.name()

    def makeCurrent(self, on):
        cmds.container(self._cmd(), edit=True, current=bool(on))

    def clear(self):
        cmds.container(self._cmd(), edit=True, removeContainer=True)

    def getPublishedNames(self, unbound=False):
        return strings(cmds.container(self._cmd(), query=True, publishName=True))

    def getPublishedPlugs(self):
        pairs = strings(cmds.container(self._cmd(), query=True, bindAttr=True))
        plugs = self._ns.MPlugArray()
        from .plugs import plug_named

        for p in pairs[::2]:
            plugs.append(plug_named(self._ns, p))
        return plugs, pairs[1::2]

