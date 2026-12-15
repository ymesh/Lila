#include "geo/InkStrokes.h"

#include "core/Profile.h"
#include "geo/Normals.h"

#include <tbb/parallel_for.h>

#include <algorithm>
#include <cmath>
#include <unordered_map>

namespace lila::geo::ink
{
namespace
{
/** A segment between two chain keys: point indices for fixed edges, triangle-edge crossings for silhouettes. */
struct Segment
{
    uint64_t ka, kb;
    glm::dvec3 a, b;
    glm::dvec3 na, nb; // surface normals at a and b
    StrokeKind kind;
};

constexpr uint64_t edgeKey(uint32_t a, uint32_t b)
{
    if (a > b)
        std::swap(a, b);
    return (uint64_t(a) + 1) << 32 | uint64_t(b);
}

/** Joins segments sharing keys into strokes, one kind at a time, walking through points where exactly two meet. */
std::vector<Stroke> chain(const std::vector<Segment>& segs)
{
    std::unordered_map<uint64_t, std::vector<uint32_t>> at;
    at.reserve(segs.size() * 2);
    for (uint32_t i = 0; i < segs.size(); ++i)
    {
        at[segs[i].ka].push_back(i);
        at[segs[i].kb].push_back(i);
    }
    std::vector<char> used(segs.size(), 0);
    std::vector<Stroke> out;
    auto other = [&](uint32_t s, uint64_t key) { return segs[s].ka == key ? segs[s].kb : segs[s].ka; };
    auto pointAt = [&](uint32_t s, uint64_t key) { return segs[s].ka == key ? segs[s].a : segs[s].b; };
    auto normalAt = [&](uint32_t s, uint64_t key) { return segs[s].ka == key ? segs[s].na : segs[s].nb; };
    auto nextFrom = [&](uint64_t key, uint32_t from) -> int64_t {
        const std::vector<uint32_t>& list = at[key];
        if (list.size() != 2)
            return -1;
        const uint32_t n = list[0] == from ? list[1] : list[0];
        return used[n] || segs[n].kind != segs[from].kind ? -1 : int64_t(n);
    };
    // Start at ends first so open strokes come out whole, then whatever is left (closed loops).
    std::vector<uint32_t> order;
    order.reserve(segs.size());
    for (uint32_t i = 0; i < segs.size(); ++i)
        if (at[segs[i].ka].size() != 2 || at[segs[i].kb].size() != 2)
            order.push_back(i);
    for (uint32_t i = 0; i < segs.size(); ++i)
        order.push_back(i);
    for (uint32_t start : order)
    {
        if (used[start])
            continue;
        used[start] = 1;
        Stroke st;
        st.kind = segs[start].kind;
        // Walk backward from ka, then forward from kb.
        std::vector<glm::dvec3> back, backNormals;
        uint64_t key = segs[start].ka;
        uint32_t cur = start;
        for (int64_t n; (n = nextFrom(key, cur)) >= 0;)
        {
            cur = uint32_t(n);
            used[cur] = 1;
            key = other(cur, key);
            back.push_back(pointAt(cur, key));
            backNormals.push_back(normalAt(cur, key));
        }
        const uint64_t backEnd = key;
        st.points.assign(back.rbegin(), back.rend());
        st.normals.assign(backNormals.rbegin(), backNormals.rend());
        st.points.push_back(segs[start].a);
        st.points.push_back(segs[start].b);
        st.normals.push_back(segs[start].na);
        st.normals.push_back(segs[start].nb);
        key = segs[start].kb;
        cur = start;
        for (int64_t n; (n = nextFrom(key, cur)) >= 0;)
        {
            cur = uint32_t(n);
            used[cur] = 1;
            key = other(cur, key);
            st.points.push_back(pointAt(cur, key));
            st.normals.push_back(normalAt(cur, key));
        }
        st.closed = key == backEnd && st.points.size() > 3;
        if (st.closed)
        {
            st.points.pop_back();
            st.normals.pop_back();
        }
        out.push_back(std::move(st));
    }
    return out;
}
/** Finds the edges where the two triangles' corner normals differ. */
void findHardEdges(StrokeMesh& sm)
{
    struct Side
    {
        uint32_t tri = 0, count = 0;
    };
    std::unordered_map<uint64_t, std::pair<Side, uint32_t>> at; // first triangle, second triangle
    at.reserve(sm.triangles.size() * 2);
    for (uint32_t t = 0; t < sm.triangles.size(); ++t)
        for (int k = 0; k < 3; ++k)
        {
            auto& e = at[edgeKey(sm.triangles[t][k], sm.triangles[t][(k + 1) % 3])];
            if (e.first.count == 0)
                e.first.tri = t;
            else
                e.second = t;
            ++e.first.count;
        }
    const auto normalAt = [&](uint32_t t, uint32_t p) {
        for (int k = 0; k < 3; ++k)
            if (sm.triangles[t][k] == p)
                return sm.cornerNormals[t][k];
        return glm::vec3(0.0f);
    };
    for (const auto& [key, e] : at)
    {
        if (e.first.count != 2)
            continue;
        const uint32_t a = uint32_t(key >> 32) - 1, b = uint32_t(key & 0xFFFFFFFFu);
        const uint32_t t0 = e.first.tri, t1 = e.second;
        if (glm::dot(normalAt(t0, a), normalAt(t1, a)) < 0.9999f || glm::dot(normalAt(t0, b), normalAt(t1, b)) < 0.9999f)
            sm.hardEdges.push_back({a, b, t0, t1});
    }
    sm.hardSides.assign(sm.triangles.size(), 0);
    for (const StrokeMesh::HardEdge& h : sm.hardEdges)
        for (uint32_t t : {h.t0, h.t1})
            for (int k = 0; k < 3; ++k)
                if (edgeKey(sm.triangles[t][k], sm.triangles[t][(k + 1) % 3]) == edgeKey(h.a, h.b))
                    sm.hardSides[t] |= uint8_t(1u << k);
}

/** Marks the hard edges that already draw as fixed edges, once both lists are made. */
void markDrawnHardEdges(StrokeMesh& sm)
{
    if (sm.hardEdges.empty())
        return;
    std::unordered_map<uint64_t, char> fixed;
    for (const StrokeMesh::Edge& e : sm.edges)
        fixed[edgeKey(e.a, e.b)] = 1;
    for (StrokeMesh::HardEdge& h : sm.hardEdges)
        h.drawn = fixed.contains(edgeKey(h.a, h.b));
}
} // namespace

std::shared_ptr<const StrokeMesh> prepare(const Mesh& mesh, const StrokeOptions& o)
{
    LILA_ZONE();
    auto out = std::make_shared<StrokeMesh>();
    StrokeMesh& sm = *out;
    std::vector<uint32_t> remap(mesh.pointCapacity(), ~0u);
    for (Index p = 0; p < mesh.pointCapacity(); ++p)
        if (mesh.pointValid(p))
        {
            remap[p] = uint32_t(sm.positions.size());
            sm.positions.push_back(mesh.position(p));
        }
    sm.normals.assign(sm.positions.size(), glm::dvec3(0.0));
    // Stored split normals win, as they do in the viewport.
    std::vector<glm::vec3> computed;
    std::span<const glm::vec3> corner = mesh.cornerAttrs().get<glm::vec3>(attr::kNormal);
    if (corner.empty())
    {
        computed = cornerNormals(mesh);
        corner = computed;
    }
    for (Index f = 0; f < mesh.faceCapacity(); ++f)
    {
        if (!mesh.faceValid(f))
            continue;
        const std::vector<Index> pts = mesh.facePoints(f);
        const std::vector<Index> corners = mesh.faceCorners(f);
        const glm::dvec3 area = mesh.faceAreaVector(f);
        for (Index p : pts)
            sm.normals[remap[p]] += area;
        const auto n = [&](size_t i) { return corners[i] < corner.size() ? corner[corners[i]] : glm::vec3(glm::normalize(area + 1e-12)); };
        for (size_t i = 1; i + 1 < pts.size(); ++i)
        {
            sm.triangles.push_back({remap[pts[0]], remap[pts[i]], remap[pts[i + 1]]});
            sm.cornerNormals.push_back({n(0), n(i), n(i + 1)});
        }
    }
    findHardEdges(sm);
    for (glm::dvec3& n : sm.normals)
    {
        const double l = glm::length(n);
        n = l > 0.0 ? n / l : glm::dvec3(0.0, 1.0, 0.0);
    }

    const std::span<const float> marked = mesh.edgeAttrs().get<float>(kMarkedAttr);
    const double creaseCos = std::cos(glm::radians(std::clamp(o.creaseAngle, 0.0, 180.0)));
    for (Index e = 0; e < mesh.edgeCapacity(); ++e)
    {
        if (!mesh.edgeValid(e))
            continue;
        const uint32_t a = remap[mesh.edgePoint(e, 0)], b = remap[mesh.edgePoint(e, 1)];
        if (a == ~0u || b == ~0u)
            continue;
        if (o.marked && e < marked.size() && marked[e] > 0.5f)
        {
            sm.edges.push_back({a, b, StrokeKind::Marked});
            continue;
        }
        const Index faces = mesh.edgeFaceCount(e);
        if (faces == 1)
        {
            if (o.borders)
                sm.edges.push_back({a, b, StrokeKind::Border});
            continue;
        }
        if (!o.creases || faces != 2)
            continue;
        const Index c = mesh.edgeCorner(e);
        const glm::dvec3 n0 = mesh.faceNormal(mesh.cornerFace(c)), n1 = mesh.faceNormal(mesh.cornerFace(mesh.cornerRadial(c)));
        if (glm::dot(n0, n1) < creaseCos)
            sm.edges.push_back({a, b, StrokeKind::Crease});
    }
    markDrawnHardEdges(sm);
    return out;
}

std::shared_ptr<const StrokeMesh> prepareTriangles(std::span<const glm::vec3> positions, std::span<const glm::vec3> normals,
                                                  std::span<const uint32_t> indices, const StrokeOptions& o)
{
    LILA_ZONE();
    auto out = std::make_shared<StrokeMesh>();
    StrokeMesh& sm = *out;
    struct PosHash
    {
        size_t operator()(const glm::vec3& v) const
        {
            const auto h = [](float f) { return std::hash<float>()(f); };
            return h(v.x) ^ (h(v.y) * 0x9E3779B97F4A7C15ull) ^ (h(v.z) * 0xC2B2AE3D27D4EB4Full);
        }
    };
    std::unordered_map<glm::vec3, uint32_t, PosHash> weld;
    weld.reserve(positions.size());
    std::vector<uint32_t> remap(positions.size());
    for (size_t i = 0; i < positions.size(); ++i)
    {
        // Adding zero turns -0 into 0, which hash alike.
        const glm::vec3 key = positions[i] + glm::vec3(0.0f);
        auto [it, fresh] = weld.try_emplace(key, uint32_t(sm.positions.size()));
        if (fresh)
            sm.positions.push_back(glm::dvec3(key));
        remap[i] = it->second;
    }
    sm.normals.assign(sm.positions.size(), glm::dvec3(0.0));
    std::vector<glm::dvec3> faceNormals;
    struct EdgeTris
    {
        uint32_t first = 0, second = 0, count = 0;
    };
    std::unordered_map<uint64_t, EdgeTris> edgeTris;
    for (size_t t = 0; t + 2 < indices.size(); t += 3)
    {
        if (indices[t] >= remap.size() || indices[t + 1] >= remap.size() || indices[t + 2] >= remap.size())
            continue;
        const glm::uvec3 tri(remap[indices[t]], remap[indices[t + 1]], remap[indices[t + 2]]);
        if (tri.x == tri.y || tri.y == tri.z || tri.x == tri.z)
            continue;
        const glm::dvec3 area = glm::cross(sm.positions[tri.y] - sm.positions[tri.x], sm.positions[tri.z] - sm.positions[tri.x]);
        const uint32_t index = uint32_t(sm.triangles.size());
        sm.triangles.push_back(tri);
        const auto vn = [&](size_t i) {
            return indices[i] < normals.size() ? normals[indices[i]] : glm::vec3(glm::normalize(area + 1e-12));
        };
        sm.cornerNormals.push_back({vn(t), vn(t + 1), vn(t + 2)});
        const double l = glm::length(area);
        faceNormals.push_back(l > 0.0 ? area / l : glm::dvec3(0.0));
        for (int k = 0; k < 3; ++k)
        {
            sm.normals[tri[k]] += area;
            EdgeTris& e = edgeTris[edgeKey(tri[k], tri[(k + 1) % 3])];
            (e.count == 0 ? e.first : e.second) = index;
            ++e.count;
        }
    }
    for (glm::dvec3& n : sm.normals)
    {
        const double l = glm::length(n);
        n = l > 0.0 ? n / l : glm::dvec3(0.0, 1.0, 0.0);
    }
    findHardEdges(sm);
    const double creaseCos = std::cos(glm::radians(std::clamp(o.creaseAngle, 0.0, 180.0)));
    for (const auto& [key, info] : edgeTris)
    {
        const uint32_t a = uint32_t(key >> 32) - 1, b = uint32_t(key & 0xFFFFFFFFu);
        if (info.count == 1 && o.borders)
            sm.edges.push_back({a, b, StrokeKind::Border});
        else if (info.count == 2 && o.creases && glm::dot(faceNormals[info.first], faceNormals[info.second]) < creaseCos)
            sm.edges.push_back({a, b, StrokeKind::Crease});
    }
    markDrawnHardEdges(sm);
    return out;
}

std::vector<Stroke> strokes(const StrokeMesh& sm, const StrokeOptions& o, const glm::dvec3& eye, bool ortho, const glm::dvec3& viewDir)
{
    LILA_ZONE();
    std::vector<Segment> segs;
    segs.reserve(sm.edges.size());
    for (const StrokeMesh::Edge& e : sm.edges)
        segs.push_back({uint64_t(e.a), uint64_t(e.b), sm.positions[e.a], sm.positions[e.b], sm.normals[e.a], sm.normals[e.b], e.kind});

    if (o.silhouettes && !sm.triangles.empty())
    {
        // Facing per triangle corner, by its shading normal: positive faces away from the eye.
        const auto facing = [&](uint32_t t, int k) {
            const uint32_t p = sm.triangles[t][k];
            const glm::dvec3 toPoint = ortho ? viewDir : sm.positions[p] - eye;
            return glm::dot(glm::dvec3(sm.cornerNormals[t][k]), toPoint);
        };
        std::vector<std::vector<Segment>> parts(std::max<size_t>(1, sm.triangles.size() / 65536 + 1));
        tbb::parallel_for(size_t(0), parts.size(), [&](size_t part) {
            const size_t begin = sm.triangles.size() * part / parts.size(), end = sm.triangles.size() * (part + 1) / parts.size();
            for (size_t t = begin; t < end; ++t)
            {
                const glm::uvec3 tri = sm.triangles[t];
                const double g[3] = {facing(uint32_t(t), 0), facing(uint32_t(t), 1), facing(uint32_t(t), 2)};
                glm::dvec3 pos[2], nrm[2];
                uint64_t key[2];
                int n = 0;
                for (int k = 0; k < 3 && n < 2; ++k)
                {
                    const int k1 = (k + 1) % 3;
                    if ((g[k] > 0.0) == (g[k1] > 0.0))
                        continue;
                    // Interpolate from the lower point index, so both triangles on a smooth edge find the same point.
                    int lo = k, hi = k1;
                    if (tri[lo] > tri[hi])
                        std::swap(lo, hi);
                    const double s = g[lo] / (g[lo] - g[hi]);
                    pos[n] = sm.positions[tri[lo]] + (sm.positions[tri[hi]] - sm.positions[tri[lo]]) * s;
                    const glm::dvec3 nl(sm.cornerNormals[t][lo]), nh(sm.cornerNormals[t][hi]);
                    nrm[n] = glm::normalize(nl + (nh - nl) * s + glm::dvec3(1e-12));
                    // A crossing on a hard edge is this triangle's own: the triangle across has other normals there.
                    key[n] = (sm.hardSides[t] >> k) & 1u ? (uint64_t(1) << 63) | (uint64_t(t) << 2) | uint64_t(k) : edgeKey(tri[k], tri[k1]);
                    ++n;
                }
                if (n == 2)
                    parts[part].push_back({key[0], key[1], pos[0], pos[1], nrm[0], nrm[1], StrokeKind::Silhouette});
            }
        });
        for (std::vector<Segment>& p : parts)
            segs.insert(segs.end(), p.begin(), p.end());
        // Along a hard edge whose two sides face opposite ways, the silhouette is the edge itself, unless it already draws.
        for (const StrokeMesh::HardEdge& h : sm.hardEdges)
        {
            if (h.drawn)
                continue;
            const auto mid = [&](uint32_t t) {
                double sum = 0.0;
                for (int k = 0; k < 3; ++k)
                    if (sm.triangles[t][k] == h.a || sm.triangles[t][k] == h.b)
                        sum += facing(t, k);
                return sum;
            };
            if ((mid(h.t0) > 0.0) != (mid(h.t1) > 0.0))
                segs.push_back({uint64_t(h.a), uint64_t(h.b), sm.positions[h.a], sm.positions[h.b], sm.normals[h.a], sm.normals[h.b],
                                StrokeKind::Silhouette});
        }
    }
    return chain(segs);
}
} // namespace lila::geo::ink
