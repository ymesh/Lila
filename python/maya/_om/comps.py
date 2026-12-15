"""Component function sets, geometry iterators, and deformers: MFnGeometryFilter and MFnSkinCluster."""

import numpy as np

from .arrays import fast_numbers
from .consts import MFn
from .core import Api, cmds, prim, strings
from .fn import MFnBase, MFnDependencyNode
from .nodes import Component, DeformerSetRef, MDagPath, MObject, NodeRef, dag_path, make_object, node_ref, ref_of


class MFnComponent(MFnBase):
    _type = "kComponent"
    _width = None

    def hasObj(self, obj):
        p = obj._p if isinstance(obj, MObject) else None
        return p is not None and p.kind == "comp" and (self._width is None or p.width() == self._width)

    @property
    def _c(self):
        if self._obj is None:
            raise RuntimeError("(kFailure): Function set is not attached to an object")
        return self._obj._p

    def object(self):
        return self._obj if self._obj is not None else self._ns.MObject()

    def create(self, fn):
        c = Component(fn)
        if self._width is None or c.width() != self._width:
            raise ValueError("(kInvalidParameter): Not a component type of this function set")
        self._obj = make_object(self._ns, c)
        return self._obj

    def componentType(self):
        return self._c._fn

    @property
    def elementCount(self):
        return len(self._c.items())

    @property
    def isComplete(self):
        return self._c.complete is not None

    @property
    def isEmpty(self):
        return not len(self._c.items())

    @property
    def hasWeights(self):
        return bool(self._c.weights)

    def isEqual(self, other):
        return list(self._c.items()) == list(other._p.items())

    def weight(self, i):
        return self._ns.MWeight(self._c.weights.get(self._c.items()[i], 1.0))

    def setWeight(self, i, w):
        self._c.weights[self._c.items()[i]] = w.influence if isinstance(w, MWeight) else float(w)
        return self

    def setCompleteData(self, *n):
        self._c.elements = []
        self._c.complete = n[0] if len(n) == 1 else tuple(n)
        return self

    def getCompleteData(self):
        if self._c.complete is None:
            raise RuntimeError("(kFailure): The component is not complete")
        return self._c.complete


class MFnSingleIndexedComponent(MFnComponent):
    _type, _width = "kSingleIndexedComponent", 1

    def addElement(self, i):
        self._c.add([int(i)])
        return self

    def addElements(self, values):
        self._c.add([int(i) for i in values])
        return self

    def element(self, i):
        return int(self._c.items()[i])

    def getElements(self):
        return fast_numbers(self._ns.MIntArray, list(self._c.items()))


class MFnDoubleIndexedComponent(MFnComponent):
    _type, _width = "kDoubleIndexedComponent", 2

    def addElement(self, u, v):
        self._c.add([(int(u), int(v))])
        return self

    def addElements(self, values):
        self._c.add([(int(a), int(b)) for a, b in values])
        return self

    def element(self, i):
        return tuple(self._c.items()[i])

    def getElements(self):
        return [tuple(e) for e in self._c.items()]


class MFnTripleIndexedComponent(MFnComponent):
    _type, _width = "kTripleIndexedComponent", 3

    def addElement(self, s, t, u):
        self._c.add([(int(s), int(t), int(u))])
        return self

    def addElements(self, values):
        self._c.add([tuple(int(x) for x in e) for e in values])
        return self

    def element(self, i):
        return tuple(self._c.items()[i])

    def getElements(self):
        return [tuple(e) for e in self._c.items()]


class MWeight(Api):
    def __init__(self, influence=1.0, seam=0.0):
        self.influence = influence.influence if isinstance(influence, MWeight) else float(influence)
        self.seam = float(seam)


