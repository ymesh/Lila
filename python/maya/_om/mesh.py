"""MFnMesh, MMeshIntersector and the mesh iterators, on Lila's bulk mesh arrays."""

import re

import numpy as np

import _lila

from . import geom
from .arrays import fast_numbers, points_np, rows, vec
from .attrs import Data
from .consts import MFn
from .core import Api, cmds, has_prim, prim, strings, unsupported
from .fn import MFnDagNode
from .math3d import MMatrix
from .nodes import Component, MDagPath, MObject, NodeRef, dag_path, dead, id_of, make_object, node_object, node_ref, ref_of

_topologies = {}


class SceneMesh:
    """A mesh in the scene, by node."""

    def __init__(self, ref):
        self.ref = ref

    @property
    def lila(self):
        name = _lila.node_full_path(self.ref.id)
        if not name:
            raise dead()
        return name

    def counts(self):
        return _lila.mesh_counts(self.lila)

    def topology(self):
        key = self.ref.id
        self.ref.name()
        held = _topologies.get(key)
        version = prim("mesh_version")(key) if has_prim("mesh_version") else None
        if held and held.view is not None and held.version == version:
            return held
        counts, corners = _lila.mesh_face_arrays(self.lila)
        if held and held.view is None and np.array_equal(held.counts, counts) and np.array_equal(held.corners, corners):
            return held
        t = geom.Topology(counts, corners, _lila.mesh_edge_arrays(self.lila), self.counts()[0])
        # The version is the mesh's address. A view of its points keeps the mesh alive and unchanged, so the address stays its own;
        # when the points come as a copy instead, the version says nothing.
        a, b = _lila.mesh_points_array(self.lila), _lila.mesh_points_array(self.lila)
        if version is not None and len(a) and a.ctypes.data == b.ctypes.data:
            t.version, t.view = version, a
        if len(_topologies) >= 16:
            _topologies.pop(next(iter(_topologies)))
        _topologies[key] = t
        return t

    def points(self):
        return np.asarray(_lila.mesh_points_array(self.lila), dtype=np.float64)

    def set_points(self, p):
        _lila.set_mesh_points(self.lila, np.ascontiguousarray(p, dtype=np.float64))

    def normals(self):
        return np.asarray(_lila.mesh_normals_array(self.lila), dtype=np.float64)

    def uv_sets(self):
        return strings(cmds.polyUVSet(self.ref.name(True), query=True, allUVSets=True))

    def current_uv_set(self):
        got = strings(cmds.polyUVSet(self.ref.name(True), query=True, currentUVSet=True))
        return got[0] if got else ""

    def _lila_set(self, name):
        sets = self.uv_sets()
        if name not in sets:
            raise RuntimeError(f"(kInvalidParameter): No uv set named '{name}'")
        return _lila.mesh_uv_sets(self.lila)[sets.index(name)]

    def uvs(self, name):
        return np.asarray(_lila.mesh_uv_array(self.lila, self._lila_set(name)), dtype=np.float64)

    def set_uvs(self, name, values):
        if not np.isfinite(values).all():
            raise unsupported("MFnMesh faces without uvs")
        prim("mesh_set_uvs")(self.ref.id, self._lila_set(name), np.ascontiguousarray(values, dtype=np.float32))

    def color_sets(self):
        return strings(cmds.polyColorSet(self.ref.name(True), query=True, allColorSets=True))

    def current_color_set(self):
        got = strings(cmds.polyColorSet(self.ref.name(True), query=True, currentColorSet=True))
        return got[0] if got else ""

    def colors(self, name):
        return np.asarray(_lila.color_set_array(self.lila, name, False), dtype=np.float64)

    def set_colors(self, name, values):
        _lila.set_color_set_array(self.lila, np.ascontiguousarray(values, dtype=np.float32), name)

    def tangents(self, name):
        return np.asarray(_lila.mesh_tangents_array(self.lila, self._lila_set(name)), dtype=np.float64)


class ArrayMesh:
    """A mesh held as data: what MFnMeshData carries."""

    def __init__(self, points, counts, corners, uvs=None):
        self._p = np.array(points, dtype=np.float64).reshape(-1, 3)
        counts, corners = np.asarray(counts, dtype=np.int64), np.asarray(corners, dtype=np.int64)
        seen, edges = set(), []
        at = 0
        for n in counts.tolist():
            ring = corners[at : at + n].tolist()
            at += n
            for a, b in zip(ring, ring[1:] + ring[:1]):
                k = (min(a, b), max(a, b))
                if k not in seen:
                    seen.add(k)
                    edges.append((a, b))
        self._t = geom.Topology(counts, corners, edges, len(self._p))
        self._uv = dict(uvs or {})

    def counts(self):
        t = self._t
        return (t.points, len(t.edges), t.faces, len(t.corners))

    def topology(self):
        return self._t

    def points(self):
        return self._p.copy()

    def set_points(self, p):
        self._p = np.array(p, dtype=np.float64)

    def normals(self):
        return geom.face_normals(self._t, self._p)[self._t.corner_face]

    def uv_sets(self):
        return list(self._uv)

    def current_uv_set(self):
        return next(iter(self._uv), "")

    def uvs(self, name):
        return np.asarray(self._uv[name], dtype=np.float64)

    def set_uvs(self, name, values):
        self._uv[name] = np.array(values, dtype=np.float64)

    def color_sets(self):
        return []

    def current_color_set(self):
        return ""

    def colors(self, name):
        raise unsupported("colours on mesh data")

    set_colors = tangents = colors


def mesh_data(plug):
    """A mesh plug's value, as an independent copy."""
    src = SceneMesh(plug._need())
    if MFn.kMesh not in src.ref.fns():
        # Deformers and creators hand their mesh to the shape they drive.
        shape = _driven_shape(plug)
        if shape is None:
            raise unsupported(f"MPlug.asMObject of {plug.name()}")
        src = SceneMesh(shape)
    counts, corners = _lila.mesh_face_arrays(src.lila)
    m = ArrayMesh.__new__(ArrayMesh)
    p = src.points()
    if plug._segs[0][0] == "worldMesh":
        p = _moved(p, dag_path(plug._ns, src.ref.name(True)).inclusiveMatrix())
    m._p = p.copy()
    m._t = geom.Topology(counts, corners, _lila.mesh_edge_arrays(src.lila), len(p))
    m._uv = {n: src.uvs(n).copy() for n in src.uv_sets()}
    return make_object(plug._ns, Data("kMeshData", m))


def _driven_shape(plug):
    for p in plug.destinations():
        if MFn.kMesh in p._r.fns():
            return p._r
    return None


def write_mesh_data(plug, m):
    ref = plug._need()
    if MFn.kMesh not in ref.fns():
        raise unsupported(f"MPlug.setMObject with mesh data on {plug.name()}")
    src = SceneMesh(ref)
    t = src.topology()
    if np.array_equal(t.counts, m._t.counts) and np.array_equal(t.corners, m._t.corners):
        src.set_points(m._p)
    else:
        prim("mesh_set")(ref.id, m._p, m._t.counts.astype(np.uint32), m._t.corners.astype(np.uint32))


def _moved(p, matrix):
    m = np.array(matrix._m).reshape(4, 4)
    return p @ m[:3, :3] + m[3, :3]


def _world_of(obj, space, path):
    """The matrix for `space`, None when it is the mesh's own."""
    if space == 4:
        if path is None:
            raise RuntimeError("(kInvalidParameter): World space needs the function set attached to a DAG path")
        m = path.inclusiveMatrix()
        return None if m.isEquivalent(MMatrix()) else m
    if space == 1 and path is not None:
        m = MMatrix()
        m._m = [float(v) for v in cmds.getAttr(path._make(path._r, path._path).pop()._full() + ".matrix")]
        return m
    return None


