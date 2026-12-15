"""Mesh topology and queries on numpy arrays: adjacency, triangles, closest points, rays, unique uvs and normals."""

import numpy as np


class Topology:
    """Connectivity of a mesh: face counts and corners, edges, and what is worked out from them when first asked for."""

    def __init__(self, counts, corners, edges, points):
        self.counts = np.asarray(counts, dtype=np.int64)
        self.corners = np.asarray(corners, dtype=np.int64)
        self.edges = np.asarray(edges, dtype=np.int64).reshape(-1, 2)
        self.points = int(points)
        # Set when the mesh this came from is held: then its points are this one's for good, and what depends on them can be kept.
        self.version = self.view = None
        self.offsets = np.concatenate(([0], np.cumsum(self.counts)))

    def _lazy(self, name, make):
        v = self.__dict__.get(name)
        if v is None:
            v = self.__dict__[name] = make()
        return v

    @property
    def faces(self):
        return len(self.counts)

    def face(self, f):
        return self.corners[self.offsets[f] : self.offsets[f + 1]].tolist()

    @property
    def corner_face(self):
        return self._lazy("_cf", lambda: np.repeat(np.arange(len(self.counts)), self.counts))

    @property
    def next_corner(self):
        def make():
            n = np.arange(1, len(self.corners) + 1)
            ends = self.offsets[1:][self.counts > 0] - 1
            n[ends] = self.offsets[:-1][self.counts > 0]
            return n

        return self._lazy("_next", make)

    @property
    def corner_edge(self):
        """The edge from each corner to the next one around its face."""

        def make():
            a, b = self.corners, self.corners[self.next_corner] if len(self.corners) else self.corners
            key = np.minimum(a, b) * (self.points + 1) + np.maximum(a, b)
            e = np.sort(self.edges, axis=1)
            have = e[:, 0] * (self.points + 1) + e[:, 1]
            order = np.argsort(have, kind="stable")
            at = np.searchsorted(have[order], key)
            return order[at]

        return self._lazy("_ce", make)

    def face_edges(self, f):
        return self.corner_edge[self.offsets[f] : self.offsets[f + 1]].tolist()

    @staticmethod
    def _group(keys, values, n):
        order = np.lexsort((values, keys))
        starts = np.searchsorted(keys[order], np.arange(n + 1))
        return values[order], starts

    @property
    def _edge_faces(self):
        return self._lazy("_ef", lambda: self._group(self.corner_edge, self.corner_face, len(self.edges)))

    def edge_faces(self, e):
        v, s = self._edge_faces
        return v[s[e] : s[e + 1]].tolist()

    @property
    def _vertex_corners(self):
        return self._lazy("_vc", lambda: self._group(self.corners, np.arange(len(self.corners)), self.points))

    def vertex_corners(self, v):
        a, s = self._vertex_corners
        return a[s[v] : s[v + 1]].tolist()

    def vertex_faces(self, v):
        out = []
        for c in self.vertex_corners(v):
            f = int(self.corner_face[c])
            if f not in out:
                out.append(f)
        return out

    @property
    def _vertex_edges(self):
        def make():
            ends = self.edges.reshape(-1)
            return self._group(ends, np.repeat(np.arange(len(self.edges)), 2), self.points)

        return self._lazy("_ve", make)

    def vertex_edges(self, v):
        a, s = self._vertex_edges
        return a[s[v] : s[v + 1]].tolist()

    def edge_other(self, e, v):
        a, b = self.edges[e].tolist()
        return b if a == v else a

    def vertex_ring(self, v):
        """The vertices one edge away, in the order of the edges."""
        return [self.edge_other(e, v) for e in self.vertex_edges(v)]

    def edge_on_boundary(self, e):
        v, s = self._edge_faces
        return int(s[e + 1] - s[e]) < 2

    def face_neighbours(self, f):
        out = []
        for e in self.face_edges(f):
            for g in self.edge_faces(e):
                if g != f and g not in out:
                    out.append(g)
        return out

    def triangles(self, points):
        """(T, 3) corners of each triangle, and each triangle's face."""
        if self.view is None or points.ctypes.data != self.view.ctypes.data:
            return triangulate(self, points)
        return self._lazy("_tri", lambda: triangulate(self, points))


