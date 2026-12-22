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
#include <memory>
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
};

/**
 * Splits every triangle in four, levels times. Midpoints of soft edges land on the source surface; crease midpoints stay
 * on their edge, so creases keep their runs. Sizes are averaged and the field matched across each edge.
 */
FineSurface refineForLayout(const Surface& iso, const std::vector<double>& size, const std::vector<glm::dvec3>& q, const geo::MeshBvh& bvh,
                            int levels)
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
                    const bool crease = s.hard.contains(key);
                    if (!crease)
                    {
                        geo::BvhClosest c;
                        if (bvh.closestPoint(p, c))
                            p = c.point;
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
 * of it lies within ratio quads of a kept run, parallel to it. Returns how many edges went.
 */
int thinCreases(Surface& s, const std::vector<double>& size, double ratio)
{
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
                    const Index f = s.adjEdge[k];
                    if (s.edgeFeature[f] && runOf[f] < 0)
                    {
                        runOf[f] = id;
                        stack.push_back(f);
                    }
                }
            }
        }
    }
    auto bend = [&](Index e) {
        return s.edgeTriCount[e] == 2 ? 1.0 - glm::dot(s.triNormal[s.edgeTris[e][0]], s.triNormal[s.edgeTris[e][1]]) : 2.0;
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
                            for (Index f : it->second)
                            {
                                const glm::dvec3 p = s.pos[s.edges[f][0]], q = s.pos[s.edges[f][1]];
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
        if (total > 0.0 && near > 0.6 * total)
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
int dissolveTinySheets(Surface& s, const std::vector<double>& size)
{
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
            if (!s.edgeFeature[e] || s.edgeTriCount[e] != 2)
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
            if (s.edgeFeature[e] && s.edgeTriCount[e] == 2)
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

    /** Lays the quads; false with error() set when it can't. */
    bool run();
    const std::string& error() const { return mError; }
    /** What is wrong with the quads, per quad asked for; lower is better. */
    double cost() const;
    geo::Mesh mesh() const;
    int patches() const { return mPatches; }

private:
    bool layOut();
    /** Whole edge counts for quads scale times the size asked for. */
    void countLines(double scale);
    /** Counts, points along the arcs and patch fills, for quads scale times the size asked for. */
    bool build(double scale);
    std::optional<PatchResult> gridFill(int r, const std::vector<Index>& ids, const PatchBoundary& b) const;
    /** Counts laid again for smaller or larger quads until the faces come to the count asked for; returns the scale kept. */
    double fitCount();
    double countMiss() const { return std::abs(std::log(double(mFaces.size()) / double(mIn.targetFaces))); }
    auto state() { return std::tie(mPoints, mFaces, mCreasePairs, mPointSheet, mFaceSheet, mPlaces, mSheets, mTrisOf, mPatches, mArcs, mLoops, mFine.size); }
    auto keep() const
    {
        return std::make_tuple(mPoints, mFaces, mCreasePairs, mPointSheet, mFaceSheet, mPlaces, mSheets, mTrisOf, mPatches, mArcs, mLoops, mFine.size);
    }

    const PatchRemeshInput& mIn;
    FineSurface mFine;
    LayoutChoice mChoice;
    std::string mError;
    std::vector<std::vector<Index>> mTrisAt; // per point
    // The layout: each patch's triangles, the arcs between patches, and each patch's border as arcs.
    std::vector<std::vector<Index>> mTrisOf;
    int mPatches = 0;
    std::vector<Arc> mArcs;
    std::vector<PatchLoop> mLoops;
    // The surface cut along the creases the layout kept.
    std::shared_ptr<const CreasedSheets> mSheets;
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
    PatchLayout chosen = layOutPatches(s, mFine.q, size, mChoice);
    for (int round = 0; round < 3 && !chosen.ok() && !chosen.blocking.empty(); ++round)
    {
        if (logging())
            std::fprintf(stderr, "patches: %s, laid out again without %zu crease edges\n", chosen.error.c_str(), chosen.blocking.size());
        for (Index e : chosen.blocking)
            mFine.s.edgeFeature[e] = 0;
        pruneOpenCreases(mFine.s, mFine.size, 3.0);
        dissolveTinySheets(mFine.s, mFine.size);
        chosen = layOutPatches(s, mFine.q, size, mChoice);
    }
    if (!chosen.ok())
    {
        mError = chosen.error;
        return false;
    }
    if (logging())
        std::fprintf(stderr, "patches: laid out as %zu patches, %zu lines\n", chosen.borders.size(), chosen.lines.size());
    const std::vector<int> patchOf = std::move(chosen.patchOf);
    mPatches = int(chosen.borders.size());
    mTrisOf.assign(mPatches, {});
    for (Index f = 0; f < Index(patchOf.size()); ++f)
        mTrisOf[patchOf[f]].push_back(f);
    mArcs.clear();
    for (PatchLayout::Line& line : chosen.lines)
    {
        Arc a;
        a.points = std::move(line.points);
        a.crease = line.crease;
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
    mSheets = std::make_shared<const CreasedSheets>(s);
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
    std::unordered_map<Index, Index> nodePoint;
    auto pointOfNode = [&](Index node) {
        const Index p = rootOf(node);
        auto [it, fresh] = nodePoint.try_emplace(p, Index(mPoints.size()));
        if (fresh)
        {
            mPoints.push_back(joinedAt.contains(p) ? joinedAt.at(p) : s.pos[p]);
            mPointSheet.push_back(s.feature[p] == FeatureKind::None ? mSheets->sheetOf(mTrisAt[p].front()) : -1);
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
                for (Index t : mTrisAt[arc.points[seg]])
                    for (Index v : s.tris[t])
                        if (v == arc.points[seg + 1])
                            mPointSheet.back() = mSheets->sheetOf(t);
        }
        arcPoints[a].push_back(pointOfNode(arc.points.back()));
        if (arc.crease)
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
                mPointSheet.push_back(mSheets->sheetOf(mTrisOf[r].front()));
                mPlaces.push_back({});
            }
        }
        for (const auto& f : res.faces)
        {
            std::vector<Index> g;
            for (Index v : f)
                g.push_back(map[v]);
            mFaces.push_back(std::move(g));
            mFaceSheet.push_back(mSheets->sheetOf(mTrisOf[r].front()));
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

double PatchMesher::cost() const
{
    std::vector<int> valence(mPoints.size(), 0);
    double sum = 0.0;
    for (size_t f = 0; f < mFaces.size(); ++f)
    {
        const std::vector<Index>& q = mFaces[f];
        glm::dvec3 middle(0.0);
        for (Index v : q)
        {
            ++valence[v];
            middle += 0.25 * mPoints[v];
        }
        const glm::dvec3 n = mSheets->nearest(mFaceSheet[f], middle).second;
        double worst = 1.0;
        std::array<double, 4> side;
        for (int k = 0; k < 4; ++k)
        {
            const glm::dvec3 a = mPoints[q[(k + 1) % 4]] - mPoints[q[k]], b = mPoints[q[(k + 3) % 4]] - mPoints[q[k]];
            side[k] = glm::length(a);
            worst = std::min(worst, glm::dot(n, glm::cross(a, b)) / std::max(glm::length(a) * glm::length(b), 1e-300));
        }
        const double u = side[0] + side[2], v = side[1] + side[3], aspect = std::max(u, v) / std::max(std::min(u, v), 1e-300);
        // Leaning corners, folded ones far more, and stretch.
        sum += (1.0 - worst) + (worst < 0.05 ? 6.0 : 0.0) + 0.15 * std::log(std::min(aspect, 50.0));
    }
    int irregular = 0;
    for (int n : valence)
        irregular += n > 0 && n != 4;
    const double faces = std::max<double>(1.0, double(mFaces.size()));
    // A pole counts the more the denser the quads: it stands out among even rows, and fewer of them are needed.
    sum += std::max(1.0, std::sqrt(faces / 1000.0)) * irregular;
    return sum / faces + (mIn.targetFaces > 0 ? 1.0 * std::max(0.0, countMiss() - 0.05) : 0.0);
}

geo::Mesh PatchMesher::mesh() const
{
    std::vector<Index> sizes, idx;
    for (const auto& f : mFaces)
    {
        sizes.push_back(Index(f.size()));
        idx.insert(idx.end(), f.begin(), f.end());
    }
    geo::Mesh out = geo::Mesh::fromPolygons(mPoints, sizes, idx);
    std::span<bool> hard = out.edgeAttrs().getOrAdd<bool>(geo::attr::kHard);
    for (const auto& [a, b] : mCreasePairs)
        if (const Index e = out.findEdge(a, b); e != kInvalid)
            hard[e] = true;
    out.compact();
    return out;
}
} // namespace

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
    FineSurface fine = refineForLayout(*in.iso, *in.size, coarseField, *in.bvh, levels);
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
    // Creases running alongside a stronger one closer than this many quads let go.
    constexpr double kThin = 0.15;
    const int thinned = thinCreases(fine.s, fine.size, kThin);
    const int gaps = closeCreaseGaps(fine.s, fine.size, 1.0);
    const int prunedCreases = pruneOpenCreases(fine.s, fine.size, 3.0);
    const int tiny = dissolveTinySheets(fine.s, fine.size);
    if (tiny > 0)
        pruneOpenCreases(fine.s, fine.size, 3.0);
    if (logging() && tiny > 0)
        std::fprintf(stderr, "patches: %d pieces smaller than a quad joined to a neighbour\n", tiny);
    if (logging())
        std::fprintf(stderr, "patches: %d crease edges alongside stronger ones let go, %d crease gaps closed, %d crease edges that end in the open let go\n",
                     thinned, gaps, prunedCreases);
    // One layout falls well where another folds, and which can't be told beforehand: a few with different weighings are
    // laid side by side and the one with the best quads kept. The dearer poles suit dense parts: unequal sides stretch
    // more quads there, for the same pole.
    constexpr std::array<LayoutChoice, 8> kChoices{{{1.2, 7}, {2.0, 7}, {3.0, 7}, {1.2, 21}, {2.0, 21}, {3.0, 21}, {6.0, 7}, {12.0, 7}}};
    std::vector<std::unique_ptr<PatchMesher>> tried(kChoices.size());
    std::vector<uint8_t> laid(kChoices.size(), 0);
    const Budget* budget = Budget::current();
    tbb::parallel_for(size_t(0), kChoices.size(), [&](size_t i) {
        const Budget onWorker(budget);
        tried[i] = std::make_unique<PatchMesher>(in, fine, kChoices[i]);
        laid[i] = tried[i]->run();
    });
    int best = -1;
    double least = 0.0;
    for (size_t i = 0; i < tried.size(); ++i)
    {
        const double cost = laid[i] ? tried[i]->cost() : 0.0;
        if (logging())
            std::fprintf(stderr, "patches: choice %zu: %s, cost %.3f\n", i, laid[i] ? "laid" : tried[i]->error().c_str(), cost);
        if (laid[i] && (best < 0 || cost < least))
        {
            best = int(i);
            least = cost;
        }
    }
    if (best < 0)
    {
        out.error = tried.front()->error();
        return out;
    }
    out.mesh = tried[best]->mesh();
    out.patches = tried[best]->patches();
    return out;
}
} // namespace lila::retopo::detail