def mesh_of(obj):
    """(source, path) behind what a mesh function set or iterator was given."""
    if isinstance(obj, MDagPath):
        d = obj._make(obj._r, obj._path)
        if MFn.kMesh not in d._need().fns():
            d.extendToShape()
        if MFn.kMesh not in d._need().fns():
            raise ValueError("(kInvalidParameter): Object is incompatible with this method")
        return SceneMesh(d._r), d
    p = obj._p
    if p is not None and p.kind == "data" and p.fn() == "kMeshData":
        return p.value, None
    r = node_ref(obj)
    if MFn.kMesh not in r.fns():
        raise ValueError("(kInvalidParameter): Object is incompatible with this method")
    return SceneMesh(r), None


def _ints(ns, values):
    return fast_numbers(ns.MIntArray, values.tolist() if hasattr(values, "tolist") else list(values))


class MFnMesh(MFnDagNode):
    _type = "kMesh"
    kAlphaChannel, kRedChannel, kGreenChannel, kBlueChannel, kRGBChannel, kRGBAChannel = 1, 1, 2, 3, 3, 4
    kInternalPoint, kOnEdge, kInvalid = 0, 1, 2
    kPolyMesh = 0
    kUnion, kDifference, kIntersection = 1, 2, 3
    kPointTolerance = 1e-10

    def __init__(self, obj=None, *parts):
        self._src = None
        self._staged = {}
        super().__init__(obj)

    def hasObj(self, obj):
        if isinstance(obj, MDagPath):
            return obj._r is not None and (MFn.kMesh in obj._r.fns() or MFn.kTransform in obj._r.fns() and _has_mesh(obj))
        if isinstance(obj, MObject) and obj._p is not None and obj._p.kind == "data":
            return obj._p.fn() == "kMeshData"
        return super().hasObj(obj)

    def setObject(self, obj):
        if not self.hasObj(obj):
            raise ValueError("(kInvalidParameter): Object is incompatible with this method")
        self._src, path = mesh_of(obj)
        self._staged = {}
        if isinstance(self._src, SceneMesh):
            self._r, self._path, self._dag = self._src.ref, path._path if path else None, path is not None
        else:
            self._r, self._data = None, obj
        return self

    def object(self):
        if self._src is not None and not isinstance(self._src, SceneMesh):
            return self._data
        return super().object()

    @property
    def _s(self):
        if self._src is None:
            raise RuntimeError("(kFailure): Function set is not attached to an object")
        return self._src

    @property
    def _t(self):
        return self._s.topology()

    def _dagpath(self):
        return self.getPath() if self.__dict__.get("_dag") else None

    def _matrix(self, space):
        return _world_of(self, space, self._dagpath())

    def _pts(self, space=2):
        p = self._s.points()
        m = self._matrix(space)
        return p if m is None else _moved(p, m)

    def _vectors(self, v, space):
        m = self._matrix(space)
        if m is None:
            return v
        inv = np.array(m.inverse()._m).reshape(4, 4)[:3, :3]
        return geom.unit(v @ inv.T)

    # Counts

    @property
    def numVertices(self):
        return int(self._s.counts()[0])

    @property
    def numEdges(self):
        return int(self._s.counts()[1])

    @property
    def numPolygons(self):
        return int(self._s.counts()[2])

    @property
    def numFaceVertices(self):
        return int(self._s.counts()[3])

    @property
    def numUVSets(self):
        return len(self._s.uv_sets())

    @property
    def numColorSets(self):
        return len(self._s.color_sets())

    @property
    def numNormals(self):
        return len(self._unique_normals()[1])

    # Points

    def getPoints(self, space=2):
        return rows(self._ns, "MPoint", self._pts(space))

    def getFloatPoints(self, space=2):
        return rows(self._ns, "MFloatPoint", self._pts(space))

    def getPoint(self, i, space=2):
        p = self._pts(space)
        if not 0 <= i < len(p):
            raise IndexError("(kInvalidParameter): Argument is out of range")
        return vec(self._ns, "MPoint", p[i])

    def setPoints(self, points, space=2):
        p = points_np(points)
        if len(p) != self.numVertices:
            raise RuntimeError("(kInvalidParameter): Wrong number of points")
        m = self._matrix(space)
        self._s.set_points(p if m is None else _moved(p, m.inverse()))
        return self

    def setPoint(self, i, point, space=2):
        p = np.array(self._s.points())
        m = self._matrix(space)
        new = points_np([point])
        p[i] = (new if m is None else _moved(new, m.inverse()))[0]
        self._s.set_points(p)
        return self

    def updateSurface(self):
        return self

    def syncObject(self):
        return self

    # Topology

    def getVertices(self):
        t = self._t
        return _ints(self._ns, t.counts), _ints(self._ns, t.corners)

    def _face(self, f):
        if not 0 <= f < self._t.faces:
            raise IndexError("(kInvalidParameter): Argument is out of range")
        return self._t.face(f)

    def getPolygonVertices(self, f):
        return _ints(self._ns, self._face(f))

    def polygonVertexCount(self, f):
        return len(self._face(f))

    def getEdgeVertices(self, e):
        t = self._t
        if not 0 <= e < len(t.edges):
            raise IndexError("(kInvalidParameter): Argument is out of range")
        return tuple(t.edges[e].tolist())

    def _tris(self):
        return self._t.triangles(self._s.points())

    def getTriangles(self, *args):
        t, f = self._tris()
        topo = self._t
        return _ints(self._ns, np.bincount(f, minlength=topo.faces)), _ints(self._ns, topo.corners[t].reshape(-1))

    def getTriangleOffsets(self):
        t, f = self._tris()
        topo = self._t
        return _ints(self._ns, np.bincount(f, minlength=topo.faces)), _ints(self._ns, (t - topo.offsets[f][:, None]).reshape(-1))

    def getPolygonTriangleVertices(self, f, tri):
        self._face(f)
        t, faces = self._tris()
        mine = t[faces == f]
        if not 0 <= tri < len(mine):
            raise IndexError("(kInvalidParameter): Argument is out of range")
        return tuple(self._t.corners[mine[tri]].tolist())

    def onBoundary(self, f):
        self._face(f)
        t = self._t
        return any(t.edge_on_boundary(e) for e in t.face_edges(f))

    def isEdgeSmooth(self, e):
        if not 0 <= e < len(self._t.edges):
            raise IndexError("(kInvalidParameter): Argument is out of range")
        t = self._t
        corners = [c for f in t.edge_faces(e) for c in range(int(t.offsets[f]), int(t.offsets[f + 1]))]
        n = self._s.normals()
        for v in t.edges[e].tolist():
            mine = [n[c] for c in corners if t.corners[c] == v]
            if len(mine) > 1 and np.abs(mine[0] - mine[1]).max() > 1e-4:
                return False
        return True

    def setEdgeSmoothing(self, e, on):
        return self.setEdgeSmoothings([e], [on])

    def setEdgeSmoothings(self, edges, flags):
        name = self._cmd()
        for on in (True, False):
            picked = [f"{name}.e[{e}]" for e, s in zip(edges, flags) if bool(s) == on]
            if picked:
                cmds.polySoftEdge(picked, angle=180 if on else 0, constructionHistory=False)
        return self

    def cleanupEdgeSmoothing(self):
        return self

    # Normals

    def _unique_normals(self):
        n = self._s.normals()
        return (n,) + (geom.unique_rows(self._t.corners, np.round(n, 6)))[::-1]

    def getNormals(self, space=2):
        n, first, ids = self._unique_normals()
        return rows(self._ns, "MFloatVector", self._vectors(n[first], space))

    def getNormalIds(self):
        n, first, ids = self._unique_normals()
        return _ints(self._ns, self._t.counts), _ints(self._ns, ids)

    def getFaceNormalIds(self, f):
        t = self._t
        self._face(f)
        return _ints(self._ns, self._unique_normals()[2][t.offsets[f] : t.offsets[f + 1]])

    def getPolygonNormal(self, f, space=2):
        n = geom.unit(geom.newell(self._s.points()[self._face(f)]))[None]
        return vec(self._ns, "MVector", self._vectors(n, space)[0])

    def _corner(self, f, v):
        ring = self._face(f)
        if v not in ring:
            raise RuntimeError("(kInvalidParameter): The face does not have that vertex")
        return int(self._t.offsets[f]) + ring.index(v)

    def getFaceVertexNormal(self, f, v, space=2):
        c = self._corner(f, v)
        return vec(self._ns, "MVector", self._vectors(self._s.normals()[c : c + 1], space)[0])

    def getFaceVertexNormals(self, f, space=2):
        t = self._t
        self._face(f)
        return rows(self._ns, "MFloatVector", self._vectors(self._s.normals()[t.offsets[f] : t.offsets[f + 1]], space))

    def getVertexNormals(self, angleWeighted, space=2):
        n = geom.vertex_normals(self._t, self._s.points(), angleWeighted)
        return rows(self._ns, "MFloatVector", self._vectors(n, space))

    def getVertexNormal(self, v, angleWeighted, space=2):
        if not 0 <= v < len(self._s.points()):
            raise IndexError("(kInvalidParameter): Argument is out of range")
        n = geom.vertex_normal(self._t, self._s.points(), v, angleWeighted)[None]
        return vec(self._ns, "MVector", self._vectors(n, space)[0])

    def isNormalLocked(self, normal_id):
        ids = self._unique_normals()[2]
        found = np.nonzero(ids == normal_id)[0]
        if not len(found):
            raise IndexError("(kInvalidParameter): Argument is out of range")
        c = int(found[0])
        return self._corner_locked(c)

    def _corner_locked(self, c):
        t = self._t
        f, v = int(t.corner_face[c]), int(t.corners[c])
        got = strings(cmds.polyNormalPerVertex(f"{self._cmd()}.vtxFace[{v}][{f}]", query=True, freezeNormal=True))
        return bool(got and got[0])

    def _set_normals(self, names, normals, space):
        m = self._matrix(space)
        for name, n in zip(names, normals):
            n = self._ns.MVector(n)
            if m is not None:
                n = n.transformAsNormal(m.inverse())
            n.normalize()
            cmds.polyNormalPerVertex(name, xyz=(n.x, n.y, n.z))

    def setFaceVertexNormal(self, n, f, v, space=2, modifier=None):
        self._set_normals([f"{self._cmd()}.vtxFace[{v}][{f}]"], [n], space)
        return self

    def setFaceVertexNormals(self, normals, faces, vertices, space=2, modifier=None):
        name = self._cmd()
        self._set_normals([f"{name}.vtxFace[{v}][{f}]" for f, v in zip(faces, vertices)], normals, space)
        return self

    def setVertexNormal(self, n, v, space=2, modifier=None):
        self._set_normals([f"{self._cmd()}.vtx[{v}]"], [n], space)
        return self

    def setVertexNormals(self, normals, vertices, space=2, modifier=None):
        name = self._cmd()
        self._set_normals([f"{name}.vtx[{v}]" for v in vertices], normals, space)
        return self

    def unlockVertexNormals(self, vertices):
        name = self._cmd()
        cmds.polyNormalPerVertex([f"{name}.vtx[{v}]" for v in vertices], unFreezeNormal=True)
        return self

    def lockVertexNormals(self, vertices):
        name = self._cmd()
        cmds.polyNormalPerVertex([f"{name}.vtx[{v}]" for v in vertices], freezeNormal=True)
        return self

    def unlockFaceVertexNormals(self, faces, vertices):
        name = self._cmd()
        cmds.polyNormalPerVertex([f"{name}.vtxFace[{v}][{f}]" for f, v in zip(faces, vertices)], unFreezeNormal=True)
        return self

    def getTangents(self, space=2, uvSet=""):
        t = self._s.tangents(uvSet or self._s.current_uv_set())[:, :3]
        return rows(self._ns, "MFloatVector", self._directions(t, space))

    def _directions(self, v, space):
        m = self._matrix(space)
        return v if m is None else geom.unit(v @ np.array(m._m).reshape(4, 4)[:3, :3])

    def getBinormals(self, space=2, uvSet=""):
        t = self._s.tangents(uvSet or self._s.current_uv_set())
        b = np.cross(self._s.normals(), t[:, :3]) * t[:, 3:4]
        return rows(self._ns, "MFloatVector", self._directions(b, space))

    def getTangentId(self, f, v):
        return self._corner(f, v)

    def getFaceVertexTangent(self, f, v, space=2, uvSet=""):
        c = self._corner(f, v)
        t = self._s.tangents(uvSet or self._s.current_uv_set())[c : c + 1, :3]
        return vec(self._ns, "MVector", self._directions(t, space)[0])

    def getFaceVertexTangents(self, f, space=2, uvSet=""):
        self._face(f)
        t = self._t
        got = self._s.tangents(uvSet or self._s.current_uv_set())[t.offsets[f] : t.offsets[f + 1], :3]
        return rows(self._ns, "MFloatVector", self._directions(got, space))

    def getFaceVertexBinormals(self, f, space=2, uvSet=""):
        self._face(f)
        t = self._t
        return self.getBinormals(space, uvSet)[int(t.offsets[f]) : int(t.offsets[f + 1])]

    # UVs

    def _uv_set(self, name=""):
        return name or self._s.current_uv_set()

    def _uvs(self, name=""):
        """(uv per face-vertex, the ids they share, one corner per id); a face-vertex with no uv has NaN and id -1."""
        uv = self._s.uvs(self._uv_set(name))
        has = np.isfinite(uv).all(axis=1) if len(uv) else np.zeros(0, dtype=bool)
        ids = np.full(len(uv), -1, dtype=np.int64)
        first = np.zeros(0, dtype=np.int64)
        if has.any():
            got, at = geom.unique_rows(self._t.corners[has], uv[has])
            ids[has] = got
            first = np.nonzero(has)[0][at]
        return uv, ids, first

    def numUVs(self, uvSet=""):
        return len(self._uvs(uvSet)[2]) if self._uv_set(uvSet) else 0

    def getUVs(self, uvSet=""):
        uv, ids, first = self._uvs(uvSet)
        return fast_numbers(self._ns.MFloatArray, uv[first, 0].tolist()), fast_numbers(self._ns.MFloatArray, uv[first, 1].tolist())

    def getUV(self, i, uvSet=""):
        uv, ids, first = self._uvs(uvSet)
        if not 0 <= i < len(first):
            raise IndexError("(kInvalidParameter): Argument is out of range")
        return tuple(uv[first[i]].tolist())

    def getAssignedUVs(self, uvSet=""):
        uv, ids, first = self._uvs(uvSet)
        has = ids >= 0
        counts = np.bincount(self._t.corner_face[has], minlength=self._t.faces)
        return _ints(self._ns, counts), _ints(self._ns, ids[has])

    def getPolygonUVid(self, f, vertex, uvSet=""):
        c = self._uv_corner(f, vertex)
        i = int(self._uvs(uvSet)[1][c])
        if i < 0:
            raise RuntimeError("(kFailure): The face has no uvs")
        return i

    def _uv_corner(self, f, k):
        n = len(self._face(f))
        if not 0 <= k < n:
            raise IndexError("(kInvalidParameter): Argument is out of range")
        return int(self._t.offsets[f]) + k

    def getPolygonUV(self, f, vertex, uvSet=""):
        uv = self._s.uvs(self._uv_set(uvSet))[self._uv_corner(f, vertex)]
        if not np.isfinite(uv).all():
            raise RuntimeError("(kFailure): The face has no uvs")
        return tuple(uv.tolist())

    def getUVSetNames(self):
        return list(self._s.uv_sets())

    def currentUVSetName(self):
        return self._s.current_uv_set()

    def setCurrentUVSetName(self, name):
        cmds.polyUVSet(self._cmd(), currentUVSet=True, uvSet=name)
        return self

    def createUVSet(self, name, modifier=None):
        cmds.polyUVSet(self._cmd(), create=True, uvSet=name)
        return name

    def deleteUVSet(self, name, modifier=None):
        cmds.polyUVSet(self._cmd(), delete=True, uvSet=name)
        return self

    def renameUVSet(self, old, new, modifier=None):
        cmds.polyUVSet(self._cmd(), rename=True, uvSet=old, newUVSet=new)
        return self

    def copyUVSet(self, src, dst, modifier=None):
        cmds.polyUVSet(self._cmd(), copy=True, uvSet=src, newUVSet=dst)
        return dst

    def getFaceUVSetNames(self, f):
        self._face(f)
        return [n for n in self.getUVSetNames() if np.isfinite(self._s.uvs(n)[int(self._t.offsets[f])]).all()]

    def setUVs(self, u, v, uvSet=""):
        name = self._uv_set(uvSet)
        uv = np.stack((np.asarray(list(u), dtype=np.float64), np.asarray(list(v), dtype=np.float64)), axis=1)
        self._staged[name] = uv
        try:
            ids = self._uvs(name)[1]
        except RuntimeError:
            return self
        if len(ids) and (ids >= 0).any() and ids.max() < len(uv):
            self._write_uvs(name, ids, uv)
        return self

    def setUV(self, i, u, v, uvSet=""):
        us, vs = self.getUVs(uvSet)
        us[i], vs[i] = u, v
        return self.setUVs(us, vs, uvSet)

    def setSomeUVs(self, ids, u, v, uvSet=""):
        us, vs = self.getUVs(uvSet)
        for i, a, b in zip(ids, u, v):
            us[i], vs[i] = a, b
        return self.setUVs(us, vs, uvSet)

    def assignUVs(self, counts, ids, uvSet=""):
        name = self._uv_set(uvSet)
        uv = self._staged.get(name)
        if uv is None:
            u, v = self.getUVs(name)
            uv = np.stack((np.array(list(u)), np.array(list(v))), axis=1)
        t = self._t
        counts, ids = np.asarray(list(counts), dtype=np.int64), np.asarray(list(ids), dtype=np.int64)
        if len(counts) != t.faces or not np.all((counts == t.counts) | (counts == 0)) or counts.sum() != len(ids):
            raise RuntimeError("(kInvalidParameter): The uv counts do not match the faces")
        out = np.full(len(t.corners), -1, dtype=np.int64)
        out[np.repeat(counts > 0, t.counts)] = ids
        self._write_uvs(name, out, uv)
        return self

    def _write_uvs(self, name, ids, uv):
        out = np.full((len(ids), 2), np.nan)
        out[ids >= 0] = uv[ids[ids >= 0]]
        self._s.set_uvs(name, out)

    def assignUV(self, f, vertex, uv_id, uvSet=""):
        name = self._uv_set(uvSet)
        uv, ids, first = self._uvs(name)
        pool = self._staged.get(name)
        if pool is None:
            pool = uv[first]
        ids[self._uv_corner(f, vertex)] = uv_id
        self._write_uvs(name, ids, pool)
        return self

    def clearUVs(self, uvSet=""):
        self._s.set_uvs(self._uv_set(uvSet), np.full((self.numFaceVertices, 2), np.nan))
        return self

    def _shells(self, uvSet):
        uv, ids, first = self._uvs(uvSet)
        t = self._t
        a, b = ids, ids[t.next_corner] if len(ids) else ids
        keep = (a >= 0) & (b >= 0)
        return geom.shells(len(first), (a[keep], b[keep]))

    def getUvShellsIds(self, uvSet=""):
        n, ids = self._shells(uvSet)
        return n, _ints(self._ns, ids)

    def getUVAtPoint(self, point, space=2, uvSet="", closestPolygon=None):
        tri, pos, bary, f, t = self._closest(point, space)
        uv = self._s.uvs(self._uv_set(uvSet))[t]
        u, v = (uv * np.array(bary)[:, None]).sum(axis=0).tolist()
        return u, v, f

    def getPointAtUV(self, f, u, v, space=2, uvSet="", tolerance=0.0):
        tris, faces = self._tris()
        uv = self._s.uvs(self._uv_set(uvSet))
        for t in tris[faces == f]:
            a, b, c = uv[t]
            d = (b[0] - a[0]) * (c[1] - a[1]) - (b[1] - a[1]) * (c[0] - a[0])
            if abs(d) < 1e-20:
                continue
            w1 = ((u - a[0]) * (c[1] - a[1]) - (v - a[1]) * (c[0] - a[0])) / d
            w2 = ((b[0] - a[0]) * (v - a[1]) - (b[1] - a[1]) * (u - a[0])) / d
            tol = max(tolerance, 1e-6)
            if w1 >= -tol and w2 >= -tol and w1 + w2 <= 1 + tol:
                p = self._pts(space)[self._t.corners[t]]
                return vec(self._ns, "MPoint", p[0] * (1 - w1 - w2) + p[1] * w1 + p[2] * w2)
        raise RuntimeError("(kFailure): No point of the face has that uv")

    # Colours

    def getColorSetNames(self):
        return list(self._s.color_sets())

    def currentColorSetName(self, instance=-1):
        return self._s.current_color_set()

    def setCurrentColorSetName(self, name, modifier=None, currentSelection=None):
        cmds.polyColorSet(self._cmd(), currentColorSet=True, colorSet=name)
        return self

    def createColorSet(self, name, clamped, rep=4, modifier=None):
        cmds.polyColorSet(self._cmd(), create=True, colorSet=name, clamped=bool(clamped), representation={1: "A", 3: "RGB", 4: "RGBA"}[rep])
        return name

    def deleteColorSet(self, name, modifier=None, currentSelection=None):
        cmds.polyColorSet(self._cmd(), delete=True, colorSet=name)
        return self

    def _color_set(self, name):
        return name or self._s.current_color_set()

    def numColors(self, colorSet=""):
        return len(self._s.colors(self._color_set(colorSet))) if self._color_set(colorSet) else 0

    def getFaceVertexColors(self, colorSet="", defaultUnsetColor=None):
        name = self._color_set(colorSet)
        if not name:
            c = np.tile(np.array(list(defaultUnsetColor or (-1, -1, -1, -1))), (self.numFaceVertices, 1))
        else:
            c = self._s.colors(name)
        return rows(self._ns, "MColor", c)

    def getVertexColors(self, colorSet="", defaultUnsetColor=None):
        name = self._color_set(colorSet)
        out = np.tile(np.array(list(defaultUnsetColor or (-1, -1, -1, -1)), dtype=np.float64), (self.numVertices, 1))
        if name:
            c, at = self._s.colors(name), self._t.corners
            total = np.zeros((self.numVertices, 4))
            np.add.at(total, at, c)
            n = np.bincount(at, minlength=self.numVertices)
            out[n > 0] = total[n > 0] / n[n > 0][:, None]
        return rows(self._ns, "MColor", out)

    def getColor(self, f, v, colorSet=""):
        return self._ns.MColor(self._s.colors(self._color_set(colorSet))[self._corner(f, v)].tolist())

    def _need_colors(self):
        name = self._s.current_color_set()
        if not name:
            name = "colorSet1"
            cmds.polyColorSet(self._cmd(), create=True, colorSet=name)
        return name, np.array(self._s.colors(name))

    def setVertexColors(self, colors, vertices, modifier=None, rep=4):
        name, c = self._need_colors()
        wanted = {int(v): list(col)[: c.shape[1]] for v, col in zip(vertices, colors)}
        t = self._t
        for v, col in wanted.items():
            c[t.vertex_corners(v)] = col
        self._s.set_colors(name, c)
        return self

    def setVertexColor(self, color, v, modifier=None, rep=4):
        return self.setVertexColors([color], [v])

    def setFaceVertexColors(self, colors, faces, vertices, modifier=None, rep=4):
        name, c = self._need_colors()
        for col, f, v in zip(colors, faces, vertices):
            c[self._corner(f, v)] = list(col)
        self._s.set_colors(name, c)
        return self

    def setFaceVertexColor(self, color, f, v, modifier=None, rep=4):
        return self.setFaceVertexColors([color], [f], [v])

    def setFaceColors(self, colors, faces, modifier=None, rep=4):
        name, c = self._need_colors()
        t = self._t
        for col, f in zip(colors, faces):
            c[t.offsets[f] : t.offsets[f + 1]] = list(col)
        self._s.set_colors(name, c)
        return self

    def setFaceColor(self, color, f, modifier=None, rep=4):
        return self.setFaceColors([color], [f])

    # Closest points and intersections

    def _closest(self, point, space):
        tris, faces = self._tris()
        if not len(tris):
            raise RuntimeError("(kFailure): The mesh has no faces")
        p = self._pts(space)
        i, pos, bary = geom.closest(points_np([point])[0], p[self._t.corners[tris]])
        return i, pos, bary, int(faces[i]), tris[i]

    def getClosestPoint(self, point, space=2, accelerator=None):
        i, pos, bary, f, t = self._closest(point, space)
        return vec(self._ns, "MPoint", pos), f

    def _normal_at(self, bary, t, space):
        n = (self._s.normals()[t] * np.array(bary)[:, None]).sum(axis=0)[None]
        return vec(self._ns, "MVector", self._vectors(geom.unit(n), space)[0])

    def getClosestNormal(self, point, space=2, accelerator=None):
        i, pos, bary, f, t = self._closest(point, space)
        return self._normal_at(bary, t, space), f

    def getClosestPointAndNormal(self, point, space=2, accelerator=None):
        i, pos, bary, f, t = self._closest(point, space)
        return vec(self._ns, "MPoint", pos), self._normal_at(bary, t, space), f

    def _hits(self, src, direction, space, max_param, both, faceIds, triIds, tolerance, sort):
        tris, faces = self._tris()
        p = self._pts(space)[self._t.corners[tris]]
        o, d = points_np([src])[0], points_np([direction])[0]
        i, t, u, v = geom.rays(o, d, p, tolerance)
        keep = (np.abs(t) <= max_param) & ((t >= 0) | bool(both))
        if faceIds is not None and len(faceIds):
            wanted = np.isin(faces[i], np.array(list(faceIds)))
            if triIds is not None and len(triIds):
                first = np.searchsorted(faces, faces[i])
                pairs = set(zip(list(faceIds), list(triIds)))
                wanted = np.array([(int(a), int(b)) in pairs for a, b in zip(faces[i], i - first)], dtype=bool)
            keep &= wanted
        i, t, u, v = i[keep], t[keep], u[keep], v[keep]
        if sort:
            order = np.argsort(np.abs(t), kind="stable")
            i, t, u, v = i[order], t[order], u[order], v[order]
        local = i - np.searchsorted(faces, faces[i]) if len(i) else i
        return o + d * t[:, None], t, faces[i], local, u, v

    def closestIntersection(
        self, raySource, rayDirection, space, maxParam, testBothDirections, faceIds=None, triIds=None, idsSorted=False,
        accelParams=None, tolerance=1e-6,
    ):  # fmt: skip
        pos, t, f, tri, u, v = self._hits(raySource, rayDirection, space, maxParam, testBothDirections, faceIds, triIds, tolerance, True)
        if not len(t):
            return self._ns.MFloatPoint(), 0.0, -1, -1, 0.0, 0.0
        return vec(self._ns, "MFloatPoint", pos[0]), float(t[0]), int(f[0]), int(tri[0]), float(1 - u[0] - v[0]), float(u[0])

    def anyIntersection(
        self, raySource, rayDirection, space, maxParam, testBothDirections, faceIds=None, triIds=None, idsSorted=False,
        accelParams=None, tolerance=1e-6,
    ):  # fmt: skip
        return self.closestIntersection(
            raySource, rayDirection, space, maxParam, testBothDirections, faceIds, triIds, idsSorted, accelParams, tolerance
        )

    def allIntersections(
        self, raySource, rayDirection, space, maxParam, testBothDirections, faceIds=None, triIds=None, idsSorted=False,
        accelParams=None, sortHits=False, tolerance=1e-6,
    ):  # fmt: skip
        pos, t, f, tri, u, v = self._hits(raySource, rayDirection, space, maxParam, testBothDirections, faceIds, triIds, tolerance, sortHits)
        ns = self._ns

        def floats(a):
            return fast_numbers(ns.MFloatArray, a.tolist())

        return rows(ns, "MFloatPoint", pos), floats(t), _ints(ns, f), _ints(ns, tri), floats(1 - u - v), floats(u)

    def intersect(self, point, direction, space, tolerance=1e-10):
        pos, t, *_ = self._hits(point, direction, space, float("inf"), False, None, None, 1e-6, True)
        if not len(t):
            raise RuntimeError("(kFailure): The ray misses the mesh")
        return rows(self._ns, "MPoint", pos)

    def autoUniformGridParams(self):
        return _Accel()

    def uniqueUniformGridParams(self, *args):
        return _Accel()

    def sortIntersectionFaceTriIds(self, faceIds, triIds):
        pairs = sorted(zip(faceIds, triIds)) if triIds is not None else [(f, 0) for f in sorted(faceIds)]
        faceIds[:] = [p[0] for p in pairs]
        if triIds is not None:
            triIds[:] = [p[1] for p in pairs]
        return self

    def cachedIntersectionAcceleratorInfo(self):
        return ""

    def freeCachedIntersectionAccelerator(self):
        return True

    @classmethod
    def clearGlobalIntersectionAcceleratorInfo(cls):
        return None

    @classmethod
    def globalIntersectionAcceleratorsInfo(cls):
        return ""

    # Shading

    def _shading(self):
        """[(set name, None or its faces)] of the shading groups on the mesh."""
        shape = self._cmd()
        short = {self._need().name(False)} | {shape}
        up = strings(cmds.listRelatives(shape, parent=True, fullPath=True))
        if up:
            short |= {up[0], strings(cmds.ls(up[0]))[0]}
        out = []
        # ls leaves Maya's default nodes out, and the default shading group is one.
        groups = strings(cmds.ls(type="shadingEngine"))
        if "initialShadingGroup" not in groups and cmds.objExists("initialShadingGroup"):
            groups.insert(0, "initialShadingGroup")
        for sg in groups:
            faces, whole = [], False
            for m in strings(cmds.sets(sg, query=True)):
                node, _, part = m.partition(".")
                if node not in short and id_of(node) != (self._r.id, self._r.shape):
                    continue
                if not part:
                    whole = True
                    continue
                k = re.match(r"^f\[(?:(\d+)(?::(\d+))?|\*)\]$", part)
                if not k:
                    continue
                if k.group(1) is None:
                    whole = True
                else:
                    faces += range(int(k.group(1)), int(k.group(2) or k.group(1)) + 1)
            if whole or faces:
                out.append((sg, None if whole else sorted(set(faces))))
        return out

    def getConnectedShaders(self, instance):
        shaders, ids = self._ns.MObjectArray(), np.full(self.numPolygons, -1, dtype=np.int64)
        groups = self._shading()
        for k, (sg, faces) in enumerate(groups):
            shaders.append(node_object(self._ns, sg))
            if faces is None:
                ids[ids < 0] = k
            else:
                ids[[f for f in faces if f < len(ids)]] = k
        return shaders, _ints(self._ns, ids)

    def getConnectedSetsAndMembers(self, instance, renderableSetsOnly):
        if not renderableSetsOnly:
            raise unsupported("MFnMesh.getConnectedSetsAndMembers of sets that are not shading groups")
        sets, comps = self._ns.MObjectArray(), self._ns.MObjectArray()
        for sg, faces in self._shading():
            sets.append(node_object(self._ns, sg))
            if faces is None:
                comps.append(self._ns.MObject())
            else:
                c = Component(MFn.kMeshPolygonComponent)
                c.add(faces)
                comps.append(make_object(self._ns, c))
        return sets, comps

    # Making

    def create(self, points, counts, corners, uValues=None, vValues=None, parent=None):
        p = points_np(points)
        counts, corners = np.array(list(counts), dtype=np.int64), np.array(list(corners), dtype=np.int64)
        if isinstance(uValues, MObject):
            uValues, parent = None, uValues
        if counts.sum() != len(corners):
            raise RuntimeError("(kInvalidParameter): The counts do not match the connections")
        data = parent is not None and parent._p is not None and parent._p.kind == "data"
        made = self._build(p, counts, corners, parent, data)
        if uValues is not None and vValues is not None and len(list(uValues)) == len(corners) and not data:
            uv = np.stack((np.array(list(uValues)), np.array(list(vValues))), axis=1)
            self._s.set_uvs(self._s.current_uv_set(), uv)
        return made

    def _build(self, p, counts, corners, parent, data):
        if data:
            parent._p.value = ArrayMesh(p, counts, corners)
            self._src, self._data, self._r = parent._p.value, parent, None
            return parent
        over = None if parent is None or parent.isNull() else node_ref(parent)
        under = over.name(True) if isinstance(over, NodeRef) else ""
        shape = prim("mesh_create")(p, counts.astype(np.uint32), corners.astype(np.uint32), under)
        ref = ref_of(shape)
        self._src = SceneMesh(ref)
        self._r, self._path, self._dag = ref, None, False
        if under:
            return self.object()
        return node_object(self._ns, strings(cmds.listRelatives(shape, parent=True, fullPath=True))[0])

    def copy(self, source, parent=None):
        src, _ = mesh_of(source)
        t = src.topology()
        data = parent is not None and parent._p is not None and parent._p.kind == "data"
        made = self._build(src.points(), t.counts, t.corners, parent, data)
        for n in src.uv_sets():
            if data:
                self._s.set_uvs(n, src.uvs(n))
            elif n == self._s.current_uv_set():
                self._s.set_uvs(n, src.uvs(n))
        return made


