#include "retopo/Internal.h"
#include "retopo/Patch.h"
#include "retopo/Retopo.h"

#include "core/Profile.h"
#include "geo/Attribute.h"

#include <Eigen/Sparse>

#include <glm/gtc/constants.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <complex>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <optional>
#include <unordered_map>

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

/**
 * Creases closer than a row of quads to a stronger one running alongside (a thread's ridges and roots, a stack of
 * chamfers) stop being creases: no row of quads fits between them. Runs are kept strongest first; a run goes when most
 * of it lies within ratio quads of a kept run, parallel to it. Returns how many edges went.
 */
std::pair<double, double> closestOnSegments(const glm::dvec3& p0, const glm::dvec3& p1, const glm::dvec3& q0, const glm::dvec3& q1);

/**
 * Corrugation (a scalloped wall, knurling, fine grooves) is flattened: a crease run with parallel creases bending the
 * other way closer than reach quads on both sides along most of its length stops being a crease, judged against all
 * the creases as they were. A band keeps only its outer edges. Returns how many edges went.
 */
int flattenCorrugation(Surface& s, const std::vector<double>& size, double reach)
{
    std::vector<int> degree(s.vertexCount(), 0);
    std::vector<Index> creases;
    for (size_t e = 0; e < s.edges.size(); ++e)
        if (s.edgeFeature[e] && s.edgeTriCount[e] == 2)
        {
            creases.push_back(Index(e));
            ++degree[s.edges[e][0]];
            ++degree[s.edges[e][1]];
        }
    if (creases.empty())
        return 0;
    // Ridge or valley: whether the second triangle's far corner lies below the first triangle's plane.
    std::vector<int8_t> ridge(s.edges.size(), 0);
    for (Index e : creases)
    {
        const auto& t2 = s.tris[s.edgeTris[e][1]];
        Index far = t2[0];
        for (Index v : t2)
            if (v != s.edges[e][0] && v != s.edges[e][1])
                far = v;
        ridge[e] = glm::dot(s.triNormal[s.edgeTris[e][0]], s.pos[far] - s.pos[s.edges[e][0]]) < 0.0 ? 1 : -1;
    }
    double cell = 0.0;
    for (double z : size)
        cell = std::max(cell, z);
    cell = std::max(1e-12, cell * reach);
    auto cellOf = [&](const glm::dvec3& p) { return glm::ivec3(glm::floor(p / cell)); };
    auto key = [](const glm::ivec3& c) { return (uint64_t(uint32_t(c.x) & 0x1fffff) << 42) | (uint64_t(uint32_t(c.y) & 0x1fffff) << 21) | uint64_t(uint32_t(c.z) & 0x1fffff); };
    std::unordered_map<uint64_t, std::vector<Index>> grid;
    for (Index e : creases)
        grid[key(cellOf(0.5 * (s.pos[s.edges[e][0]] + s.pos[s.edges[e][1]])))].push_back(e);
    // Runs between junctions and ends.
    std::vector<int> runOf(s.edges.size(), -1);
    std::vector<std::vector<Index>> runs;
    for (Index e0 : creases)
    {
        if (runOf[e0] >= 0)
            continue;
        const int id = int(runs.size());
        runs.emplace_back();
        std::vector<Index> stack{e0};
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
                    if (const Index f = s.adjEdge[k]; s.edgeFeature[f] && s.edgeTriCount[f] == 2 && runOf[f] < 0)
                    {
                        runOf[f] = id;
                        stack.push_back(f);
                    }
            }
        }
    }
    std::vector<uint8_t> flatten(runs.size(), 0);
    for (size_t r = 0; r < runs.size(); ++r)
    {
        double both = 0.0, total = 0.0;
        for (Index e : runs[r])
        {
            const Index a = s.edges[e][0], b = s.edges[e][1];
            const glm::dvec3 mid = 0.5 * (s.pos[a] + s.pos[b]), d = glm::normalize(s.pos[b] - s.pos[a]);
            const glm::dvec3 n = glm::normalize(s.triNormal[s.edgeTris[e][0]] + s.triNormal[s.edgeTris[e][1]]);
            const glm::dvec3 side = glm::cross(n, d);
            const double len = glm::distance(s.pos[a], s.pos[b]), limit = reach * 0.5 * (size[a] + size[b]);
            total += len;
            bool left = false, right = false;
            const glm::ivec3 c = cellOf(mid);
            for (int x = -1; x <= 1; ++x)
                for (int y = -1; y <= 1; ++y)
                    for (int z = -1; z <= 1; ++z)
                        if (const auto it = grid.find(key(c + glm::ivec3(x, y, z))); it != grid.end())
                            for (Index o : it->second)
                            {
                                // Corrugation alternates: a neighbour bending the same way is a chamfer's or a fillet's other edge.
                                if (runOf[o] == int(r) || ridge[o] == ridge[e])
                                    continue;
                                const glm::dvec3 p = s.pos[s.edges[o][0]], q = s.pos[s.edges[o][1]];
                                if (std::abs(glm::dot(glm::normalize(q - p), d)) < 0.85)
                                    continue;
                                const glm::dvec3 off = 0.5 * (p + q) - mid;
                                const double across = glm::dot(off, side), apart = glm::length(off - d * glm::dot(off, d));
                                // Beside it, not further along the same line.
                                if (apart > limit || std::abs(across) < 0.5 * apart || apart < 0.1 * limit)
                                    continue;
                                (across > 0.0 ? left : right) = true;
                            }
            if (left && right)
                both += len;
        }
        flatten[r] = both > 0.5 * total;
    }
    int dropped = 0;
    for (size_t r = 0; r < runs.size(); ++r)
        if (flatten[r])
            for (Index e : runs[r])
            {
                s.edgeFeature[e] = 0;
                ++dropped;
            }
    if (dropped > 0)
        for (Index v = 0; v < s.vertexCount(); ++v)
            if (s.feature[v] != FeatureKind::None)
            {
                bool any = false;
                for (Index k = s.adjStart[v]; k < s.adjStart[v + 1] && !any; ++k)
                    any = s.edgeFeature[s.adjEdge[k]] != 0;
                if (!any)
                    s.feature[v] = FeatureKind::None;
            }
    return dropped;
}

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
    std::vector<std::pair<double, int>> order;
    for (size_t r = 0; r < runs.size(); ++r)
    {
        double b = 0.0;
        for (Index e : runs[r])
            b += bend(e);
        order.push_back({-b / double(runs[r].size()), int(r)});
    }
    std::sort(order.begin(), order.end());
    double cell = 0.0;
    for (double z : size)
        cell = std::max(cell, z);
    cell = std::max(1e-12, cell * ratio);
    auto cellOf = [&](const glm::dvec3& p) { return glm::ivec3(glm::floor(p / cell)); };
    auto key = [](const glm::ivec3& c) { return (uint64_t(uint32_t(c.x) & 0x1fffff) << 42) | (uint64_t(uint32_t(c.y) & 0x1fffff) << 21) | uint64_t(uint32_t(c.z) & 0x1fffff); };
    std::unordered_map<uint64_t, std::vector<Index>> kept; // edges of kept runs by midpoint cell
    int dropped = 0;
    for (const auto& [neg, r] : order)
    {
        double near = 0.0, total = 0.0;
        for (Index e : runs[r])
        {
            const glm::dvec3 a = s.pos[s.edges[e][0]], b = s.pos[s.edges[e][1]], mid = 0.5 * (a + b), d = glm::normalize(b - a);
            const double len = glm::distance(a, b);
            total += len;
            const double reach = ratio * 0.5 * (size[s.edges[e][0]] + size[s.edges[e][1]]);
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
 * The working surface for the layout from the source's own triangles, split until no edge is longer than a quarter of
 * the smallest quad: every crease of the source sharper than the crease angle is kept as it is, where the working
 * triangles laid at quad size merge rings closer than a quad and drop short creases. Sizes come from the nearest
 * working triangle point; the field is solved on it.
 */
FineSurface fineFromSource(const PatchRemeshInput& in, const FieldOptions& fo)
{
    FineSurface f;
    f.s = surfaceFromMesh(*in.src, false);
    double smallest = std::numeric_limits<double>::max();
    for (double z : *in.size)
        smallest = std::min(smallest, z);
    refineSurface(f.s, std::max(0.25 * smallest, 0.25 * in.h0));
    f.s.buildTopology();
    f.s.buildGeometry();
    f.s.density.resize(f.s.pos.size(), 1.0f);
    f.s.detectFeatures(in.sharpAngle, 75.0, 0.0);
    // Sizes from the nearest working triangle point, through a grid.
    const Surface& iso = *in.iso;
    const double cell = std::max(in.h0, 1e-9);
    auto key = [&](const glm::dvec3& p) {
        const glm::ivec3 c(glm::floor(p / cell));
        return (uint64_t(uint32_t(c.x) & 0x1fffff) << 42) | (uint64_t(uint32_t(c.y) & 0x1fffff) << 21) | uint64_t(uint32_t(c.z) & 0x1fffff);
    };
    std::unordered_map<uint64_t, std::vector<Index>> grid;
    for (Index v = 0; v < iso.vertexCount(); ++v)
        grid[key(iso.pos[v])].push_back(v);
    f.size.resize(f.s.vertexCount(), in.h0);
    for (Index v = 0; v < f.s.vertexCount(); ++v)
    {
        const glm::ivec3 c(glm::floor(f.s.pos[v] / cell));
        double best = std::numeric_limits<double>::max();
        for (int ring = 1; ring <= 3 && best == std::numeric_limits<double>::max(); ++ring)
            for (int x = -ring; x <= ring; ++x)
                for (int y = -ring; y <= ring; ++y)
                    for (int z = -ring; z <= ring; ++z)
                    {
                        const glm::ivec3 cc = c + glm::ivec3(x, y, z);
                        const auto it = grid.find((uint64_t(uint32_t(cc.x) & 0x1fffff) << 42) | (uint64_t(uint32_t(cc.y) & 0x1fffff) << 21) |
                                                  uint64_t(uint32_t(cc.z) & 0x1fffff));
                        if (it == grid.end())
                            continue;
                        for (Index u : it->second)
                            if (const double d = glm::distance(iso.pos[u], f.s.pos[v]); d < best)
                            {
                                best = d;
                                f.size[v] = (*in.size)[u];
                            }
                    }
    }
    f.q = solveCrossField(f.s, fo);
    return f;
}

/** The field as one direction per triangle, for following it across the surface. */
class TriField
{
public:
    TriField(const Surface& s, const std::vector<glm::dvec3>& q) : mS(s), mQ(q), mDir(s.tris.size())
    {
        for (size_t t = 0; t < s.tris.size(); ++t)
        {
            const auto& f = s.tris[t];
            const glm::dvec3 n = s.triNormal[t];
            const glm::dvec3 d = q[f[0]] - n * glm::dot(n, q[f[0]]);
            glm::dvec3 sum = d;
            for (int k = 1; k < 3; ++k)
            {
                const glm::dvec3 o = matchQuarterRotation(d, q[f[k]], n);
                sum += o - n * glm::dot(n, o);
            }
            const double len = glm::length(sum);
            mDir[t] = len > 0.0 ? sum / len : anyTangent(n);
        }
    }

    /** The field direction in triangle t nearest d. */
    glm::dvec3 along(Index t, const glm::dvec3& d) const
    {
        const glm::dvec3 n = mS.triNormal[t], u = mDir[t], w = glm::cross(n, u);
        glm::dvec3 best = u;
        double bestDot = -2.0;
        for (const glm::dvec3& c : {u, w, -u, -w})
            if (const double dd = glm::dot(c, d); dd > bestDot)
            {
                bestDot = dd;
                best = c;
            }
        return best;
    }

    /** The field angle at a spot in triangle t, from its direction there: corners blended as fourth powers. */
    double angle(Index t, const glm::dvec3& bary) const
    {
        const glm::dvec3 n = mS.triNormal[t], u = mDir[t], w = glm::cross(n, u);
        std::complex<double> z(0.0, 0.0);
        const auto& f = mS.tris[t];
        for (int k = 0; k < 3; ++k)
            z += bary[k] * std::polar(1.0, 4.0 * std::atan2(glm::dot(mQ[f[k]], w), glm::dot(mQ[f[k]], u)));
        return std::arg(z) / 4.0;
    }

    const glm::dvec3& dir(Index t) const { return mDir[t]; }

private:
    const Surface& mS;
    const std::vector<glm::dvec3>& mQ;
    std::vector<glm::dvec3> mDir;
};

/**
 * Directions out of a pole in triangle t along which the field points straight out from it: a three-edge pole has
 * three, a five-edge pole five. Sampled round the triangle's centre.
 */
std::vector<glm::dvec3> separatrices(const Surface& s, const TriField& field, Index t, int count)
{
    constexpr int kSamples = 144;
    const auto& f = s.tris[t];
    const glm::dvec3 n = s.triNormal[t], u = field.dir(t), w = glm::cross(n, u);
    const glm::dvec3 c = (s.pos[f[0]] + s.pos[f[1]] + s.pos[f[2]]) / 3.0;
    double r = std::numeric_limits<double>::max();
    for (int k = 0; k < 3; ++k)
        r = std::min(r, glm::distance(c, 0.5 * (s.pos[f[k]] + s.pos[f[(k + 1) % 3]])));
    std::vector<double> miss(kSamples);
    for (int i = 0; i < kSamples; ++i)
    {
        const double phi = 2.0 * kPi * i / kSamples;
        const glm::dvec3 x = c + 0.5 * r * (std::cos(phi) * u + std::sin(phi) * w);
        const glm::dvec3 e0 = s.pos[f[1]] - s.pos[f[0]], e1 = s.pos[f[2]] - s.pos[f[0]], ex = x - s.pos[f[0]];
        const double d00 = glm::dot(e0, e0), d01 = glm::dot(e0, e1), d11 = glm::dot(e1, e1), d20 = glm::dot(ex, e0), d21 = glm::dot(ex, e1);
        const double den = d00 * d11 - d01 * d01;
        const double b1 = (d11 * d20 - d01 * d21) / den, b2 = (d00 * d21 - d01 * d20) / den;
        const double a = field.angle(t, glm::dvec3(1.0 - b1 - b2, b1, b2));
        miss[i] = std::abs(std::remainder(4.0 * (a - phi), 2.0 * kPi));
    }
    std::vector<std::pair<double, int>> minima;
    for (int i = 0; i < kSamples; ++i)
        if (miss[i] <= miss[(i + kSamples - 1) % kSamples] && miss[i] < miss[(i + 1) % kSamples])
            minima.push_back({miss[i], i});
    std::sort(minima.begin(), minima.end());
    std::vector<glm::dvec3> out;
    std::vector<double> taken;
    for (const auto& [m, i] : minima)
    {
        if (int(out.size()) == count)
            break;
        const double phi = 2.0 * kPi * i / kSamples;
        bool clear = true;
        for (double o : taken)
            clear = clear && std::abs(std::remainder(phi - o, 2.0 * kPi)) > kPi / 6.0;
        if (!clear)
            continue;
        taken.push_back(phi);
        out.push_back(std::cos(phi) * u + std::sin(phi) * w);
    }
    return out;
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
 * The patch layout as a motorcycle graph (Eppstein et al. 2008), the way feature-line driven quad remeshing lays it out:
 * every pole sends a curve out along each of its field directions, and every concave crease corner one per spare half
 * turn. All advance together, each at a quad per unit of time, and a curve stops where it first comes within reach of a
 * crease or of a trail another curve has already laid there, so each patch between them is a disc with four corners where
 * the field allows. Curves are streamlines through the triangles, laid onto the nearest mesh edges only once settled.
 */
class Layout
{
public:
    enum class End : uint8_t
    {
        Open,
        Crease,
        Pole,
        Trail,
    };

    struct Curve
    {
        std::vector<glm::dvec3> pts;
        std::vector<Index> onEdge; // per point, the working edge it crosses (kInvalid at the ends)
        std::vector<double> length, time;
        Index from = kInvalid;
        int source = -1;
        double t0 = 0.0; // start time: cuts added later begin after everything already laid
        End natural = End::Open;
        Index naturalVertex = kInvalid;
        // Resolved
        End end = End::Open;
        double stop = 0.0; // time
        int hit = -1;      // curve, or -1 for a crease
        Index hitEdge = kInvalid;
        glm::dvec3 at{0.0};
        bool removed = false;
        bool fixed = false; // laid as given: nothing stops it
        std::vector<Index> run; // a fixed curve's points
        std::vector<Index> chain;
        size_t body = 0; // chain points before the bridge to where it ends
    };

    Layout(const Surface& s, const TriField& field, const std::vector<double>& size, double reach, double maxLength)
        : mS(s), mField(field), mSize(size), mReach(reach), mMaxLength(maxLength), stopAtPoles(std::getenv("LILA_PATCH_POLE_STOP") != nullptr), mPathEdge(s.edges.size(), 0), mCurveOfEdge(s.edges.size(), -1)
    {
        for (size_t e = 0; e < s.edges.size(); ++e)
            mEdgeOf.emplace(edgeKey(s.edges[e][0], s.edges[e][1]), Index(e));
        mAround.resize(s.vertexCount());
        for (Index t = 0; t < Index(s.tris.size()); ++t)
            for (Index v : s.tris[t])
                mAround[v].push_back(t);
    }

    const std::vector<std::vector<Index>>& around() const { return mAround; }
    std::vector<Curve>& curves() { return mCurves; }
    const std::vector<uint8_t>& pathEdges() const { return mPathEdge; }
    /** Per working edge, the curve laid along it, or -1. */
    const std::vector<int>& curveOfEdge() const { return mCurveOfEdge; }

    void addPole(Index tri, int source, Index vertex)
    {
        mPoleTri.emplace(tri, std::make_pair(source, vertex));
        mPoleSource.insert(source);
    }

    /** Follows the field from p in triangle t, heading d (kept straight for the first straightFor of length). */
    Curve trace(const glm::dvec3& start, Index t, glm::dvec3 d, Index from, int source, double straightFor, double t0) const
    {
        Curve c;
        c.from = from;
        c.source = source;
        c.t0 = t0;
        c.pts.push_back(start);
        c.onEdge.push_back(kInvalid);
        c.length.push_back(0.0);
        c.time.push_back(t0);
        glm::dvec3 p = start;
        int enteredBy = -1;
        for (size_t guard = 0; guard < 4 * mS.tris.size() + 100; ++guard)
        {
            const auto& f = mS.tris[t];
            const glm::dvec3 n = mS.triNormal[t], u = mField.dir(t), w = glm::cross(n, u);
            auto to2 = [&](const glm::dvec3& x) { return glm::dvec2(glm::dot(x - mS.pos[f[0]], u), glm::dot(x - mS.pos[f[0]], w)); };
            const glm::dvec2 p2 = to2(p);
            double exitS = 0.0, exitTau = 0.0;
            int exitK = -1;
            auto findExit = [&](const glm::dvec3& dir) {
                const glm::dvec2 v2(glm::dot(dir, u), glm::dot(dir, w));
                exitS = std::numeric_limits<double>::max();
                exitK = -1;
                for (int k = 0; k < 3; ++k)
                {
                    if (k == enteredBy)
                        continue;
                    const glm::dvec2 a2 = to2(mS.pos[f[k]]), b2 = to2(mS.pos[f[(k + 1) % 3]]), e2 = b2 - a2;
                    const double den = v2.x * e2.y - v2.y * e2.x;
                    if (std::abs(den) < 1e-14)
                        continue;
                    const glm::dvec2 ap = a2 - p2;
                    const double sv = (ap.x * e2.y - ap.y * e2.x) / den;
                    const double tau = (ap.x * v2.y - ap.y * v2.x) / den;
                    if (sv > 1e-12 && tau >= -1e-9 && tau <= 1.0 + 1e-9 && sv < exitS)
                    {
                        exitS = sv;
                        exitTau = std::clamp(tau, 1e-4, 1.0 - 1e-4);
                        exitK = k;
                    }
                }
            };
            glm::dvec3 v = c.length.back() < straightFor ? d : mField.along(t, d);
            findExit(v);
            if (exitK < 0)
            {
                v = d;
                findExit(v);
            }
            if (exitK < 0)
                return c;
            const Index a = f[exitK], b = f[(exitK + 1) % 3];
            const glm::dvec3 x = glm::mix(mS.pos[a], mS.pos[b], exitTau);
            const Index e = mEdgeOf.at(edgeKey(a, b));
            const double step = glm::distance(p, x);
            const double sz = std::max(1e-12, glm::mix(mSize[a], mSize[b], exitTau));
            c.pts.push_back(x);
            c.onEdge.push_back(e);
            c.length.push_back(c.length.back() + step);
            c.time.push_back(c.time.back() + step / sz);
            if (mS.edgeFeature[e] || mS.edgeTriCount[e] != 2)
            {
                c.natural = End::Crease;
                c.naturalVertex = exitTau < 0.5 ? a : b;
                return c;
            }
            if (c.length.back() > mMaxLength)
                return c;
            const Index next = mS.edgeTris[e][0] == t ? mS.edgeTris[e][1] : mS.edgeTris[e][0];
            if (const auto it = mPoleTri.find(next); stopAtPoles && it != mPoleTri.end() && it->second.first != source)
            {
                const auto& g = mS.tris[next];
                const glm::dvec3 centre = (mS.pos[g[0]] + mS.pos[g[1]] + mS.pos[g[2]]) / 3.0;
                c.pts.push_back(centre);
                c.onEdge.push_back(kInvalid);
                const double last = glm::distance(x, centre);
                c.length.push_back(c.length.back() + last);
                c.time.push_back(c.time.back() + last / sz);
                c.natural = End::Pole;
                c.naturalVertex = it->second.second;
                return c;
            }
            const glm::dvec3 n2 = mS.triNormal[next];
            const glm::dvec3 d2 = v - n2 * glm::dot(n2, v);
            d = glm::length(d2) > 0.0 ? glm::normalize(d2) : v;
            enteredBy = -1;
            for (int k = 0; k < 3; ++k)
                if ((mS.tris[next][k] == a && mS.tris[next][(k + 1) % 3] == b) || (mS.tris[next][k] == b && mS.tris[next][(k + 1) % 3] == a))
                    enteredBy = k;
            p = x;
            t = next;
        }
        return c;
    }

    void add(Curve c) { mCurves.push_back(std::move(c)); }

    /** A curve laid along the given run of working points as it is, from a crease to a crease. */
    void addFixed(const std::vector<Index>& run, int source, double t0)
    {
        Curve c;
        c.from = run.front();
        c.source = source;
        c.t0 = t0;
        c.fixed = true;
        c.pts.push_back(mS.pos[run.front()]);
        c.onEdge.push_back(kInvalid);
        c.length.push_back(0.0);
        c.time.push_back(t0);
        for (size_t k = 1; k < run.size(); ++k)
        {
            const double step = glm::distance(mS.pos[run[k - 1]], mS.pos[run[k]]);
            c.pts.push_back(mS.pos[run[k]]);
            c.onEdge.push_back(mEdgeOf.at(edgeKey(run[k - 1], run[k])));
            c.length.push_back(c.length.back() + step);
            c.time.push_back(c.time.back() + step / std::max(1e-12, mSize[run[k]]));
        }
        c.natural = End::Crease;
        c.naturalVertex = run.back();
        c.run = run;
        mCurves.push_back(std::move(c));
    }
    /** Takes a curve out; a pole left with only one curve loses that too, which would hang loose from it. */
    void remove(int i)
    {
        mCurves[i].removed = true;
        if (!mPoleSource.contains(mCurves[i].source))
            return;
        int left = -1, count = 0;
        for (size_t k = 0; k < mCurves.size(); ++k)
            if (!mCurves[k].removed && mCurves[k].source == mCurves[i].source)
            {
                left = int(k);
                ++count;
            }
        if (count == 1)
            mCurves[left].removed = true;
    }

    /**
     * Settles where every curve stops: events are places a curve comes within reach of a crease, of another curve, or of
     * itself further back, taken in the order the moving curve reaches them. A curve stops at one when the other's trail
     * is already there and still being laid then. Then lays each curve onto mesh edges.
     */
    void resolve()
    {
        struct Event
        {
            double s;
            int i;
            int j; // -1: crease
            double t;
            glm::dvec3 at;
            Index edge;
        };
        std::vector<Event> events;
        // Grid of segments: curves' and creases'.
        // Cells about the median reach: sizes vary a lot on a large part, and cells from the largest would each hold
        // a crowd of segments.
        std::vector<double> sorted = mSize;
        std::nth_element(sorted.begin(), sorted.begin() + sorted.size() / 2, sorted.end());
        const double cell = std::max(1e-12, sorted[sorted.size() / 2] * std::max(mReach, mAlongside));
        auto cellOf = [&](const glm::dvec3& p) { return glm::ivec3(glm::floor(p / cell)); };
        auto key = [](const glm::ivec3& c) { return (uint64_t(uint32_t(c.x) & 0x1fffff) << 42) | (uint64_t(uint32_t(c.y) & 0x1fffff) << 21) | uint64_t(uint32_t(c.z) & 0x1fffff); };
        std::unordered_map<uint64_t, std::vector<std::pair<int, Index>>> grid; // (curve or -1 - crease edge, segment)
        auto insert = [&](int id, Index seg, const glm::dvec3& a, const glm::dvec3& b) {
            const glm::ivec3 lo = cellOf(glm::min(a, b)), hi = cellOf(glm::max(a, b));
            for (int x = lo.x; x <= hi.x; ++x)
                for (int y = lo.y; y <= hi.y; ++y)
                    for (int z = lo.z; z <= hi.z; ++z)
                        grid[key({x, y, z})].push_back({id, seg});
        };
        for (size_t e = 0; e < mS.edges.size(); ++e)
            if (mS.edgeFeature[e])
                insert(-1, Index(e), mS.pos[mS.edges[e][0]], mS.pos[mS.edges[e][1]]);
        for (size_t i = 0; i < mCurves.size(); ++i)
            if (!mCurves[i].removed)
                for (size_t k = 0; k + 1 < mCurves[i].pts.size(); ++k)
                    insert(int(i), Index(k), mCurves[i].pts[k], mCurves[i].pts[k + 1]);
        for (size_t i = 0; i < mCurves.size(); ++i)
        {
            const Curve& ci = mCurves[i];
            if (ci.removed || ci.fixed)
                continue;
            std::unordered_set<uint64_t> seen;
            std::unordered_map<int, std::pair<Event, Event>> firstByCurve;
            Event firstCrease{std::numeric_limits<double>::max(), int(i), -1, -1e300, glm::dvec3(0.0), kInvalid};
            for (size_t k = 0; k + 1 < ci.pts.size(); ++k)
            {
                seen.clear();
                const glm::dvec3 a = ci.pts[k], b = ci.pts[k + 1];
                const int rings = int(std::ceil(std::max(mReach, mAlongside) * localSize(ci, k, 0.0) / cell));
                const glm::ivec3 lo = cellOf(glm::min(a, b)) - glm::ivec3(rings), hi = cellOf(glm::max(a, b)) + glm::ivec3(rings);
                for (int x = lo.x; x <= hi.x; ++x)
                    for (int y = lo.y; y <= hi.y; ++y)
                        for (int z = lo.z; z <= hi.z; ++z)
                        {
                            const auto it = grid.find(key({x, y, z}));
                            if (it == grid.end())
                                continue;
                            for (const auto& [id, seg] : it->second)
                            {
                                if (!seen.insert((uint64_t(uint32_t(id + 1)) << 32) | seg).second)
                                    continue;
                                glm::dvec3 q0, q1;
                                if (id < 0)
                                {
                                    q0 = mS.pos[mS.edges[seg][0]];
                                    q1 = mS.pos[mS.edges[seg][1]];
                                }
                                else
                                {
                                    q0 = mCurves[id].pts[seg];
                                    q1 = mCurves[id].pts[seg + 1];
                                }
                                const auto [fs, ft] = closestOnSegments(a, b, q0, q1);
                                const glm::dvec3 pa = glm::mix(a, b, fs), pb = glm::mix(q0, q1, ft);
                                const double li = glm::mix(ci.length[k], ci.length[k + 1], fs);
                                const double reach = mReach * localSize(ci, k, fs);
                                // Running alongside another line stops a curve sooner: the strip between would be too
                                // thin for a row of quads.
                                const double gap = glm::distance(pa, pb);
                                if (gap > reach)
                                {
                                    if (gap > mAlongside * localSize(ci, k, fs))
                                        continue;
                                    const glm::dvec3 di = b - a, dj = q1 - q0;
                                    if (glm::length(di) <= 0.0 || glm::length(dj) <= 0.0 ||
                                        std::abs(glm::dot(glm::normalize(di), glm::normalize(dj))) < std::cos(glm::radians(30.0)))
                                        continue;
                                }
                                const double si = glm::mix(ci.time[k], ci.time[k + 1], fs);
                                // A cut or carried-on end starts on the layout: nothing stops it right where it leaves.
                                if (ci.t0 > 0.0 && li < 2.0 * reach)
                                    continue;
                                if (id < 0)
                                {
                                    // A curve leaving a crease corner starts on the crease.
                                    if (li < 1.5 * reach && ci.from != kInvalid && mS.feature[ci.from] != FeatureKind::None)
                                        continue;
                                    if (si < firstCrease.s)
                                        firstCrease = {si, int(i), -1, -1e300, pb, seg};
                                    continue;
                                }
                                const Curve& cj = mCurves[id];
                                const double lj = glm::mix(cj.length[seg], cj.length[seg + 1], ft);
                                if (id == int(i))
                                {
                                    if (li - lj < 4.0 * reach)
                                        continue;
                                }
                                else if (cj.source == ci.source && li < 2.0 * reach && lj < 2.0 * reach)
                                    continue;
                                const double tj = glm::mix(cj.time[seg], cj.time[seg + 1], ft);
                                // Only a trail laid before can stop it; per other curve the first such place and the one
                                // laid earliest are all that can decide.
                                if (!(tj < si))
                                    continue;
                                const Event ev{si, int(i), id, tj, pb, kInvalid};
                                auto [kept, fresh] = firstByCurve.try_emplace(id, ev, ev);
                                if (!fresh)
                                {
                                    if (ev.s < kept->second.first.s)
                                        kept->second.first = ev;
                                    if (ev.t < kept->second.second.t)
                                        kept->second.second = ev;
                                }
                            }
                        }
            }
            if (firstCrease.s < std::numeric_limits<double>::max())
                events.push_back(firstCrease);
            for (const auto& [id, pair] : firstByCurve)
            {
                events.push_back(pair.first);
                if (pair.second.s != pair.first.s)
                    events.push_back(pair.second);
            }
        }
        std::sort(events.begin(), events.end(), [](const Event& x, const Event& y) { return x.s < y.s; });
        for (Curve& c : mCurves)
        {
            c.end = c.natural;
            c.stop = c.time.back();
            c.hit = -1;
            c.hitEdge = kInvalid;
        }
        for (const Event& ev : events)
        {
            Curve& ci = mCurves[ev.i];
            if (ev.s >= ci.stop)
                continue;
            if (ev.j >= 0)
            {
                const Curve& cj = mCurves[ev.j];
                if (!(ev.t < ev.s && ev.t < cj.stop))
                    continue;
            }
            ci.stop = ev.s;
            ci.end = ev.j >= 0 ? End::Trail : End::Crease;
            ci.hit = ev.j;
            ci.hitEdge = ev.edge;
            ci.at = ev.at;
        }
    }

    /** Curves that ran out without meeting anything: taken out, and the rest settled again without them. */
    int dropOpen()
    {
        int n = 0;
        for (size_t i = 0; i < mCurves.size(); ++i)
            if (!mCurves[i].removed && mCurves[i].end == End::Open)
            {
                remove(int(i));
                ++n;
            }
        return n;
    }

    /** Lays the settled curves onto the working edges. */
    void embed()
    {
        std::fill(mPathEdge.begin(), mPathEdge.end(), 0);
        std::fill(mCurveOfEdge.begin(), mCurveOfEdge.end(), -1);
        for (Curve& c : mCurves)
        {
            c.chain.clear();
            if (c.removed)
                continue;
            if (c.fixed)
            {
                c.chain = c.run;
                continue;
            }
            // The shortest way along the edges of the triangles the streamline crossed: no loops, and as straight as
            // the edges there allow.
            std::unordered_set<Index> band{c.from};
            Index last = c.from;
            for (size_t k = 1; k < c.pts.size(); ++k)
            {
                if (c.time[k] >= c.stop || c.onEdge[k] == kInvalid)
                    break;
                const Index e = c.onEdge[k];
                const Index a = mS.edges[e][0], b = mS.edges[e][1];
                band.insert(a);
                band.insert(b);
                last = glm::distance(c.pts[k], mS.pos[a]) <= glm::distance(c.pts[k], mS.pos[b]) ? a : b;
            }
            c.chain = shortestWithin(c.from, last, band);
        }
        for (size_t ci = 0; ci < mCurves.size(); ++ci)
        {
            Curve& c = mCurves[ci];
            if (c.removed)
                continue;
            if (c.fixed)
            {
                c.body = c.chain.size();
                continue;
            }
            Index target = kInvalid;
            switch (c.end)
            {
            case End::Crease:
                if (c.hitEdge != kInvalid)
                {
                    const Index a = mS.edges[c.hitEdge][0], b = mS.edges[c.hitEdge][1];
                    target = glm::distance(c.at, mS.pos[a]) <= glm::distance(c.at, mS.pos[b]) ? a : b;
                }
                else
                    target = c.naturalVertex;
                break;
            case End::Pole:
                target = c.naturalVertex;
                break;
            case End::Trail:
            {
                double best = std::numeric_limits<double>::max();
                for (Index v : mCurves[c.hit].chain)
                    if (const double d = glm::distance(mS.pos[v], c.at); d < best)
                    {
                        best = d;
                        target = v;
                    }
                break;
            }
            case End::Open:
                break;
            }
            c.body = c.chain.size();
            if (target != kInvalid)
                append(c.chain, target);
            // Bridging back over its own run (a curve stopped right where it left) leaves loops: each is cut out.
            std::vector<Index> clean;
            std::unordered_map<Index, size_t> at;
            for (Index v : c.chain)
            {
                if (const auto it = at.find(v); it != at.end())
                {
                    for (size_t k = it->second + 1; k < clean.size(); ++k)
                        at.erase(clean[k]);
                    clean.resize(it->second + 1);
                    continue;
                }
                at[v] = clean.size();
                clean.push_back(v);
            }
            c.body = std::min(c.body, clean.size());
            c.chain = std::move(clean);
        }
        // A curve's own run claims its edges before the bridges where others end on it.
        for (int pass = 0; pass < 2; ++pass)
            for (size_t ci = 0; ci < mCurves.size(); ++ci)
            {
                const Curve& c = mCurves[ci];
                if (c.removed)
                    continue;
                const size_t from = pass == 0 ? 0 : (c.body > 0 ? c.body - 1 : 0), to = pass == 0 ? c.body : c.chain.size();
                for (size_t k = from; k + 1 < to; ++k)
                    if (const auto it = mEdgeOf.find(edgeKey(c.chain[k], c.chain[k + 1])); it != mEdgeOf.end() && !mS.edgeFeature[it->second])
                    {
                        mPathEdge[it->second] = 1;
                        if (mCurveOfEdge[it->second] < 0)
                            mCurveOfEdge[it->second] = int(ci);
                    }
            }
    }

private:
    double localSize(const Curve& c, size_t k, double f) const
    {
        const double dt = c.time[k + 1] - c.time[k], dl = c.length[k + 1] - c.length[k];
        (void)f;
        return dt > 1e-300 ? dl / dt : (c.onEdge[k + 1] != kInvalid ? 0.5 * (mSize[mS.edges[c.onEdge[k + 1]][0]] + mSize[mS.edges[c.onEdge[k + 1]][1]]) : mSize[c.from]);
    }

    bool adjacent(Index a, Index b) const { return mEdgeOf.contains(edgeKey(a, b)); }

    /** The shortest edge path from a to b through the given points only; just a when b can't be reached. */
    std::vector<Index> shortestWithin(Index a, Index b, const std::unordered_set<Index>& allowed) const
    {
        if (a == b)
            return {a};
        std::unordered_map<Index, double> dist{{a, 0.0}};
        std::unordered_map<Index, Index> parent;
        std::vector<std::pair<double, Index>> heap{{0.0, a}};
        while (!heap.empty())
        {
            std::pop_heap(heap.begin(), heap.end(), std::greater<>());
            const auto [d, x] = heap.back();
            heap.pop_back();
            if (d > dist[x])
                continue;
            if (x == b)
            {
                std::vector<Index> way;
                for (Index y = b; y != a; y = parent[y])
                    way.push_back(y);
                way.push_back(a);
                std::reverse(way.begin(), way.end());
                return way;
            }
            for (Index k = mS.adjStart[x]; k < mS.adjStart[x + 1]; ++k)
            {
                const Index y = mS.adj[k];
                if (!allowed.contains(y))
                    continue;
                const double nd = d + glm::distance(mS.pos[x], mS.pos[y]);
                if (auto it = dist.find(y); it == dist.end() || nd < it->second)
                {
                    dist[y] = nd;
                    parent[y] = x;
                    heap.push_back({nd, y});
                    std::push_heap(heap.begin(), heap.end(), std::greater<>());
                }
            }
        }
        ++mGaps;
        return {a};
    }

    /** Appends v to a chain of points joined by edges, bridging a gap by the shortest way along edges. */
    void append(std::vector<Index>& chain, Index v) const
    {
        if (chain.empty())
        {
            chain.push_back(v);
            return;
        }
        const Index last = chain.back();
        if (last == v)
            return;
        if (adjacent(last, v))
        {
            chain.push_back(v);
            return;
        }
        // Dijkstra from last to v, a few rings out at most.
        std::unordered_map<Index, double> dist{{last, 0.0}};
        std::unordered_map<Index, Index> parent;
        std::vector<std::pair<double, Index>> heap{{0.0, last}};
        const double limit = 4.0 * glm::distance(mS.pos[last], mS.pos[v]) + 1e-12;
        bool found = false;
        while (!heap.empty())
        {
            std::pop_heap(heap.begin(), heap.end(), std::greater<>());
            const auto [d, x] = heap.back();
            heap.pop_back();
            if (d > dist[x])
                continue;
            if (x == v)
            {
                found = true;
                break;
            }
            for (Index k = mS.adjStart[x]; k < mS.adjStart[x + 1]; ++k)
            {
                const Index y = mS.adj[k];
                const double nd = d + glm::distance(mS.pos[x], mS.pos[y]);
                if (nd > limit)
                    continue;
                if (auto it = dist.find(y); it == dist.end() || nd < it->second)
                {
                    dist[y] = nd;
                    parent[y] = x;
                    heap.push_back({nd, y});
                    std::push_heap(heap.begin(), heap.end(), std::greater<>());
                }
            }
        }
        if (!found)
        {
            ++mGaps;
            chain.push_back(v);
            return;
        }
        std::vector<Index> way;
        for (Index x = v; x != last; x = parent[x])
            way.push_back(x);
        chain.insert(chain.end(), way.rbegin(), way.rend());
    }

    const Surface& mS;
    const TriField& mField;
    const std::vector<double>& mSize;
    double mReach, mMaxLength;
    double mAlongside = std::getenv("LILA_PATCH_ALONGSIDE") ? std::atof(std::getenv("LILA_PATCH_ALONGSIDE")) : 0.3;
    bool stopAtPoles;
    std::vector<Curve> mCurves;
    std::vector<uint8_t> mPathEdge;
    std::vector<int> mCurveOfEdge;
    mutable int mGaps = 0;

public:
    int gaps() const { return mGaps; }

private:
    std::unordered_map<uint64_t, Index> mEdgeOf;
    std::unordered_map<Index, std::pair<int, Index>> mPoleTri;
    std::unordered_set<int> mPoleSource;
    std::vector<std::vector<Index>> mAround;
};

/** Per vertex, its triangles in fan order (counter-clockwise about the normal) and whether the fan closes. */
struct Fan
{
    std::vector<Index> tris;
    std::vector<Index> firstSide; // per fan triangle, the vertex after v going round
    bool closed = false;
};

Fan fanOf(const Surface& s, const std::vector<std::vector<Index>>& around, Index v)
{
    Fan fan;
    std::unordered_map<Index, Index> byFirst;
    auto sides = [&](Index t, Index& a, Index& b) {
        const auto& tri = s.tris[t];
        const int k = tri[0] == v ? 0 : tri[1] == v ? 1 : 2;
        a = tri[(k + 1) % 3];
        b = tri[(k + 2) % 3];
    };
    for (Index t : around[v])
    {
        Index a, b;
        sides(t, a, b);
        byFirst[a] = t;
    }
    // Start after a border if there is one, else anywhere.
    Index start = around[v].empty() ? kInvalid : around[v].front();
    for (Index t : around[v])
    {
        Index a, b;
        sides(t, a, b);
        bool hasBefore = false;
        for (Index o : around[v])
        {
            Index c, d;
            sides(o, c, d);
            hasBefore |= d == a;
        }
        if (!hasBefore)
            start = t;
    }
    Index t = start;
    for (size_t guard = 0; t != kInvalid && guard <= around[v].size(); ++guard)
    {
        Index a, b;
        sides(t, a, b);
        fan.tris.push_back(t);
        fan.firstSide.push_back(a);
        auto it = byFirst.find(b);
        if (it == byFirst.end())
            break;
        if (it->second == start)
        {
            fan.closed = true;
            break;
        }
        t = it->second;
    }
    return fan;
}

double cornerAngle(const glm::dvec3& at, const glm::dvec3& a, const glm::dvec3& b)
{
    return std::acos(std::clamp(glm::dot(glm::normalize(a - at), glm::normalize(b - at)), -1.0, 1.0));
}

/** The triangle round v that direction d leaves v through, or kInvalid. */
Index fanTriangleToward(const Surface& s, const std::vector<std::vector<Index>>& around, Index v, const glm::dvec3& d)
{
    Index best = kInvalid;
    double bestScore = -1e300;
    for (Index t : around[v])
    {
        const auto& tri = s.tris[t];
        const int k = tri[0] == v ? 0 : tri[1] == v ? 1 : 2;
        const glm::dvec3 n = s.triNormal[t];
        const glm::dvec3 a = s.pos[tri[(k + 1) % 3]] - s.pos[v], b = s.pos[tri[(k + 2) % 3]] - s.pos[v];
        glm::dvec3 dp = d - n * glm::dot(n, d);
        if (glm::length(dp) <= 0.0)
            continue;
        dp = glm::normalize(dp);
        // Inside the corner: on the inner side of both its edges. The least outside wins when rounding leaves none.
        const double sa = glm::dot(glm::cross(a, dp), n), sb = glm::dot(glm::cross(dp, b), n);
        const double score = std::min(sa / glm::length(a), sb / glm::length(b));
        if (score > bestScore)
        {
            bestScore = score;
            best = t;
        }
    }
    return best;
}


/**
 * Curves from crease corners whose sectors turn the long way (a concave corner, a crease that ends in the open): each
 * sector of k quarter turns gets ceil(k / 2) - 1 curves, at every half turn from its first crease.
 */
void traceFromCorners(const Surface& s, Layout& lay, const std::vector<double>& size, int& source)
{
    const auto& around = lay.around();
    for (Index v = 0; v < s.vertexCount(); ++v)
    {
        int creases = 0;
        for (Index k = s.adjStart[v]; k < s.adjStart[v + 1]; ++k)
            creases += s.edgeFeature[s.adjEdge[k]] != 0;
        if (creases == 0 || s.onBoundary[v])
            continue;
        const Fan fan = fanOf(s, around, v);
        if (!fan.closed)
            continue;
        auto isCrease = [&](Index a) {
            for (Index k = s.adjStart[v]; k < s.adjStart[v + 1]; ++k)
                if (s.adj[k] == a)
                    return s.edgeFeature[s.adjEdge[k]] != 0;
            return false;
        };
        size_t first = 0;
        while (first < fan.tris.size() && !isCrease(fan.firstSide[first]))
            ++first;
        if (first == fan.tris.size())
            continue;
        const size_t n = fan.tris.size();
        size_t i = 0;
        while (i < n)
        {
            std::vector<size_t> sector;
            double angle = 0.0;
            size_t j = i;
            do
            {
                const size_t at = (first + j) % n;
                sector.push_back(at);
                const auto& tri = s.tris[fan.tris[at]];
                const int k = tri[0] == v ? 0 : tri[1] == v ? 1 : 2;
                angle += cornerAngle(s.pos[v], s.pos[tri[(k + 1) % 3]], s.pos[tri[(k + 2) % 3]]);
                ++j;
            } while (j < n && !isCrease(fan.firstSide[(first + j) % n]));
            const int quarters = int(std::lround(angle / (0.5 * kPi)));
            for (int c = 1; c < (quarters + 1) / 2; ++c)
            {
                const double want = std::min(angle, c * kPi * angle / (0.5 * kPi * quarters));
                double before = 0.0;
                for (size_t at : sector)
                {
                    const Index t = fan.tris[at];
                    const auto& tri = s.tris[t];
                    const int k = tri[0] == v ? 0 : tri[1] == v ? 1 : 2;
                    const glm::dvec3 a = s.pos[tri[(k + 1) % 3]], b = s.pos[tri[(k + 2) % 3]];
                    const double own = cornerAngle(s.pos[v], a, b);
                    if (before + own >= want)
                    {
                        const glm::dvec3 first2 = glm::normalize(a - s.pos[v]);
                        const double turn = want - before;
                        const glm::dvec3 d = std::cos(turn) * first2 + std::sin(turn) * glm::cross(s.triNormal[t], first2);
                        lay.add(lay.trace(s.pos[v], t, d, v, source, 0.5 * size[v], 0.0));
                        break;
                    }
                    before += own;
                }
            }
            ++source;
            i = j;
        }
    }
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
/** What the edge counts must satisfy: per four-sided patch its two pairs of opposite sides, per other patch its arcs. */
struct CountProblem
{
    std::vector<double> target; // per arc, at least 1
    /** Per four-sided patch, its sides as arc lists in order round it. */
    std::vector<std::array<std::vector<int>, 4>> quads;
    std::vector<int> quadRegion;
    /** Per other patch, its arcs. */
    std::vector<std::vector<int>> loose;
    std::vector<int> looseRegion;
    /** Per arc, the fewest edges its turning allows (a hole's rim stays round); 0 for none. */
    std::vector<double> least;
    /** Per patch of two, three, five or six sides, its sides as arc lists in order round it (see starBounds). */
    std::vector<std::vector<std::vector<int>>> stars;
};

/** A linear bound on arc counts: the sum of coefficient times count at least `least`. */
struct CountBound
{
    std::vector<std::pair<int, double>> terms;
    double least = 0.0;
    /** How stiffly it is held once broken, against the quads' equal sides. */
    double weight = 0.01;
};

/**
 * What a star-filled patch needs of its side counts (see Patch.cpp): every side two or more, and every spoke, half an
 * alternating sum of the sides, at least one.
 */
std::vector<CountBound> starBounds(const std::vector<std::vector<int>>& sides)
{
    const int n = int(sides.size());
    auto at = [&](int i) { return ((i % n) + n) % n; };
    std::vector<std::vector<std::pair<int, int>>> twice; // per spoke, (side, sign)
    for (int i = 0; i < n; ++i)
    {
        if (n == 2)
            twice.push_back({{at(i + 1), 1}});
        else if (n == 3)
            twice.push_back({{at(i + 1), 1}, {at(i + 2), 1}, {at(i), -1}});
        else if (n == 5)
            twice.push_back({{at(i + 1), 1}, {at(i + 3), -1}, {at(i), 1}, {at(i + 2), -1}, {at(i + 4), 1}});
        else if (n == 6)
            twice.push_back({{at(i + 1), 1}, {at(i + 3), -1}, {at(i + 5), 1}});
    }
    std::vector<CountBound> out;
    for (int i = 0; i < n; ++i)
    {
        CountBound room;
        for (int a : sides[i])
            room.terms.push_back({a, 1.0});
        room.least = 2.0;
        out.push_back(std::move(room));
    }
    for (const auto& spoke : twice)
    {
        std::map<int, double> row;
        for (const auto& [side, sign] : spoke)
            for (int a : sides[side])
                row[a] += sign;
        CountBound b;
        for (const auto& [a, c] : row)
            if (c != 0.0)
                b.terms.push_back({a, c});
        b.least = 2.0;
        out.push_back(std::move(b));
    }
    return out;
}

/**
 * Whole edge counts per arc, as near their targets as they can be with every arc at least one edge and every four-sided
 * patch's opposite sides equal; a four-sided patch where that can't hold drops to keeping its total even, and is listed
 * in relaxed. Three- and five-sided patches get side counts their star pattern fits, so the fill keeps its corners. Least
 * squares with the equalities as stiff penalties, arcs that fall under one held at one, bounds a solve breaks held at
 * their least, and the values rounded a fifth at a time, the nearest to whole first, solving again between.
 */
std::vector<int> solveCounts(const CountProblem& p, std::vector<int>& relaxedQuads)
{
    const size_t n = p.target.size();
    std::vector<int> fixed(n, 0); // 0 free, else the value
    std::vector<uint8_t> dropped(p.quads.size(), 0);
    std::vector<double> value(p.target);
    std::vector<CountBound> bounds;
    // Three- and five-sided patches: bounding two and six sides too costs more faces and folds than the poles it saves.
    const std::string starSides = std::getenv("LILA_PATCH_STAR_COUNTS") ? std::getenv("LILA_PATCH_STAR_COUNTS") : "35";
    for (const auto& sides : p.stars)
        if (starSides.find(char('0' + sides.size())) != std::string::npos)
            for (CountBound& b : starBounds(sides))
                bounds.push_back(std::move(b));
    // Star bounds give way to the quads' equal sides (held as stiffly, they leave three times the quads unmatched); a
    // rim's fewest edges don't.
    for (size_t a = 0; a < p.least.size(); ++a)
        if (p.least[a] > 1.0)
            bounds.push_back({{{int(a), 1.0}}, p.least[a], 1.0});
    for (int restart = 0; restart < 8; ++restart)
    {
        std::fill(fixed.begin(), fixed.end(), 0);
        // Bounds a solve broke are held at their least from then on.
        std::vector<uint8_t> active(bounds.size(), 0), heldAtOne(n, 0);
        // Rows: sum of side k minus sum of side k + 2. A strip a quad or less across holds its sides equal far harder:
        // unequal, it can only twist; a wide patch takes the difference with a pole.
        std::vector<std::vector<std::pair<int, double>>> rows;
        std::vector<double> rowWeight;
        for (size_t q = 0; q < p.quads.size(); ++q)
        {
            if (dropped[q])
                continue;
            double across = std::numeric_limits<double>::max();
            for (int k = 0; k < 4; ++k)
            {
                double t = 0.0;
                for (int a : p.quads[q][k])
                    t += p.target[a];
                across = std::min(across, t);
            }
            const double weight = across <= 1.5 ? 100.0 : 1.0;
            for (int k = 0; k < 2; ++k)
            {
                std::map<int, double> row;
                for (int a : p.quads[q][k])
                    row[a] += 1.0;
                for (int a : p.quads[q][k + 2])
                    row[a] -= 1.0;
                std::vector<std::pair<int, double>> r;
                for (const auto& [a, c] : row)
                    if (c != 0.0)
                        r.push_back({a, c});
                if (!r.empty())
                {
                    rows.push_back(std::move(r));
                    rowWeight.push_back(weight);
                }
            }
        }
        double wmax = 0.0;
        for (double t : p.target)
            wmax = std::max(wmax, 1.0 / t);
        const double stiff = 1e4 * wmax;
        auto solve = [&]() {
            std::vector<int> index(n, -1);
            int m = 0;
            for (size_t a = 0; a < n; ++a)
                if (!fixed[a])
                    index[a] = m++;
            if (m == 0)
                return;
            std::vector<Eigen::Triplet<double>> trip;
            Eigen::VectorXd rhs = Eigen::VectorXd::Zero(m);
            for (size_t a = 0; a < n; ++a)
                if (index[a] >= 0)
                {
                    const double w = 1.0 / p.target[a];
                    trip.push_back({index[a], index[a], w});
                    rhs[index[a]] += w * p.target[a];
                }
            auto penalize = [&](const std::vector<std::pair<int, double>>& r, double equal, double stiff) {
                double constant = -equal;
                for (const auto& [a, c] : r)
                    if (fixed[a])
                        constant += c * fixed[a];
                for (const auto& [a, c] : r)
                {
                    if (index[a] < 0)
                        continue;
                    for (const auto& [b, d] : r)
                        if (index[b] >= 0)
                            trip.push_back({index[a], index[b], stiff * c * d});
                    rhs[index[a]] -= stiff * c * constant;
                }
            };
            for (size_t k = 0; k < rows.size(); ++k)
                penalize(rows[k], 0.0, stiff * rowWeight[k]);
            for (size_t k = 0; k < bounds.size(); ++k)
                if (active[k])
                    penalize(bounds[k].terms, bounds[k].least, stiff * bounds[k].weight);
            Eigen::SparseMatrix<double> A(m, m);
            A.setFromTriplets(trip.begin(), trip.end());
            Eigen::SimplicialLDLT<Eigen::SparseMatrix<double>> ldlt(A);
            if (ldlt.info() != Eigen::Success)
                return;
            const Eigen::VectorXd x = ldlt.solve(rhs);
            for (size_t a = 0; a < n; ++a)
                if (index[a] >= 0)
                    value[a] = x[index[a]];
        };
        for (int guard = 0; guard < 4 * int(n) + 8; ++guard)
        {
            solve();
            // Arcs under one edge are held at one.
            bool under = false;
            for (size_t a = 0; a < n; ++a)
                if (!fixed[a] && value[a] < 1.0)
                {
                    fixed[a] = 1;
                    heldAtOne[a] = 1;
                    under = true;
                }
            if (under)
                continue;
            bool broke = false;
            for (size_t k = 0; k < bounds.size(); ++k)
            {
                if (active[k])
                    continue;
                double sum = 0.0;
                for (const auto& [a, c] : bounds[k].terms)
                    sum += c * (fixed[a] ? double(fixed[a]) : value[a]);
                if (sum < bounds[k].least - 1e-6)
                {
                    active[k] = 1;
                    broke = true;
                    // An arc held at one that the bound needs longer is let go again.
                    for (const auto& [a, c] : bounds[k].terms)
                        if (c > 0.0 && heldAtOne[a])
                            fixed[a] = heldAtOne[a] = 0;
                }
            }
            if (broke)
                continue;
            std::vector<std::pair<double, size_t>> open;
            for (size_t a = 0; a < n; ++a)
                if (!fixed[a])
                    open.push_back({std::abs(value[a] - std::round(value[a])), a});
            if (open.empty())
                break;
            std::sort(open.begin(), open.end());
            const size_t take = std::max<size_t>(1, open.size() / 5);
            for (size_t k = 0; k < take; ++k)
                fixed[open[k].second] = std::max(1, int(std::lround(value[open[k].second])));
        }
        // Quads whose sides came out unequal can't be matched this way: they keep their total even instead.
        bool changed = false;
        for (size_t q = 0; q < p.quads.size(); ++q)
        {
            if (dropped[q])
                continue;
            for (int k = 0; k < 2; ++k)
            {
                int a0 = 0, a2 = 0;
                for (int a : p.quads[q][k])
                    a0 += fixed[a];
                for (int a : p.quads[q][k + 2])
                    a2 += fixed[a];
                if (a0 != a2)
                {
                    dropped[q] = 1;
                    changed = true;
                    break;
                }
            }
        }
        if (!changed)
            break;
    }
    relaxedQuads.clear();
    for (size_t q = 0; q < p.quads.size(); ++q)
        if (dropped[q])
            relaxedQuads.push_back(int(q));
    return fixed;
}

} // namespace

/**
 * Per patch and node, the quarter turns the patch spans there: each angle rounded, then the roundings furthest off
 * moved until a node's quarters add up to its whole angle rounded (four where the surface is flat round it).
 */
std::vector<std::unordered_map<Index, int>> jointQuarters(const std::vector<std::unordered_map<Index, double>>& measured)
{
    constexpr double kQuarter = 0.5 * glm::pi<double>();
    std::unordered_map<Index, std::vector<std::pair<int, double>>> atNode;
    for (int r = 0; r < int(measured.size()); ++r)
        for (const auto& [v, angle] : measured[r])
            atNode[v].push_back({r, angle});
    std::vector<std::unordered_map<Index, int>> quarters(measured.size());
    for (const auto& [v, around] : atNode)
    {
        double total = 0.0;
        for (const auto& [r, angle] : around)
            total += angle;
        const int want = std::max(1, int(std::lround(total / kQuarter)));
        std::vector<int> q;
        int sum = 0;
        for (const auto& [r, angle] : around)
        {
            q.push_back(std::clamp(int(std::lround(angle / kQuarter)), 1, 4));
            sum += q.back();
        }
        while (sum != want)
        {
            int pick = -1;
            double worst = 0.0;
            for (size_t i = 0; i < q.size(); ++i)
            {
                const double off = q[i] - around[i].second / kQuarter;
                if (sum > want && q[i] > 1 && (pick < 0 || off > worst))
                    pick = int(i), worst = off;
                else if (sum < want && q[i] < 4 && (pick < 0 || off < worst))
                    pick = int(i), worst = off;
            }
            if (pick < 0)
                break;
            const int step = sum > want ? -1 : 1;
            q[pick] += step;
            sum += step;
        }
        for (size_t i = 0; i < q.size(); ++i)
            quarters[around[i].first][v] = q[i];
    }
    return quarters;
}

PatchRemeshResult patchRemesh(const PatchRemeshInput& in)
{
    LILA_ZONE();

    PatchRemeshResult out;
    const auto began = std::chrono::steady_clock::now();
    auto seconds = [&]() { return std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count(); };
    FieldOptions fo;
    fo.scale = in.h0;
    fo.jointStiffness = 0.0;
    if (const char* c = std::getenv("LILA_PATCH_CURVATURE"))
        fo.curvatureWeight = std::atof(c);
    const std::vector<glm::dvec3> coarseField = solveCrossField(*in.iso, fo);
    // The working triangles split in four until there are about a hundred thousand to lay curves on (at most twice):
    // a large part, or one with fine working triangles between close creases, needs none.
    int levels = 0;
    while (levels < 2 && double(in.iso->tris.size()) * std::pow(4.0, levels) < 100000.0)
        ++levels;
    if (const char* l = std::getenv("LILA_PATCH_LEVELS"))
        levels = std::atoi(l);
    FineSurface fine = std::getenv("LILA_PATCH_FROM_SOURCE") ? fineFromSource(in, fo) : refineForLayout(*in.iso, *in.size, coarseField, *in.bvh, levels);
    // Sizes held within half again of their median: patches don't need curvature's dense and sparse areas the way a
    // flowing layout does, and a face three times coarser than the rest fills with skewed quads round few poles.
    {
        const double spread = std::getenv("LILA_PATCH_SIZE_SPREAD") ? std::atof(std::getenv("LILA_PATCH_SIZE_SPREAD")) : 1.5;
        std::vector<double> sorted = fine.size;
        std::nth_element(sorted.begin(), sorted.begin() + sorted.size() / 2, sorted.end());
        const double mid = sorted[sorted.size() / 2];
        for (double& z : fine.size)
            z = std::clamp(z, mid / spread, mid * spread);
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
    auto dumpCreases = [&](const char* var) {
        if (const char* path = std::getenv(var))
            if (FILE* f = std::fopen(path, "w"))
            {
                for (const glm::dvec3& p : fine.s.pos)
                    std::fprintf(f, "v %.9g %.9g %.9g\n", p.x, p.y, p.z);
                for (size_t e = 0; e < fine.s.edges.size(); ++e)
                    if (fine.s.edgeFeature[e])
                        std::fprintf(f, "l %u %u\n", unsigned(fine.s.edges[e][0] + 1), unsigned(fine.s.edges[e][1] + 1));
                std::fclose(f);
            }
    };
    dumpCreases("LILA_PATCH_CREASES_BEFORE");
    const double thinRatio = std::getenv("LILA_PATCH_THIN") ? std::atof(std::getenv("LILA_PATCH_THIN")) : in.thinRatio;
    const double corrugation = std::getenv("LILA_PATCH_CORRUGATION") ? std::atof(std::getenv("LILA_PATCH_CORRUGATION")) : in.corrugation;
    const int corrugated = corrugation > 0.0 ? flattenCorrugation(fine.s, fine.size, corrugation) : 0;
    const int thinned = thinRatio > 0.0 ? thinCreases(fine.s, fine.size, thinRatio) : 0;
    const int gaps = closeCreaseGaps(fine.s, fine.size, 1.0);
    const int prunedCreases = std::getenv("LILA_PATCH_NO_PRUNE") ? 0 : pruneOpenCreases(fine.s, fine.size, 3.0);
    dumpCreases("LILA_PATCH_CREASES_AFTER");
    if (logging())
        std::fprintf(stderr, "patches: %d crease edges in corrugation and %d alongside stronger ones let go, %d crease gaps closed, %d crease edges that end in the open let go\n",
                     corrugated, thinned, gaps, prunedCreases);
    const Surface& s = fine.s;
    const std::vector<double>& size = fine.size;
    const Index nv = s.vertexCount();
    // The working triangles as a mesh, creases marked hard.
    geo::Mesh m;
    {
        std::vector<Index> sizes(s.tris.size(), 3), corners;
        for (const auto& t : s.tris)
            corners.insert(corners.end(), t.begin(), t.end());
        m = geo::Mesh::fromPolygons(s.pos, sizes, corners);
        if (m.pointCapacity() != nv || m.faceCapacity() != Index(s.tris.size()))
        {
            out.error = "the working triangles don't make a clean mesh";
            return out;
        }
    }

    const TriField field(s, fine.q);
    const geo::Bounds box = in.src->bounds();
    const double reach = std::getenv("LILA_PATCH_REACH") ? std::atof(std::getenv("LILA_PATCH_REACH")) : 0.12;
    Layout lay(s, field, size, reach, std::min(4.0 * glm::length(box.max - box.min), 40.0 * in.h0));
    const std::vector<FieldSingularity> poles = cancelClosePoles(s, fieldSingularities(s, fine.q), size, 1.5);
    std::vector<Index> creaseCorners;
    for (Index v = 0; v < s.vertexCount(); ++v)
        if (s.feature[v] == FeatureKind::Corner)
            creaseCorners.push_back(v);
    // A pole next to a crease corner is that corner's own turn, spilled a triangle or two off it: it sends no curves.
    auto usable = [&](const FieldSingularity& p) {
        const int valence = 4 - p.index;
        const auto& f = s.tris[p.tri];
        if (!(valence >= 1 && valence <= 8 && s.feature[f[0]] == FeatureKind::None && s.feature[f[1]] == FeatureKind::None &&
              s.feature[f[2]] == FeatureKind::None))
            return false;
        const glm::dvec3 c = (s.pos[f[0]] + s.pos[f[1]] + s.pos[f[2]]) / 3.0;
        for (Index v : creaseCorners)
            if (glm::distance(c, s.pos[v]) < 1.25 * size[f[0]])
                return false;
        return true;
    };
    int source = 0;
    for (const FieldSingularity& p : poles)
        if (usable(p))
            lay.addPole(p.tri, source++, s.tris[p.tri][0]);
    source = 0;
    for (const FieldSingularity& p : poles)
    {
        if (!usable(p))
            continue;
        const auto& f = s.tris[p.tri];
        const glm::dvec3 centre = (s.pos[f[0]] + s.pos[f[1]] + s.pos[f[2]]) / 3.0;
        for (const glm::dvec3& d : separatrices(s, field, p.tri, 4 - p.index))
            lay.add(lay.trace(centre, p.tri, d, f[0], source, 0.25 * size[f[0]], 0.0));
        ++source;
    }
    traceFromCorners(s, lay, size, source);
    auto settle = [&]() {
        lay.resolve();
        int open = 0;
        for (int k = 0; k < 6; ++k)
        {
            const int n = lay.dropOpen();
            if (n == 0)
                break;
            open += n;
            lay.resolve();
        }
        lay.embed();
        if (logging())
        {
            int dangling = 0;
            for (const auto& c : lay.curves())
                if (!c.removed && c.end == Layout::End::Open)
                    ++dangling;
            std::fprintf(stderr, "patches: settled, %d curves ran out and went, %d still open, %d gaps bridged straight\n", open, dangling, lay.gaps());
        }
    };
    settle();
    if (logging())
    {
        int ends[4] = {0, 0, 0, 0};
        for (const auto& c : lay.curves())
            if (!c.removed)
                ++ends[int(c.end)];
        std::fprintf(stderr, "patches: %.1fs %u fine triangles, %zu poles, %zu curves: %d crease, %d pole, %d trail ends\n", seconds(), unsigned(s.tris.size()),
                     poles.size(), lay.curves().size(), ends[1], ends[2], ends[3]);
    }

    std::unordered_map<uint64_t, Index> edgeIndex;
    for (size_t e = 0; e < s.edges.size(); ++e)
        edgeIndex.emplace(edgeKey(s.edges[e][0], s.edges[e][1]), Index(e));
    std::vector<uint8_t> meshCrease(m.edgeCapacity(), 0);
    for (size_t e = 0; e < s.edges.size(); ++e)
        if (s.edgeFeature[e])
            if (const Index me = m.findEdge(s.edges[e][0], s.edges[e][1]); me != kInvalid)
                meshCrease[me] = 1;
    auto isCrease = [&](Index e) { return e < meshCrease.size() && meshCrease[e]; };
    // The layout from the creases and curves; patches that can't be filled lose a curve and it is built again.
    constexpr int kAttempts = 20;
    // From this round on the fallbacks that always settle a layout come in: slits let go, stubborn patches split.
    constexpr int lateRound = kAttempts / 2;
    // Corners given to patches whose border has fewer than two: per point, a triangle of the patch it is a corner of.
    std::unordered_map<Index, Index> forcedCorner;
    // Curve edges that turned out to bound nothing (one patch on both sides), left soft.
    std::unordered_set<Index> softened;
    // Borders between the pieces a patch was split into when nothing else made it fillable.
    std::unordered_set<Index> splitEdges;
    // Debugging only: patches left unfilled.
    std::vector<uint8_t> skip;
    // Open ends already carried on once.
    std::unordered_set<Index> extended;
    const double sliverWidth = std::getenv("LILA_PATCH_SLIVER") ? std::atof(std::getenv("LILA_PATCH_SLIVER")) : 0.5;
    std::vector<int> region;
    // Per patch, its working triangles.
    std::vector<std::vector<Index>> facesOf;
    int regions = 0;
    std::vector<Arc> arcs;
    std::vector<PatchLoop> loops;
    std::span<const bool> hard;
    auto isHard = [&](Index e) { return e < hard.size() && (hard[e] || m.isBoundaryEdge(e)); };
    // A layout a handful of patches short of usable at the last round gets a few more.
    int attemptLimit = kAttempts;
    int refineRounds = 0;
    for (int attempt = 0; attempt < attemptLimit; ++attempt)
    {
        {
            std::span<bool> hardOut = m.edgeAttrs().getOrAdd<bool>(geo::attr::kHard);
            for (Index e = 0; e < m.edgeCapacity(); ++e)
                hardOut[e] = isCrease(e);
            for (size_t e = 0; e < s.edges.size(); ++e)
                if (lay.pathEdges()[e])
                    if (const Index me = m.findEdge(s.edges[e][0], s.edges[e][1]); me != kInvalid && !softened.contains(me))
                        hardOut[me] = true;
            for (Index e : splitEdges)
                hardOut[e] = true;
            // Curve runs that end in the open are cut back to the junction they leave from: a stub bounds nothing.
            std::vector<int> degree(m.pointCapacity(), 0);
            for (Index e = 0; e < m.edgeCapacity(); ++e)
                if (m.edgeValid(e) && hardOut[e])
                {
                    ++degree[m.edgePoint(e, 0)];
                    ++degree[m.edgePoint(e, 1)];
                }
            std::vector<Index> loose;
            for (Index p = 0; p < m.pointCapacity(); ++p)
                if (m.pointValid(p) && degree[p] == 1 && !m.isBoundaryPoint(p))
                    loose.push_back(p);
            int trimmed = 0;
            while (!loose.empty())
            {
                const Index p = loose.back();
                loose.pop_back();
                if (degree[p] != 1)
                    continue;
                Index edge = kInvalid;
                m.forEachPointEdge(p, [&](Index e) {
                    if (hardOut[e])
                        edge = e;
                });
                if (edge == kInvalid || isCrease(edge))
                    continue;
                hardOut[edge] = false;
                ++trimmed;
                --degree[p];
                const Index q = m.edgeOtherPoint(edge, p);
                if (--degree[q] == 1 && !m.isBoundaryPoint(q))
                    loose.push_back(q);
            }
            if (logging() && trimmed > 0)
                std::fprintf(stderr, "patches: %d curve edges hanging loose trimmed\n", trimmed);
        }
        hard = m.edgeAttrs().get<bool>(geo::attr::kHard);

        if (const char* path = std::getenv("LILA_PATCH_DUMP"))
            if (FILE* f = std::fopen(path, "w"))
            {
                for (Index p = 0; p < m.pointCapacity(); ++p)
                    std::fprintf(f, "v %.9g %.9g %.9g\n", m.position(p).x, m.position(p).y, m.position(p).z);
                for (Index e = 0; e < m.edgeCapacity(); ++e)
                    if (m.edgeValid(e) && isHard(e))
                        std::fprintf(f, "l %u %u\n", unsigned(m.edgePoint(e, 0) + 1), unsigned(m.edgePoint(e, 1) + 1));
                std::fclose(f);
            }
        // Patches: faces joined across soft edges.
        region.assign(m.faceCapacity(), -1);
        regions = 0;
        for (Index f0 = 0; f0 < m.faceCapacity(); ++f0)
        {
            if (!m.faceValid(f0) || region[f0] >= 0)
                continue;
            std::vector<Index> stack{f0};
            region[f0] = regions;
            while (!stack.empty())
            {
                const Index f = stack.back();
                stack.pop_back();
                for (Index c : m.faceCorners(f))
                {
                    const Index e = m.cornerEdge(c);
                    if (isHard(e))
                        continue;
                    const Index g = m.oppositeFace(e, f);
                    if (g != kInvalid && region[g] < 0)
                    {
                        region[g] = regions;
                        stack.push_back(g);
                    }
                }
            }
            ++regions;
        }
        facesOf.assign(regions, {});
        for (Index f = 0; f < m.faceCapacity(); ++f)
            if (m.faceValid(f) && region[f] >= 0)
                facesOf[region[f]].push_back(f);

        // Nodes: where hard edges branch or end, and where a hard run bends sharply.
        std::vector<int> hardDegree(m.pointCapacity(), 0);
        for (Index e = 0; e < m.edgeCapacity(); ++e)
            if (m.edgeValid(e) && isHard(e))
            {
                ++hardDegree[m.edgePoint(e, 0)];
                ++hardDegree[m.edgePoint(e, 1)];
            }
        std::vector<uint8_t> node(m.pointCapacity(), 0);
        for (Index p = 0; p < m.pointCapacity(); ++p)
        {
            if (!m.pointValid(p) || hardDegree[p] == 0)
                continue;
            // A crease corner where the crease only bends is judged by its bend below, like any crease point: a faceted
            // round rim (an octagon's 135 degree vertices) stays one line instead of eight one-quad arcs.
            if (hardDegree[p] != 2 || forcedCorner.contains(p))
            {
                node[p] = 1;
                continue;
            }
            // A crease bending sharply is a corner; a curve's bends are only the zigzag of following mesh edges.
            std::vector<Index> ends;
            bool creaseOnly = true;
            m.forEachPointEdge(p, [&](Index e) {
                if (isHard(e))
                {
                    ends.push_back(m.edgeOtherPoint(e, p));
                    creaseOnly = creaseOnly && isCrease(e);
                }
            });
            if (creaseOnly && ends.size() == 2 && cornerAngle(m.position(p), m.position(ends[0]), m.position(ends[1])) < 0.75 * kPi)
                node[p] = 1;
        }

        // Arcs: hard runs from node to node; a closed run with no node gets one.
        arcs.clear();
        std::unordered_map<Index, std::pair<int, bool>> arcOfEdge; // first edge from a point -> arc and whether walked backwards
        std::vector<uint8_t> walked(m.edgeCapacity(), 0);
        auto walkArc = [&](Index from, Index e0) {
            Arc a;
            a.points.push_back(from);
            Index p = from, e = e0;
            while (true)
            {
                walked[e] = 1;
                const Index next = m.edgeOtherPoint(e, p);
                a.length += glm::distance(m.position(p), m.position(next));
                a.points.push_back(next);
                p = next;
                if (node[p])
                    break;
                Index ne = kInvalid;
                m.forEachPointEdge(p, [&](Index x) {
                    if (ne == kInvalid && isHard(x) && !walked[x])
                        ne = x;
                });
                if (ne == kInvalid)
                    break;
                e = ne;
            }
            arcs.push_back(std::move(a));
        };
        for (Index p = 0; p < m.pointCapacity(); ++p)
            if (m.pointValid(p) && node[p])
                m.forEachPointEdge(p, [&](Index e) {
                    if (isHard(e) && !walked[e])
                        walkArc(p, e);
                });
        for (Index e = 0; e < m.edgeCapacity(); ++e)
            if (m.edgeValid(e) && isHard(e) && !walked[e])
            {
                node[m.edgePoint(e, 0)] = 1;
                walkArc(m.edgePoint(e, 0), e);
            }
        // A curve's run zigzags along the mesh edges: smoothed on the surface, its ends held. Creases are exact.
        for (Arc& arc : arcs)
        {
            arc.at.clear();
            for (Index p : arc.points)
                arc.at.push_back(m.position(p));
            bool curve = false;
            for (size_t k = 0; k + 1 < arc.points.size() && !curve; ++k)
                curve = !isCrease(m.findEdge(arc.points[k], arc.points[k + 1]));
            arc.crease = !curve;
            if (curve && arc.at.size() > 2)
                for (int it = 0; it < 30; ++it)
                {
                    std::vector<glm::dvec3> next = arc.at;
                    for (size_t k = 1; k + 1 < arc.at.size(); ++k)
                    {
                        next[k] = 0.5 * arc.at[k] + 0.25 * (arc.at[k - 1] + arc.at[k + 1]);
                        geo::BvhClosest c;
                        if (in.bvh->closestPoint(next[k], c))
                            next[k] = c.point;
                    }
                    arc.at = std::move(next);
                }
        }
        // Each directed hard edge's arc, for walking patch borders.
        std::unordered_map<uint64_t, std::pair<int, bool>> arcByStep; // (from, to) of an arc's first step -> arc, reversed
        for (size_t i = 0; i < arcs.size(); ++i)
        {
            const auto& pts = arcs[i].points;
            arcByStep[(uint64_t(pts[0]) << 32) | pts[1]] = {int(i), false};
            arcByStep[(uint64_t(pts.back()) << 32) | pts[pts.size() - 2]] = {int(i), true};
        }

        // Each patch's border, walked with the patch on its left, as arcs; patches must be discs.
        loops.assign(regions, {});
        std::vector<std::unordered_map<Index, Index>> nextOf(regions);
        std::vector<int> faceCount(regions, 0), badLoops(regions, 0);
        std::vector<Index> slitEdges;
        for (Index f = 0; f < m.faceCapacity(); ++f)
        {
            if (!m.faceValid(f))
                continue;
            const int r = region[f];
            ++faceCount[r];
            const std::vector<Index> corners = m.faceCorners(f);
            for (Index c : corners)
            {
                const Index e = m.cornerEdge(c);
                if (!isHard(e))
                    continue;
                const Index other = m.oppositeFace(e, f);
                if (other != kInvalid && region[other] == r)
                {
                    ++badLoops[r]; // a slit: the same patch on both sides
                    slitEdges.push_back(e);
                    continue;
                }
                const Index a = m.cornerPoint(c), b = m.cornerNextPoint(c);
                if (!nextOf[r].emplace(a, b).second)
                    ++badLoops[r];
            }
        }
        // Corner test: the patch's own angle at a node, from its faces' corners there.
        std::vector<std::unordered_map<Index, double>> angleAt(regions);
        for (Index f = 0; f < m.faceCapacity(); ++f)
        {
            if (!m.faceValid(f))
                continue;
            const std::vector<Index> pts = m.facePoints(f);
            for (size_t k = 0; k < pts.size(); ++k)
                if (node[pts[k]])
                    angleAt[region[f]][pts[k]] += cornerAngle(m.position(pts[k]), m.position(pts[(k + pts.size() - 1) % pts.size()]),
                                                              m.position(pts[(k + 1) % pts.size()]));
        }
        int failed = 0;
        bool reshaped = false;
        // Patches narrower than half a quad: slivers between curves running close together, which fill with stretched
        // quads. One of their curves goes.
        std::vector<double> patchArea(regions, 0.0), patchSize(regions, 0.0), perimeter(regions, 0.0);
        std::vector<std::unordered_map<int, double>> alongCurve(regions);
        for (Index f = 0; f < m.faceCapacity(); ++f)
        {
            if (!m.faceValid(f))
                continue;
            const int r = region[f];
            patchArea[r] += s.triArea[f];
            for (Index v : s.tris[f])
                patchSize[r] += size[v] / 3.0;
            for (Index c : m.faceCorners(f))
            {
                const Index e = m.cornerEdge(c);
                if (!isHard(e))
                    continue;
                const double len = glm::distance(m.position(m.edgePoint(e, 0)), m.position(m.edgePoint(e, 1)));
                perimeter[r] += len;
                if (isCrease(e))
                    continue;
                const auto it = edgeIndex.find(edgeKey(m.edgePoint(e, 0), m.edgePoint(e, 1)));
                if (it != edgeIndex.end() && lay.curveOfEdge()[it->second] >= 0)
                    alongCurve[r][lay.curveOfEdge()[it->second]] += len;
            }
        }
        std::vector<int> drop;
        std::vector<uint8_t> sliver(regions, 0);
        for (int r = 0; r < regions; ++r)
        {
            patchSize[r] /= std::max(1, faceCount[r]);
            // Width as twice the area over the perimeter: a strip's width, half a disc's radius.
            const double width = 2.0 * patchArea[r] / std::max(perimeter[r], 1e-300);
            int longest = -1;
            double most = 0.0;
            for (const auto& [ci, len] : alongCurve[r])
                if (!lay.curves()[ci].fixed && (len > most || (len == most && ci > longest)))
                {
                    most = len;
                    longest = ci;
                }
            // Only a curve running along a good part of the patch made it thin: a cut across a thin ring between two
            // creases is what splits it.
            if (width < sliverWidth * patchSize[r] && longest >= 0 && most > 0.25 * perimeter[r])
            {
                drop.push_back(longest);
                sliver[r] = 1;
            }
        }
        std::vector<Index> cutFrom(regions, kInvalid);
        std::vector<uint8_t> notDisc(regions, 0);
        int forced = 0;
        std::vector<uint8_t> cornered(regions, 0);
        std::vector<int> badRegions;
        std::string why;
        std::map<std::string, int> reasons;
        // A patch with a corner point inside it (a cone's tip) keeps its own border: merged, the fill misses the tip.
        auto holdsApex = [&](int r) {
            for (Index f : facesOf[r])
                for (Index v : s.tris[f])
                    if (v < nv && s.feature[v] == FeatureKind::Corner && hardDegree[v] == 0)
                        return true;
            return false;
        };
        // Corners are decided per node, not per patch: each patch there spans a whole number of quarter turns, as near its
        // angle as can be with the node's turns adding up, so a junction takes four edges and no pole. Measured first.
        std::vector<std::unordered_map<Index, double>> measured(regions);
        std::vector<std::unordered_map<Index, int>> quarters(regions);
        for (int pass = 0; pass < 2; ++pass)
        {
            if (pass == 1)
                quarters = jointQuarters(measured);
            for (int r = 0; r < regions; ++r)
            {
                auto fail = [&](const std::string& w) {
                    if (pass == 0)
                        return;
                    ++failed;
                    badRegions.push_back(r);
                    ++reasons[w];
                    if (why.empty())
                        why = w;
                };
                loops[r] = {};
                cutFrom[r] = kInvalid;
                if (badLoops[r] || nextOf[r].empty())
                {
                    fail("a patch has a curve ending inside it");
                    continue;
                }
                // One loop through every border step, starting at a node.
                Index start = kInvalid;
                for (const auto& [a, b] : nextOf[r])
                    if (node[a])
                    {
                        start = a;
                        break;
                    }
                if (start == kInvalid)
                {
                    fail("a patch has no corner on its border");
                    continue;
                }
                size_t steps = 0;
                Index p = start;
                bool broken = false;
                do
                {
                    auto it = arcByStep.find((uint64_t(p) << 32) | nextOf[r][p]);
                    if (it == arcByStep.end())
                    {
                        broken = true;
                        break;
                    }
                    const auto [ai, rev] = it->second;
                    const auto& pts = arcs[ai].points;
                    for (size_t k = 0; k + 1 < pts.size(); ++k)
                    {
                        const Index a = rev ? pts[pts.size() - 1 - k] : pts[k], b = rev ? pts[pts.size() - 2 - k] : pts[k + 1];
                        auto nx = nextOf[r].find(a);
                        if (nx == nextOf[r].end() || nx->second != b)
                        {
                            broken = true;
                            break;
                        }
                        ++steps;
                    }
                    if (broken)
                        break;
                    loops[r].arcs.push_back({ai, rev});
                    p = rev ? pts.front() : pts.back();
                } while (p != start && !broken && steps <= nextOf[r].size());
                if (broken || steps != nextOf[r].size())
                {
                    fail("a patch isn't a disc");
                    notDisc[r] = 1;
                    continue;
                }
                // Each node's angle inside the patch, from points half a quad along the arcs either side: the arcs zigzag
                // along mesh edges right at a junction.
                bool inward = false;
                const size_t na = loops[r].arcs.size();
                for (size_t k = 0; k < na; ++k)
                {
                    const auto [ai, rev] = loops[r].arcs[k];
                    const auto [bi, brev] = loops[r].arcs[(k + 1) % na];
                    const Index at = rev ? arcs[ai].points.front() : arcs[ai].points.back();
                    const double halfQuad = 0.3 * (at < nv ? size[at] : in.h0);
                    auto along = [&](int a, bool backwards, bool fromEnd) {
                        // Walk from the arc's end at the node out a quarter quad.
                        std::vector<glm::dvec3> pts = arcs[a].at;
                        if (backwards != fromEnd)
                            std::reverse(pts.begin(), pts.end());
                        double gone = 0.0;
                        for (size_t i = 1; i < pts.size(); ++i)
                        {
                            const double step = glm::distance(pts[i - 1], pts[i]);
                            if (gone + step >= halfQuad)
                                return glm::mix(pts[i - 1], pts[i], (halfQuad - gone) / std::max(step, 1e-300));
                            gone += step;
                        }
                        return pts.back();
                    };
                    const glm::dvec3 before = along(ai, rev, true), after = along(bi, brev, false), here = m.position(at);
                    glm::dvec3 n(0.0);
                    for (Index f : m.pointFaces(at))
                        if (region[f] == r)
                            n += m.faceNormal(f);
                    const double sum = angleAt[r][at];
                    double interior = sum;
                    // Which line each side runs along: a curve, or -2 for a crease.
                    auto lineOf = [&](int a, bool backwards, bool fromEnd) {
                        const auto& pts = arcs[a].points;
                        const bool atStart = backwards == fromEnd;
                        const Index p0 = atStart ? pts[0] : pts.back(), p1 = atStart ? pts[1] : pts[pts.size() - 2];
                        const Index e = m.findEdge(p0, p1);
                        if (isCrease(e))
                            return -2;
                        const auto it = edgeIndex.find(edgeKey(p0, p1));
                        return it == edgeIndex.end() ? -3 : lay.curveOfEdge()[it->second];
                    };
                    const int lineBefore = lineOf(ai, rev, true), lineAfter = lineOf(bi, brev, false);
                    const bool throughCurve = lineBefore >= 0 && lineBefore == lineAfter && lay.curves()[lineBefore].from != at;
                    const bool throughCrease = lineBefore == -2 && lineAfter == -2 && s.feature[at] != FeatureKind::Corner;
                    int curvesHere = 0;
                    for (Index k2 = s.adjStart[at]; k2 < s.adjStart[at + 1]; ++k2)
                        curvesHere += lay.pathEdges()[s.adjEdge[k2]] != 0;
                    const bool flatT = lineBefore >= 0 && lineAfter >= 0 && curvesHere == 3 && std::abs(sum - kPi) < glm::radians(35.0);
                    if (throughCurve || flatT)
                        interior = kPi;
                    else if (throughCrease)
                        interior = sum;
                    else if (glm::length(n) > 0.0 && glm::length(here - before) > 0.0 && glm::length(after - here) > 0.0)
                    {
                        n = glm::normalize(n);
                        const glm::dvec3 u = glm::normalize(here - before), w = glm::normalize(after - here);
                        const double turn = std::atan2(glm::dot(glm::cross(u, w), n), glm::dot(u, w));
                        // A crease corner keeps its true angle: the surface bends there, the plane test can't see it.
                        if (!(at < nv && s.feature[at] == FeatureKind::Corner))
                            interior = kPi - turn;
                    }
                    if (pass == 0)
                    {
                        if (!throughCurve && !flatT)
                            measured[r][at] = interior;
                        continue;
                    }
                    angleAt[r][at] = interior;
                    bool corner = interior < 0.75 * kPi;
                    if (const auto q = quarters[r].find(at); q != quarters[r].end() && !throughCurve && !flatT && interior <= 1.25 * kPi)
                        corner = q->second == 1;
                    if (const auto fc = forcedCorner.find(at); fc != forcedCorner.end() && region[fc->second] == r)
                    {
                        interior = 0.5 * kPi;
                        corner = true;
                    }
                    loops[r].cornerAfter.push_back(corner);
                    if (interior > 1.25 * kPi)
                    {
                        inward = true;
                        cutFrom[r] = at;
                    }
                }
                if (pass == 0)
                    continue;
                // Late on, a corner turning inwards that cuts haven't cleared is taken as a point along a side.
                if (inward && 2 * attempt >= kAttempts)
                    inward = false;
                if (inward)
                    fail("a patch turns inwards at a corner");
                else
                {
                    // More than six corners: the sharpest six stay corners, the rest are bends along a side.
                    std::vector<std::pair<double, size_t>> sharp;
                    for (size_t k2 = 0; k2 < loops[r].arcs.size(); ++k2)
                        if (loops[r].cornerAfter[k2])
                        {
                            const auto [ai, rev] = loops[r].arcs[k2];
                            sharp.push_back({angleAt[r][rev ? arcs[ai].points.front() : arcs[ai].points.back()], k2});
                        }
                    if (sharp.size() > 6)
                    {
                        std::sort(sharp.begin(), sharp.end());
                        for (size_t k2 = 6; k2 < sharp.size(); ++k2)
                            loops[r].cornerAfter[sharp[k2].second] = 0;
                    }
                    const int cornersHere = int(std::count(loops[r].cornerAfter.begin(), loops[r].cornerAfter.end(), uint8_t(1)));
                    if (cornersHere < 2)
                    {
                        // A round cap or a strip closed on itself: four corners spread round its border, kept from any it has.
                        std::vector<Index> ring;
                        std::vector<double> run{0.0};
                        size_t keep = 0;
                        for (size_t k = 0; k < loops[r].arcs.size(); ++k)
                        {
                            const auto [ai, rev] = loops[r].arcs[k];
                            std::vector<Index> pts = arcs[ai].points;
                            if (rev)
                                std::reverse(pts.begin(), pts.end());
                            for (size_t i = 0; i + 1 < pts.size(); ++i)
                            {
                                if (!ring.empty())
                                    run.push_back(run.back() + glm::distance(m.position(ring.back()), m.position(pts[i])));
                                ring.push_back(pts[i]);
                            }
                            if (loops[r].cornerAfter[k])
                                keep = ring.size() % std::max<size_t>(1, ring.size());
                        }
                        if (ring.size() >= 4)
                        {
                            const double total = run.back() + glm::distance(m.position(ring.back()), m.position(ring.front()));
                            const double offset = run[std::min(keep, run.size() - 1)];
                            for (int c = cornersHere; c < 4; ++c)
                            {
                                const double want = std::fmod(offset + total * c / 4.0, total);
                                const size_t i = size_t(std::lower_bound(run.begin(), run.end(), want) - run.begin()) % ring.size();
                                for (Index f : m.pointFaces(ring[i]))
                                    if (region[f] == r)
                                    {
                                        forcedCorner[ring[i]] = f;
                                        break;
                                    }
                            }
                            ++forced;
                            cornered[r] = 1;
                        }
                        else
                        {
                            // Too small to take four corners: one side opens, a curve's before a crease's, and it joins a
                            // neighbour.
                            Index open = kInvalid;
                            for (size_t i = 0; i < ring.size(); ++i)
                                if (const Index e = m.findEdge(ring[i], ring[(i + 1) % ring.size()]); e != kInvalid && (open == kInvalid || (isCrease(open) && !isCrease(e))))
                                    open = e;
                            if (open != kInvalid)
                            {
                                if (isCrease(open))
                                    meshCrease[open] = 0;
                                else
                                    softened.insert(open);
                                splitEdges.erase(open);
                                ++forced;
                            }
                        }
                        fail("a patch has " + std::to_string(cornersHere) + " corners");
                    }
                    else if (cornersHere == 2 && 2 * attempt < lateRound && patchArea[r] < 4.0 * patchSize[r] * patchSize[r] && !holdsApex(r))
                    {
                        // A small lens fills only round two poles: early on, the traced curve along most of it goes and it
                        // joins a neighbour. A large one (a cone's side) keeps its shape.
                        int longest = -1;
                        double most = 0.0;
                        for (const auto& [ci, len] : alongCurve[r])
                            if (!lay.curves()[ci].fixed && (len > most || (len == most && ci > longest)))
                            {
                                most = len;
                                longest = ci;
                            }
                        if (longest >= 0 && std::find(drop.begin(), drop.end(), longest) == drop.end())
                            drop.push_back(longest);
                    }
                    else if ((cornersHere == 2 || cornersHere == 3) && attempt + 4 < kAttempts && std::getenv("LILA_PATCH_SPLIT_FEW_CORNERS"))
                    {
                        // A lens or a triangle fills only round poles: a corner at the middle of each side of a lens, or of a
                        // triangle's longest side, makes it four-sided.
                        std::vector<Index> ring;
                        std::vector<double> run{0.0};
                        std::vector<size_t> cornerAt;
                        for (size_t k = 0; k < loops[r].arcs.size(); ++k)
                        {
                            const auto [ai, rev] = loops[r].arcs[k];
                            std::vector<Index> pts = arcs[ai].points;
                            if (rev)
                                std::reverse(pts.begin(), pts.end());
                            for (size_t i = 0; i + 1 < pts.size(); ++i)
                            {
                                if (!ring.empty())
                                    run.push_back(run.back() + glm::distance(m.position(ring.back()), m.position(pts[i])));
                                ring.push_back(pts[i]);
                            }
                            if (loops[r].cornerAfter[k])
                                cornerAt.push_back(ring.size() % ring.size());
                        }
                        const double total = run.back() + glm::distance(m.position(ring.back()), m.position(ring.front()));
                        std::sort(cornerAt.begin(), cornerAt.end());
                        struct Side
                        {
                            double from, length;
                        };
                        std::vector<Side> sides;
                        for (size_t k = 0; k < cornerAt.size(); ++k)
                        {
                            const double a = run[cornerAt[k]], b = run[cornerAt[(k + 1) % cornerAt.size()]];
                            sides.push_back({a, b > a ? b - a : b - a + total});
                        }
                        std::sort(sides.begin(), sides.end(), [](const Side& x, const Side& y) { return x.length > y.length; });
                        const size_t add = cornersHere == 2 ? 2 : 1;
                        bool placed = false;
                        for (size_t k = 0; k < add && k < sides.size(); ++k)
                        {
                            if (sides[k].length < 2.0 * patchSize[r])
                                continue;
                            const double want = std::fmod(sides[k].from + 0.5 * sides[k].length, total);
                            const size_t i = size_t(std::lower_bound(run.begin(), run.end(), want) - run.begin()) % ring.size();
                            if (node[ring[i]] || forcedCorner.contains(ring[i]))
                                continue;
                            for (Index f : m.pointFaces(ring[i]))
                                if (region[f] == r)
                                {
                                    forcedCorner[ring[i]] = f;
                                    placed = true;
                                    break;
                                }
                        }
                        // Laid out again with the new corner, without counting as a failure.
                        reshaped = reshaped || placed;
                    }
                    else if (cornersHere > 6)
                    {
                        fail("a patch has " + std::to_string(cornersHere) + " corners");
                        if (cornersHere > 6)
                            for (size_t k = 0; k < loops[r].arcs.size() && cutFrom[r] == kInvalid; ++k)
                            {
                                const auto [ai, rev] = loops[r].arcs[k];
                                const Index end = rev ? arcs[ai].points.front() : arcs[ai].points.back();
                                if (!loops[r].cornerAfter[k])
                                    cutFrom[r] = end;
                            }
                    }
                }
            }
        }
        if (logging())
        {
            std::fprintf(stderr, "patches: %.1fs %d patches, %zu arcs, %d unusable:", seconds(), regions, arcs.size(), failed);
            for (const auto& [w, n] : reasons)
                std::fprintf(stderr, " %d %s;", n, w.c_str());
            std::fprintf(stderr, "\n");
        }
        if (attempt + 1 == attemptLimit && failed > 0 && failed <= 5 && attemptLimit < kAttempts + 10)
            ++attemptLimit;
        if (failed == 0 && reshaped)
            continue;
        // A patch no cut has made fillable is cut across along the field: from its deepest point, the shortest runs to its
        // border either way along whichever field direction crosses it in less, laid as one fixed curve.
        auto cutAcross = [&](int r) {
            std::unordered_set<Index> verts;
            for (Index f : facesOf[r])
                for (Index p : m.facePoints(f))
                    verts.insert(p);
            std::unordered_map<Index, double> depth;
            std::vector<std::pair<double, Index>> heap;
            for (Index v : verts)
                if (hardDegree[v] > 0)
                {
                    depth[v] = 0.0;
                    heap.push_back({0.0, v});
                }
            std::make_heap(heap.begin(), heap.end(), std::greater<>());
            while (!heap.empty())
            {
                std::pop_heap(heap.begin(), heap.end(), std::greater<>());
                const auto [d, x] = heap.back();
                heap.pop_back();
                if (d > depth[x])
                    continue;
                for (Index k = s.adjStart[x]; k < s.adjStart[x + 1]; ++k)
                {
                    const Index y = s.adj[k];
                    if (!verts.contains(y))
                        continue;
                    const double nd = d + glm::distance(s.pos[x], s.pos[y]);
                    if (auto it = depth.find(y); it == depth.end() || nd < it->second)
                    {
                        depth[y] = nd;
                        heap.push_back({nd, y});
                        std::push_heap(heap.begin(), heap.end(), std::greater<>());
                    }
                }
            }
            Index centre = kInvalid;
            double deepest = 0.0;
            for (const auto& [v, d] : depth)
                if (d > deepest)
                {
                    deepest = d;
                    centre = v;
                }
            if (centre == kInvalid || centre >= nv || deepest < 0.5 * size[centre])
                return 0;
            auto triOf = [&](Index v) {
                for (Index t : lay.around()[v])
                    if (region[t] == r)
                        return t;
                return kInvalid;
            };
            const Index t0 = triOf(centre);
            if (t0 == kInvalid)
                return 0;
            const glm::dvec3 n0 = s.triNormal[t0];
            glm::dvec3 any = std::abs(n0.x) < 0.9 ? glm::dvec3(1, 0, 0) : glm::dvec3(0, 1, 0);
            any = glm::normalize(any - n0 * glm::dot(any, n0));
            const glm::dvec3 u = field.along(t0, any), w = glm::cross(n0, u);
            // Out from the centre to the border, heading along dir and following the field's nearest direction.
            auto runTo = [&](const glm::dvec3& dir) {
                std::unordered_map<Index, double> cost{{centre, 0.0}};
                std::unordered_map<Index, Index> parent;
                std::vector<std::pair<double, Index>> h{{0.0, centre}};
                while (!h.empty())
                {
                    std::pop_heap(h.begin(), h.end(), std::greater<>());
                    const auto [d, x] = h.back();
                    h.pop_back();
                    if (d > cost[x])
                        continue;
                    if (x != centre && hardDegree[x] > 0)
                    {
                        std::vector<Index> path{x};
                        while (path.back() != centre)
                            path.push_back(parent[path.back()]);
                        std::reverse(path.begin(), path.end());
                        return std::make_pair(d, path);
                    }
                    const Index tx = triOf(x);
                    for (Index k = s.adjStart[x]; k < s.adjStart[x + 1]; ++k)
                    {
                        const Index y = s.adj[k];
                        if (!verts.contains(y) || isHard(m.findEdge(x, y)))
                            continue;
                        const glm::dvec3 e = s.pos[y] - s.pos[x];
                        const double len = glm::length(e);
                        if (len <= 0.0)
                            continue;
                        const glm::dvec3 a = tx != kInvalid ? field.along(tx, dir) : dir;
                        const double along = glm::dot(e / len, a);
                        const double nd = d + len * (1.0 + 4.0 * (1.0 - std::abs(along)) + (along < 0.0 ? 4.0 : 0.0));
                        if (auto it = cost.find(y); it == cost.end() || nd < it->second)
                        {
                            cost[y] = nd;
                            parent[y] = x;
                            h.push_back({nd, y});
                            std::push_heap(h.begin(), h.end(), std::greater<>());
                        }
                    }
                }
                return std::make_pair(std::numeric_limits<double>::max(), std::vector<Index>{});
            };
            std::vector<Index> best;
            double bestCost = std::numeric_limits<double>::max();
            for (const glm::dvec3& axis : {u, w})
            {
                const auto [ca, a] = runTo(axis);
                const auto [cb, b] = runTo(-axis);
                if (a.size() < 2 || b.size() < 2 || ca + cb >= bestCost)
                    continue;
                bestCost = ca + cb;
                best.assign(a.rbegin(), a.rend());
                best.insert(best.end(), b.begin() + 1, b.end());
            }
            if (best.size() < 3)
                return 0;
            lay.addFixed(best, source++, 1e6 * (attempt + 1));
            for (size_t k = 0; k + 1 < best.size(); ++k)
                softened.erase(m.findEdge(best[k], best[k + 1]));
            if (logging())
                std::fprintf(stderr, "patches: cut a stubborn patch of %zu faces across along the field\n", facesOf[r].size());
            return 1;
        };
        if (failed == 0 && (drop.empty() || 2 * attempt >= kAttempts))
        {
            // Large patches fill with rows bent to their corners rather than along the field: once the layout is valid,
            // each large and broad one (a long strip needs no cut across) is cut across along the field, a few rounds.
            if (refineRounds < 3 && !std::getenv("LILA_PATCH_NO_REFINE"))
            {
                int cutNow = 0;
                for (int r = 0; r < regions; ++r)
                    if (patchArea[r] > 64.0 * patchSize[r] * patchSize[r] && 2.0 * patchArea[r] / std::max(perimeter[r], 1e-300) > 3.0 * patchSize[r] &&
                        !holdsApex(r))
                        cutNow += cutAcross(r);
                if (cutNow > 0)
                {
                    ++refineRounds;
                    attemptLimit = std::max(attemptLimit, attempt + 6);
                    if (logging())
                        std::fprintf(stderr, "patches: %d large patches cut across\n", cutNow);
                    settle();
                    continue;
                }
            }
            break;
        }
        if (!drop.empty() && attempt + 1 < kAttempts)
        {
            std::sort(drop.begin(), drop.end());
            drop.erase(std::unique(drop.begin(), drop.end()), drop.end());
            for (int c : drop)
                lay.remove(c);
            if (logging())
                std::fprintf(stderr, "patches: %zu curves dropped beside slivers\n", drop.size());
            if (failed == 0)
            {
                settle();
                continue;
            }
        }
        if (attempt + 1 == attemptLimit && std::getenv("LILA_PATCH_PARTIAL"))
        {
            skip.assign(regions, 0);
            for (int r : badRegions)
                skip[r] = 1;
            break;
        }
        if (attempt + 1 == attemptLimit)
        {
            out.error = std::to_string(failed) + " of " + std::to_string(regions) + " patches can't be filled: " + why;
            return out;
        }
        // Each unusable patch gets a cut into it: from a corner turning inwards, else from a flat junction when it has
        // too many corners, else from its border point farthest from its curves and corners.
        int cuts = 0;
        const double late = 1e6 * (attempt + 1);
        // The crease run through edge e, both ways to where it ends or branches: open when an end is loose, and its length.
        auto creaseRun = [&](Index e0, std::vector<Index>* edges) {
            bool open = false;
            double length = 0.0;
            for (int side = 0; side < 2; ++side)
            {
                Index at = m.edgePoint(e0, side), from = m.edgePoint(e0, 1 - side);
                for (int guard = 0; guard < 100000; ++guard)
                {
                    int degree = 0;
                    Index next = kInvalid;
                    for (Index k2 = s.adjStart[at]; k2 < s.adjStart[at + 1]; ++k2)
                        if (isCrease(m.findEdge(at, s.adj[k2])))
                        {
                            ++degree;
                            if (s.adj[k2] != from)
                                next = s.adj[k2];
                        }
                    if (degree == 1)
                        open = true;
                    if (degree != 2 || next == kInvalid || next == m.edgePoint(e0, 1 - side))
                        break;
                    const Index e = m.findEdge(at, next);
                    if (e == e0)
                        break;
                    length += glm::distance(m.position(at), m.position(next));
                    if (edges)
                        edges->push_back(e);
                    from = at;
                    at = next;
                }
            }
            return std::make_pair(open, length + glm::distance(m.position(m.edgePoint(e0, 0)), m.position(m.edgePoint(e0, 1))));
        };
        // A crease or curve that ends in the open is carried on straight along the field until it meets something.
        std::unordered_set<int> continued;
        for (Index v = 0; v < nv; ++v)
        {
            if (hardDegree[v] != 1 || s.onBoundary[v])
                continue;
            Index prev = kInvalid;
            for (Index k2 = s.adjStart[v]; k2 < s.adjStart[v + 1]; ++k2)
                if (isHard(m.findEdge(v, s.adj[k2])))
                    prev = s.adj[k2];
            if (prev == kInvalid)
                continue;
            const glm::dvec3 ahead = glm::normalize(s.pos[v] - s.pos[prev]);
            const Index t0 = fanTriangleToward(s, lay.around(), v, ahead);
            if (t0 == kInvalid)
                continue;
            const Index t = fanTriangleToward(s, lay.around(), v, field.along(t0, ahead));
            if (t == kInvalid)
                continue;
            if (extended.contains(v) && isCrease(m.findEdge(v, prev)))
            {
                // A short crease that ends in the open and couldn't be carried on stops being a patch border.
                std::vector<Index> run{m.findEdge(v, prev)};
                const auto [open, length] = creaseRun(run.front(), &run);
                if (open && length < 3.0 * size[v])
                {
                    for (Index e : run)
                        meshCrease[e] = 0;
                    ++cuts;
                    continue;
                }
            }
            if (!extended.insert(v).second)
            {
                // Carried on once already and still hanging: the curve it ends goes instead.
                const auto it = edgeIndex.find(edgeKey(v, prev));
                if (it != edgeIndex.end() && lay.curveOfEdge()[it->second] >= 0)
                    drop.push_back(lay.curveOfEdge()[it->second]);
                continue;
            }
            lay.add(lay.trace(s.pos[v], t, field.along(t0, ahead), v, source++, 0.5 * size[v], late));
            ++cuts;
            for (Index f : m.pointFaces(v))
                continued.insert(region[f]);
        }
        // Late on, slits that cuts and carrying on haven't cleared: a crease with one patch on both sides bounds nothing
        // and stops being a border, a curve there goes.
        if (attempt >= lateRound)
            for (Index e : slitEdges)
            {
                if (isCrease(e) && (4 * attempt >= 3 * kAttempts || creaseRun(e, nullptr).first))
                {
                    meshCrease[e] = 0;
                    ++cuts;
                }
                else if (!isCrease(e))
                {
                    // A curve with one patch on both sides bounds nothing: a traced one goes (it is laid again on other
                    // edges each round), a fixed cut's stretch stops being a border.
                    const auto it = edgeIndex.find(edgeKey(m.edgePoint(e, 0), m.edgePoint(e, 1)));
                    const int ci = it == edgeIndex.end() ? -1 : lay.curveOfEdge()[it->second];
                    if (ci >= 0 && !lay.curves()[ci].fixed)
                        drop.push_back(ci);
                    else
                        softened.insert(e);
                    ++cuts;
                }
            }
        for (int c : drop)
            lay.remove(c);
        // A patch with several border loops: shortest runs inside it join the loops in a cycle (each to the next and
        // the last back to the first, no two runs touching), which leaves it in pieces that are discs.
        auto cutRing = [&](int r) {
            std::unordered_set<Index> verts;
            for (Index f : facesOf[r])
                    for (Index p : m.facePoints(f))
                        verts.insert(p);
            // Border points of the patch, grouped into loops along its hard edges.
            std::unordered_map<Index, int> loopOf;
            int nloops = 0;
            for (Index v : verts)
            {
                if (loopOf.contains(v) || hardDegree[v] == 0)
                    continue;
                std::vector<Index> stack{v};
                loopOf[v] = nloops;
                while (!stack.empty())
                {
                    const Index x = stack.back();
                    stack.pop_back();
                    for (Index k = s.adjStart[x]; k < s.adjStart[x + 1]; ++k)
                    {
                        const Index y = s.adj[k];
                        if (verts.contains(y) && !loopOf.contains(y) && isHard(m.findEdge(x, y)))
                        {
                            loopOf[y] = nloops;
                            stack.push_back(y);
                        }
                    }
                }
                ++nloops;
            }
            if (nloops < 2)
                return 0;
            std::vector<std::vector<Index>> runs;
            for (int clear = 1; clear >= 0 && int(runs.size()) < nloops; --clear)
            {
            runs.clear();
            std::unordered_set<Index> blocked;
            for (int a = 0; a < nloops; ++a)
            {
                const int b = (a + 1) % nloops;
                std::unordered_map<Index, double> dist;
                std::unordered_map<Index, Index> parent;
                std::vector<std::pair<double, Index>> heap;
                for (const auto& [v, l] : loopOf)
                    if (l == a && !blocked.contains(v))
                    {
                        dist[v] = 0.0;
                        heap.push_back({0.0, v});
                    }
                std::make_heap(heap.begin(), heap.end(), std::greater<>());
                Index reached = kInvalid;
                while (!heap.empty())
                {
                    std::pop_heap(heap.begin(), heap.end(), std::greater<>());
                    const auto [d, x] = heap.back();
                    heap.pop_back();
                    if (d > dist[x])
                        continue;
                    if (const auto it = loopOf.find(x); it != loopOf.end() && it->second == b && !blocked.contains(x))
                    {
                        reached = x;
                        break;
                    }
                    for (Index k = s.adjStart[x]; k < s.adjStart[x + 1]; ++k)
                    {
                        const Index y = s.adj[k];
                        if (!verts.contains(y) || blocked.contains(y) || isHard(m.findEdge(x, y)))
                            continue;
                        // Through the patch, not along its border.
                        if (loopOf.contains(y) && loopOf[y] != b)
                            continue;
                        const double nd = d + glm::distance(s.pos[x], s.pos[y]);
                        if (auto it = dist.find(y); it == dist.end() || nd < it->second)
                        {
                            dist[y] = nd;
                            parent[y] = x;
                            heap.push_back({nd, y});
                            std::push_heap(heap.begin(), heap.end(), std::greater<>());
                        }
                    }
                }
                if (reached == kInvalid)
                    break;
                std::vector<Index> run;
                for (Index x = reached; ; x = parent[x])
                {
                    run.push_back(x);
                    if (!parent.contains(x))
                        break;
                }
                std::reverse(run.begin(), run.end());
                if (run.size() < 2)
                    break;
                // Keep the next run clear of this one: by a quad when there is room, else just off it.
                {
                    std::unordered_map<Index, double> near;
                    std::vector<std::pair<double, Index>> h2;
                    for (Index x : run)
                    {
                        near[x] = 0.0;
                        h2.push_back({0.0, x});
                    }
                    std::make_heap(h2.begin(), h2.end(), std::greater<>());
                    while (!h2.empty())
                    {
                        std::pop_heap(h2.begin(), h2.end(), std::greater<>());
                        const auto [d, x] = h2.back();
                        h2.pop_back();
                        if (d > near[x])
                            continue;
                        blocked.insert(x);
                        const double limit = clear ? size[x] : 0.0;
                        for (Index k = s.adjStart[x]; k < s.adjStart[x + 1]; ++k)
                        {
                            const Index y = s.adj[k];
                            const double nd = d + glm::distance(s.pos[x], s.pos[y]);
                            if (!verts.contains(y) || nd > limit)
                                continue;
                            if (auto it = near.find(y); it == near.end() || nd < it->second)
                            {
                                near[y] = nd;
                                h2.push_back({nd, y});
                                std::push_heap(h2.begin(), h2.end(), std::greater<>());
                            }
                        }
                    }
                }
                runs.push_back(std::move(run));
            }
            }
            // All runs or none: fewer leave the patch with a slit.
            if (int(runs.size()) < nloops)
                return 0;
            for (const auto& run : runs)
            {
                lay.addFixed(run, source++, late);
                for (size_t k = 0; k + 1 < run.size(); ++k)
                    softened.erase(m.findEdge(run[k], run[k + 1]));
            }
            return int(runs.size());
        };
        // A patch no cut has made fillable (a handle over a rim, a ring the cuts can't cross) is split into pieces grown
        // from points spread over it, each piece's faces nearest its own point; borders between pieces are new borders.
        auto splitPatch = [&](int r) {
            std::vector<Index> faces;
            for (Index f : facesOf[r])
                    faces.push_back(f);
            if (faces.size() < 8)
                return 0;
            auto centre = [&](Index f) { return (s.pos[s.tris[f][0]] + s.pos[s.tris[f][1]] + s.pos[s.tris[f][2]]) / 3.0; };
            double area = 0.0, z = 0.0;
            for (Index f : faces)
            {
                area += s.triArea[f];
                z += (size[s.tris[f][0]] + size[s.tris[f][1]] + size[s.tris[f][2]]) / 3.0;
            }
            z /= double(faces.size());
            const int pieces = std::clamp(int(std::ceil(area / (9.0 * z * z))), 3, 12);
            std::unordered_map<Index, double> dist;
            std::unordered_map<Index, int> label;
            std::vector<Index> seeds{faces.front()};
            auto grow = [&]() {
                dist.clear();
                label.clear();
                std::vector<std::pair<double, Index>> heap;
                for (size_t k = 0; k < seeds.size(); ++k)
                {
                    dist[seeds[k]] = 0.0;
                    label[seeds[k]] = int(k);
                    heap.push_back({0.0, seeds[k]});
                }
                std::make_heap(heap.begin(), heap.end(), std::greater<>());
                while (!heap.empty())
                {
                    std::pop_heap(heap.begin(), heap.end(), std::greater<>());
                    const auto [d, f] = heap.back();
                    heap.pop_back();
                    if (d > dist[f])
                        continue;
                    for (Index c2 : m.faceCorners(f))
                    {
                        const Index e = m.cornerEdge(c2);
                        if (isHard(e))
                            continue;
                        const Index g = m.oppositeFace(e, f);
                        if (g == kInvalid || region[g] != r)
                            continue;
                        const double nd = d + glm::distance(centre(f), centre(g));
                        if (auto it = dist.find(g); it == dist.end() || nd < it->second)
                        {
                            dist[g] = nd;
                            label[g] = label[f];
                            heap.push_back({nd, g});
                            std::push_heap(heap.begin(), heap.end(), std::greater<>());
                        }
                    }
                }
            };
            grow();
            while (int(seeds.size()) < pieces)
            {
                Index far = kInvalid;
                double best = -1.0;
                for (const auto& [f, d] : dist)
                    if (d > best)
                    {
                        best = d;
                        far = f;
                    }
                if (far == kInvalid || best <= 0.0)
                    break;
                seeds.push_back(far);
                grow();
            }
            int made = 0;
            for (Index f : faces)
                for (Index c2 : m.faceCorners(f))
                {
                    const Index e = m.cornerEdge(c2);
                    const Index g = m.oppositeFace(e, f);
                    if (g != kInvalid && region[g] == r && !isHard(e) && label.contains(f) && label.contains(g) && label[f] != label[g])
                    {
                        splitEdges.insert(e);
                        softened.erase(e);
                        ++made;
                    }
                }
            if (logging())
                std::fprintf(stderr, "patches: split a stubborn patch of %zu faces into %zu pieces\n", faces.size(), seeds.size());
            return made > 0 ? 1 : 0;
        };
        for (int r : badRegions)
        {
            if (attempt >= lateRound)
            {
                const int made = (!std::getenv("LILA_PATCH_VORONOI") && !notDisc[r] && attempt < kAttempts - 3 ? cutAcross(r) : 0) || splitPatch(r) ? 1 : 0;
                cuts += made;
                if (made > 0)
                    continue;
                // Too small to split: its curve borders let go (and late on its crease borders), so it joins a neighbour.
                if (facesOf[r].size() < 8)
                {
                    int opened = 0;
                    for (Index f : facesOf[r])
                        for (Index c2 : m.faceCorners(f))
                        {
                            const Index e = m.cornerEdge(c2);
                            if (!isHard(e) || m.isBoundaryEdge(e))
                                continue;
                            if (!isCrease(e))
                            {
                                softened.insert(e);
                                splitEdges.erase(e);
                                ++opened;
                            }
                            else if (4 * attempt >= 3 * kAttempts)
                            {
                                meshCrease[e] = 0;
                                ++opened;
                            }
                        }
                    if (opened > 0)
                    {
                        ++cuts;
                        continue;
                    }
                }
            }
            long euler = 0;
            {
                std::unordered_set<Index> vs, es;
                for (Index f : facesOf[r])
                    {
                        ++euler;
                        for (Index c2 : m.faceCorners(f))
                        {
                            vs.insert(m.cornerPoint(c2));
                            es.insert(m.cornerEdge(c2));
                        }
                    }
                euler += long(vs.size()) - long(es.size());
            }
            if (notDisc[r] || euler <= 0)
            {
                const int made = cutRing(r);
                cuts += made;
                if (made > 0)
                    continue;
            }
            if (continued.contains(r))
                continue;
            if (cornered[r] || sliver[r])
                continue;
            // From a corner turning inwards or a flat junction, else from the border point farthest from the layout.
            std::vector<Index> starts;
            if (cutFrom[r] != kInvalid)
                starts.push_back(cutFrom[r]);
            else
            {
                std::unordered_set<Index> verts;
                for (Index f : facesOf[r])
                        for (Index p : m.facePoints(f))
                            verts.insert(p);
                for (int pick = 0; pick < 1; ++pick)
                {
                    std::unordered_map<Index, double> dist;
                    std::vector<std::pair<double, Index>> heap;
                    for (Index v : verts)
                    {
                        bool seed = node[v] != 0 || std::find(starts.begin(), starts.end(), v) != starts.end();
                        for (Index k = s.adjStart[v]; k < s.adjStart[v + 1] && !seed; ++k)
                            seed = lay.pathEdges()[s.adjEdge[k]] != 0;
                        if (seed)
                        {
                            dist[v] = 0.0;
                            heap.push_back({0.0, v});
                        }
                    }
                    if (heap.empty())
                        for (Index v : verts)
                            if (s.feature[v] != FeatureKind::None)
                            {
                                dist[v] = 0.0;
                                heap.push_back({0.0, v});
                                break;
                            }
                    std::make_heap(heap.begin(), heap.end(), std::greater<>());
                    while (!heap.empty())
                    {
                        std::pop_heap(heap.begin(), heap.end(), std::greater<>());
                        const auto [d, v] = heap.back();
                        heap.pop_back();
                        if (d > dist[v])
                            continue;
                        for (Index k = s.adjStart[v]; k < s.adjStart[v + 1]; ++k)
                        {
                            const Index u = s.adj[k];
                            if (!verts.contains(u))
                                continue;
                            const double nd = d + glm::distance(s.pos[u], s.pos[v]);
                            if (auto it = dist.find(u); it == dist.end() || nd < it->second)
                            {
                                dist[u] = nd;
                                heap.push_back({nd, u});
                                std::push_heap(heap.begin(), heap.end(), std::greater<>());
                            }
                        }
                    }
                    double far = -1.0;
                    Index best = kInvalid;
                    for (const auto& [v, d] : dist)
                        if (s.feature[v] == FeatureKind::Line && d > far)
                        {
                            far = d;
                            best = v;
                        }
                    if (best != kInvalid)
                        starts.push_back(best);
                }
            }
            for (const Index start : starts)
            {
                glm::dvec3 inward(0.0);
                for (Index t : lay.around()[start])
                    if (region[t] == r)
                        inward += glm::normalize((s.pos[s.tris[t][0]] + s.pos[s.tris[t][1]] + s.pos[s.tris[t][2]]) / 3.0 - s.pos[start]);
                if (glm::length(inward) <= 0.0)
                    continue;
                inward = glm::normalize(inward);
                const Index t0 = fanTriangleToward(s, lay.around(), start, inward);
                if (t0 == kInvalid || region[t0] != r)
                    continue;
                const glm::dvec3 d = field.along(t0, inward);
                const Index t = fanTriangleToward(s, lay.around(), start, d);
                if (t == kInvalid)
                    continue;
                lay.add(lay.trace(s.pos[start], t, d, start, source++, 0.5 * size[start], late));
                ++cuts;
            }
        }
        if (cuts == 0 && forced == 0 && drop.empty())
        {
            // Nothing early on can mend it: straight on to the late rounds' fallbacks (cuts across, splits).
            if (attempt + 1 < lateRound)
            {
                attempt = lateRound - 1;
                continue;
            }
            out.error = std::to_string(failed) + " of " + std::to_string(regions) + " patches can't be filled: " + why;
            return out;
        }
        settle();
        if (logging())
        {
            std::fprintf(stderr, "patches: %d cuts\n", cuts);
        }
    }

    std::vector<glm::dvec3> points;
    std::vector<std::vector<Index>> faces;
    std::vector<std::pair<Index, Index>> creasePairs;
    // Counts, points along the arcs and patch fills, for quads scale times the size asked for.
    auto build = [&](double scale) -> bool {
        // Edge counts: as near each arc's length over the quad size as they can be with every arc at least one edge,
        // every four-sided patch's opposite sides matching and every other patch's total even.
        {
            const size_t na = arcs.size();
            std::vector<std::vector<int>> regionsOfArc(na);
            for (int r = 0; r < regions; ++r)
                for (const auto& [a, rev] : loops[r].arcs)
                    regionsOfArc[a].push_back(r);
            CountProblem problem;
            const double perTurn = std::getenv("LILA_PATCH_TURN") ? std::atof(std::getenv("LILA_PATCH_TURN")) : 24.0;
            problem.target.resize(na);
            problem.least.assign(na, 0.0);
            for (size_t a = 0; a < na; ++a)
            {
                double mean = 0.0;
                for (Index p : arcs[a].points)
                    mean += p < nv ? size[p] : in.h0;
                mean /= double(arcs[a].points.size());
                double t = std::max(1.0, arcs[a].length / std::max(scale * mean, 1e-12));
                // A curved run keeps its shape: an edge for every 24 degrees it turns, so a hole stays round at any size.
                double turning = 0.0;
                const auto& at = arcs[a].at;
                for (size_t k = 1; k + 1 < at.size(); ++k)
                {
                    const glm::dvec3 u = at[k] - at[k - 1], w = at[k + 1] - at[k];
                    if (glm::length(u) > 0.0 && glm::length(w) > 0.0)
                        turning += std::acos(std::clamp(glm::dot(glm::normalize(u), glm::normalize(w)), -1.0, 1.0));
                }
                // ... but no edge shorter than a third of a quad: a hole much smaller than a quad needn't take ten.
                const double byTurn = std::min(std::floor(turning / glm::radians(perTurn) + 0.5), arcs[a].length / std::max(scale * mean / 3.0, 1e-12));
                problem.target[a] = std::max(t, byTurn);
                problem.least[a] = byTurn;
            }
            // Each patch's sides: arcs between its corners, the loop's last run joined to its first when the loop
            // starts at a node that isn't a corner.
            std::vector<int> quadOf(regions, -1);
            std::vector<std::unordered_map<int, int>> sideOf(regions); // arc -> side index, four-sided patches
            for (int r = 0; r < regions; ++r)
            {
                if ((!skip.empty() && skip[r]) || loops[r].arcs.empty())
                    continue;
                std::vector<std::vector<int>> sides(1);
                for (size_t k = 0; k < loops[r].arcs.size(); ++k)
                {
                    sides.back().push_back(loops[r].arcs[k].first);
                    if (loops[r].cornerAfter[k] && k + 1 < loops[r].arcs.size())
                        sides.emplace_back();
                }
                if (!loops[r].cornerAfter.back() && sides.size() > 1)
                {
                    sides.front().insert(sides.front().end(), sides.back().begin(), sides.back().end());
                    sides.pop_back();
                }
                if (sides.size() == 4)
                {
                    quadOf[r] = int(problem.quads.size());
                    problem.quads.push_back({sides[0], sides[1], sides[2], sides[3]});
                    problem.quadRegion.push_back(r);
                    for (int k = 0; k < 4; ++k)
                        for (int a : sides[k])
                            sideOf[r][a] = k;
                }
                else
                {
                    std::vector<int> all;
                    for (const auto& side : sides)
                        all.insert(all.end(), side.begin(), side.end());
                    problem.loose.push_back(std::move(all));
                    if (sides.size() == 2 || sides.size() == 3 || sides.size() == 5 || sides.size() == 6)
                        problem.stars.push_back(sides);
                    problem.looseRegion.push_back(r);
                }
            }
            std::vector<int> relaxedQuads;
            const std::vector<int> counts = solveCounts(problem, relaxedQuads);
            if (logging())
            {
                std::map<int, int> byCorners;
                for (int r = 0; r < regions; ++r)
                    if (skip.empty() || !skip[r])
                        ++byCorners[int(std::count(loops[r].cornerAfter.begin(), loops[r].cornerAfter.end(), uint8_t(1)))];
                std::fprintf(stderr, "patches: corners per patch:");
                for (const auto& [c, k] : byCorners)
                    std::fprintf(stderr, " %d:%d", c, k);
                std::fprintf(stderr, "\n");
            }
            if (logging())
                std::fprintf(stderr, "patches: counts for %zu arcs, %zu four-sided patches (%zu couldn't match their sides), %zu others\n", na,
                             problem.quads.size(), relaxedQuads.size(), problem.loose.size());
            for (size_t a = 0; a < na; ++a)
                arcs[a].count = std::max(1, counts[a]);
            std::vector<uint8_t> tight(regions, 0);
            for (int r = 0; r < regions; ++r)
                tight[r] = quadOf[r] >= 0;
            for (int q : relaxedQuads)
                tight[problem.quadRegion[q]] = 0;
            std::vector<int> total(regions, 0);
            for (int r = 0; r < regions; ++r)
                for (const auto& [a, rev] : loops[r].arcs)
                    total[r] += arcs[a].count;
            // A patch needs four edges round it at least: two more on its longest arc keeps every parity.
            for (int r = 0; r < regions; ++r)
                while ((skip.empty() || !skip[r]) && !tight[r] && !loops[r].arcs.empty() && total[r] < 4)
                {
                    int longest = loops[r].arcs.front().first;
                    for (const auto& [a, rev] : loops[r].arcs)
                        if (arcs[a].length > arcs[longest].length)
                            longest = a;
                    arcs[longest].count += 2;
                    for (int o : regionsOfArc[longest])
                        total[o] += 2;
                }
            // Odd patches in pairs: a walk from each to the nearest other odd one, one more edge on every arc it crosses.
            // It crosses a four-sided patch only from a side to the opposite one, so that patch's sides stay equal.
            auto odd = [&](int r) { return (skip.empty() || !skip[r]) && !tight[r] && total[r] % 2 == 1; };
            // When no such walk reaches another odd patch, one may cross a four-sided patch between any two sides: its
            // total stays even, its sides no longer match.
            for (int strict = 1; strict >= 0; --strict)
            for (int r0 = 0; r0 < regions; ++r0)
            {
                if (!odd(r0))
                    continue;
                // Search over arcs: entering arc a into patch r.
                std::map<std::pair<int, int>, std::pair<int, int>> parent; // (arc, patch entered) -> previous
                std::vector<std::pair<int, int>> queue;
                // An arc on the mesh's border has no patch beyond it: a walk may end there (-2).
                auto across = [&](int arc) {
                    std::vector<int> o = regionsOfArc[arc];
                    if (o.size() == 1)
                        o.push_back(-2);
                    return o;
                };
                for (const auto& [a, rev] : loops[r0].arcs)
                    for (int o : across(a))
                        if (o != r0 && !parent.contains({a, o}))
                        {
                            parent[{a, o}] = {-1, r0};
                            queue.push_back({a, o});
                        }
                std::pair<int, int> found{-1, -1};
                for (size_t head = 0; head < queue.size() && found.first < 0; ++head)
                {
                    const auto [a, r] = queue[head];
                    if (r == -2)
                    {
                        found = {a, r};
                        break;
                    }
                    if (skip.size() && skip[r])
                        continue;
                    if (r != r0 && odd(r))
                    {
                        found = {a, r};
                        break;
                    }
                    for (const auto& [b, brev] : loops[r].arcs)
                    {
                        if (b == a)
                            continue;
                        if (strict && tight[r] && sideOf[r][b] != (sideOf[r][a] + 2) % 4)
                            continue;
                        for (int o : across(b))
                            if (o != r && !parent.contains({b, o}))
                            {
                                parent[{b, o}] = {a, r};
                                queue.push_back({b, o});
                            }
                    }
                }
                if (found.first < 0)
                    continue;
                for (std::pair<int, int> at = found; at.first >= 0;)
                {
                    ++arcs[at.first].count;
                    for (int o : regionsOfArc[at.first])
                        ++total[o];
                    at = parent[at];
                }
            }
            for (size_t a = 0; a < arcs.size(); ++a)
                if (arcs[a].count < 1)
                {
                    out.error = "a patch side came out with no edges";
                    return false;
                }
        }

        // Points along each arc, shared by both patches on it.
        points.clear();
        creasePairs.clear();
        std::unordered_map<Index, Index> nodePoint;
        auto pointOfNode = [&](Index p) {
            auto [it, fresh] = nodePoint.try_emplace(p, Index(points.size()));
            if (fresh)
                points.push_back(m.position(p));
            return it->second;
        };
        std::vector<std::vector<Index>> arcPoints(arcs.size());
        for (size_t a = 0; a < arcs.size(); ++a)
        {
            const Arc& arc = arcs[a];
            const std::vector<glm::dvec3>& at = arc.at;
            std::vector<double> along{0.0};
            for (size_t k = 1; k < at.size(); ++k)
                along.push_back(along.back() + glm::distance(at[k - 1], at[k]));
            arcPoints[a].push_back(pointOfNode(arc.points.front()));
            size_t seg = 0;
            for (int i = 1; i < arc.count; ++i)
            {
                const double want = along.back() * i / arc.count;
                while (seg + 2 < along.size() && along[seg + 1] < want)
                    ++seg;
                const double span = std::max(1e-300, along[seg + 1] - along[seg]);
                arcPoints[a].push_back(Index(points.size()));
                points.push_back(glm::mix(at[seg], at[seg + 1], std::clamp((want - along[seg]) / span, 0.0, 1.0)));
            }
            arcPoints[a].push_back(pointOfNode(arc.points.back()));
            if (arc.crease)
                for (size_t k = 0; k + 1 < arcPoints[a].size(); ++k)
                    creasePairs.push_back({arcPoints[a][k], arcPoints[a][k + 1]});
        }

        // A four-sided patch whose opposite sides match is filled on its own triangles: they are laid flat onto a
        // rectangle a by b quads (a Tutte embedding, which can't fold with a convex border), the grid is placed there and
        // carried back. A 3D fill would cut across a patch that bends round a rounded edge.
        // Any other patch is laid flat onto a circle instead, its border points spaced round it by their place, filled
        // there by its pattern and carried back the same way.
        auto gridFill = [&](int r, const std::vector<Index>& ids, const PatchBoundary& b) -> std::optional<PatchResult> {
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
            for (Index f : facesOf[r])
                {
                    tris.push_back(f);
                    for (Index q : m.facePoints(f))
                        if (local.emplace(q, int(pointsOf.size())).second)
                            pointsOf.push_back(q);
                }
            const int np = int(pointsOf.size());
            std::vector<glm::dvec2> uv(np, glm::dvec2(0.0));
            std::vector<uint8_t> onBorder(np, 0);
            // Border points along each arc, placed between the grid places of the arc's ends by length along it.
            int at = 0;
            for (size_t k = 0; k < loops[r].arcs.size(); ++k)
            {
                const auto [ai, rev] = loops[r].arcs[k];
                const Arc& arc = arcs[ai];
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
                    const std::vector<Index> q = m.facePoints(f);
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
                const std::vector<Index> q = m.facePoints(tris[t]);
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
                    const std::vector<Index> q = m.facePoints(tris[t]);
                    if (q.size() != 3)
                        continue;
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
                        best = w0 * m.position(q[0]) + w1 * m.position(q[1]) + w2 * m.position(q[2]);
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
                res.positions.push_back(points[id]);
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
                    if (in.bvh->closestPoint(p, hit))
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
                    if (in.bvh->closestPoint(p, hit))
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
        };
        faces.clear();
        int unfilled = 0;
        std::string fillWhy;
        for (int r = 0; r < regions; ++r)
        {
            if (!skip.empty() && skip[r])
                continue;
            PatchBoundary b;
            std::vector<Index> ids;
            for (size_t k = 0; k < loops[r].arcs.size(); ++k)
            {
                const auto [a, rev] = loops[r].arcs[k];
                std::vector<Index> pts = arcPoints[a];
                if (rev)
                    std::reverse(pts.begin(), pts.end());
                pts.pop_back();
                ids.insert(ids.end(), pts.begin(), pts.end());
                if (loops[r].cornerAfter[k])
                    b.corners.push_back(k + 1 < loops[r].arcs.size() ? int(ids.size()) : 0);
            }
            std::sort(b.corners.begin(), b.corners.end());
            for (Index id : ids)
                b.points.push_back(points[id]);
            PatchOptions po;
            std::optional<PatchResult> grid = std::getenv("LILA_PATCH_NO_GRID") ? std::nullopt : gridFill(r, ids, b);
            PatchResult res = grid ? std::move(*grid) : fillPatch(b, po, in.bvh);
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
                    map[i] = Index(points.size());
                    points.push_back(res.positions[i]);
                }
            }
            for (const auto& f : res.faces)
            {
                std::vector<Index> g;
                for (Index v : f)
                    g.push_back(map[v]);
                faces.push_back(std::move(g));
            }
        }
        if (logging())
            std::fprintf(stderr, "patches: %zu faces, %d patches not filled (%s)\n", faces.size(), unfilled, fillWhy.c_str());
        if (unfilled > 0 && !std::getenv("LILA_PATCH_PARTIAL"))
        {
            out.error = std::to_string(unfilled) + " of " + std::to_string(regions) + " patches couldn't be filled: " + fillWhy;
            return false;
        }
        return true;
    };
    const double scale = 1.0;
    if (!build(scale))
        return out;
    // The face count off the one asked for: the sizes scaled by the root of the miss and the counts laid again, a few
    // times, keeping the closest.
    if (in.targetFaces > 0)
    {
        double scaleNow = scale;
        for (int round = 0; round < 3; ++round)
        {
            const double ratio = double(faces.size()) / double(in.targetFaces);
            if (ratio <= 1.1 && ratio >= 0.9)
                break;
            const std::vector<glm::dvec3> keepPoints = points;
            const std::vector<std::vector<Index>> keepFaces = faces;
            const std::vector<std::pair<Index, Index>> keepPairs = creasePairs;
            const double next = scaleNow * std::sqrt(ratio);
            const bool built = build(next);
            const double nextRatio = double(faces.size()) / double(in.targetFaces);
            if (logging())
                std::fprintf(stderr, "patches: %.2f of the faces asked for, sizes scaled by %.2f: %zu faces\n", ratio, next, faces.size());
            if (!built || std::abs(std::log(nextRatio)) >= std::abs(std::log(ratio)))
            {
                points = keepPoints;
                faces = keepFaces;
                creasePairs = keepPairs;
                out.error.clear();
                break;
            }
            scaleNow = next;
        }
    }
    std::vector<Index> sizes, idx;
    for (const auto& f : faces)
    {
        sizes.push_back(Index(f.size()));
        idx.insert(idx.end(), f.begin(), f.end());
    }
    out.mesh = geo::Mesh::fromPolygons(points, sizes, idx);
    {
        std::span<bool> hardOut = out.mesh.edgeAttrs().getOrAdd<bool>(geo::attr::kHard);
        for (const auto& [a, b] : creasePairs)
            if (const Index e = out.mesh.findEdge(a, b); e != kInvalid)
                hardOut[e] = true;
    }
    out.mesh.compact();
    // The whole mesh evened out on the source, points on creases sliding along them: patch fills are relaxed one by one,
    // so rows bend where patches meet.
    if (!std::getenv("LILA_PATCH_NO_RELAX"))
    {
        RelaxOptions ro;
        ro.iterations = 20;
        ro.sharpAngle = -1.0;
        ro.hardEdgesAreCreases = false;
        // Points on creases were laid on the source's own creases: they stay.
        ro.pinned.assign(out.mesh.pointCapacity(), 0);
        if (const auto h = out.mesh.edgeAttrs().get<bool>(geo::attr::kHard); !h.empty())
            for (Index e = 0; e < out.mesh.edgeCapacity(); ++e)
                if (out.mesh.edgeValid(e) && h[e])
                {
                    ro.pinned[out.mesh.edgePoint(e, 0)] = 1;
                    ro.pinned[out.mesh.edgePoint(e, 1)] = 1;
                }
        relaxMesh(out.mesh, in.bvh, ro);
    }
    out.patches = regions;
    return out;
}
} // namespace lila::retopo::detail
