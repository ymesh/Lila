#include "retopo/Internal.h"
#include "retopo/Patch.h"
#include "retopo/PatchCounts.h"
#include "retopo/PatchLayout.h"
#include "retopo/PatchSmooth.h"
#include "retopo/Retopo.h"

#include "core/Profile.h"
#include "geo/Attribute.h"

#include <Eigen/Sparse>

#include <glm/gtc/constants.hpp>

#include <algorithm>
#include <cmath>
#include <complex>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <limits>
#include <memory>
#include <numeric>
#include <set>
#include <optional>
#include <set>
#include <tuple>
#include <unordered_map>

#include <tbb/parallel_for.h>

/**
 * Hard-surface quad remeshing by patches, after Reliable Feature-Line Driven Quad-Remeshing (Pietroni et al. 2021): the
 * surface is cut into patches along its creases and along curves traced in a crease-aligned cross field from its poles
 * and concave crease corners, each patch side gets a whole number of edges so opposite sides match, and each patch is
 * filled with quads. Creases are patch borders, so every one comes out as an edge loop.
 */
namespace lila::retopo::detail
{
namespace
{
constexpr double kPi = glm::pi<double>();

bool logging() { return std::getenv("LILA_STAGE_LOG") != nullptr; }

/** The working triangles split finer for laying curves on, with their quad sizes and field carried over. */
struct FineSurface
{
    Surface s;
    std::vector<double> size;
    std::vector<glm::dvec3> q;
    /** Per triangle, whether it is in a cover closing the cut of a half; empty for a whole shape. */
    std::vector<uint8_t> cover;