def _has_mesh(path):
    return any(MFn.kMesh in ref_of(s).fns() for s in path._shapes())


class _Accel:
    """What grid parameters stand for; every query here is exact without them."""


class MPointOnMesh(Api):
    def __init__(self, point=None, normal=None, face=-1, triangle=-1, bary=(0.0, 0.0)):
        self._v = (point, normal, face, triangle, bary)

    @property
    def point(self):
        return self._v[0]

    @property
    def normal(self):
        return self._v[1]

    @property
    def face(self):
        return self._v[2]

    @property
    def triangle(self):
        return self._v[3]

    @property
    def barycentricCoords(self):
        return self._v[4]

    def getPoint(self):
        return self._v[0]

    def getNormal(self):
        return self._v[1]


class MMeshIntersector(Api):
    """Closest points in the space of the matrix given to create()."""

    def __init__(self):
        self._fn = None

    def create(self, obj, matrix=None):
        self._fn = self._ns.MFnMesh(obj)
        p = self._fn._s.points()
        if matrix is not None:
            p = _moved(p, matrix)
        self._tris, self._faces = self._fn._tris()
        self._p = p[self._fn._t.corners[self._tris]]
        n = np.cross(self._p[:, 1] - self._p[:, 0], self._p[:, 2] - self._p[:, 0])
        self._n = geom.unit(n)
        return self

    @property
    def isCreated(self):
        return self._fn is not None

    def getClosestPoint(self, point, maxDistance=float("inf")):
        q = points_np([point])[0]
        i, pos, bary = geom.closest(q, self._p)
        if np.linalg.norm(pos - q) > maxDistance:
            raise RuntimeError("(kFailure): No point of the mesh is that near")
        f = int(self._faces[i])
        tri = i - int(np.searchsorted(self._faces, f))
        return self._ns.MPointOnMesh(
            vec(self._ns, "MFloatPoint", pos), vec(self._ns, "MFloatVector", self._n[i]), f, tri, (float(bary[0]), float(bary[1]))
        )

    def getMatrix(self):
        return self._ns.MMatrix()