def triangulate(topo, points):
    counts, offsets, corners = topo.counts, topo.offsets, topo.corners
    parts, faces = [], []
    tri = np.nonzero(counts == 3)[0]
    if len(tri):
        o = offsets[tri]
        parts.append(np.stack((o, o + 1, o + 2), axis=1))
        faces.append(tri)
    quad = np.nonzero(counts == 4)[0]
    if len(quad):
        o = offsets[quad]
        p = points[corners[np.stack((o, o + 1, o + 2, o + 3), axis=1)]]
        n = np.cross(p[:, 2] - p[:, 0], p[:, 3] - p[:, 1])
        a = np.einsum("ij,ij->i", np.cross(p[:, 1] - p[:, 0], p[:, 2] - p[:, 0]), n)
        b = np.einsum("ij,ij->i", np.cross(p[:, 2] - p[:, 0], p[:, 3] - p[:, 0]), n)
        flip = (a < 0) | (b < 0)
        one = np.where(flip[:, None], np.stack((o, o + 1, o + 3), axis=1), np.stack((o, o + 1, o + 2), axis=1))
        two = np.where(flip[:, None], np.stack((o + 1, o + 2, o + 3), axis=1), np.stack((o, o + 2, o + 3), axis=1))
        parts.append(np.stack((one, two), axis=1).reshape(-1, 3))
        faces.append(np.repeat(quad, 2))
    for f in np.nonzero(counts > 4)[0].tolist():
        o = int(offsets[f])
        ears = _ears(points[corners[o : o + int(counts[f])]])
        parts.append(np.array(ears) + o)
        faces.append(np.full(len(ears), f))
    if not parts:
        return np.zeros((0, 3), dtype=np.int64), np.zeros(0, dtype=np.int64)
    t, f = np.concatenate(parts), np.concatenate(faces)
    order = np.argsort(f, kind="stable")
    return t[order], f[order]


def newell(p):
    q = np.roll(p, -1, axis=0)
    return np.array(
        [
            ((p[:, 1] - q[:, 1]) * (p[:, 2] + q[:, 2])).sum(),
            ((p[:, 2] - q[:, 2]) * (p[:, 0] + q[:, 0])).sum(),
            ((p[:, 0] - q[:, 0]) * (p[:, 1] + q[:, 1])).sum(),
        ]
    )


def _ears(p):
    n = newell(p)
    drop = int(np.argmax(np.abs(n)))
    keep = [k for k in range(3) if k != drop]
    flat = p[:, keep]
    sign = n[drop] * (-1 if drop == 1 else 1)
    if sign < 0:
        flat = flat * np.array([-1.0, 1.0])

    def area(a, b, c):
        return (flat[b][0] - flat[a][0]) * (flat[c][1] - flat[a][1]) - (flat[b][1] - flat[a][1]) * (flat[c][0] - flat[a][0])

    ring, out = list(range(len(p))), []
    while len(ring) > 3:
        for k in range(len(ring)):
            a, b, c = ring[k - 1], ring[k], ring[(k + 1) % len(ring)]
            if area(a, b, c) <= 0:
                continue
            if any(area(a, b, q) >= 0 and area(b, c, q) >= 0 and area(c, a, q) >= 0 for q in ring if q not in (a, b, c)):
                continue
            out.append((a, b, c))
            del ring[k]
            break
        else:
            out += [(ring[0], ring[k], ring[k + 1]) for k in range(1, len(ring) - 1)]
            return out
    out.append(tuple(ring))
    return out


def face_normals(topo, points):
    """(F, 3) unit normals of faces, by Newell's sum."""
    p = points[topo.corners]
    q = p[topo.next_corner] if len(p) else p
    each = np.stack(
        (
            (p[:, 1] - q[:, 1]) * (p[:, 2] + q[:, 2]),
            (p[:, 2] - q[:, 2]) * (p[:, 0] + q[:, 0]),
            (p[:, 0] - q[:, 0]) * (p[:, 1] + q[:, 1]),
        ),
        axis=1,
    )
    n = np.zeros((topo.faces, 3))
    np.add.at(n, topo.corner_face, each)
    return unit(n)


def face_areas(topo, points):
    t, f = topo.triangles(points)
    p = points[topo.corners[t]]
    a = np.linalg.norm(np.cross(p[:, 1] - p[:, 0], p[:, 2] - p[:, 0]), axis=1) / 2
    out = np.zeros(topo.faces)
    np.add.at(out, f, a)
    return out


def unit(v):
    n = np.linalg.norm(v, axis=-1, keepdims=True)
    return np.divide(v, n, out=np.zeros_like(v), where=n > 0)


def vertex_normals(topo, points, angle_weighted):
    fn = face_normals(topo, points)
    w = np.ones(len(topo.corners))
    if angle_weighted:
        w = corner_angles(topo, points)
    n = np.zeros((topo.points, 3))
    np.add.at(n, topo.corners, fn[topo.corner_face] * w[:, None])
    return unit(n)


def vertex_normal(topo, points, v, angle_weighted):
    """vertex_normals for one vertex."""
    total = np.zeros(3)
    for c in topo.vertex_corners(v):
        ring = points[topo.face(int(topo.corner_face[c]))]
        n = unit(newell(ring))
        if angle_weighted:
            k = c - int(topo.offsets[topo.corner_face[c]])
            a, b = unit(ring[(k + 1) % len(ring)] - ring[k]), unit(ring[k - 1] - ring[k])
            n = n * np.arccos(np.clip(a @ b, -1, 1))
        total += n
    return unit(total)