    bool covered(Index t) const { return !cover.empty() && cover[t]; }
    /** Whether an edge lies along the cut. */
    bool onRim(Index e) const { return !cover.empty() && s.edgeTriCount[e] == 2 && cover[s.edgeTris[e][0]] != cover[s.edgeTris[e][1]]; }
};

/**
 * Closes the open border of a half with a cone over each loop, its tip far out on the other side of the plane: seen from
 * the border, the cone runs straight on like the mirror image does, so normals and angles there come out as the whole
 * shape's. False when the border touches itself.
 */
bool coverCut(FineSurface& f, int axis)
{
    Surface& s = f.s;
    std::unordered_set<uint64_t> ways;
    for (const auto& t : s.tris)
        for (int k = 0; k < 3; ++k)
            ways.insert((uint64_t(t[k]) << 32) | t[(k + 1) % 3]);
    std::map<Index, Index> next;
    for (const auto& t : s.tris)
        for (int k = 0; k < 3; ++k)
            if (const Index a = t[k], b = t[(k + 1) % 3]; !ways.contains((uint64_t(b) << 32) | a) && !next.emplace(a, b).second)
                return false;
    glm::dvec3 lo(1e300), hi(-1e300);
    for (const glm::dvec3& p : s.pos)
    {
        lo = glm::min(lo, p);
        hi = glm::max(hi, p);
    }
    const double away = 100.0 * glm::length(hi - lo);
    f.cover.assign(s.tris.size(), 0);
    std::unordered_set<Index> done;
    for (const auto& [first, unused] : next)
    {
        if (done.contains(first))
            continue;
        std::vector<Index> loop;
        for (Index at = first; done.insert(at).second; at = next.at(at))
        {
            loop.push_back(at);
            if (!next.contains(next.at(at)))
                return false;
        }
        const Index tip = Index(s.pos.size());
        glm::dvec3 middle(0.0);
        double size = 0.0;
        for (Index v : loop)
        {
            middle += s.pos[v] / double(loop.size());
            size += f.size[v] / double(loop.size());
        }
        middle[axis] = -away;
        s.pos.push_back(middle);
        s.density.push_back(1.0f);
        f.size.push_back(size);
        f.q.push_back(glm::dvec3(axis == 1, axis == 2, axis == 0));
        for (size_t k = 0; k < loop.size(); ++k)
        {
            const Index a = loop[k], b = loop[(k + 1) % loop.size()];
            s.tris.push_back({b, a, tip});
            f.cover.push_back(1);
            s.hard.insert(edgeKey(a, b));
        }
    }
    return true;
}

/**
 * Splits every triangle in four, levels times. Midpoints of soft edges land on the source surface; crease midpoints stay
 * on their edge, so creases keep their runs. Sizes are averaged and the field matched across each edge. The border of a
 * half stays on its plane, across halfAxis.
 */
FineSurface refineForLayout(const Surface& iso, const std::vector<double>& size, const std::vector<glm::dvec3>& q, const geo::MeshBvh& bvh,
                            int levels, int halfAxis)
{
    FineSurface f;
    f.s.pos = iso.pos;
    f.s.tris = iso.tris;
    f.s.hard = iso.hard;
    f.s.pins = iso.pins;
    f.s.density = iso.density;
    f.s.density.resize(iso.pos.size(), 1.0f);
    f.size = size;
    f.q = q;
    std::unordered_set<uint64_t> rim;
    for (size_t e = 0; halfAxis >= 0 && e < iso.edges.size(); ++e)
        if (iso.edgeTriCount[e] == 1)
            rim.insert(edgeKey(iso.edges[e][0], iso.edges[e][1]));
    for (int level = 0; level < levels; ++level)
    {
        Surface& s = f.s;
        std::unordered_map<uint64_t, Index> mid;
        std::unordered_set<uint64_t> hard;
        std::vector<std::array<Index, 3>> tris;
        tris.reserve(4 * s.tris.size());
        for (const auto& t : s.tris)
        {
            const glm::dvec3 n = glm::normalize(glm::cross(s.pos[t[1]] - s.pos[t[0]], s.pos[t[2]] - s.pos[t[0]]));
            Index m[3];
            for (int k = 0; k < 3; ++k)
            {
                const Index a = t[k], b = t[(k + 1) % 3];
                const uint64_t key = edgeKey(a, b);
                auto [it, fresh] = mid.try_emplace(key, Index(s.pos.size()));
                if (fresh)
                {
                    glm::dvec3 p = 0.5 * (s.pos[a] + s.pos[b]);
                    const bool crease = s.hard.contains(key), cut = rim.contains(key);
                    if (!crease)
                    {
                        geo::BvhClosest c;
                        for (int again = 0; again < (cut ? 3 : 1); ++again)
                        {
                            if (bvh.closestPoint(p, c))
                                p = c.point;
                            if (cut)
                                p[halfAxis] = 0.0;
                        }
                    }
                    s.pos.push_back(p);
                    s.density.push_back(0.5f * (s.density[a] + s.density[b]));
                    f.size.push_back(0.5 * (f.size[a] + f.size[b]));
                    const glm::dvec3 qb = matchQuarterRotation(f.q[a], f.q[b], n);
                    glm::dvec3 qm = f.q[a] + qb;
                    f.q.push_back(glm::length(qm) > 0.0 ? glm::normalize(qm) : f.q[a]);
                    if (crease)
                    {
                        hard.insert(edgeKey(a, it->second));
                        hard.insert(edgeKey(it->second, b));
                    }
                    if (cut)
                    {
                        rim.insert(edgeKey(a, it->second));
                        rim.insert(edgeKey(it->second, b));
                    }
                }
                m[k] = it->second;
            }
            tris.push_back({t[0], m[0], m[2]});
            tris.push_back({m[0], t[1], m[1]});
            tris.push_back({m[2], m[1], t[2]});
            tris.push_back({m[0], m[1], m[2]});
        }
        s.tris = std::move(tris);
        s.hard = std::move(hard);
    }
    if (halfAxis >= 0 && !coverCut(f, halfAxis))
        f.cover.clear();
    f.s.buildTopology();
    f.s.buildGeometry();
    f.s.detectFeatures(-1.0, 75.0, 0.0);
    for (Index v = 0; v < f.s.vertexCount(); ++v)
    {
        const glm::dvec3 n = f.s.normal[v];
        glm::dvec3 d = f.q[v] - n * glm::dot(n, f.q[v]);
        f.q[v] = glm::length(d) > 0.0 ? glm::normalize(d) : anyTangent(n);
    }
    return f;
}

/**
 * Joins crease ends that stop short of each other (a rim whose dihedral dips under the crease angle for a stretch):
 * each open end is joined to the nearest other open end within reach quads, along the mesh edges that bend most.
 * Returns how many gaps were closed.
 */
int closeCreaseGaps(Surface& s, const std::vector<double>& size, double reachQuads)
{
    std::vector<int> degree(s.vertexCount(), 0);
    for (size_t e = 0; e < s.edges.size(); ++e)
        if (s.edgeFeature[e])
        {
            ++degree[s.edges[e][0]];
            ++degree[s.edges[e][1]];
        }
    auto bend = [&](Index e) {
        if (s.edgeTriCount[e] != 2)
            return 1.0;
        return 0.5 * (1.0 - glm::dot(s.triNormal[s.edgeTris[e][0]], s.triNormal[s.edgeTris[e][1]]));
    };
    int closed = 0;
    for (Index v = 0; v < s.vertexCount(); ++v)
    {
        if (degree[v] != 1 || s.onBoundary[v])
            continue;
        const double reach = reachQuads * size[v];
        std::unordered_map<Index, double> dist{{v, 0.0}}, along{{v, 0.0}};
        std::unordered_map<Index, std::pair<Index, Index>> parent; // point -> (previous point, edge)
        std::vector<std::pair<double, Index>> heap{{0.0, v}};
        Index found = kInvalid;
        while (!heap.empty())
        {
            std::pop_heap(heap.begin(), heap.end(), std::greater<>());
            const auto [d, x] = heap.back();
            heap.pop_back();
            if (d > dist[x])
                continue;
            if (x != v && s.feature[x] != FeatureKind::None)
            {
                // Another crease: only an open end counts, not the run this end belongs to.
                if (degree[x] == 1)
                    found = x;
                if (degree[x] == 1 || along[x] > 0.0)
                    break;
                continue;
            }
            for (Index k = s.adjStart[x]; k < s.adjStart[x + 1]; ++k)
            {
                const Index y = s.adj[k], e = s.adjEdge[k];
                if (s.edgeFeature[e])
                    continue;
                const double len = glm::distance(s.pos[x], s.pos[y]);
                const double l = along[x] + len;
                if (l > reach)
                    continue;
                // Bent edges are cheap: a flat one costs ten times its length.
                const double nd = d + len * (1.0 + 9.0 * (1.0 - std::min(1.0, bend(e) / 0.067)));
                if (auto it = dist.find(y); it == dist.end() || nd < it->second)
                {
                    dist[y] = nd;
                    along[y] = l;
                    parent[y] = {x, e};
                    heap.push_back({nd, y});
                    std::push_heap(heap.begin(), heap.end(), std::greater<>());
                }
            }
        }
        if (found == kInvalid)
            continue;
        for (Index x = found; x != v; x = parent[x].first)
        {
            s.edgeFeature[parent[x].second] = 1;
            if (s.feature[x] == FeatureKind::None)
                s.feature[x] = FeatureKind::Line;
        }
        ++degree[v];
        ++degree[found];
        ++closed;
    }
    return closed;
}

/**
 * Crease runs that end in the open (fading out across a face) and are shorter than maxQuads quads stop being creases,
 * until none are left: they bound no patch, and a curve carrying one on would run beside it. Returns how many edges went.
 */
int pruneOpenCreases(Surface& s, const std::vector<double>& size, double maxQuads)
{
    int pruned = 0;
    for (bool again = true; again;)
    {
        again = false;
        std::vector<int> degree(s.vertexCount(), 0);
        for (size_t e = 0; e < s.edges.size(); ++e)
            if (s.edgeFeature[e] && !s.edgeBoundary[e])
            {
                ++degree[s.edges[e][0]];
                ++degree[s.edges[e][1]];
            }
        std::vector<uint8_t> walked(s.edges.size(), 0);
        for (Index v = 0; v < s.vertexCount(); ++v)
        {
            if (degree[v] != 1 || s.onBoundary[v])
                continue;
            std::vector<Index> run;
            double length = 0.0;
            Index at = v, from = kInvalid;
            while (true)
            {
                Index next = kInvalid, edge = kInvalid;
                for (Index k = s.adjStart[at]; k < s.adjStart[at + 1]; ++k)
                    if (s.edgeFeature[s.adjEdge[k]] && s.adj[k] != from && !walked[s.adjEdge[k]])
                    {
                        next = s.adj[k];
                        edge = s.adjEdge[k];
                    }
                if (next == kInvalid)
                    break;
                walked[edge] = 1;
                run.push_back(edge);
                length += glm::distance(s.pos[at], s.pos[next]);
                from = at;
                at = next;
                if (degree[at] != 2)
                    break;
            }
            if (!run.empty() && length < maxQuads * size[v])
            {
                for (Index e : run)
                    s.edgeFeature[e] = 0;
                pruned += int(run.size());
                again = true;
            }
        }
    }
    if (pruned > 0)
        for (Index v = 0; v < s.vertexCount(); ++v)
        {
            bool any = false;
            for (Index k = s.adjStart[v]; k < s.adjStart[v + 1] && !any; ++k)
                any = s.edgeFeature[s.adjEdge[k]] != 0;
            if (!any)
                s.feature[v] = FeatureKind::None;
        }
    return pruned;
}

/** Closest points between segments p0-p1 and q0-q1: the fractions along each. */
std::pair<double, double> closestOnSegments(const glm::dvec3& p0, const glm::dvec3& p1, const glm::dvec3& q0, const glm::dvec3& q1)
{
    const glm::dvec3 d1 = p1 - p0, d2 = q1 - q0, r = p0 - q0;
    const double a = glm::dot(d1, d1), e = glm::dot(d2, d2), f = glm::dot(d2, r);
    double s = 0.0, t = 0.0;
    if (a <= 1e-300 && e <= 1e-300)
        return {0.0, 0.0};
    if (a <= 1e-300)
        return {0.0, std::clamp(f / e, 0.0, 1.0)};
    const double c = glm::dot(d1, r);
    if (e <= 1e-300)
        return {std::clamp(-c / a, 0.0, 1.0), 0.0};
    const double b = glm::dot(d1, d2), den = a * e - b * b;
    s = den > 1e-300 ? std::clamp((b * f - c * e) / den, 0.0, 1.0) : 0.0;
    t = (b * s + f) / e;
    if (t < 0.0)
    {
        t = 0.0;
        s = std::clamp(-c / a, 0.0, 1.0);
    }
    else if (t > 1.0)
    {
        t = 1.0;
        s = std::clamp((b - c) / a, 0.0, 1.0);
    }
    return {s, t};
}

/**
 * Creases closer than a row of quads to a stronger one running alongside (a thread's ridges and roots, a stack of
 * chamfers) stop being creases: no row of quads fits between them. Runs are kept strongest first; a run goes when most
 * of it lies within ratio quads of a kept run, parallel to it. Returns how many edges went. The cut of a half always stays.
 */
int thinCreases(FineSurface& f, double ratio)
{
    Surface& s = f.s;
    const std::vector<double>& size = f.size;
    std::vector<int> degree(s.vertexCount(), 0);
    for (size_t e = 0; e < s.edges.size(); ++e)
        if (s.edgeFeature[e])
        {
            ++degree[s.edges[e][0]];
            ++degree[s.edges[e][1]];
        }
    // Runs between junctions or ends; closed loops whole.
    std::vector<int> runOf(s.edges.size(), -1);
    std::vector<std::vector<Index>> runs;
    for (size_t e0 = 0; e0 < s.edges.size(); ++e0)
    {
        if (!s.edgeFeature[e0] || runOf[e0] >= 0)
            continue;
        const int id = int(runs.size());
        runs.emplace_back();
        std::vector<Index> stack{Index(e0)};
        runOf[e0] = id;
        while (!stack.empty())
        {
            const Index e = stack.back();
            stack.pop_back();
            runs[id].push_back(e);
            for (Index v : s.edges[e])
            {
                if (degree[v] != 2)
                    continue;
                for (Index k = s.adjStart[v]; k < s.adjStart[v + 1]; ++k)
                {
                    const Index o = s.adjEdge[k];
                    if (s.edgeFeature[o] && runOf[o] < 0)
                    {
                        runOf[o] = id;
                        stack.push_back(o);
                    }
                }
            }
        }
    }
    auto bend = [&](Index e) {
        return s.edgeTriCount[e] == 2 && !f.onRim(e) ? 1.0 - glm::dot(s.triNormal[s.edgeTris[e][0]], s.triNormal[s.edgeTris[e][1]]) : 2.0;
    };
    // Short runs that end in the open go last, and go when a kept one is within three times the distance: a broken piece
    // of a ring beside a whole one holds nothing.
    constexpr double kOpenReach = 3.0, kShortOpen = 10.0;
    std::vector<std::tuple<bool, double, int>> order;
    for (size_t r = 0; r < runs.size(); ++r)
    {
        double b = 0.0;
        bool open = false;
        double quads = 0.0;
        for (Index e : runs[r])
        {
            b += bend(e);
            quads += glm::distance(s.pos[s.edges[e][0]], s.pos[s.edges[e][1]]) / size[s.edges[e][0]];
            open = open || degree[s.edges[e][0]] == 1 || degree[s.edges[e][1]] == 1;
        }
        order.push_back({open && quads < kShortOpen, -b / double(runs[r].size()), int(r)});
    }
    std::sort(order.begin(), order.end());
    double cell = 0.0;
    for (double z : size)
        cell = std::max(cell, z);
    cell = std::max(1e-12, cell * ratio * kOpenReach);
    auto cellOf = [&](const glm::dvec3& p) { return glm::ivec3(glm::floor(p / cell)); };
    auto key = [](const glm::ivec3& c) { return (uint64_t(uint32_t(c.x) & 0x1fffff) << 42) | (uint64_t(uint32_t(c.y) & 0x1fffff) << 21) | uint64_t(uint32_t(c.z) & 0x1fffff); };
    std::unordered_map<uint64_t, std::vector<Index>> kept; // edges of kept runs by midpoint cell
    int dropped = 0;
    for (const auto& [open, strength, r] : order)
    {
        double near = 0.0, total = 0.0;
        for (Index e : runs[r])
        {
            const glm::dvec3 a = s.pos[s.edges[e][0]], b = s.pos[s.edges[e][1]], mid = 0.5 * (a + b), d = glm::normalize(b - a);
            const double len = glm::distance(a, b);
            total += len;
            const double reach = ratio * (open ? kOpenReach : 1.0) * 0.5 * (size[s.edges[e][0]] + size[s.edges[e][1]]);
            const glm::ivec3 c = cellOf(mid);
            bool hit = false;
            for (int x = -1; x <= 1 && !hit; ++x)
                for (int y = -1; y <= 1 && !hit; ++y)
                    for (int z = -1; z <= 1 && !hit; ++z)
                        if (const auto it = kept.find(key(c + glm::ivec3(x, y, z))); it != kept.end())
                            for (Index o : it->second)
                            {
                                const glm::dvec3 p = s.pos[s.edges[o][0]], q = s.pos[s.edges[o][1]];
                                if (std::abs(glm::dot(d, glm::normalize(q - p))) < std::cos(glm::radians(30.0)))
                                    continue;
                                const auto [fa, fb] = closestOnSegments(a, b, p, q);
                                if (glm::distance(glm::mix(a, b, fa), glm::mix(p, q, fb)) < reach)
                                {
                                    hit = true;
                                    break;
                                }
                            }
            near += hit ? len : 0.0;
        }
        if (total > 0.0 && near > 0.6 * total && !f.onRim(runs[r].front()))
        {
            for (Index e : runs[r])
                s.edgeFeature[e] = 0;
            dropped += int(runs[r].size());
            continue;
        }
        for (Index e : runs[r])
            kept[key(cellOf(0.5 * (s.pos[s.edges[e][0]] + s.pos[s.edges[e][1]])))].push_back(e);
    }
    if (dropped > 0)
        for (Index v = 0; v < s.vertexCount(); ++v)
        {
            bool any = false;
            for (Index k = s.adjStart[v]; k < s.adjStart[v + 1] && !any; ++k)
                any = s.edgeFeature[s.adjEdge[k]] != 0;
            if (!any)
                s.feature[v] = FeatureKind::None;
        }
    return dropped;
}

/**
 * Pieces of surface shut in by creases with less than a third of a quad in them can't be a patch: each joins the
 * neighbour it bends to least. Then points the clean-up left with two creases running nearly straight on are plain
 * crease points again. Returns how many pieces went.
 */
int dissolveTinySheets(FineSurface& f)
{
    Surface& s = f.s;
    const std::vector<double>& size = f.size;
    constexpr double kSmallest = 0.35;
    int gone = 0;
    for (int pass = 0; pass < 8; ++pass)
    {
        std::vector<std::vector<Index>> beside(s.tris.size());
        for (size_t e = 0; e < s.edges.size(); ++e)
            if (!s.edgeFeature[e] && s.edgeTriCount[e] == 2)
            {
                beside[s.edgeTris[e][0]].push_back(s.edgeTris[e][1]);
                beside[s.edgeTris[e][1]].push_back(s.edgeTris[e][0]);
            }
        std::vector<int> sheet(s.tris.size(), -1);
        std::vector<double> quads;
        for (Index t0 = 0; t0 < Index(s.tris.size()); ++t0)
        {
            if (sheet[t0] >= 0)
                continue;
            std::vector<Index> stack{t0};
            sheet[t0] = int(quads.size());
            quads.push_back(0.0);
            while (!stack.empty())
            {
                const Index t = stack.back();
                stack.pop_back();
                const double z = (size[s.tris[t][0]] + size[s.tris[t][1]] + size[s.tris[t][2]]) / 3.0;
                quads.back() += s.triArea[t] / (z * z);
                for (Index u : beside[t])
                    if (sheet[u] < 0)
                    {
                        sheet[u] = sheet[t0];
                        stack.push_back(u);
                    }
            }
        }
        // Per small sheet and neighbour: the border's length in quads and its bend times length.
        std::map<std::pair<int, int>, std::array<double, 2>> border;
        for (size_t e = 0; e < s.edges.size(); ++e)
        {
            if (!s.edgeFeature[e] || s.edgeTriCount[e] != 2 || f.onRim(Index(e)))
                continue;
            const int a = sheet[s.edgeTris[e][0]], b = sheet[s.edgeTris[e][1]];
            const double length = glm::distance(s.pos[s.edges[e][0]], s.pos[s.edges[e][1]]) / size[s.edges[e][0]];
            const double bend = std::acos(std::clamp(glm::dot(s.triNormal[s.edgeTris[e][0]], s.triNormal[s.edgeTris[e][1]]), -1.0, 1.0));
            for (const auto& [x, y] : {std::pair(a, b), std::pair(b, a)})
                if (x != y && quads[x] < kSmallest)
                {
                    border[{x, y}][0] += length;
                    border[{x, y}][1] += length * bend;
                }
        }
        std::map<int, std::pair<double, int>> best; // per small sheet, the neighbour to join
        for (const auto& [pair, sums] : border)
        {
            // A short stretch of shared border is a poor join, however flat.
            const double score = sums[1] / sums[0] + 0.3 * std::sqrt(quads[pair.first]) / std::max(sums[0], 1e-300);
            const auto it = best.find(pair.first);
            if (it == best.end() || score < it->second.first)
                best[pair.first] = {score, pair.second};
        }
        std::set<std::pair<int, int>> join;
        std::vector<uint8_t> busy(quads.size(), 0);
        for (const auto& [small, to] : best)
            if (!busy[small] && !busy[to.second])
            {
                busy[small] = 1;
                busy[to.second] = quads[to.second] < kSmallest;
                join.insert({std::min(small, to.second), std::max(small, to.second)});
            }
        if (join.empty())
            break;
        for (size_t e = 0; e < s.edges.size(); ++e)
            if (s.edgeFeature[e] && s.edgeTriCount[e] == 2 && !f.onRim(Index(e)))
            {
                const int a = sheet[s.edgeTris[e][0]], b = sheet[s.edgeTris[e][1]];
                if (join.contains({std::min(a, b), std::max(a, b)}))
                    s.edgeFeature[e] = 0;
            }
        gone += int(join.size());
    }
    for (Index v = 0; v < s.vertexCount(); ++v)
    {
        std::vector<Index> along;
        for (Index k = s.adjStart[v]; k < s.adjStart[v + 1]; ++k)
            if (s.edgeFeature[s.adjEdge[k]])
                along.push_back(s.adj[k]);
        if (along.empty() && s.feature[v] == FeatureKind::Line)
            s.feature[v] = FeatureKind::None;
        if (along.size() == 2 && s.feature[v] == FeatureKind::Corner)
        {
            const glm::dvec3 a = glm::normalize(s.pos[along[0]] - s.pos[v]), b = glm::normalize(s.pos[along[1]] - s.pos[v]);
            if (glm::dot(a, b) < -std::cos(glm::radians(40.0)))
                s.feature[v] = FeatureKind::Line;
        }
    }
    return gone;
}


double cornerAngle(const glm::dvec3& at, const glm::dvec3& a, const glm::dvec3& b)
{
    return std::acos(std::clamp(glm::dot(glm::normalize(a - at), glm::normalize(b - at)), -1.0, 1.0));
}

/** A crease or traced run between two nodes, as points of the cut mesh in order. */
struct Arc
{
    std::vector<Index> points;
    /** Runs along a crease. */
    bool crease = false;
    /** Runs along the cut of a half, a crease as far as the layout goes. */
    bool rim = false;
    /** Where the points lie once a curve's zigzag along the mesh edges is smoothed out; a crease's own positions. */
    std::vector<glm::dvec3> at;
    double length = 0.0;
    int count = 1;
};

/** A patch: its boundary as arcs in order (reversed ones marked), and which arc ends are its corners. */
struct PatchLoop
{
    std::vector<std::pair<int, bool>> arcs;
    std::vector<uint8_t> cornerAfter; // per arc: the node after it is a corner
};

/** A light part of few quads lays out in a moment, and one bad patch shows on it: more layouts are tried and judged harder. */
bool isSmall(const PatchRemeshInput& in)
{
    constexpr int kSmall = 1000;
    constexpr size_t kLight = 12000;
    return in.targetFaces > 0 && in.targetFaces < kSmall && in.iso->tris.size() < kLight;
}

/**
 * One go at quads for the prepared surface: the layout, a whole number of edges for every arc, points along the arcs,
 * each patch filled, and the quads evened out. Several with different choices are laid side by side and the best kept.
 */
class PatchMesher
{
public:
    PatchMesher(const PatchRemeshInput& in, FineSurface fine, const LayoutChoice& choice) : mIn(in), mFine(std::move(fine)), mChoice(choice)
    {
        mTrisAt.resize(mFine.s.vertexCount());
        for (Index f = 0; f < Index(mFine.s.tris.size()); ++f)
            for (Index v : mFine.s.tris[f])
                mTrisAt[v].push_back(f);
    }