# Iterators


class _MeshIt(Api):
    _comp = 0

    def __init__(self, obj, comp=None):
        self._given = (obj, comp)
        self.reset(obj, comp)

    def reset(self, *args):
        if args:
            obj, comp = args[0], args[1] if len(args) > 1 else None
            self._src, self._dagp = mesh_of(obj)
            self._t = self._src.topology()
            self._items = self._pick(comp)
            self._pcache = self._ncache = None
        self._at = 0
        return self

    def _total(self):
        raise NotImplementedError

    def _pick(self, comp):
        if comp is None or comp._p is None:
            return range(self._total())
        if comp._p.kind != "comp" or comp._p._fn != self._comp:
            raise ValueError("(kInvalidParameter): The component is of another kind")
        return list(comp._p.items())

    def isDone(self):
        return self._at >= len(self._items)

    def next(self, *args):
        self._at += 1
        return self

    def __iter__(self):
        return self

    def __next__(self):
        if self.__dict__.get("_started"):
            self._at += 1
        self._started = True
        if self.isDone():
            self._started = False
            raise StopIteration
        return self

    def count(self):
        return len(self._items)

    def __len__(self):
        return len(self._items)

    @property
    def _i(self):
        if self.isDone():
            raise RuntimeError("(kFailure): The iterator is done")
        return int(self._items[self._at])

    def index(self):
        return self._i

    def setIndex(self, i):
        if not 0 <= i < self._total():
            raise IndexError("(kInvalidParameter): Argument is out of range")
        if isinstance(self._items, range):
            self._at = i
        else:
            self._items, self._at = range(self._total()), i
        return self._at

    def currentItem(self):
        c = Component(self._comp)
        c.add([self._i])
        return make_object(self._ns, c)

    def updateSurface(self):
        self._pcache = self._ncache = None
        return self

    def geomChanged(self):
        return self.updateSurface()

    def _points(self, space=2):
        if self._pcache is None or self._pcache[0] != space:
            p = self._src.points()
            m = _world_of(self, space, self._dagp)
            self._pcache = (space, p if m is None else _moved(p, m))
        return self._pcache[1]

    def _fn(self):
        fn = self._ns.MFnMesh()
        fn._src, fn._staged = self._src, {}
        if isinstance(self._src, SceneMesh):
            fn._r, fn._path, fn._dag = self._src.ref, self._dagp._path if self._dagp else None, self._dagp is not None
        return fn

    def _corner_normals(self):
        if self._ncache is None:
            self._ncache = self._src.normals()
        return self._ncache

    def _normal(self, n, space):
        return vec(self._ns, "MVector", self._fn()._vectors(np.asarray(n, dtype=np.float64)[None], space)[0])