def corner_angles(topo, points):
    nxt = topo.next_corner
    prev = np.empty_like(nxt)
    prev[nxt] = np.arange(len(nxt))
    p = points[topo.corners]
    a, b = unit(p[nxt] - p), unit(p[prev] - p)
    return np.arccos(np.clip(np.einsum("ij,ij->i", a, b), -1, 1))


def closest_on_triangles(point, a, b, c):
    """The nearest point of every triangle to one point, and its barycentric weights: (T, 3), (T, 3)."""
    ab, ac, ap = b - a, c - a, point - a
    d1, d2 = np.einsum("ij,ij->i", ab, ap), np.einsum("ij,ij->i", ac, ap)
    bp = point - b
    d3, d4 = np.einsum("ij,ij->i", ab, bp), np.einsum("ij,ij->i", ac, bp)
    cp = point - c
    d5, d6 = np.einsum("ij,ij->i", ab, cp), np.einsum("ij,ij->i", ac, cp)
    va, vb, vc = d3 * d6 - d5 * d4, d5 * d2 - d1 * d6, d1 * d4 - d3 * d2
    with np.errstate(divide="ignore", invalid="ignore"):
        total = va + vb + vc
        v, w = vb / total, vc / total
        t_ab, t_ac = d1 / (d1 - d3), d2 / (d2 - d6)
        t_bc = (d4 - d3) / ((d4 - d3) + (d5 - d6))
    one, zero = np.ones(len(a)), np.zeros(len(a))
    conds = [
        (d1 <= 0) & (d2 <= 0),
        (d3 >= 0) & (d4 <= d3),
        (vc <= 0) & (d1 >= 0) & (d3 <= 0),
        (d6 >= 0) & (d5 <= d6),
        (vb <= 0) & (d2 >= 0) & (d6 <= 0),
        (va <= 0) & ((d4 - d3) >= 0) & ((d5 - d6) >= 0),
    ]
    v = np.select(conds, [zero, one, t_ab, zero, zero, 1 - t_bc], v)
    w = np.select(conds, [zero, zero, zero, one, t_ac, t_bc], w)
    v, w = np.nan_to_num(v), np.nan_to_num(w)
    bary = np.stack((1 - v - w, v, w), axis=1)
    return a * bary[:, :1] + b * bary[:, 1:2] + c * bary[:, 2:], bary


def closest(point, tri_points):
    """(triangle, position, barycentric) of the nearest triangle to a point."""
    pos, bary = closest_on_triangles(point, tri_points[:, 0], tri_points[:, 1], tri_points[:, 2])
    d = ((pos - point) ** 2).sum(axis=1)
    i = int(np.argmin(d))
    return i, pos[i], bary[i]


def rays(origin, direction, tri_points, tolerance=1e-6):
    """Every hit of a line with the triangles: indices, parameters (signed) and the second and third barycentrics."""
    a, e1, e2 = tri_points[:, 0], tri_points[:, 1] - tri_points[:, 0], tri_points[:, 2] - tri_points[:, 0]
    h = np.cross(direction, e2)
    det = np.einsum("ij,ij->i", e1, h)
    with np.errstate(divide="ignore", invalid="ignore"):
        inv = 1.0 / det
        s = origin - a
        u = np.einsum("ij,ij->i", s, h) * inv
        q = np.cross(s, e1)
        v = (q @ direction) * inv
        t = np.einsum("ij,ij->i", e2, q) * inv
        ok = (np.abs(det) > 1e-300) & (u >= -tolerance) & (v >= -tolerance) & (u + v <= 1 + tolerance) & np.isfinite(t)
    i = np.nonzero(ok)[0]
    return i, t[i], u[i], v[i]


def unique_rows(keys, values):
    """Numbers distinct (key, value row) pairs in the order first met: (ids per row, index of each id's first row)."""
    rows = np.concatenate((np.asarray(keys, dtype=np.float64)[:, None], np.asarray(values, dtype=np.float64)), axis=1)
    _, first, inv = np.unique(rows, axis=0, return_index=True, return_inverse=True)
    inv = inv.reshape(-1)
    order = np.argsort(first, kind="stable")
    rank = np.empty(len(order), dtype=np.int64)
    rank[order] = np.arange(len(order))
    return rank[inv], first[order]


def shells(n, groups):
    """Connected groups of 0..n-1, numbered by their lowest member; `groups` are (a, b) index arrays that belong together."""
    label = np.arange(n)
    a, b = groups
    while True:
        low = np.minimum(label[a], label[b])
        new = label.copy()
        np.minimum.at(new, a, low)
        np.minimum.at(new, b, low)
        new = new[new]
        if np.array_equal(new, label):
            break
        label = new
    used, ids = np.unique(label, return_inverse=True)
    return len(used), ids.reshape(-1)