    /** How good a layout's quads are. */
    struct Quality
    {
        double cost = std::numeric_limits<double>::infinity(); // what is wrong with them, per quad; infinite when not laid
        double irregular = 0.0;                                // poles, those on a half's cut as half each
        int folded = 0, faces = 0;
        bool laid() const { return std::isfinite(cost); }
    };

    /** Lays the quads; false with error() set when it can't. */
    bool run();
    const std::string& error() const { return mError; }
    Quality quality() const;
    /** Closes quads whose poles cancel when two opposite corners become one, and evens out the rest. */
    void joinPoles();
    /** Relays the quads round each folded one, by one collapsed or one edge turned, where that opens the fold. */
    void openFolds();
    geo::Mesh mesh() const;
    int patches() const { return mPatches; }
    /** Patches left with two corners. */
    int lenses() const { return mLenses; }

private:
    /** How softly evening starts on quads evened before: a softer start would fold them again. */
    static constexpr double kSettled = 0.02;

    struct FaceCost
    {
        double cost;
        bool folded;
    };
    /** What a quad on a sheet costs for leaning corners, folded ones far more, and stretch; on a small part cutting across the shape too. */
    FaceCost faceCost(const std::vector<glm::dvec3>& points, const std::vector<Index>& q, int sheet) const;
    /** A pole counts the more the denser the quads: it stands out among even rows, and fewer of them are needed. */
    double poleCost() const { return std::max(1.0, std::sqrt((mIn.halfAxis >= 0 ? 2.0 : 1.0) * double(mFaces.size()) / 1000.0)); }
    bool layOut();
    /** The surface for points or quads of these patches, with the patches they are open to: a sheet that wraps round a crease's end is cut down to it. */
    int surfaceOf(std::set<int> patches, bool andOpen);
    /** Whole edge counts for quads scale times the size asked for. */
    void countLines(double scale);
    /** Counts, points along the arcs and patch fills, for quads scale times the size asked for. */
    bool build(double scale);
    std::optional<PatchResult> gridFill(int r, const std::vector<Index>& ids, const PatchBoundary& b) const;
    /** Counts laid again for smaller or larger quads until the faces come to the count asked for; returns the scale kept. */
    double fitCount();
    double countMiss() const { return std::abs(std::log(double(mFaces.size()) / double(mIn.targetFaces))); }
    auto state() { return std::tie(mPoints, mFaces, mCreasePairs, mPointSheet, mFaceSheet, mPlaces, mSheets, mTrisOf, mPatchOf, mOpenTo, mCreaseTo, mPatches, mLenses, mArcs, mLoops, mFine.size); }
    auto keep() const
    {
        return std::make_tuple(mPoints, mFaces, mCreasePairs, mPointSheet, mFaceSheet, mPlaces, mSheets, mTrisOf, mPatchOf, mOpenTo, mCreaseTo, mPatches, mLenses, mArcs, mLoops, mFine.size);
    }