class MItMeshVertex(_MeshIt):
    _comp = MFn.kMeshVertComponent

    def _total(self):
        return self._t.points

    def position(self, space=2):
        return vec(self._ns, "MPoint", self._points(space)[self._i])

    def setPosition(self, p, space=2):
        self._fn().setPoint(self._i, p, space)
        self._pcache = None
        return self

    def translateBy(self, v, space=2):
        return self.setPosition(self.position(space) + self._ns.MVector(v), space)

    def getConnectedVertices(self):
        return _ints(self._ns, self._t.vertex_ring(self._i))

    def getConnectedEdges(self):
        return _ints(self._ns, self._t.vertex_edges(self._i))

    def getConnectedFaces(self):
        return _ints(self._ns, self._t.vertex_faces(self._i))

    def numConnectedVertices(self):
        return len(self._t.vertex_edges(self._i))

    def numConnectedEdges(self):
        return len(self._t.vertex_edges(self._i))

    def numConnectedFaces(self):
        return len(self._t.vertex_faces(self._i))

    def connectedToFace(self, f):
        return f in self._t.vertex_faces(self._i)

    def connectedToEdge(self, e):
        return e in self._t.vertex_edges(self._i)

    def onBoundary(self):
        return any(self._t.edge_on_boundary(e) for e in self._t.vertex_edges(self._i))

    def vertexIsBoundary(self):
        return self.onBoundary()

    def getNormal(self, space=2):
        c = self._t.vertex_corners(self._i)
        n = self._corner_normals()[c].sum(axis=0) if c else np.zeros(3)
        return self._normal(geom.unit(n), space)

    def getNormals(self, space=2):
        c = self._t.vertex_corners(self._i)
        return rows(self._ns, "MVector", self._fn()._vectors(self._corner_normals()[c], space))

    def getNormalIndices(self):
        ids = self._fn()._unique_normals()[2]
        return _ints(self._ns, list(dict.fromkeys(ids[self._t.vertex_corners(self._i)].tolist())))

    def _uv_here(self, uvSet):
        return self._src.uvs(uvSet or self._src.current_uv_set())[self._t.vertex_corners(self._i)]

    def getUV(self, uvSet=""):
        uv = self._uv_here(uvSet)
        uv = uv[np.isfinite(uv).all(axis=1)]
        if not len(uv):
            raise RuntimeError("(kFailure): The vertex has no uv")
        return tuple(uv[0].tolist())

    def getUVs(self, uvSet=""):
        uv, f = self._uv_here(uvSet), self._t.corner_face[self._t.vertex_corners(self._i)]
        keep = np.isfinite(uv).all(axis=1)
        ns = self._ns
        return (
            fast_numbers(ns.MFloatArray, uv[keep, 0].tolist()),
            fast_numbers(ns.MFloatArray, uv[keep, 1].tolist()),
            _ints(ns, f[keep]),
        )

    def getUVIndices(self, uvSet=""):
        ids = self._fn()._uvs(uvSet)[1][self._t.vertex_corners(self._i)]
        return _ints(self._ns, [i for i in ids.tolist() if i >= 0])

    def numUVs(self, uvSet=""):
        return len(set(self.getUVIndices(uvSet)))

    def hasColor(self, *args):
        return bool(self._src.current_color_set())

    def getColor(self, colorSet="", face=None):
        name = colorSet or self._src.current_color_set()
        c = self._src.colors(name)
        if face is not None and not isinstance(face, str):
            return self._ns.MColor(c[self._fn()._corner(face, self._i)].tolist())
        return self._ns.MColor(c[self._t.vertex_corners(self._i)].mean(axis=0).tolist())

    def getColors(self, colorSet=""):
        c = self._src.colors(colorSet or self._src.current_color_set())
        return rows(self._ns, "MColor", c[self._t.vertex_corners(self._i)])

    def getOppositeVertex(self, e):
        return self._t.edge_other(e, self._i)


