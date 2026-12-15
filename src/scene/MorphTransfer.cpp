#include "scene/Morphs.h"

#include "ops/Command.h"
#include "core/Profile.h"
#include "deform/Deform.h"
#include "deform/DeformUtil.h"
#include "geo/Bvh.h"
#include "geo/Mesh.h"
#include "geo/Normals.h"
#include "geo/Triangulate.h"

#include <tbb/enumerable_thread_specific.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <limits>
#include <numeric>
#include <queue>
#include <unordered_map>
#include <unordered_set>

namespace lila::scene::morphs
{
namespace
{
geo::Mesh transferWorldCopy(const geo::Mesh& m, const glm::dmat4& world)
{
    geo::Mesh out(m);
    for (geo::Index p = 0; p < out.pointCapacity(); ++p)
        if (out.pointValid(p))
            out.setPosition(p, glm::dvec3(world * glm::dvec4(out.position(p), 1.0)));
    return out;
}

/** One uv per point: the first live corner's. Seam points get either side, which lands on the same source spot when layouts match. */
std::vector<glm::dvec2> transferPointUvs(const geo::Mesh& m, std::span<const glm::vec2> uv, std::vector<char>& has)
{
    std::vector<glm::dvec2> out(m.pointCapacity(), glm::dvec2(0.0));
    has.assign(m.pointCapacity(), 0);
    for (geo::Index c = 0; c < m.cornerCapacity() && c < uv.size(); ++c)
        if (m.cornerValid(c))
            if (geo::Index p = m.cornerPoint(c); !has[p])
            {
                out[p] = glm::dvec2(uv[c]);
                has[p] = 1;
            }
    return out;
}

/** Connected pieces of a mesh: a shell id per point. */
std::vector<uint32_t> transferShells(const geo::Mesh& m)
{
    std::vector<uint32_t> parent(m.pointCapacity());
    std::iota(parent.begin(), parent.end(), 0u);
    auto root = [&](uint32_t a) {
        while (parent[a] != a)
            a = parent[a] = parent[parent[a]];
        return a;
    };
    for (geo::Index c = 0; c < m.cornerCapacity(); ++c)
        if (m.cornerValid(c))
            if (uint32_t a = root(m.cornerPoint(c)), b = root(m.cornerNextPoint(c)); a != b)
                parent[std::max(a, b)] = std::min(a, b);
    for (uint32_t p = 0; p < parent.size(); ++p)
        parent[p] = root(p);
    return parent;
}

struct TransferHit
{
    geo::Index tri = geo::kInvalid;
    glm::dvec3 bary{0.0};
};

/** The nearest triangle ok() accepts, looking a little wider than the plain closest point each round. */
template <class Ok> TransferHit transferSearch(const geo::MeshBvh& bvh, const glm::dvec3& wp, const geo::BvhClosest& c, double avgEdge, Ok&& ok)
{
    if (ok(c.triangle))
        return {c.triangle, c.bary};
    TransferHit best;
    double bestDist = std::numeric_limits<double>::max();
    double r = std::max(c.distance * 4.0, avgEdge * 3.0);
    for (int grow = 0; grow < 3 && best.tri == geo::kInvalid; ++grow, r *= 3.0)
    {
        geo::Bounds box;
        box.extend(wp - glm::dvec3(r));
        box.extend(wp + glm::dvec3(r));
        for (geo::Index tri : bvh.overlapping(box))
        {
            if (!ok(tri))
                continue;
            glm::dvec3 a, b, cc, bary;
            bvh.trianglePoints(tri, a, b, cc);
            const double d = glm::length(deform::closestOnTriangle(wp, a, b, cc, bary) - wp);
            if (d < bestDist && d <= r)
            {
                bestDist = d;
                best = {tri, bary};
            }
        }
    }
    return best;
}

/** Whether two spots on the source are joined by its surface within limit, walking its edges (a little longer than the true path). */
bool transferJoined(const geo::Mesh& src, const deform::Adjacency& adj, const uint32_t* ca, const glm::dvec3& spotA, const uint32_t* cb,
                    const glm::dvec3& spotB, double limit, std::unordered_map<uint32_t, double>& dist)
{
    dist.clear();
    using Item = std::pair<double, uint32_t>;
    std::priority_queue<Item, std::vector<Item>, std::greater<>> open;
    for (int i = 0; i < 3; ++i)
    {
        const double d = glm::length(src.position(ca[i]) - spotA);
        if (auto it = dist.find(ca[i]); it == dist.end() || d < it->second)
        {
            dist[ca[i]] = d;
            open.push({d, ca[i]});
        }
    }
    while (!open.empty())
    {
        auto [d, p] = open.top();
        open.pop();
        if (d > limit)
            return false;
        if (d > dist[p])
            continue;
        for (int i = 0; i < 3; ++i)
            if (cb[i] == p && d + glm::length(src.position(p) - spotB) <= limit)
                return true;
        for (uint32_t k = adj.offsets[p]; k < adj.offsets[p + 1]; ++k)
        {
            const uint32_t q = adj.neighbors[k];
            const double nd = d + glm::length(src.position(q) - src.position(p));
            if (nd > limit)
                continue;
            if (auto it = dist.find(q); it == dist.end() || nd < it->second)
            {
                dist[q] = nd;
                open.push({nd, q});
            }
        }
    }
    return false;
}
} // namespace

Transfer bindTransfer(const geo::Mesh& source, const glm::dmat4& sourceWorld, const geo::Mesh& dest, const glm::dmat4& destWorld, const TransferOptions& o)
{
    LILA_ZONE();
    Transfer t;
    t.toDest = glm::inverse(glm::dmat3(destWorld)) * glm::dmat3(sourceWorld);
    const size_t n = dest.pointCapacity();
    t.corners.assign(n * 3, 0);
    t.bary.assign(n, glm::dvec3(0.0));
    t.distance.assign(n, 0.0);

    const geo::Mesh src = transferWorldCopy(source, sourceWorld);
    const geo::Mesh dst = transferWorldCopy(dest, destWorld);
    geo::Triangulation tris = geo::triangulate(src);
    if (tris.triangleCount() == 0)
        throw CommandError("the source has no faces");
    geo::MeshBvh bvh;
    bvh.build(src, tris);

    const size_t triCount = tris.triangleCount();
    std::vector<glm::dvec3> triNormal(triCount);
    double edgeSum = 0.0;
    for (size_t k = 0; k < triCount; ++k)
    {
        glm::dvec3 a, b, c;
        bvh.trianglePoints(geo::Index(k), a, b, c);
        const glm::dvec3 nn = glm::cross(b - a, c - a);
        const double l = glm::length(nn);
        triNormal[k] = l > 1e-14 ? nn / l : glm::dvec3(0.0);
        edgeSum += glm::length(b - a);
    }
    const double avgEdge = std::max(edgeSum / double(triCount), 1e-6);
    const double cosLimit = std::cos(glm::radians(std::clamp(o.normalAngle, 0.0, 180.0)));
    auto triPoint = [&](geo::Index tri, int i) { return uint32_t(src.cornerPoint(tris.corners[size_t(tri) * 3 + i])); };

    std::vector<glm::vec3> normals = geo::pointNormals(dst);

    // UV layouts: the source's triangles flattened into the uv plane, searched like a surface.
    geo::MeshBvh uvBvh;
    std::vector<glm::dvec2> destUv;
    std::vector<char> destHasUv;
    if (o.uv)
    {
        std::span<const glm::vec2> su = source.cornerAttrs().get<glm::vec2>(o.uvSet);
        std::span<const glm::vec2> du = dest.cornerAttrs().get<glm::vec2>(o.uvSet);
        if (su.empty() || du.empty())
            throw CommandError("uv matching needs the uv set " + o.uvSet + " on both meshes");
        std::vector<glm::vec3> soup(triCount * 3);
        for (size_t k = 0; k < triCount * 3; ++k)
            soup[k] = glm::vec3(su[tris.corners[k]], 0.0f);
        uvBvh.buildSoup(soup);
        destUv = transferPointUvs(dest, du, destHasUv);
    }

    // Border points (the edge of a lip, an eyelid rim) point inward along the surface toward their own faces.
    const deform::Adjacency dstAdj = deform::pointAdjacency(dst);
    std::vector<glm::dvec3> inward(n, glm::dvec3(0.0));
    for (size_t p = 0; p < n && p < dstAdj.boundary.size(); ++p)
    {
        if (!dstAdj.boundary[p] || dstAdj.offsets[p] == dstAdj.offsets[p + 1])
            continue;
        glm::dvec3 mean(0.0);
        for (uint32_t k = dstAdj.offsets[p]; k < dstAdj.offsets[p + 1]; ++k)
            mean += dst.position(dstAdj.neighbors[k]);
        glm::dvec3 v = mean / double(dstAdj.offsets[p + 1] - dstAdj.offsets[p]) - dst.position(geo::Index(p));
        const glm::dvec3 pn = p < normals.size() ? glm::dvec3(normals[p]) : glm::dvec3(0.0);
        v -= pn * glm::dot(v, pn);
        if (glm::length(v) > 1e-9)
            inward[p] = glm::normalize(v);
    }

    std::vector<TransferHit> hit(n);
    std::vector<char> byUv(n, 0), fellBack(n, 0);
    auto facing = [&](size_t p, geo::Index tri) {
        const glm::dvec3 pn = p < normals.size() ? glm::dvec3(normals[p]) : glm::dvec3(0.0);
        if (glm::dot(pn, pn) > 1e-12 && glm::dot(triNormal[tri], pn) < cosLimit)
            return false;
        if (inward[p] == glm::dvec3(0.0))
            return true;
        // A border point that lands on a triangle's edge, off its face, takes it only when the triangle lies on its own side.
        glm::dvec3 a, b, c, bary;
        bvh.trianglePoints(tri, a, b, c);
        const glm::dvec3 on = deform::closestOnTriangle(dst.position(geo::Index(p)), a, b, c, bary);
        if (std::min({bary.x, bary.y, bary.z}) > 1e-6)
            return true;
        return glm::dot((a + b + c) / 3.0 - on, inward[p]) > 0.0;
    };
    deform::parallelPoints(n, [&](size_t p) {
        if (!dst.pointValid(geo::Index(p)))
            return;
        const glm::dvec3 wp = dst.position(geo::Index(p));
        if (o.uv)
        {
            geo::BvhClosest c;
            if (destHasUv[p] && uvBvh.closestPoint(glm::dvec3(destUv[p], 0.0), c, o.uvTolerance))
            {
                hit[p] = {c.triangle, c.bary};
                byUv[p] = 1;
                return;
            }
            fellBack[p] = 1;
        }
        geo::BvhClosest c;
        bvh.closestPoint(wp, c);
        // The nearest surface may face the other way: the other lip, the inside of an eyelid.
        hit[p] = transferSearch(bvh, wp, c, avgEdge, [&](geo::Index tri) { return facing(p, tri); });
        if (hit[p].tri == geo::kInvalid)
        {
            hit[p] = {c.triangle, c.bary};
            fellBack[p] = 1;
        }
    });

    if (o.matchShells)
    {
        // Each destination shell keeps to the source shells its points mostly land on, so points where two shells touch
        // (upper and lower teeth, tongue and mouth) don't follow the wrong one. A shell's share is how much of it is landed on.
        const std::vector<uint32_t> srcShell = transferShells(src), dstShell = transferShells(dst);
        std::unordered_map<uint32_t, size_t> srcShellSize;
        for (geo::Index p = 0; p < src.pointCapacity(); ++p)
            if (src.pointValid(p))
                ++srcShellSize[srcShell[p]];
        std::unordered_map<uint32_t, std::unordered_map<uint32_t, std::unordered_set<uint32_t>>> landed;
        for (size_t p = 0; p < n; ++p)
            if (hit[p].tri != geo::kInvalid && !byUv[p])
                for (int i = 0; i < 3; ++i)
                {
                    const uint32_t sp = triPoint(hit[p].tri, i);
                    landed[dstShell[p]][srcShell[sp]].insert(sp);
                }
        std::unordered_map<uint32_t, std::unordered_set<uint32_t>> allowed;
        for (auto& [ds, bySrc] : landed)
        {
            double top = 0.0;
            for (auto& [ss, pts] : bySrc)
                top = std::max(top, double(pts.size()) / double(srcShellSize[ss]));
            for (auto& [ss, pts] : bySrc)
                if (double(pts.size()) / double(srcShellSize[ss]) >= 0.25 * top)
                    allowed[ds].insert(ss);
        }
        std::atomic<size_t> rebound = 0;
        deform::parallelPoints(n, [&](size_t p) {
            if (hit[p].tri == geo::kInvalid || byUv[p])
                return;
            const auto& ok = allowed[dstShell[p]];
            auto inShell = [&](geo::Index tri) { return ok.count(srcShell[triPoint(tri, 0)]) > 0; };
            if (inShell(hit[p].tri))
                return;
            const glm::dvec3 wp = dst.position(geo::Index(p));
            geo::BvhClosest c;
            bvh.closestPoint(wp, c);
            TransferHit h = transferSearch(bvh, wp, c, avgEdge, [&](geo::Index tri) { return inShell(tri) && facing(p, tri); });
            if (h.tri != geo::kInvalid)
            {
                hit[p] = h;
                ++rebound;
            }
        });
        t.rebound = rebound;
    }

    // Whether two hits sit on source surface joined nearby, at the scale of the triangles they land on.
    const deform::Adjacency adj = deform::pointAdjacency(src);
    auto cornersOf = [&](const TransferHit& h, uint32_t* c) {
        for (int i = 0; i < 3; ++i)
            c[i] = triPoint(h.tri, i);
    };
    auto spotOf = [&](const uint32_t* c, const glm::dvec3& bary) {
        return src.position(c[0]) * bary.x + src.position(c[1]) * bary.y + src.position(c[2]) * bary.z;
    };
    auto triSize = [&](const uint32_t* c) {
        return std::max({glm::length(src.position(c[0]) - src.position(c[1])), glm::length(src.position(c[1]) - src.position(c[2])),
                         glm::length(src.position(c[2]) - src.position(c[0]))});
    };
    auto joined = [&](const TransferHit& ha, const TransferHit& hb, std::unordered_map<uint32_t, double>& scratch) {
        uint32_t ca[3], cb[3];
        cornersOf(ha, ca);
        cornersOf(hb, cb);
        for (int i = 0; i < 3; ++i)
            for (int j = 0; j < 3; ++j)
                if (ca[i] == cb[j])
                    return true;
        const glm::dvec3 sa = spotOf(ca, ha.bary), sb = spotOf(cb, hb.bary);
        const double limit = 2.0 * glm::length(sa - sb) + 1.5 * std::max(triSize(ca), triSize(cb));
        return transferJoined(src, adj, ca, sa, cb, sb, limit, scratch);
    };

    // A point whose spot the source surface doesn't join to most of its neighbours' spots took the wrong side of a narrow
    // slit (the lips where they curl into the mouth): it moves to the surface its neighbours landed on.
    std::vector<std::vector<uint32_t>> pointTris(src.pointCapacity());
    for (size_t k = 0; k < triCount; ++k)
        for (int i = 0; i < 3; ++i)
            pointTris[triPoint(geo::Index(k), i)].push_back(uint32_t(k));
    for (int round = 0; round < 3; ++round)
    {
        std::vector<TransferHit> next = hit;
        std::atomic<size_t> moved = 0;
        tbb::enumerable_thread_specific<std::unordered_map<uint32_t, double>> scratches;
        deform::parallelPoints(n, [&](size_t p) {
            if (hit[p].tri == geo::kInvalid || byUv[p] || p + 1 >= dstAdj.offsets.size())
                return;
            auto& scratch = scratches.local();
            std::vector<uint32_t> apart;
            size_t total = 0;
            for (uint32_t k = dstAdj.offsets[p]; k < dstAdj.offsets[p + 1]; ++k)
            {
                const uint32_t q = dstAdj.neighbors[k];
                if (hit[q].tri == geo::kInvalid)
                    continue;
                ++total;
                if (!joined(hit[p], hit[q], scratch))
                    apart.push_back(q);
            }
            if (apart.size() * 2 <= total)
                return;
            const glm::dvec3 wp = dst.position(geo::Index(p));
            TransferHit best;
            double bestDist = std::numeric_limits<double>::max();
            for (uint32_t q : apart)
            {
                uint32_t cq[3];
                cornersOf(hit[q], cq);
                for (uint32_t sp : cq)
                    for (uint32_t tri : pointTris[sp])
                    {
                        if (!facing(p, tri))
                            continue;
                        glm::dvec3 a, b, c, bary;
                        bvh.trianglePoints(tri, a, b, c);
                        const double d = glm::length(deform::closestOnTriangle(wp, a, b, c, bary) - wp);
                        if (d < bestDist)
                        {
                            bestDist = d;
                            best = {tri, bary};
                        }
                    }
            }
            if (best.tri != geo::kInvalid && best.tri != hit[p].tri)
            {
                next[p] = best;
                ++moved;
            }
        });
        hit = std::move(next);
        t.rebound += moved;
        if (moved == 0)
            break;
    }

    for (size_t p = 0; p < n; ++p)
    {
        if (hit[p].tri == geo::kInvalid)
            continue;
        cornersOf(hit[p], &t.corners[p * 3]);
        t.bary[p] = hit[p].bary;
        t.distance[p] = glm::length(dst.position(geo::Index(p)) - spotOf(&t.corners[p * 3], hit[p].bary));
        if (fellBack[p])
            t.fallbacks.push_back(uint32_t(p));
    }

    // Destination edges whose ends land on parts of the source its surface doesn't join nearby: across the lips, between shells.
    std::unordered_map<uint32_t, double> scratch;
    for (geo::Index e = 0; e < dst.edgeCapacity(); ++e)
    {
        if (!dst.edgeValid(e))
            continue;
        const uint32_t a = uint32_t(dst.edgePoint(e, 0)), b = uint32_t(dst.edgePoint(e, 1));
        if (hit[a].tri != geo::kInvalid && hit[b].tri != geo::kInvalid && !joined(hit[a], hit[b], scratch))
            t.gaps.push_back({a, b});
    }
    return t;
}

std::vector<glm::dvec3> transferOffsets(const Transfer& t, const std::vector<glm::dvec3>& sourceOffsets)
{
    std::vector<glm::dvec3> out(t.bary.size(), glm::dvec3(0.0));
    auto at = [&](uint32_t sp) { return sp < sourceOffsets.size() ? sourceOffsets[sp] : glm::dvec3(0.0); };
    for (size_t p = 0; p < out.size(); ++p)
    {
        const glm::dvec3& b = t.bary[p];
        const glm::dvec3 d = at(t.corners[p * 3]) * b.x + at(t.corners[p * 3 + 1]) * b.y + at(t.corners[p * 3 + 2]) * b.z;
        out[p] = t.toDest * d;
    }
    return out;
}

std::vector<float> transferValues(const Transfer& t, const std::vector<float>& source, float fallback)
{
    std::vector<float> out(t.bary.size(), fallback);
    auto at = [&](uint32_t sp) { return sp < source.size() ? double(source[sp]) : double(fallback); };
    for (size_t p = 0; p < out.size(); ++p)
    {
        const glm::dvec3& b = t.bary[p];
        if (b.x + b.y + b.z > 0.5)
            out[p] = float(at(t.corners[p * 3]) * b.x + at(t.corners[p * 3 + 1]) * b.y + at(t.corners[p * 3 + 2]) * b.z);
    }
    return out;
}

std::vector<std::pair<uint32_t, uint32_t>> tornEdges(const Transfer& t, const geo::Mesh& dest, const std::vector<glm::dvec3>& destOffsets)
{
    std::vector<std::pair<double, std::pair<uint32_t, uint32_t>>> bad;
    for (auto [a, b] : t.gaps)
    {
        if (a >= destOffsets.size() || b >= destOffsets.size())
            continue;
        const double len = glm::length(dest.position(b) - dest.position(a));
        const double apart = glm::length(destOffsets[a] - destOffsets[b]);
        if (apart > std::max(0.25 * len, 1e-3))
            bad.push_back({apart / std::max(len, 1e-9), {a, b}});
    }
    std::sort(bad.begin(), bad.end(), [](auto& x, auto& y) { return x.first > y.first; });
    std::vector<std::pair<uint32_t, uint32_t>> out;
    out.reserve(bad.size());
    for (auto& [s, e] : bad)
        out.push_back(e);
    return out;
}
} // namespace lila::scene::morphs