    const PatchRemeshInput& mIn;
    FineSurface mFine;
    LayoutChoice mChoice;
    std::string mError;
    std::vector<std::vector<Index>> mTrisAt; // per point
    // The layout: each patch's triangles, the arcs between patches, and each patch's border as arcs.
    std::vector<std::vector<Index>> mTrisOf;
    int mPatches = 0, mLenses = 0;
    std::vector<Arc> mArcs;
    std::vector<PatchLoop> mLoops;
    // The surface cut along the creases the layout kept.
    std::shared_ptr<CreasedSheets> mSheets;
    std::vector<int> mPatchOf;             // per triangle, -1 on covers
    std::vector<std::set<int>> mOpenTo;    // per patch, those joined to it by a line and nowhere by a crease
    std::vector<std::set<int>> mCreaseTo;  // per patch, those a crease joins to it
    std::vector<glm::dvec3> mPoints;
    std::vector<std::vector<Index>> mFaces;
    std::vector<std::pair<Index, Index>> mCreasePairs;
    // Per point, the sheet it moves on (-1 on a crease) and its place along a crease; per face, its sheet.
    std::vector<int> mPointSheet, mFaceSheet;
    std::vector<CreasedSheets::Place> mPlaces;
};

bool PatchMesher::layOut()
{
    const Surface& s = mFine.s;
    const std::vector<double>& size = mFine.size;
    PatchLayout chosen = layOutPatches(s, mFine.q, size, mFine.cover, mChoice);
    for (int round = 0; round < 3 && !chosen.ok() && !chosen.blocking.empty(); ++round)
    {
        if (logging())
            std::fprintf(stderr, "patches: %s, laid out again without %zu crease edges\n", chosen.error.c_str(), chosen.blocking.size());
        for (Index e : chosen.blocking)
            mFine.s.edgeFeature[e] = 0;
        pruneOpenCreases(mFine.s, mFine.size, 3.0);
        dissolveTinySheets(mFine);
        chosen = layOutPatches(s, mFine.q, size, mFine.cover, mChoice);
    }
    if (!chosen.ok())
    {
        mError = chosen.error;
        return false;
    }
    if (logging())
        std::fprintf(stderr, "patches: laid out as %zu patches, %zu lines\n", chosen.borders.size(), chosen.lines.size());
    mPatchOf = std::move(chosen.patchOf);
    const std::vector<int>& patchOf = mPatchOf;
    mPatches = int(chosen.borders.size());
    mLenses = chosen.lenses;
    mTrisOf.assign(mPatches, {});
    for (Index f = 0; f < Index(patchOf.size()); ++f)
        if (patchOf[f] >= 0)
            mTrisOf[patchOf[f]].push_back(f);
    mOpenTo.assign(mPatches, {});
    mCreaseTo.assign(mPatches, {});
    for (const bool crease : {false, true})
        for (size_t e = 0; e < s.edges.size(); ++e)
        {
            if (s.edgeTriCount[e] != 2 || (s.edgeFeature[e] != 0) != crease)
                continue;
            const int a = patchOf[s.edgeTris[e][0]], b = patchOf[s.edgeTris[e][1]];
            if (a < 0 || b < 0 || a == b)
                continue;
            if (crease)
            {
                mOpenTo[a].erase(b);
                mOpenTo[b].erase(a);
                mCreaseTo[a].insert(b);
                mCreaseTo[b].insert(a);
            }
            else
            {
                mOpenTo[a].insert(b);
                mOpenTo[b].insert(a);
            }
        }
    mArcs.clear();
    for (PatchLayout::Line& line : chosen.lines)
    {
        Arc a;
        a.points = std::move(line.points);
        a.crease = line.crease;
        a.rim = line.rim;
        for (Index p : a.points)
            a.at.push_back(s.pos[p]);
        // A curve's run zigzags along the mesh edges: smoothed on the surface, its ends held. Creases are exact.
        for (int it = 0; !a.crease && a.at.size() > 2 && it < 30; ++it)
        {
            std::vector<glm::dvec3> next = a.at;
            for (size_t k = 1; k + 1 < a.at.size(); ++k)
            {
                next[k] = 0.5 * a.at[k] + 0.25 * (a.at[k - 1] + a.at[k + 1]);
                geo::BvhClosest c;
                if (mIn.bvh->closestPoint(next[k], c))
                    next[k] = c.point;
            }
            a.at = std::move(next);
        }
        mArcs.push_back(std::move(a));
    }
    mLoops.clear();
    for (PatchLayout::Border& border : chosen.borders)
        mLoops.push_back({std::move(border.lines), std::move(border.cornerAfter)});
    mSheets = std::make_shared<CreasedSheets>(s);
    return true;
}

void PatchMesher::countLines(double scale)
{
    const Surface& s = mFine.s;
    const std::vector<double>& size = mFine.size;
    std::vector<CountedLine> lines(mArcs.size());
    std::unordered_map<Index, int> nodeOf;
    std::vector<Index> nodes;
    std::unordered_map<Index, int> creasesAt;
    std::unordered_set<Index> onRim;
    for (const Arc& arc : mArcs)
        if (arc.rim)
            onRim.insert({arc.points.front(), arc.points.back()});
    // Half of what a crease turns by at each point it runs straight through belongs to the arcs either side of it.
    auto bendAt = [&](Index v) {
        std::vector<Index> next;
        for (Index k = s.adjStart[v]; k < s.adjStart[v + 1]; ++k)
            if (s.edgeFeature[s.adjEdge[k]])
                next.push_back(s.adj[k]);
        return next.size() == 2 && s.feature[v] != FeatureKind::Corner ? kPi - cornerAngle(s.pos[v], s.pos[next[0]], s.pos[next[1]]) : 0.0;
    };
    for (size_t a = 0; a < mArcs.size(); ++a)
    {
        const Arc& arc = mArcs[a];
        double turning = 0.0, quads = 0.0;
        for (size_t k = 0; k + 1 < arc.at.size(); ++k)
        {
            const glm::dvec3 u = arc.at[k + 1] - arc.at[k];
            quads += glm::length(u) / (0.5 * scale * (size[arc.points[k]] + size[arc.points[k + 1]]));
            if (k == 0)
                continue;
            const glm::dvec3 before = arc.at[k] - arc.at[k - 1];
            if (glm::length(u) > 0.0 && glm::length(before) > 0.0)
                turning += std::acos(std::clamp(glm::dot(glm::normalize(before), glm::normalize(u)), -1.0, 1.0));
        }
        lines[a].quads = quads;
        if (arc.crease)
            turning += 0.5 * (bendAt(arc.points.front()) + bendAt(arc.points.back()));
        // A curved crease keeps its shape: an edge for every 30 degrees it turns, but none shorter than a quarter of a quad.
        if (arc.crease)
            lines[a].least = int(std::min(std::floor(turning / glm::radians(30.0) + 0.45), std::floor(4.0 * quads)));
        for (int k = 0; k < 2; ++k)
        {
            const Index v = k == 0 ? arc.points.front() : arc.points.back();
            const auto [it, fresh] = nodeOf.try_emplace(v, int(nodes.size()));
            if (fresh)
                nodes.push_back(v);
            lines[a].node[k] = it->second;
            creasesAt[v] += arc.crease;
        }
        lines[a].depth = 0.0;
        // An edge straight from cut to cut would lie on its own mirror image.
        lines[a].fewest = !arc.rim && onRim.contains(arc.points.front()) && onRim.contains(arc.points.back()) ? 2 : 1;
    }
    std::vector<char> fixedNode(nodes.size(), 0);
    for (size_t n = 0; n < nodes.size(); ++n)
        fixedNode[n] = creasesAt[nodes[n]] > 2 || creasesAt[nodes[n]] == 1 || s.feature[nodes[n]] == FeatureKind::Corner;
    for (size_t a = 0; a < mArcs.size(); ++a)
    {
        const auto [n0, n1] = lines[a].node;
        const bool creases = creasesAt[nodes[n0]] > 0 && creasesAt[nodes[n1]] > 0;
        lines[a].mayVanish = n0 != n1 && !(fixedNode[n0] && fixedNode[n1]) && (mArcs[a].crease || !creases);
    }
    std::vector<CountedPatch> patches(mPatches);
    for (int r = 0; r < mPatches; ++r)
    {
        auto& sides = patches[r].sides;
        sides.emplace_back();
        for (size_t k = 0; k < mLoops[r].arcs.size(); ++k)
        {
            sides.back().push_back(mLoops[r].arcs[k].first);
            if (mLoops[r].cornerAfter[k] && k + 1 < mLoops[r].arcs.size())
                sides.emplace_back();
        }
        if (!mLoops[r].cornerAfter.back() && sides.size() > 1)
        {
            sides.front().insert(sides.front().end(), sides.back().begin(), sides.back().end());
            sides.pop_back();
        }
        double area = 0.0;
        for (Index f : mTrisOf[r])
            area += s.triArea[f] / std::pow(scale * size[s.tris[f][0]], 2.0);
        std::vector<double> length;
        for (const auto& side : sides)
        {
            length.push_back(0.0);
            for (int a : side)
                length.back() += lines[a].quads;
        }
        for (size_t k = 0; k < sides.size(); ++k)
            for (int a : sides[k])
                lines[a].depth += 0.5 * std::max(1.0, sides.size() == 4 ? 0.5 * (length[(k + 1) % 4] + length[(k + 3) % 4]) : std::sqrt(area));
    }
    const std::vector<int> counts = solveLineCounts(lines, patches, fixedNode, mChoice.mismatch);
    for (size_t a = 0; a < mArcs.size(); ++a)
        mArcs[a].count = counts[a];
}

// A four-sided patch whose opposite sides match is filled on its own triangles: they are laid flat onto a
// rectangle a by b quads (a Tutte embedding, which can't fold with a convex border), the grid is placed there and
// carried back. A 3D fill would cut across a patch that bends round a rounded edge.
// Any other patch is laid flat onto a circle instead, its border points spaced round it by their place, filled
// there by its pattern and carried back the same way.
std::optional<PatchResult> PatchMesher::gridFill(int r, const std::vector<Index>& ids, const PatchBoundary& b) const
{
    const Surface& s = mFine.s;
    const int n = int(ids.size());
    if (n < 3 || b.corners.empty())
        return std::nullopt;
    const int c0 = b.corners[0];
    bool rectangle = b.corners.size() == 4;
    int A = 0, B = 0;
    if (rectangle)
    {
        const int c1 = b.corners[1], c2 = b.corners[2], c3 = b.corners[3];
        A = c1 - c0;
        B = c2 - c1;
        rectangle = A == c3 - c2 && B == n - c3 + c0 && A >= 1 && B >= 1;
    }
    // Flat coordinates of the border points, by their place in ids.
    auto gridOf = [&](int i) {
        if (!rectangle)
        {
            const double angle = 2.0 * kPi * double(((i - c0) % n + n) % n) / double(n);
            return glm::dvec2(std::cos(angle), std::sin(angle));
        }
        const int k = ((i - c0) % n + n) % n;
        if (k <= A)
            return glm::dvec2(k, 0);
        if (k <= A + B)
            return glm::dvec2(A, k - A);
        if (k <= 2 * A + B)
            return glm::dvec2(A - (k - A - B), B);
        return glm::dvec2(0, B - (k - 2 * A - B));
    };
    // The patch's own triangles and points.
    std::vector<Index> tris;
    std::unordered_map<Index, int> local;
    std::vector<Index> pointsOf;
    for (Index f : mTrisOf[r])
    {
        tris.push_back(f);
        for (Index q : s.tris[f])
            if (local.emplace(q, int(pointsOf.size())).second)
                pointsOf.push_back(q);
    }
    const int np = int(pointsOf.size());
    std::vector<glm::dvec2> uv(np, glm::dvec2(0.0));
    std::vector<uint8_t> onBorder(np, 0);
    // Border points along each arc, placed between the grid places of the arc's ends by length along it.
    int at = 0;
    for (size_t k = 0; k < mLoops[r].arcs.size(); ++k)
    {
        const auto [ai, rev] = mLoops[r].arcs[k];
        const Arc& arc = mArcs[ai];
        const glm::dvec2 from = gridOf(at), to = gridOf(at + arc.count);
        auto onBorder2 = [&](double f) {
            if (rectangle)
                return glm::mix(from, to, f);
            const double angle = 2.0 * kPi * (double(((at - c0) % n + n) % n) + f * arc.count) / double(n);
            return glm::dvec2(std::cos(angle), std::sin(angle));
        };
        std::vector<double> along{0.0};
        for (size_t j = 1; j < arc.at.size(); ++j)
            along.push_back(along.back() + glm::distance(arc.at[j - 1], arc.at[j]));
        const double total = std::max(along.back(), 1e-300);
        for (size_t j = 0; j < arc.points.size(); ++j)
        {
            const size_t jj = rev ? arc.points.size() - 1 - j : j;
            const double f = rev ? 1.0 - along[jj] / total : along[jj] / total;
            const auto it = local.find(arc.points[jj]);
            if (it == local.end())
                return std::nullopt;
            uv[it->second] = onBorder2(f);
            onBorder[it->second] = 1;
        }
        at += arc.count;
    }
    // Inner points: each the plain average of its neighbours in the patch.
    std::vector<int> inner(np, -1);
    int ni = 0;
    for (int i = 0; i < np; ++i)
        if (!onBorder[i])
            inner[i] = ni++;
    if (ni > 0)
    {
        std::vector<std::unordered_set<int>> nb(np);
        for (Index f : tris)
        {
            const std::array<Index, 3>& q = s.tris[f];
            for (size_t k = 0; k < q.size(); ++k)
            {
                const int x = local[q[k]], y = local[q[(k + 1) % q.size()]];
                nb[x].insert(y);
                nb[y].insert(x);
            }
        }
        std::vector<Eigen::Triplet<double>> trip;
        Eigen::VectorXd bu = Eigen::VectorXd::Zero(ni), bv = Eigen::VectorXd::Zero(ni);
        for (int i = 0; i < np; ++i)
        {
            if (inner[i] < 0)
                continue;
            trip.push_back({inner[i], inner[i], double(nb[i].size())});
            for (int j : nb[i])
            {
                if (inner[j] >= 0)
                    trip.push_back({inner[i], inner[j], -1.0});
                else
                {
                    bu[inner[i]] += uv[j].x;
                    bv[inner[i]] += uv[j].y;
                }
            }
        }
        Eigen::SparseMatrix<double> L(ni, ni);
        L.setFromTriplets(trip.begin(), trip.end());
        Eigen::SimplicialLDLT<Eigen::SparseMatrix<double>> ldlt(L);
        if (ldlt.info() != Eigen::Success)
            return std::nullopt;
        const Eigen::VectorXd xu = ldlt.solve(bu), xv = ldlt.solve(bv);
        for (int i = 0; i < np; ++i)
            if (inner[i] >= 0)
                uv[i] = glm::dvec2(xu[inner[i]], xv[inner[i]]);
    }
    // Triangles by cell of the rectangle, to find where each grid point lies.
    const int cells = std::max(1, int(std::sqrt(double(tris.size()) / 2.0)));
    const glm::dvec2 origin = rectangle ? glm::dvec2(0.0) : glm::dvec2(-1.0);
    const glm::dvec2 cellSize = rectangle ? glm::dvec2(double(A) / cells, double(B) / cells) : glm::dvec2(2.0 / cells);
    std::vector<std::vector<int>> bucket(size_t(cells) * cells);
    auto cellIndex = [&](double u, double v) {
        const int cu = std::clamp(int((u - origin.x) / cellSize.x), 0, cells - 1), cv = std::clamp(int((v - origin.y) / cellSize.y), 0, cells - 1);
        return size_t(cv) * cells + cu;
    };
    for (size_t t = 0; t < tris.size(); ++t)
    {
        const std::array<Index, 3>& q = s.tris[tris[t]];
        glm::dvec2 lo(1e300), hi(-1e300);
        for (Index x : q)
        {
            lo = glm::min(lo, uv[local[x]]);
            hi = glm::max(hi, uv[local[x]]);
        }
        const int u0 = std::clamp(int((lo.x - origin.x) / cellSize.x), 0, cells - 1), u1 = std::clamp(int((hi.x - origin.x) / cellSize.x), 0, cells - 1);
        const int v0 = std::clamp(int((lo.y - origin.y) / cellSize.y), 0, cells - 1), v1 = std::clamp(int((hi.y - origin.y) / cellSize.y), 0, cells - 1);
        for (int v = v0; v <= v1; ++v)
            for (int u = u0; u <= u1; ++u)
                bucket[size_t(v) * cells + u].push_back(int(t));
    }
    auto place = [&](const glm::dvec2& g) -> std::optional<glm::dvec3> {
        double bestMiss = 1e300;
        glm::dvec3 best(0.0);
        for (int t : bucket[cellIndex(g.x, g.y)])
        {
            const std::array<Index, 3>& q = s.tris[tris[t]];
            const glm::dvec2 p0 = uv[local[q[0]]], p1 = uv[local[q[1]]], p2 = uv[local[q[2]]];
            const double den = (p1.y - p2.y) * (p0.x - p2.x) + (p2.x - p1.x) * (p0.y - p2.y);
            if (std::abs(den) < 1e-300)
                continue;
            const double w0 = ((p1.y - p2.y) * (g.x - p2.x) + (p2.x - p1.x) * (g.y - p2.y)) / den;
            const double w1 = ((p2.y - p0.y) * (g.x - p2.x) + (p0.x - p2.x) * (g.y - p2.y)) / den;
            const double w2 = 1.0 - w0 - w1;
            const double miss = std::max({0.0, -w0, -w1, -w2});
            if (miss < bestMiss)
            {
                bestMiss = miss;
                best = w0 * s.pos[q[0]] + w1 * s.pos[q[1]] + w2 * s.pos[q[2]];
            }
            if (miss == 0.0)
                break;
        }
        if (bestMiss > 0.5)
            return std::nullopt;
        return best;
    };
    PatchResult res;
    for (Index id : ids)
        res.positions.push_back(mPoints[id]);
    if (!rectangle)
    {
        PatchBoundary flat;
        flat.corners = b.corners;
        for (int i = 0; i < n; ++i)
        {
            const glm::dvec2 g = gridOf(i);
            flat.points.push_back(glm::dvec3(g.x, g.y, 0.0));
        }
        PatchOptions po;
        const PatchResult laid = fillPatch(flat, po, nullptr);
        if (!laid.ok())
            return std::nullopt;
        for (size_t i = size_t(n); i < laid.positions.size(); ++i)
        {
            const std::optional<glm::dvec3> pos = place(glm::dvec2(laid.positions[i].x, laid.positions[i].y));
            if (!pos)
                return std::nullopt;
            glm::dvec3 p = *pos;
            geo::BvhClosest hit;
            if (mIn.bvh->closestPoint(p, hit))
                p = hit.point;
            res.positions.push_back(p);
        }
        res.faces = laid.faces;
        return res;
    }
    for (int j = 1; j < B; ++j)
        for (int i = 1; i < A; ++i)
        {
            const std::optional<glm::dvec3> pos = place(glm::dvec2(i, j));
            if (!pos)
                return std::nullopt;
            glm::dvec3 p = *pos;
            geo::BvhClosest hit;
            if (mIn.bvh->closestPoint(p, hit))
                p = hit.point;
            res.positions.push_back(p);
        }
    auto index = [&](int i, int j) -> Index {
        if (j == 0)
            return Index((c0 + i) % n);
        if (i == A)
            return Index((c0 + A + j) % n);
        if (j == B)
            return Index((c0 + A + B + (A - i)) % n);
        if (i == 0)
            return Index((c0 + 2 * A + B + (B - j)) % n);
        return Index(n + (j - 1) * (A - 1) + (i - 1));
    };
    for (int j = 0; j < B; ++j)
        for (int i = 0; i < A; ++i)
            res.faces.push_back({index(i, j), index(i + 1, j), index(i + 1, j + 1), index(i, j + 1)});
    return res;
}

int PatchMesher::surfaceOf(std::set<int> patches, bool andOpen)
{
    if (patches.empty())
        return -1;
    const int sheet = mSheets->sheetOf(mTrisOf[*patches.begin()].front());
    if (!mSheets->wraps(sheet))
        return sheet;
    if (andOpen)
    {
        std::set<int> open = patches;
        for (int r : patches)
            for (int o : mOpenTo[r])
                if (std::all_of(patches.begin(), patches.end(), [&](int p) { return p == o || p == r || !mCreaseTo[p].contains(o); }))
                    open.insert(o);
        patches = std::move(open);
    }
    return mSheets->part(mFine.s, std::vector<int>(patches.begin(), patches.end()), mTrisOf);
}

bool PatchMesher::build(double scale)
{
    const Surface& s = mFine.s;
    countLines(scale);

    // Points along each arc, shared by both patches on it.
    mPoints.clear();
    mCreasePairs.clear();
    mPointSheet.clear();
    mFaceSheet.clear();
    mPlaces.clear();
    // Ends of an arc with no edges are one point: at a crease corner if either is one, else half way along it.
    std::unordered_map<Index, Index> joinedTo;
    std::unordered_map<Index, glm::dvec3> joinedAt;
    std::unordered_map<Index, CreasedSheets::Place> joinedPlace;
    auto rootOf = [&](Index p) {
        for (auto it = joinedTo.find(p); it != joinedTo.end(); it = joinedTo.find(p))
            p = it->second;
        return p;
    };
    auto rankOf = [&](Index p) { return int(s.feature[p]); };
    for (const Arc& arc : mArcs)
        if (arc.count == 0)
        {
            Index a = rootOf(arc.points.front()), b = rootOf(arc.points.back());
            if (a == b)
                continue;
            if (rankOf(b) > rankOf(a))
                std::swap(a, b);
            if (rankOf(a) == rankOf(b) && rankOf(a) != int(FeatureKind::Corner) && !joinedAt.contains(a) && !joinedAt.contains(b))
            {
                joinedAt[a] = arc.at[arc.at.size() / 2];
                if (arc.crease)
                    joinedPlace[a] = mSheets->placeOf(arc.points[arc.points.size() / 2]);
            }
            joinedTo[b] = a;
        }
    auto patchesAt = [&](const std::vector<Index>& tris) {
        std::set<int> out;
        for (Index t : tris)
            if (mPatchOf[t] >= 0)
                out.insert(mPatchOf[t]);
        return out;
    };
    std::unordered_map<Index, Index> nodePoint;
    auto pointOfNode = [&](Index node) {
        const Index p = rootOf(node);
        auto [it, fresh] = nodePoint.try_emplace(p, Index(mPoints.size()));
        if (fresh)
        {
            mPoints.push_back(joinedAt.contains(p) ? joinedAt.at(p) : s.pos[p]);
            mPointSheet.push_back(s.feature[p] == FeatureKind::None ? surfaceOf(patchesAt(mTrisAt[p]), true) : -1);
            mPlaces.push_back(joinedPlace.contains(p) ? joinedPlace.at(p) : mSheets->placeOf(p));
        }
        return it->second;
    };
    std::vector<std::vector<Index>> arcPoints(mArcs.size());
    for (size_t a = 0; a < mArcs.size(); ++a)
    {
        const Arc& arc = mArcs[a];
        const std::vector<glm::dvec3>& at = arc.at;
        std::vector<double> along{0.0};
        for (size_t k = 1; k < at.size(); ++k)
            along.push_back(along.back() + glm::distance(at[k - 1], at[k]));
        arcPoints[a].push_back(pointOfNode(arc.points.front()));
        if (arc.count == 0)
            continue;
        size_t seg = 0;
        for (int i = 1; i < arc.count; ++i)
        {
            const double want = along.back() * i / arc.count;
            while (seg + 2 < along.size() && along[seg + 1] < want)
                ++seg;
            const double span = std::max(1e-300, along[seg + 1] - along[seg]);
            arcPoints[a].push_back(Index(mPoints.size()));
            mPoints.push_back(glm::mix(at[seg], at[seg + 1], std::clamp((want - along[seg]) / span, 0.0, 1.0)));
            mPointSheet.push_back(-1);
            mPlaces.push_back({});
            if (arc.crease)
                mPlaces.back() = mSheets->along(arc.points[seg], arc.points[seg + 1], want - along[seg]);
            else
            {
                std::vector<Index> on;
                for (Index t : mTrisAt[arc.points[seg]])
                    if (std::find(s.tris[t].begin(), s.tris[t].end(), arc.points[seg + 1]) != s.tris[t].end())
                        on.push_back(t);
                mPointSheet.back() = surfaceOf(patchesAt(on), true);
            }
        }
        arcPoints[a].push_back(pointOfNode(arc.points.back()));
        if (arc.crease && !arc.rim)
            for (size_t k = 0; k + 1 < arcPoints[a].size(); ++k)
                mCreasePairs.push_back({arcPoints[a][k], arcPoints[a][k + 1]});
    }

    mFaces.clear();
    int unfilled = 0;
    std::string fillWhy;
    for (int r = 0; r < mPatches; ++r)
    {
        PatchBoundary b;
        std::vector<Index> ids;
        for (size_t k = 0; k < mLoops[r].arcs.size(); ++k)
        {
            const auto [a, rev] = mLoops[r].arcs[k];
            std::vector<Index> pts = arcPoints[a];
            if (rev)
                std::reverse(pts.begin(), pts.end());
            pts.pop_back();
            ids.insert(ids.end(), pts.begin(), pts.end());
            if (mLoops[r].cornerAfter[k])
                b.corners.push_back(k + 1 < mLoops[r].arcs.size() ? int(ids.size()) : 0);
        }
        for (int& c : b.corners)
            c %= std::max(1, int(ids.size()));
        std::sort(b.corners.begin(), b.corners.end());
        for (Index id : ids)
            b.points.push_back(mPoints[id]);
        PatchOptions po;
        std::optional<PatchResult> grid = gridFill(r, ids, b);
        PatchResult res = grid ? std::move(*grid) : fillPatch(b, po, mIn.bvh);
        if (!res.ok())
        {
            ++unfilled;
            if (fillWhy.empty())
                fillWhy = res.error;
            continue;
        }
        std::vector<Index> map(res.positions.size());
        for (size_t i = 0; i < res.positions.size(); ++i)
        {
            if (i < ids.size())
                map[i] = ids[i];
            else
            {
                map[i] = Index(mPoints.size());
                mPoints.push_back(res.positions[i]);
                mPointSheet.push_back(surfaceOf({r}, true));
                mPlaces.push_back({});
            }
        }
        for (const auto& f : res.faces)
        {
            std::vector<Index> g;
            for (Index v : f)
                g.push_back(map[v]);
            mFaces.push_back(std::move(g));
            mFaceSheet.push_back(surfaceOf({r}, false));
        }
    }
    if (logging())
        std::fprintf(stderr, "patches: %zu faces, %d patches not filled (%s)\n", mFaces.size(), unfilled, fillWhy.c_str());
    if (unfilled > 0)
    {
        mError = std::to_string(unfilled) + " of " + std::to_string(mPatches) + " patches couldn't be filled: " + fillWhy;
        return false;
    }
    return true;
}

double PatchMesher::fitCount()
{
    double scale = 1.0, next = 1.0;
    for (int round = 0; round < 5 && countMiss() > 0.05; ++round)
    {
        const auto before = keep();
        const double was = countMiss();
        next = scale * std::sqrt(double(mFaces.size()) / double(mIn.targetFaces));
        if (!build(next) || countMiss() >= was)
        {
            state() = before;
                mError.clear();
            break;
        }
        scale = next;
    }
    return scale;
}

bool PatchMesher::run()
{
    LILA_ZONE();

    if (!layOut() || !build(1.0))
        return false;
    if (mIn.targetFaces > 0)
    {
        // Thin patches and round rims take more faces than their area does, so a detailed part comes out over the count.
        // It is laid out again for the size that met it, where fewer lines are worth keeping.
        for (int again = 0; again < 2; ++again)
        {
            const double scale = fitCount();
            if (std::abs(std::log(scale)) < 0.1)
                break;
            const auto before = keep();
            const double was = countMiss();
            for (double& z : mFine.size)
                z *= scale;
            if (!layOut() || !build(1.0) || countMiss() > std::max(was, 0.25))
            {
                state() = before;
                mError.clear();
                break;
            }
        }
        fitCount();
    }
    evenQuads(mPoints, mFaces, mFaceSheet, mPointSheet, mPlaces, *mSheets, 60);
    return true;
}

void PatchMesher::joinPoles()
{
    std::vector<std::vector<Index>> at(mPoints.size());
    for (Index f = 0; f < Index(mFaces.size()); ++f)
        for (Index v : mFaces[f])
            at[v].push_back(f);
    std::vector<uint8_t> border(mPoints.size(), 0);
    auto beside = [&](Index v) {
        std::vector<Index> out;
        for (Index f : at[v])
            for (size_t k = 0; k < 4; ++k)
                if (mFaces[f][k] == v)
                {
                    out.push_back(mFaces[f][(k + 1) % 4]);
                    out.push_back(mFaces[f][(k + 3) % 4]);
                }
        std::sort(out.begin(), out.end());
        return out;
    };
    for (Index v = 0; v < Index(mPoints.size()); ++v)
    {
        // Inside the surface each neighbour is met from two quads.
        const std::vector<Index> near = beside(v);
        for (size_t k = 0; k < near.size(); ++k)
            if ((k == 0 || near[k - 1] != near[k]) && (k + 1 == near.size() || near[k + 1] != near[k]))
                border[v] = 1;
    }
    auto off = [](int valence) { return std::abs(valence - 4); };
    std::vector<uint8_t> gone(mFaces.size(), 0);
    int joined = 0;
    for (bool again = true; again;)
    {
        again = false;
        for (Index f = 0; f < Index(mFaces.size()); ++f)
        {
            if (gone[f])
                continue;
            const std::vector<Index> q = mFaces[f];
            if (std::any_of(q.begin(), q.end(), [&](Index v) { return border[v] != 0; }))
                continue;
            for (size_t k = 0; k < 2 && !gone[f]; ++k)
            {
                Index keep = q[k], drop = q[k + 2];
                const Index b = q[k + 1], d = q[(k + 3) % 4];
                // One on a crease keeps its place; two on creases can't meet.
                if (mPointSheet[drop] < 0)
                    std::swap(keep, drop);
                const int vk = int(at[keep].size()), vd = int(at[drop].size()), vb = int(at[b].size()), ve = int(at[d].size());
                if (mPointSheet[drop] < 0 || vb < 4 || ve < 4)
                    continue;
                if (off(vk) + off(vd) + off(vb) + off(ve) - off(vk + vd - 2) - off(vb - 1) - off(ve - 1) < 2)
                    continue;
                std::vector<Index> nk = beside(keep), nd = beside(drop), both;
                nk.erase(std::unique(nk.begin(), nk.end()), nk.end());
                nd.erase(std::unique(nd.begin(), nd.end()), nd.end());
                std::set_intersection(nk.begin(), nk.end(), nd.begin(), nd.end(), std::back_inserter(both));
                if (both.size() != 2)
                    continue;
                if (mPointSheet[keep] >= 0)
                    mPoints[keep] = mSheets->nearest(mPointSheet[keep], 0.5 * (mPoints[keep] + mPoints[drop])).first;
                gone[f] = 1;
                for (Index v : q)
                    std::erase(at[v], f);
                for (Index o : at[drop])
                {
                    std::replace(mFaces[o].begin(), mFaces[o].end(), drop, keep);
                    at[keep].push_back(o);
                }
                at[drop].clear();
                ++joined;
                again = true;
            }
        }
    }
    size_t kept = 0;
    for (size_t f = 0; f < mFaces.size(); ++f)
        if (!gone[f])
        {
            if (kept != f)
            {
                mFaces[kept] = std::move(mFaces[f]);
                mFaceSheet[kept] = mFaceSheet[f];
            }
            ++kept;
        }
    mFaces.resize(kept);
    mFaceSheet.resize(kept);
    if (joined > 0)
        evenQuads(mPoints, mFaces, mFaceSheet, mPointSheet, mPlaces, *mSheets, 60, kSettled);
}

PatchMesher::FaceCost PatchMesher::faceCost(const std::vector<glm::dvec3>& points, const std::vector<Index>& q, int sheet) const
{
    glm::dvec3 middle(0.0);
    for (Index v : q)
        middle += 0.25 * points[v];
    const auto [under, n] = mSheets->nearest(sheet, middle);
    double worst = 1.0, off = glm::distance(under, middle);
    std::array<double, 4> side;
    for (int k = 0; k < 4; ++k)
    {
        if (const glm::dvec3 half = 0.5 * (points[q[k]] + points[q[(k + 1) % 4]]); isSmall(mIn))
            off = std::max(off, glm::distance(mSheets->nearest(sheet, half).first, half));
        const glm::dvec3 a = points[q[(k + 1) % 4]] - points[q[k]], b = points[q[(k + 3) % 4]] - points[q[k]];
        side[k] = glm::length(a);
        worst = std::min(worst, glm::dot(n, glm::cross(a, b)) / std::max(glm::length(a) * glm::length(b), 1e-300));
    }
    const double u = side[0] + side[2], v = side[1] + side[3], aspect = std::max(u, v) / std::max(std::min(u, v), 1e-300);
    off /= std::max(*std::max_element(side.begin(), side.end()), 1e-300);
    constexpr double kOff = 20.0;
    return {(1.0 - worst) + (worst < 0.05 ? 6.0 : 0.0) + 0.15 * std::log(std::min(aspect, 50.0)) + (isSmall(mIn) ? kOff * off * off : 0.0), worst < 0.0};
}

void PatchMesher::openFolds()
{
    using Side = std::pair<Index, Index>;
    constexpr int kRings = 3;
    constexpr int kMost = 200;
    const std::set<Side> creases = [&]() {
        std::set<Side> out;
        for (const auto& [a, b] : mCreasePairs)
            out.insert(std::minmax(a, b));
        return out;
    }();
    std::vector<std::vector<Index>> at(mPoints.size());
    for (Index f = 0; f < Index(mFaces.size()); ++f)
        for (Index v : mFaces[f])
            at[v].push_back(f);
    auto facesOn = [&](Index a, Index b) {
        std::vector<Index> out;
        for (Index f : at[a])
            for (size_t k = 0; k < 4; ++k)
                if (std::minmax(mFaces[f][k], mFaces[f][(k + 1) % 4]) == std::minmax(a, b))
                    out.push_back(f);
        return out;
    };
    auto onBorder = [&](Index v) {
        for (Index f : at[v])
            for (size_t k = 0; k < 4; ++k)
                if ((mFaces[f][k] == v || mFaces[f][(k + 1) % 4] == v) && facesOn(mFaces[f][k], mFaces[f][(k + 1) % 4]).size() != 2)
                    return true;
        return false;
    };
    auto beside = [&](Index v) {
        std::set<Index> out;
        for (Index f : at[v])
            for (size_t k = 0; k < 4; ++k)
                if (mFaces[f][k] == v)
                    out.insert({mFaces[f][(k + 1) % 4], mFaces[f][(k + 3) % 4]});
        return out;
    };
    /** A change to a few quads: those that go, those that come in their place, and a point that becomes another. */
    struct Change
    {
        std::vector<Index> gone;
        std::vector<std::vector<Index>> come;
        Index drop = kInvalid, keep = kInvalid;
    };
    auto changesAt = [&](Index f, std::vector<Change>& out) {
        const std::vector<Index>& q = mFaces[f];
        for (size_t k = 0; k < 2; ++k)
        {
            Index keep = q[k], drop = q[k + 2];
            if (mPointSheet[drop] < 0)
                std::swap(keep, drop);
            if (mPointSheet[drop] < 0 || at[q[k + 1]].size() < 4 || at[q[(k + 3) % 4]].size() < 4 || onBorder(keep) || onBorder(drop))
                continue;
            const std::set<Index> a = beside(keep), b = beside(drop);
            if (std::count_if(a.begin(), a.end(), [&](Index v) { return b.contains(v); }) == 2)
                out.push_back({{f}, {}, drop, keep});
        }
        for (size_t k = 0; k < 4; ++k)
        {
            const Index a = q[k], b = q[(k + 1) % 4];
            const std::vector<Index> on = facesOn(a, b);
            if (on.size() != 2 || creases.contains(std::minmax(a, b)) || at[a].size() < 4 || at[b].size() < 4)
                continue;
            const Index other = on[0] == f ? on[1] : on[0];
            const std::vector<Index>& o = mFaces[other];
            const size_t j = size_t(std::find(o.begin(), o.end(), a) - o.begin());
            if (other == f || o[(j + 3) % 4] != b)
                continue;
            // The six points round the two quads, the shared side between the first and the fourth.
            const std::array<Index, 6> r{b, q[(k + 2) % 4], q[(k + 3) % 4], a, o[(j + 1) % 4], o[(j + 2) % 4]};
            if (std::set<Index>(r.begin(), r.end()).size() != 6)
                continue;
            for (size_t i : {1, 2})
                if (!beside(r[i]).contains(r[i + 3]))
                    out.push_back({{f, other}, {{r[i], r[i + 1], r[i + 2], r[i + 3]}, {r[i + 3], r[(i + 4) % 6], r[(i + 5) % 6], r[i]}}});
        }
    };
    /** The quads near a change once it is made, their points evened, and what they cost before and after. */
    struct Local
    {
        std::vector<Index> faces;
        std::vector<Index> points;
        std::vector<glm::dvec3> pos;
        std::vector<CreasedSheets::Place> places;
        double saved = 0.0;
        int opened = 0;
    };
    const double pole = poleCost();
    auto attempt = [&](const Change& change) {
        Local out;
        std::set<Index> faces(change.gone.begin(), change.gone.end());
        for (int ring = 0; ring < kRings; ++ring)
            for (Index f : std::vector<Index>(faces.begin(), faces.end()))
                for (Index v : mFaces[f])
                    faces.insert(at[v].begin(), at[v].end());
        std::map<Index, Index> local;
        std::vector<int> valence;
        for (Index f : faces)
            for (Index v : mFaces[f])
                if (local.try_emplace(v, Index(out.points.size())).second)
                {
                    out.points.push_back(v);
                    valence.push_back(int(at[v].size()));
                }
        std::vector<std::vector<Index>> quads;
        std::vector<int> quadSheet, pointSheet;
        std::vector<uint8_t> held(out.points.size(), 0);
        for (size_t i = 0; i < out.points.size(); ++i)
        {
            const Index v = out.points[i];
            out.pos.push_back(mPoints[v]);
            out.places.push_back(mPlaces[v]);
            pointSheet.push_back(mPointSheet[v]);
            held[i] = !std::all_of(at[v].begin(), at[v].end(), [&](Index f) { return faces.contains(f); });
        }
        auto irregular = [&]() { return double(std::count_if(valence.begin(), valence.end(), [](int n) { return n != 0 && n != 4; })); };
        double before = pole * irregular();
        auto add = [&](std::vector<Index> q, int sheet) {
            for (Index& v : q)
            {
                v = local.at(v == change.drop ? change.keep : v);
                ++valence[v];
            }
            quads.push_back(std::move(q));
            quadSheet.push_back(sheet);
        };
        for (Index f : faces)
        {
            const FaceCost c = faceCost(mPoints, mFaces[f], mFaceSheet[f]);
            before += c.cost;
            out.opened += c.folded;
            for (Index v : mFaces[f])
                --valence[local.at(v)];
            if (std::find(change.gone.begin(), change.gone.end(), f) == change.gone.end())
                add(mFaces[f], mFaceSheet[f]);
        }
        for (size_t i = 0; i < change.come.size(); ++i)
            add(change.come[i], mFaceSheet[change.gone[i]]);
        evenQuads(out.pos, quads, quadSheet, pointSheet, out.places, *mSheets, 40, kSettled, &held);
        double after = pole * irregular();
        for (size_t i = 0; i < quads.size(); ++i)
        {
            const FaceCost c = faceCost(out.pos, quads[i], quadSheet[i]);
            after += c.cost;
            out.opened -= c.folded;
        }
        out.saved = before - after;
        return out;
    };
    int changed = 0;
    std::set<Index> stuck;
    for (bool again = true; again && changed < kMost;)
    {
        again = false;
        for (Index f = 0; f < Index(mFaces.size()) && changed < kMost; ++f)
        {
            if (mFaces[f].empty() || stuck.contains(f) || !faceCost(mPoints, mFaces[f], mFaceSheet[f]).folded)
                continue;
            std::vector<Change> changes;
            std::set<Index> from{f};
            for (Index v : mFaces[f])
                from.insert(at[v].begin(), at[v].end());
            for (Index t : from)
                changesAt(t, changes);
            std::vector<Local> tries(changes.size());
            tbb::parallel_for(size_t(0), changes.size(), [&](size_t i) { tries[i] = attempt(changes[i]); });
            size_t best = tries.size();
            for (size_t i = 0; i < tries.size(); ++i)
                if (tries[i].opened > 0 && tries[i].saved > 1e-6 && (best == tries.size() || tries[i].saved > tries[best].saved))
                    best = i;
            if (best == tries.size())
            {
                stuck.insert(f);
                continue;
            }
            const Change& change = changes[best];
            for (Index g : change.gone)
                for (Index v : mFaces[g])
                    std::erase(at[v], g);
            for (size_t i = 0; i < change.gone.size(); ++i)
            {
                mFaces[change.gone[i]] = i < change.come.size() ? change.come[i] : std::vector<Index>{};
                for (Index v : mFaces[change.gone[i]])
                    at[v].push_back(change.gone[i]);
            }
            if (change.drop != kInvalid)
                for (Index g : std::exchange(at[change.drop], {}))
                {
                    std::replace(mFaces[g].begin(), mFaces[g].end(), change.drop, change.keep);
                    at[change.keep].push_back(g);
                }
            for (size_t i = 0; i < tries[best].points.size(); ++i)
            {
                mPoints[tries[best].points[i]] = tries[best].pos[i];
                mPlaces[tries[best].points[i]] = tries[best].places[i];
            }
            ++changed;
            again = true;
        }
    }
    size_t kept = 0;
    for (size_t f = 0; f < mFaces.size(); ++f)
        if (!mFaces[f].empty())
        {
            if (kept != f)
            {
                mFaces[kept] = std::move(mFaces[f]);
                mFaceSheet[kept] = mFaceSheet[f];
            }
            ++kept;
        }
    mFaces.resize(kept);
    mFaceSheet.resize(kept);
    if (logging())
        std::fprintf(stderr, "patches: %d places relaid to open folds, %zu quads still folded\n", changed, stuck.size());
}

PatchMesher::Quality PatchMesher::quality() const
{
    std::vector<int> valence(mPoints.size(), 0);
    double sum = 0.0;
    int folded = 0;
    // A half's points on its cut have as many faces again across it. A quad with two edges there would lie on its own
    // mirror image, as would an edge from cut to cut.
    std::vector<uint8_t> onRim(mPoints.size(), 0);
    if (mIn.halfAxis >= 0)
    {
        std::map<std::pair<Index, Index>, int> uses;
        for (const auto& q : mFaces)
            for (size_t k = 0; k < q.size(); ++k)
                ++uses[std::minmax(q[k], q[(k + 1) % q.size()])];
        for (const auto& [e, n] : uses)
            if (n == 1)
                onRim[e.first] = onRim[e.second] = 1;
        for (const auto& [e, n] : uses)
            sum += n > 1 && onRim[e.first] && onRim[e.second] ? 50.0 : 0.0;
    }
    for (size_t f = 0; f < mFaces.size(); ++f)
    {
        for (Index v : mFaces[f])
            ++valence[v];
        const FaceCost c = faceCost(mPoints, mFaces[f], mFaceSheet[f]);
        folded += c.folded;
        sum += c.cost;
    }
    // Quads far smaller or larger than the rest: rows squeezed together into a fan.
    if (isSmall(mIn))
    {
        constexpr double kUneven = 4.0;
        constexpr double kSize = 4.0;
        std::vector<double> area;
        for (const auto& q : mFaces)
            area.push_back(0.5 * glm::length(glm::cross(mPoints[q[2]] - mPoints[q[0]], mPoints[q[3]] - mPoints[q[1]])));
        const double mean = std::accumulate(area.begin(), area.end(), 0.0) / std::max<double>(1.0, double(area.size()));
        for (double a : area)
            sum += kSize * std::max(0.0, std::abs(std::log(std::max(a, 1e-6 * mean) / std::max(mean, 1e-300))) - std::log(kUneven));
    }
    // One on the cut is shared with the other half.
    double irregular = 0.0;
    for (size_t v = 0; v < valence.size(); ++v)
    {
        if (valence[v] > 0 && valence[v] != (onRim[v] ? 2 : 4))
            irregular += onRim[v] ? 0.5 : 1.0;
        sum += onRim[v] && valence[v] == 1 ? 50.0 : 0.0;
    }
    const double faces = std::max<double>(1.0, double(mFaces.size()));
    sum += poleCost() * irregular;
    return {sum / faces + (mIn.targetFaces > 0 ? 1.0 * std::max(0.0, countMiss() - 0.05) : 0.0), irregular, folded, int(mFaces.size())};
}

geo::Mesh PatchMesher::mesh() const
{
    std::vector<Index> sizes, idx, number(mPoints.size(), kInvalid);
    for (const auto& f : mFaces)
        for (Index v : f)
            number[v] = 0;
    // Points that collapsed quads left behind stay out.
    std::vector<glm::dvec3> points;
    for (size_t v = 0; v < mPoints.size(); ++v)
        if (number[v] != kInvalid)
        {
            number[v] = Index(points.size());
            points.push_back(mPoints[v]);
        }
    for (const auto& f : mFaces)
    {
        sizes.push_back(Index(f.size()));
        for (Index v : f)
            idx.push_back(number[v]);
    }
    geo::Mesh out = geo::Mesh::fromPolygons(points, sizes, idx);
    std::span<bool> hard = out.edgeAttrs().getOrAdd<bool>(geo::attr::kHard);
    for (const auto& [a, b] : mCreasePairs)
        if (const Index e = number[a] == kInvalid || number[b] == kInvalid ? kInvalid : out.findEdge(number[a], number[b]); e != kInvalid)
            hard[e] = true;
    out.compact();
    return out;
}
} // namespace

/** Lets go of creases patches can't be laid between: those running alongside a stronger one closer than thin quads, broken ends, tiny pieces. */
void clearCreases(FineSurface& fine, double thin)
{
    const int thinned = thinCreases(fine, thin);
    const int gaps = closeCreaseGaps(fine.s, fine.size, 1.0);
    const int prunedCreases = pruneOpenCreases(fine.s, fine.size, 3.0);
    const int tiny = dissolveTinySheets(fine);
    if (tiny > 0)
        pruneOpenCreases(fine.s, fine.size, 3.0);
    if (logging() && tiny > 0)
        std::fprintf(stderr, "patches: %d pieces smaller than a quad joined to a neighbour\n", tiny);
    if (logging())
        std::fprintf(stderr, "patches: %d crease edges alongside stronger ones let go, %d crease gaps closed, %d crease edges that end in the open let go\n",
                     thinned, gaps, prunedCreases);
}

PatchRemeshResult patchRemesh(const PatchRemeshInput& in)
{
    LILA_ZONE();

    PatchRemeshResult out;
    FieldOptions fo;
    fo.scale = in.h0;
    fo.jointStiffness = 0.0;
    const std::vector<glm::dvec3> coarseField = solveCrossField(*in.iso, fo);
    // The working triangles split in four until there are about a hundred thousand to lay curves on (at most twice):
    // a large part, or one with fine working triangles between close creases, needs none.
    int levels = 0;
    while (levels < 2 && double(in.iso->tris.size()) * std::pow(4.0, levels) < 100000.0)
        ++levels;
    FineSurface fine = refineForLayout(*in.iso, *in.size, coarseField, *in.bvh, levels, in.halfAxis);
    if (in.halfAxis >= 0 && fine.cover.empty())
    {
        out.error = "the shape touches itself on the symmetry plane";
        return out;
    }
    // Sizes held near their median: patches don't need curvature's dense and sparse areas the way a flowing layout does,
    // and even quads are what a flat face wants. Density asked for by hand is kept.
    {
        std::vector<double> sorted = fine.size;
        std::nth_element(sorted.begin(), sorted.begin() + sorted.size() / 2, sorted.end());
        const double mid = sorted[sorted.size() / 2];
        for (double& z : fine.size)
            z = std::clamp(z, mid / in.sizeSpread, mid * in.sizeSpread);
    }
    // The sizes scaled so the faces they predict (each triangle's area over its quad size squared) come to the count
    // asked for, before anything is laid out: curve spacing and slivers are judged at the quads' real size.
    if (in.targetFaces > 0)
    {
        double predicted = 0.0;
        for (size_t t = 0; t < fine.s.tris.size(); ++t)
        {
            if (fine.covered(Index(t)))
                continue;
            const auto& f = fine.s.tris[t];
            const double z = (fine.size[f[0]] + fine.size[f[1]] + fine.size[f[2]]) / 3.0;
            predicted += fine.s.triArea[t] / std::max(z * z, 1e-300);
        }
        const double grow = std::sqrt(std::max(predicted, 1.0) / double(in.targetFaces));
        for (double& z : fine.size)
            z *= grow;
        if (logging())
            std::fprintf(stderr, "patches: sizes predict %.0f faces, scaled by %.2f\n", predicted, grow);
    }
    // One layout falls well where another folds, and which can't be told beforehand: a few with different weighings are
    // laid side by side and the one with the best quads kept. The dearer poles suit dense parts: unequal sides stretch
    // more quads there, for the same pole.
    constexpr std::array<LayoutChoice, 8> kChoices{{{1.2, 7}, {2.0, 7}, {3.0, 7}, {1.2, 21}, {2.0, 21}, {3.0, 21}, {6.0, 7}, {12.0, 7}}};
    constexpr double kThin = 0.15;
    constexpr double kThinFolding = 0.25;
    const FineSurface whole = fine;
    clearCreases(fine, kThin);
    std::vector<LayoutChoice> choices(kChoices.begin(), kChoices.end());
    const bool small = isSmall(in);
    std::vector<std::unique_ptr<PatchMesher>> tried;
    std::vector<PatchMesher::Quality> laid;
    const Budget* budget = Budget::current();
    auto layNew = [&](const FineSurface& on) {
        const size_t from = tried.size();
        tried.resize(choices.size());
        laid.resize(choices.size());
        tbb::parallel_for(from, choices.size(), [&](size_t i) {
            const Budget onWorker(budget);
            tried[i] = std::make_unique<PatchMesher>(in, on, choices[i]);
            if (!tried[i]->run())
                return;
            if (small)
                tried[i]->joinPoles();
            laid[i] = tried[i]->quality();
        });
        for (size_t i = from; logging() && i < choices.size(); ++i)
            std::fprintf(stderr, "patches: choice %zu: %s, cost %.3f, %.1f poles, %d folded\n", i, laid[i].laid() ? "laid" : tried[i]->error().c_str(),
                         laid[i].cost, laid[i].irregular, laid[i].folded);
    };
    layNew(fine);
    constexpr double kPoor = 0.3;
    if (small && std::none_of(laid.begin(), laid.end(), [](const PatchMesher::Quality& q) { return q.cost < kPoor; }))
    {
        for (uint64_t seed : {3, 11, 35, 49, 77, 91})
            for (double mismatch : {1.2, 2.0, 3.0, 6.0})
                choices.push_back({mismatch, seed});
        layNew(fine);
    }
    const size_t plainChoices = choices.size();
    auto cheaper = [](const PatchMesher::Quality& a, const PatchMesher::Quality& b) { return a.cost < b.cost; };
    size_t best = size_t(std::min_element(laid.begin(), laid.end(), cheaper) - laid.begin());
    // Layouts with many two-cornered patches again with grids in them: rows straight through instead of tight pairs of poles.
    // Whether that suits the patches round them shows only once it is laid, and it has to be clearly better with no more
    // poles: it moves corners onto smooth curves.
    constexpr int kOneIn = 40;
    constexpr double kClearly = 0.85;
    for (size_t i = 0; i < plainChoices; ++i)
        if (laid[i].laid() && kOneIn * tried[i]->lenses() >= tried[i]->patches())
        {
            choices.push_back(choices[i]);
            choices.back().gridLenses = true;
        }
    layNew(fine);
    const PatchMesher::Quality plain = laid[best];
    for (size_t i = plainChoices; i < laid.size(); ++i)
        if (laid[i].cost < kClearly * plain.cost && laid[i].cost < laid[best].cost && laid[i].irregular <= plain.irregular)
            best = i;
    // Where many quads fold, the strips between creases are too thin for the quads asked for: laid again with more of those
    // creases let go.
    constexpr double kFolding = 0.01;
    constexpr int kFewestFolded = 20;
    if (laid[best].laid() && laid[best].folded >= kFewestFolded && laid[best].folded > kFolding * laid[best].faces)
    {
        FineSurface wider = whole;
        const PatchMesher::Quality folding = laid[best];
        clearCreases(wider, kThinFolding);
        const size_t from = choices.size();
        choices.insert(choices.end(), kChoices.begin(), kChoices.end());
        layNew(wider);
        for (size_t i = from; i < laid.size(); ++i)
            if (laid[i].cost < kClearly * folding.cost && laid[i].cost < laid[best].cost && laid[i].folded < folding.folded)
                best = i;
    }
    if (!laid[best].laid())
    {
        out.error = tried.front()->error();
        return out;
    }
    if (logging() && best >= kChoices.size())
        std::fprintf(stderr, "patches: %d asked for, took choice %zu (cost %.3f, %.1f poles, %d folded, %d faces) over plain (cost %.3f, %.1f poles, %d folded, %d faces)\n",
                     in.targetFaces, best, laid[best].cost, laid[best].irregular, laid[best].folded, laid[best].faces, plain.cost, plain.irregular, plain.folded, plain.faces);
    if (!small)
        tried[best]->joinPoles();
    tried[best]->openFolds();
    out.mesh = tried[best]->mesh();
    out.patches = tried[best]->patches();
    return out;
}
} // namespace lila::retopo::detail