class MItMeshEdge(_MeshIt):
    _comp = MFn.kMeshEdgeComponent

    def _total(self):
        return len(self._t.edges)

    def vertexId(self, i):
        return int(self._t.edges[self._i][i])

    def point(self, i, space=2):
        return vec(self._ns, "MPoint", self._points(space)[self.vertexId(i)])

    def center(self, space=2):
        return vec(self._ns, "MPoint", self._points(space)[self._t.edges[self._i]].mean(axis=0))

    def length(self, space=2):
        a, b = self._points(space)[self._t.edges[self._i]]
        return float(np.linalg.norm(a - b))

    def setPoint(self, p, i, space=2):
        self._fn().setPoint(self.vertexId(i), p, space)
        self._pcache = None
        return self

    def getConnectedFaces(self):
        return _ints(self._ns, self._t.edge_faces(self._i))

    def numConnectedFaces(self):
        return len(self._t.edge_faces(self._i))

    def getConnectedEdges(self):
        e = self._i
        out = []
        for v in self._t.edges[e].tolist():
            out += [x for x in self._t.vertex_edges(v) if x != e and x not in out]
        return _ints(self._ns, out)

    def numConnectedEdges(self):
        return len(self.getConnectedEdges())

    def connectedToFace(self, f):
        return f in self._t.edge_faces(self._i)

    def connectedToEdge(self, e):
        return e in self.getConnectedEdges()

    def onBoundary(self):
        return self._t.edge_on_boundary(self._i)

    @property
    def isSmooth(self):
        return self._fn().isEdgeSmooth(self._i)

    def setSmoothing(self, on):
        self._fn().setEdgeSmoothing(self._i, on)
        self._ncache = None
        return self