class MItGeometry(Api):
    """Points of a mesh or curve."""

    def __init__(self, obj, comp=None, *rest):
        if isinstance(obj, MObject) and obj._p is not None and obj._p.kind == "node" and MFn.kGeometryFilt in obj._p.fns():
            obj = make_object(self._ns, NodeRef(*prim("skin_geometry")(obj._p.id)[0]))
        fn_mesh = _is_mesh(obj)
        self._it = self._ns.MItMeshVertex(obj, comp) if fn_mesh else self._ns.MItCurveCV(obj, comp)
        self._mesh, self._given = fn_mesh, obj

    def isDone(self):
        return self._it.isDone()

    def next(self):
        self._it.next()
        return self

    def reset(self, *args):
        self._it.reset(*args)
        return self

    def index(self):
        return self._it.index()

    def positionIndex(self):
        return self._it._at

    def count(self):
        return len(self._it._items)

    def exactCount(self):
        return len(self._it._items)

    def currentItem(self):
        return self._it.currentItem()

    component = currentItem

    def position(self, space=2):
        return self._it.position(space)

    def setPosition(self, p, space=2):
        self._it.setPosition(p, space)
        return self

    def translateBy(self, v, space=2):
        self._it.translateBy(v, space)
        return self

    def normal(self, space=2):
        return self._it.getNormal(space)

    def allPositions(self, space=2):
        fn = self._it._fn()
        p = fn.getPoints(space) if self._mesh else fn.cvPositions(space)
        out = self._ns.MPointArray()
        out._a = [p._a[i] for i in self._it._items]
        return out

    def setAllPositions(self, points, space=2):
        fn = self._it._fn()
        p = fn.getPoints(space) if self._mesh else fn.cvPositions(space)
        for i, q in zip(self._it._items, points):
            p[i] = q
        (fn.setPoints if self._mesh else fn.setCVPositions)(p, space)
        return self


def _is_mesh(obj):
    if isinstance(obj, MDagPath):
        d = obj._make(obj._r, obj._path)
        if MFn.kTransform in d._need().fns():
            d.extendToShape()
        return MFn.kMesh in d._r.fns()
    return obj.hasFn(MFn.kMesh) or obj.hasFn(MFn.kMeshData)


class MFnGeometryFilter(MFnDependencyNode):
    _type = "kGeometryFilt"

    def _geometry(self):
        return [NodeRef(*g) for g in prim("skin_geometry")(self._need().id)]

    def _objects(self, refs):
        out = self._ns.MObjectArray()
        for r in refs:
            out.append(make_object(self._ns, r))
        return out

    def getOutputGeometry(self):
        return self._objects(self._geometry())

    def getInputGeometry(self):
        return self._objects(self._geometry())

    def numOutputConnections(self):
        return len(self._geometry())

    def _shape_at(self, i):
        shapes = self._geometry()
        if not 0 <= i < len(shapes):
            raise IndexError("(kInvalidParameter): Argument is out of range")
        return shapes[i]

    def outputShapeAtIndex(self, i):
        return make_object(self._ns, self._shape_at(i))

    def inputShapeAtIndex(self, i):
        return make_object(self._ns, self._shape_at(i))

    def indexForOutputConnection(self, i):
        self._shape_at(i)
        return i

    def indexForOutputShape(self, obj):
        key = node_ref(obj).key()
        for i, r in enumerate(self._geometry()):
            if r.key() == key:
                return i
        raise RuntimeError("(kInvalidParameter): The deformer does not drive that shape")

    def getPathAtIndex(self, i):
        return dag_path(self._ns, self._shape_at(i).name(True))

    @property
    def envelope(self):
        return cmds.getAttr(self._at("envelope"))

    @envelope.setter
    def envelope(self, v):
        cmds.setAttr(self._at("envelope"), v)

    def setEnvelope(self, v):
        self.envelope = v
        return self

    @property
    def deformerSet(self):
        return make_object(self._ns, DeformerSetRef(self._need()))


