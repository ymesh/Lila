#include "geo/PrimitiveOrder.h"

#include "core/Profile.h"

#include <algorithm>
#include <map>
#include <numeric>
#include <optional>

namespace lila::geo
{
namespace
{
using Pair = std::pair<Index, Index>;

Pair sorted(Index a, Index b) { return {std::min(a, b), std::max(a, b)}; }

/** What goes where: each list holds the elements of the source mesh in their new order, edges as pairs of new points. */
struct Order
{
    std::vector<Index> points, faces;
    std::vector<Pair> edges;
};

bool whole(std::vector<Index> order, size_t count)
{
    std::ranges::sort(order);
    if (order.size() != count)
        return false;
    for (size_t i = 0; i < count; ++i)
        if (order[i] != Index(i))
            return false;
    return true;
}

bool apply(Mesh& m, const Order& o)
{
    if (!whole(o.points, m.pointCapacity()) || !whole(o.faces, m.faceCapacity()) || o.edges.size() != m.edgeCapacity())
        return false;
    std::vector<Index> to(o.points.size());
    for (size_t i = 0; i < o.points.size(); ++i)
        to[o.points[i]] = Index(i);
    std::map<Pair, Index> source;
    for (Index e = 0; e < m.edgeCapacity(); ++e)
        source[sorted(to[m.edgePoint(e, 0)], to[m.edgePoint(e, 1)])] = e;
    for (const Pair& e : o.edges)
        if (!source.contains(sorted(e.first, e.second)))
            return false;

    Mesh out;
    out.reserve(m.pointCapacity(), m.edgeCapacity(), m.faceCapacity(), m.cornerCapacity());
    out.pointAttrs().mergeLayout(m.pointAttrs());
    out.edgeAttrs().mergeLayout(m.edgeAttrs());
    out.faceAttrs().mergeLayout(m.faceAttrs());
    out.cornerAttrs().mergeLayout(m.cornerAttrs());
    for (size_t i = 0; i < o.points.size(); ++i)
        out.pointAttrs().copyFrom(m.pointAttrs(), out.addPoint(m.position(o.points[i])), o.points[i]);
    for (const Pair& e : o.edges)
        out.edgeAttrs().copyFrom(m.edgeAttrs(), out.addEdge(e.first, e.second), source[sorted(e.first, e.second)]);
    for (Index f : o.faces)
    {
        std::vector<Index> points = m.facePoints(f);
        const std::vector<Index> corners = m.faceCorners(f);
        for (Index& p : points)
            p = to[p];
        const Index made = out.addFace(points);
        if (made == kInvalid)
            return false;
        out.faceAttrs().copyFrom(m.faceAttrs(), made, f);
        const std::vector<Index> now = out.faceCorners(made);
        for (size_t k = 0; k < now.size(); ++k)
            out.cornerAttrs().copyFrom(m.cornerAttrs(), now[k], corners[k]);
    }
    if (out.edgeCapacity() != m.edgeCapacity())
        return false;
    out.materialNames() = m.materialNames();
    m = std::move(out);
    return true;
}

std::vector<Index> counted(size_t n)
{
    std::vector<Index> v(n);
    std::iota(v.begin(), v.end(), Index(0));
    return v;
}

/** The edges of a mesh not yet listed, in the order its faces reach them, as pairs of new points. */
void addRest(const Mesh& m, Order& o)
{
    std::vector<Index> to(m.pointCapacity());
    for (size_t i = 0; i < o.points.size(); ++i)
        to[o.points[i]] = Index(i);
    std::map<Pair, bool> have;
    for (const Pair& e : o.edges)
        have[sorted(e.first, e.second)] = true;
    for (Index f : o.faces)
    {
        const std::vector<Index> p = m.facePoints(f);
        for (size_t k = 0; k < p.size(); ++k)
        {
            const Pair e = {to[p[k]], to[p[(k + 1) % p.size()]]};
            if (!have[sorted(e.first, e.second)])
                o.edges.push_back(e);
            have[sorted(e.first, e.second)] = true;
        }
    }
}

/** Rows of points around the cube from the bottom of the front: up it, back over the top, down the back, forward underneath. */
std::optional<Order> cubeOrder(const Mesh& m, const glm::ivec3& s)
{
    // The points inside a subdivided left or right side belong to no row.
    if (s.y > 1 && s.z > 1)
        return std::nullopt;
    const Bounds b = m.bounds();
    std::map<std::array<int, 3>, Index> at;
    for (Index p = 0; p < m.pointCapacity(); ++p)
    {
        const glm::dvec3 t = (m.position(p) - b.min) / (b.max - b.min) * glm::dvec3(s);
        at[{int(std::lround(t.x)), int(std::lround(t.y)), int(std::lround(t.z))}] = p;
    }
    std::vector<std::pair<int, int>> rows; // y, z
    for (int y = 0; y <= s.y; ++y)
        rows.emplace_back(y, s.z);
    for (int z = s.z - 1; z >= 0; --z)
        rows.emplace_back(s.y, z);
    for (int y = s.y - 1; y >= 0; --y)
        rows.emplace_back(y, 0);
    for (int z = 1; z < s.z; ++z)
        rows.emplace_back(0, z);
    Order o;
    for (const auto& [y, z] : rows)
        for (int x = 0; x <= s.x; ++x)
        {
            const auto it = at.find({x, y, z});
            if (it == at.end())
                return std::nullopt;
            o.points.push_back(it->second);
        }
    const Index w = Index(s.x + 1);
    const Index n = Index(rows.size());
    for (Index r = 0; r < n; ++r)
        for (Index x = 0; x + 1 < w; ++x)
            o.edges.emplace_back(r * w + x, r * w + x + 1);
    for (Index r = 0; r < n; ++r)
        for (Index x = 0; x < w; ++x)
            o.edges.emplace_back(r * w + x, (r + 1) % n * w + x);
    o.faces = counted(m.faceCapacity());
    addRest(m, o);
    return o;
}

/** Each point's edge to its right, then the one to the row behind. */
Order planeOrder(const Mesh& m, const glm::ivec3& s)
{
    Order o{counted(m.pointCapacity()), counted(m.faceCapacity()), {}};
    const Index w = Index(s.x + 1), d = Index(s.z + 1);
    for (Index r = 0; r < d; ++r)
        for (Index x = 0; x < w; ++x)
        {
            if (x + 1 < w)
                o.edges.emplace_back(r * w + x, r * w + x + 1);
            if (r + 1 < d)
                o.edges.emplace_back(r * w + x, (r + 1) * w + x);
        }
    return o;
}

/** Rings from the bottom, each starting a step round from +X; the points on the axis last. Sides, then the caps. */
std::optional<Order> roundOrder(const Mesh& m, PrimitiveKind kind, const glm::ivec3& s)
{
    const Index n = Index(s.x);
    Order o;
    std::vector<Index> rim, axis;
    for (Index p = 0; p < m.pointCapacity(); ++p)
        (glm::length(glm::dvec2(m.position(p).x, m.position(p).z)) < 1e-9 ? axis : rim).push_back(p);
    const Index rings = Index(kind == PrimitiveKind::Cylinder ? s.y + 1 : kind == PrimitiveKind::Cone ? s.y : s.y - 1);
    if (rim.size() != size_t(n) * rings)
        return std::nullopt;
    std::vector<int> ringOf(m.pointCapacity(), -1);
    for (size_t i = 0; i < rim.size(); ++i)
        ringOf[rim[i]] = int(i / n);
    for (Index r = 0; r < rings; ++r)
        for (Index k = 0; k < n; ++k)
            o.points.push_back(rim[r * n + (k + 1) % n]);
    const Index firstAxis = Index(o.points.size());
    o.points.insert(o.points.end(), axis.begin(), axis.end());

    const Bounds b = m.bounds();
    std::vector<Index> sides, tips, bottom, top;
    for (Index f = 0; f < m.faceCapacity(); ++f)
    {
        bool flat = true, pole = false;
        const std::vector<Index> p = m.facePoints(f);
        for (Index q : p)
        {
            flat = flat && std::abs(m.position(q).y - m.position(p[0]).y) < 1e-9;
            pole = pole || ringOf[q] < 0;
        }
        const bool low = m.position(p[0]).y < 0.5 * (b.min.y + b.max.y);
        if (flat)
            (low ? bottom : top).push_back(f);
        else if (pole && kind == PrimitiveKind::Sphere)
            (ringOf[p[0]] == 0 || ringOf[p[1]] == 0 ? bottom : top).push_back(f);
        else
            (pole ? tips : sides).push_back(f);
    }
    const auto turned = [&](const std::vector<Index>& faces) {
        for (size_t i = 0; i < faces.size(); ++i)
            o.faces.push_back(faces.size() % n ? faces[i] : faces[i / n * n + (i % n + 1) % n]);
    };
    // A two-ring sphere's caps share their only ring, so which ring a cap touches doesn't tell them apart.
    if (kind == PrimitiveKind::Sphere && rings == 1)
    {
        std::vector<Index> all = bottom;
        all.insert(all.end(), top.begin(), top.end());
        bottom.clear();
        top.clear();
        for (Index f : all)
            (m.faceCentroid(f).y < 0.5 * (b.min.y + b.max.y) ? bottom : top).push_back(f);
    }
    turned(sides);
    turned(tips);
    turned(bottom);
    turned(top);

    for (Index r = 0; r < rings; ++r)
        for (Index k = 0; k < n; ++k)
            o.edges.emplace_back(r * n + k, r * n + (k + 1) % n);
    for (Index r = 0; r + 1 < rings; ++r)
        for (Index k = 0; k < n; ++k)
            o.edges.emplace_back(r * n + k, (r + 1) * n + k);
    if (kind == PrimitiveKind::Sphere)
        for (Index k = 0; k < n; ++k)
            o.edges.emplace_back(firstAxis, k);
    if (kind != PrimitiveKind::Cylinder)
        for (Index k = 0; k < n; ++k)
            o.edges.emplace_back((rings - 1) * n + k, Index(o.points.size() - 1));
    addRest(m, o);
    return o;
}
} // namespace

bool mayaOrder(Mesh& m, PrimitiveKind kind, const glm::ivec3& subdivisions)
{
    LILA_ZONE();

    std::optional<Order> o;
    if (kind == PrimitiveKind::Cube)
        o = cubeOrder(m, subdivisions);
    else if (kind == PrimitiveKind::Plane)
        o = planeOrder(m, subdivisions);
    else
        o = roundOrder(m, kind, subdivisions);
    return o && apply(m, *o);
}
} // namespace lila::geo