class MItMeshPolygon(_MeshIt):
    _comp = MFn.kMeshPolygonComponent

    def _total(self):
        return self._t.faces

    def _ring(self):
        return self._t.face(self._i)

    def polygonVertexCount(self):
        return len(self._ring())

    def vertexIndex(self, k):
        return self._ring()[k]

    def getVertices(self):
        return _ints(self._ns, self._ring())

    def getPoints(self, space=2):
        return rows(self._ns, "MPoint", self._points(space)[self._ring()])

    def point(self, k, space=2):
        return vec(self._ns, "MPoint", self._points(space)[self._ring()[k]])

    def setPoint(self, p, k, space=2):
        self._fn().setPoint(self._ring()[k], p, space)
        self._pcache = None
        return self

    def setPoints(self, points, space=2):
        for k, p in enumerate(points):
            self.setPoint(p, k, space)
        return self

    def center(self, space=2):
        return vec(self._ns, "MPoint", self._points(space)[self._ring()].mean(axis=0))

    def getEdges(self):
        return _ints(self._ns, self._t.face_edges(self._i))

    def getConnectedFaces(self):
        return _ints(self._ns, self._t.face_neighbours(self._i))

    def numConnectedFaces(self):
        return len(self._t.face_neighbours(self._i))

    def getConnectedEdges(self):
        mine, out = set(self._t.face_edges(self._i)), []
        for v in self._ring():
            out += [e for e in self._t.vertex_edges(v) if e not in mine and e not in out]
        return _ints(self._ns, out)

    def numConnectedEdges(self):
        return len(self.getConnectedEdges())

    def getConnectedVertices(self):
        ring, out = set(self._ring()), []
        for v in self._ring():
            out += [w for w in self._t.vertex_ring(v) if w not in ring and w not in out]
        return _ints(self._ns, out)

    def isConnectedToFace(self, f):
        return f in self._t.face_neighbours(self._i)

    def isConnectedToEdge(self, e):
        return e in self.getConnectedEdges() or e in self._t.face_edges(self._i)

    def isConnectedToVertex(self, v):
        return v in self.getConnectedVertices() or v in self._ring()

    def onBoundary(self):
        return any(self._t.edge_on_boundary(e) for e in self._t.face_edges(self._i))

    def isConvex(self):
        p = self._points()[self._ring()]
        n = geom.newell(p)
        nxt, prv = np.roll(p, -1, axis=0), np.roll(p, 1, axis=0)
        return bool((np.cross(p - prv, nxt - p) @ n >= -1e-12).all())

    def isPlanar(self):
        p = self._points()[self._ring()]
        n = geom.unit(geom.newell(p))
        return bool(np.abs((p - p[0]) @ n).max() <= 1e-5)

    def zeroArea(self):
        return self.getArea() < 1e-10

    def isLamina(self):
        ring = set(self._ring())
        return any(set(self._t.face(f)) == ring for f in self._t.face_neighbours(self._i))

    def isStarlike(self):
        raise unsupported("MItMeshPolygon.isStarlike")

    def getArea(self, space=2):
        p = self._points(space)[self._ring()]
        return float(sum(np.linalg.norm(np.cross(p[k] - p[0], p[k + 1] - p[0])) / 2 for k in range(1, len(p) - 1))) if len(
            p
        ) < 5 else self._ear_area(p)

    @staticmethod
    def _ear_area(p):
        return float(sum(np.linalg.norm(np.cross(p[b] - p[a], p[c] - p[a])) / 2 for a, b, c in geom._ears(p)))

    def _tris(self):
        f = self._i
        o = int(self._t.offsets[f])
        ring = self._ring()
        one = geom.Topology([len(ring)], list(range(len(ring))), np.zeros((0, 2)), len(ring))
        t, _ = geom.triangulate(one, self._points()[ring])
        return t, o, ring

    def hasValidTriangulation(self):
        return len(self._ring()) >= 3

    def numTriangles(self):
        return len(self._tris()[0])

    def getTriangle(self, k, space=2):
        t, o, ring = self._tris()
        ids = [ring[c] for c in t[k]]
        return rows(self._ns, "MPoint", self._points(space)[ids]), _ints(self._ns, ids)

    def getTriangles(self, space=2):
        t, o, ring = self._tris()
        ids = [ring[c] for c in t.reshape(-1)]
        return rows(self._ns, "MPoint", self._points(space)[ids]), _ints(self._ns, ids)

    def getNormal(self, *args):
        """The face's normal, or the one at a vertex of it."""
        space = args[-1] if args else 2
        if len(args) == 2:
            c = int(self._t.offsets[self._i]) + args[0]
            return self._normal(self._corner_normals()[c], space)
        return self._normal(geom.unit(geom.newell(self._points()[self._ring()])), space)

    def getNormals(self, space=2):
        o = int(self._t.offsets[self._i])
        return rows(self._ns, "MVector", self._fn()._vectors(self._corner_normals()[o : o + len(self._ring())], space))

    def normalIndex(self, k):
        return int(self._fn()._unique_normals()[2][int(self._t.offsets[self._i]) + k])

    def _uv(self, uvSet):
        o = int(self._t.offsets[self._i])
        return self._src.uvs(uvSet or self._src.current_uv_set())[o : o + len(self._ring())]

    def hasUVs(self, uvSet=""):
        name = uvSet or self._src.current_uv_set()
        return bool(name) and bool(np.isfinite(self._uv(name)).all())

    def getUV(self, k, uvSet=""):
        uv = self._uv(uvSet)[k]
        if not np.isfinite(uv).all():
            raise RuntimeError("(kFailure): The face has no uvs")
        return tuple(uv.tolist())

    def getUVs(self, uvSet=""):
        uv = self._uv(uvSet)
        if not np.isfinite(uv).all():
            raise RuntimeError("(kFailure): The face has no uvs")
        return fast_numbers(self._ns.MFloatArray, uv[:, 0].tolist()), fast_numbers(self._ns.MFloatArray, uv[:, 1].tolist())

    def getUVIndex(self, k, uvSet=""):
        return self._fn().getPolygonUVid(self._i, k, uvSet)

    def getUVSetNames(self):
        return self._fn().getFaceUVSetNames(self._i)

    def getUVArea(self, uvSet=""):
        uv = self._uv(uvSet)
        nxt = np.roll(uv, -1, axis=0)
        return float(abs((uv[:, 0] * nxt[:, 1] - uv[:, 1] * nxt[:, 0]).sum()) / 2)

    def getUVAtPoint(self, point, space=2, uvSet=""):
        t, o, ring = self._tris()
        p = self._points(space)[ring][t]
        i, pos, bary = geom.closest(points_np([point])[0], p)
        return tuple((self._uv(uvSet)[t[i]] * bary[:, None]).sum(axis=0).tolist())

    def hasColor(self, *args):
        return bool(self._src.current_color_set())

    def getColor(self, *args):
        c = self._src.colors(self._src.current_color_set())
        o = int(self._t.offsets[self._i])
        if args and isinstance(args[0], int):
            return self._ns.MColor(c[o + args[0]].tolist())
        return self._ns.MColor(c[o : o + len(self._ring())].mean(axis=0).tolist())

    def getColors(self, colorSet=""):
        c = self._src.colors(colorSet or self._src.current_color_set())
        o = int(self._t.offsets[self._i])
        return rows(self._ns, "MColor", c[o : o + len(self._ring())])