class MFnSkinCluster(MFnGeometryFilter):
    _type = "kSkinClusterFilter"

    def _influences(self):
        return strings(cmds.skinCluster(self._cmd(), query=True, influence=True))

    def influenceObjects(self):
        out = self._ns.MDagPathArray()
        for n in self._influences():
            out.append(dag_path(self._ns, ref_of(n).name(True)))
        return out

    def _logical(self):
        """Each influence's index in the matrix array, in physical order."""
        keys = [ref_of(n).key() for n in self._influences()]
        if not cmds.objExists(self._at("matrix")):
            return list(range(len(keys)))
        pairs = strings(cmds.listConnections(self._at("matrix"), plugs=True, connections=True, source=True, destination=False))
        at = {}
        for mine, other in zip(pairs[::2], pairs[1::2]):
            at[ref_of(other.partition(".")[0]).key()] = int(mine.rsplit("[", 1)[1].split("]")[0])
        return [at.get(k, i) for i, k in enumerate(keys)]

    def indexForInfluenceObject(self, path):
        key = node_ref(path).key()
        for n, i in zip(self._influences(), self._logical()):
            if ref_of(n).key() == key:
                return i
        raise RuntimeError("(kInvalidParameter): The object is not an influence")

    def _vertices(self, path, comp, total):
        if comp is None or comp._p is None:
            return np.arange(total, dtype=np.uint32)
        return np.array(list(comp._p.items()), dtype=np.uint32)

    def getWeights(self, path, components, influence=None):
        w = np.asarray(prim("skin_get")(self._need().id), dtype=np.float64)
        w = w[self._vertices(path, components, len(w))]
        if influence is None:
            return fast_numbers(self._ns.MDoubleArray, w.reshape(-1).tolist()), w.shape[1]
        wanted = [influence] if isinstance(influence, int) else list(influence)
        return fast_numbers(self._ns.MDoubleArray, w[:, wanted].reshape(-1).tolist())

    def setWeights(self, path, components, influences, weights, normalize=True, returnOldWeights=False):
        ref = self._need()
        all_of = np.asarray(prim("skin_get")(ref.id), dtype=np.float64)
        verts = self._vertices(path, components, len(all_of))
        infl = np.array([influences] if isinstance(influences, int) else list(influences), dtype=np.uint32)
        if len(infl) and int(infl.max()) >= all_of.shape[1]:
            raise RuntimeError("(kInvalidParameter): Argument is out of range")
        old = all_of[verts][:, infl] if returnOldWeights else None
        if isinstance(weights, (int, float)):
            w = np.full((len(verts), len(infl)), float(weights))
        else:
            w = np.array(list(weights), dtype=np.float64)
            if w.size != len(verts) * len(infl):
                raise RuntimeError("(kInvalidParameter): Wrong number of weights")
            w = w.reshape(len(verts), len(infl))
        prim("skin_set")(ref.id, verts, infl, np.ascontiguousarray(w), bool(normalize))
        return fast_numbers(self._ns.MDoubleArray, old.reshape(-1).tolist()) if returnOldWeights else None

    def getBlendWeights(self, path, components):
        w = np.asarray(prim("skin_blend_get")(self._need().id), dtype=np.float64)
        return fast_numbers(self._ns.MDoubleArray, w[self._vertices(path, components, len(w))].tolist())

    def setBlendWeights(self, path, components, weights):
        total = len(prim("skin_blend_get")(self._need().id))
        verts = self._vertices(path, components, total)
        prim("skin_blend_set")(self._need().id, verts, np.array(list(weights), dtype=np.float64))
        return self

    def getPointsAffectedByInfluence(self, path):
        names = [ref_of(n).key() for n in self._influences()]
        k = names.index(node_ref(path).key())
        w = np.asarray(prim("skin_get")(self._need().id), dtype=np.float64)[:, k]
        hit = np.nonzero(w > 0)[0]
        sel = self._ns.MSelectionList()
        if len(hit):
            c = Component(MFn.kMeshVertComponent)
            c.add(hit.tolist())
            shape = dag_path(self._ns, self._geometry()[0].name(True))
            sel.add((shape, make_object(self._ns, c)))
        return sel, fast_numbers(self._ns.MDoubleArray, w[hit].tolist())