class MItMeshFaceVertex(_MeshIt):
    _comp = MFn.kMeshVtxFaceComponent

    def _total(self):
        return len(self._t.corners)

    def _pick(self, comp):
        if comp is None or comp._p is None:
            return range(self._total())
        c = comp._p
        if c._fn == MFn.kMeshPolygonComponent:
            return [k for f in c.items() for k in range(int(self._t.offsets[f]), int(self._t.offsets[f + 1]))]
        if c._fn not in (MFn.kMeshVtxFaceComponent, MFn.kMeshFaceVertComponent):
            raise ValueError("(kInvalidParameter): The component is of another kind")
        return [int(self._t.offsets[f]) + self._t.face(f).index(v) for v, f in c.items()]

    def faceId(self):
        return int(self._t.corner_face[self._i])

    def vertexId(self):
        return int(self._t.corners[self._i])

    def faceVertexId(self):
        return self._i - int(self._t.offsets[self.faceId()])

    def index(self):
        return self.faceVertexId()

    def setIndex(self, face, vertex):
        self._items = range(self._total())
        self._at = int(self._t.offsets[face]) + vertex
        return self

    def currentItem(self):
        c = Component(MFn.kMeshVtxFaceComponent)
        c.add([(self.vertexId(), self.faceId())])
        return make_object(self._ns, c)

    def position(self, space=2):
        return vec(self._ns, "MPoint", self._points(space)[self.vertexId()])

    def getNormal(self, space=2):
        return self._normal(self._corner_normals()[self._i], space)

    def normalId(self):
        return int(self._fn()._unique_normals()[2][self._i])

    def getTangent(self, space=2, uvSet=""):
        return self._fn().getFaceVertexTangent(self.faceId(), self.vertexId(), space, uvSet)

    def getBinormal(self, space=2, uvSet=""):
        return self._fn().getBinormals(space, uvSet)[self._i]

    def tangentId(self):
        return self._i

    def hasUVs(self, uvSet=""):
        name = uvSet or self._src.current_uv_set()
        return bool(name) and bool(np.isfinite(self._src.uvs(name)[self._i]).all())

    def getUV(self, uvSet=""):
        return tuple(self._src.uvs(uvSet or self._src.current_uv_set())[self._i].tolist())

    def getUVIndex(self, uvSet=""):
        return int(self._fn()._uvs(uvSet)[1][self._i])

    def hasColor(self):
        return bool(self._src.current_color_set())

    def getColor(self, colorSet=""):
        return self._ns.MColor(self._src.colors(colorSet or self._src.current_color_set())[self._i].tolist())
