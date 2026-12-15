#include "splat/SplatCollision.h"

#include "core/Log.h"
#include "core/Profile.h"
#include "core/Progress.h"
#include "geo/Mesh.h"
#include "ops/Command.h"
#include "scene/Georef.h"
#include "scene/Graph.h"
#include "scene/MeshNodes.h"
#include "splat/SplatNode.h"

#include <glm/gtx/component_wise.hpp>

#include <algorithm>
#include <map>
#include <numeric>
#include <unordered_map>
#include <unordered_set>

namespace lila::splat
{
using scene::Graph;
using scene::Node;
using scene::NodeId;
using scene::Transform;

namespace
{
uint64_t keyOf(const glm::ivec3& c)
{
    constexpr int bias = 1 << 20;
    return (uint64_t(uint32_t(c.x + bias) & 0x1fffff) << 42) | (uint64_t(uint32_t(c.y + bias) & 0x1fffff) << 21) |
           uint64_t(uint32_t(c.z + bias) & 0x1fffff);
}

struct Voxel
{
    float weight = 0.0f;
    float flatWeight = 0.0f;
    glm::vec3 axisWeight{0.0f}; // flat splats' squared normal components, summed
    glm::dvec3 positionSum{0.0};
    int8_t axis = -1;           // the axis its surface faces along, -1 when it has no clear one
    bool explained = false;     // inside a wall, floor or ceiling box
};

using VoxelMap = std::unordered_map<uint64_t, Voxel>;

struct Grid2
{
    int w = 0, h = 0;
    std::vector<uint8_t> v;
    uint8_t& at(int x, int y) { return v[size_t(y) * size_t(w) + size_t(x)]; }
    uint8_t get(int x, int y) const { return x < 0 || y < 0 || x >= w || y >= h ? 0 : v[size_t(y) * size_t(w) + size_t(x)]; }
};

Grid2 dilate(const Grid2& g, int r)
{
    Grid2 out = g;
    for (int y = 0; y < g.h; ++y)
        for (int x = 0; x < g.w; ++x)
        {
            uint8_t any = 0;
            for (int dy = -r; dy <= r && !any; ++dy)
                for (int dx = -r; dx <= r && !any; ++dx)
                    any = g.get(x + dx, y + dy);
            out.at(x, y) = any;
        }
    return out;
}

Grid2 erode(const Grid2& g, int r)
{
    Grid2 out = g;
    for (int y = 0; y < g.h; ++y)
        for (int x = 0; x < g.w; ++x)
        {
            uint8_t all = 1;
            for (int dy = -r; dy <= r && all; ++dy)
                for (int dx = -r; dx <= r && all; ++dx)
                {
                    const int xx = x + dx, yy = y + dy;
                    // Past the edge counts as filled, so closing never eats a surface's border.
                    if (xx >= 0 && yy >= 0 && xx < g.w && yy < g.h)
                        all = g.get(xx, yy);
                }
            out.at(x, y) = all;
        }
    return out;
}

/** Holes no path through empty cells connects to the grid's border: windows, the floor under a parked car. */
void fillEnclosed(Grid2& g)
{
    std::vector<uint8_t> outside(g.v.size(), 0);
    std::vector<std::pair<int, int>> stack;
    auto push = [&](int x, int y) {
        if (x < 0 || y < 0 || x >= g.w || y >= g.h)
            return;
        const size_t i = size_t(y) * size_t(g.w) + size_t(x);
        if (g.v[i] || outside[i])
            return;
        outside[i] = 1;
        stack.emplace_back(x, y);
    };
    for (int x = 0; x < g.w; ++x)
        push(x, 0), push(x, g.h - 1);
    for (int y = 0; y < g.h; ++y)
        push(0, y), push(g.w - 1, y);
    while (!stack.empty())
    {
        auto [x, y] = stack.back();
        stack.pop_back();
        push(x + 1, y), push(x - 1, y), push(x, y + 1), push(x, y - 1);
    }
    for (size_t i = 0; i < g.v.size(); ++i)
        if (!outside[i])
            g.v[i] = 1;
}

/** 4-connected regions of filled cells, each as its cells' indices. */
std::vector<std::vector<int>> regions(const Grid2& g)
{
    std::vector<int> label(g.v.size(), -1);
    std::vector<std::vector<int>> out;
    for (int start = 0; start < int(g.v.size()); ++start)
    {
        if (!g.v[size_t(start)] || label[size_t(start)] >= 0)
            continue;
        std::vector<int> cells, stack{start};
        label[size_t(start)] = int(out.size());
        while (!stack.empty())
        {
            const int i = stack.back();
            stack.pop_back();
            cells.push_back(i);
            const int x = i % g.w, y = i / g.w;
            const int n[4][2] = {{x + 1, y}, {x - 1, y}, {x, y + 1}, {x, y - 1}};
            for (const auto& p : n)
            {
                if (p[0] < 0 || p[1] < 0 || p[0] >= g.w || p[1] >= g.h)
                    continue;
                const int j = p[1] * g.w + p[0];
                if (g.v[size_t(j)] && label[size_t(j)] < 0)
                {
                    label[size_t(j)] = label[size_t(start)];
                    stack.push_back(j);
                }
            }
        }
        out.push_back(std::move(cells));
    }
    return out;
}

struct Rect
{
    int x0, y0, x1, y1; // inclusive
};

/** The largest all-filled rectangle (histogram of runs per row), area 0 when the grid is empty. */
Rect largestRect(const Grid2& g, int& area)
{
    std::vector<int> heights(size_t(g.w), 0), stack;
    area = 0;
    Rect best{0, 0, -1, -1};
    for (int y = 0; y < g.h; ++y)
    {
        for (int x = 0; x < g.w; ++x)
            heights[size_t(x)] = g.get(x, y) ? heights[size_t(x)] + 1 : 0;
        stack.clear();
        for (int x = 0; x <= g.w; ++x)
        {
            const int h = x < g.w ? heights[size_t(x)] : 0;
            while (!stack.empty() && heights[size_t(stack.back())] >= h)
            {
                const int top = heights[size_t(stack.back())];
                stack.pop_back();
                const int left = stack.empty() ? 0 : stack.back() + 1;
                if (top * (x - left) > area)
                {
                    area = top * (x - left);
                    best = {left, y - top + 1, x - 1, y};
                }
            }
            stack.push_back(x);
        }
    }
    return best;
}

/** Covers the filled cells with rectangles, largest first, down to minCells; smaller leftovers are dropped. */
std::vector<Rect> rectangles(Grid2 g, int minCells)
{
    std::vector<Rect> out;
    for (;;)
    {
        int area = 0;
        const Rect r = largestRect(g, area);
        if (area < std::max(minCells, 1))
            break;
        for (int y = r.y0; y <= r.y1; ++y)
            for (int x = r.x0; x <= r.x1; ++x)
                g.at(x, y) = 0;
        out.push_back(r);
    }
    return out;
}

glm::dvec3 axisVector(int a)
{
    glm::dvec3 v(0.0);
    v[a] = 1.0;
    return v;
}

/** Boxes over a set of cells (3D greedy): runs along the first axis, rows along the second, layers along the third. */
std::vector<std::pair<glm::ivec3, glm::ivec3>> boxCells(std::unordered_set<uint64_t> cells, const std::vector<glm::ivec3>& list, const int order[3])
{
    std::vector<std::pair<glm::ivec3, glm::ivec3>> out;
    std::vector<glm::ivec3> sorted = list;
    std::sort(sorted.begin(), sorted.end(), [&](const glm::ivec3& a, const glm::ivec3& b) {
        for (int k = 2; k >= 0; --k)
            if (a[order[k]] != b[order[k]])
                return a[order[k]] < b[order[k]];
        return false;
    });
    auto has = [&](glm::ivec3 c) { return cells.contains(keyOf(c)); };
    const int A = order[0], B = order[1], C = order[2];
    for (const glm::ivec3& start : sorted)
    {
        if (!has(start))
            continue;
        glm::ivec3 hi = start;
        while (has(hi + glm::ivec3(axisVector(A))))
            hi[A]++;
        auto rowWhole = [&](int b, int c) {
            for (int a = start[A]; a <= hi[A]; ++a)
            {
                glm::ivec3 p;
                p[A] = a, p[B] = b, p[C] = c;
                if (!has(p))
                    return false;
            }
            return true;
        };
        while (rowWhole(hi[B] + 1, start[C]))
            hi[B]++;
        auto layerWhole = [&](int c) {
            for (int b = start[B]; b <= hi[B]; ++b)
                if (!rowWhole(b, c))
                    return false;
            return true;
        };
        while (layerWhole(hi[C] + 1))
            hi[C]++;
        for (int c = start[C]; c <= hi[C]; ++c)
            for (int b = start[B]; b <= hi[B]; ++b)
                for (int a = start[A]; a <= hi[A]; ++a)
                {
                    glm::ivec3 p;
                    p[A] = a, p[B] = b, p[C] = c;
                    cells.erase(keyOf(p));
                }
        out.emplace_back(start, hi);
    }
    return out;
}

/** Boxes hashed into 100 cm cells, for testing many points against them. */
class BoxGrid
{
public:
    explicit BoxGrid(const std::vector<CollisionBox>& boxes) : mBoxes(boxes)
    {
        for (size_t i = 0; i < boxes.size(); ++i)
        {
            const glm::ivec3 lo = cellOf(boxes[i].center - boxes[i].half), hi = cellOf(boxes[i].center + boxes[i].half);
            for (int z = lo.z; z <= hi.z; ++z)
                for (int y = lo.y; y <= hi.y; ++y)
                    for (int x = lo.x; x <= hi.x; ++x)
                        mCells[keyOf({x, y, z})].push_back(uint32_t(i));
        }
    }

    /** Whether p is inside a box grown by margin, other than boxes of kind skip. */
    bool inside(const glm::dvec3& p, double margin, const char* skip = nullptr) const
    {
        auto it = mCells.find(keyOf(cellOf(p)));
        if (it == mCells.end())
            return false;
        for (uint32_t i : it->second)
        {
            const CollisionBox& b = mBoxes[i];
            if (skip && b.kind == skip)
                continue;
            const glm::dvec3 d = glm::abs(p - b.center) - b.half;
            if (d.x <= margin && d.y <= margin && d.z <= margin)
                return true;
        }
        return false;
    }

private:
    static glm::ivec3 cellOf(const glm::dvec3& p) { return glm::ivec3(glm::floor(p / 100.0)); }
    const std::vector<CollisionBox>& mBoxes;
    std::unordered_map<uint64_t, std::vector<uint32_t>> mCells;
};

bool overlaps(const CollisionBox& a, const CollisionBox& b, double grow)
{
    const glm::dvec3 d = glm::abs(a.center - b.center) - (a.half + b.half + grow);
    return d.x <= 0.0 && d.y <= 0.0 && d.z <= 0.0;
}

/**
 * Walls reach down to the floor and up to the ceiling they stop short of (within 60 cm), and pieces of one wall with a gap
 * narrower than fillHoles between them meet, so there are no slots to slip through. Doorways are wider and stay open.
 */
void joinSlabs(std::vector<CollisionBox>& boxes, const CollisionOptions& o, int U)
{
    LILA_ZONE();
    const int ua = (U + 1) % 3, va = (U + 2) % 3;
    for (CollisionBox& w : boxes)
    {
        if (w.kind != "wall")
            continue;
        double bottom = w.center[U] - w.half[U], top = w.center[U] + w.half[U];
        double newBottom = bottom, newTop = top;
        for (const CollisionBox& f : boxes)
        {
            if (f.kind == "wall" || f.kind == "object")
                continue;
            // Footprints overlap, grown by a wall's thickness.
            if (std::abs(f.center[ua] - w.center[ua]) > f.half[ua] + w.half[ua] + o.thickness ||
                std::abs(f.center[va] - w.center[va]) > f.half[va] + w.half[va] + o.thickness)
                continue;
            if (f.kind == "floor")
            {
                const double floorTop = f.center[U] + f.half[U];
                if (floorTop <= bottom + 5.0 && bottom - floorTop < 60.0)
                    newBottom = std::min(newBottom, floorTop);
            }
            else
            {
                const double ceilingBottom = f.center[U] - f.half[U];
                if (ceilingBottom >= top - 5.0 && ceilingBottom - top < 60.0)
                    newTop = std::max(newTop, ceilingBottom);
            }
        }
        w.center[U] = (newBottom + newTop) * 0.5;
        w.half[U] = (newTop - newBottom) * 0.5;
    }
    for (size_t i = 0; i < boxes.size(); ++i)
    {
        CollisionBox& a = boxes[i];
        if (a.kind != "wall")
            continue;
        // The wall's thin axis, and the horizontal one it runs along.
        const int thin = a.half[ua] <= a.half[va] ? ua : va, along = thin == ua ? va : ua;
        for (size_t j = 0; j < boxes.size(); ++j)
        {
            const CollisionBox& b = boxes[j];
            if (i == j || b.kind != "wall" || std::abs(a.center[thin] - b.center[thin]) > 10.0 || b.half[thin] > b.half[along])
                continue;
            const double vertical = std::min(a.center[U] + a.half[U], b.center[U] + b.half[U]) - std::max(a.center[U] - a.half[U], b.center[U] - b.half[U]);
            if (vertical < 0.5 * std::min(a.half[U], b.half[U]) * 2.0)
                continue;
            const double aEnd = a.center[along] + a.half[along], bStart = b.center[along] - b.half[along];
            const double gap = bStart - aEnd;
            if (gap > 0.0 && gap < o.fillHoles)
            {
                const double start = a.center[along] - a.half[along];
                a.center[along] = (start + bStart) * 0.5;
                a.half[along] = (bStart - start) * 0.5;
            }
        }
    }
}

/** Merges an object's boxes while the merged box is barely bigger than the two it replaces. */
void mergeBoxes(std::vector<CollisionBox>& boxes)
{
    auto volume = [](const CollisionBox& b) { return 8.0 * b.half.x * b.half.y * b.half.z; };
    for (bool merged = true; merged;)
    {
        merged = false;
        for (size_t i = 0; i < boxes.size() && !merged; ++i)
            for (size_t j = i + 1; j < boxes.size() && !merged; ++j)
            {
                const glm::dvec3 lo = glm::min(boxes[i].center - boxes[i].half, boxes[j].center - boxes[j].half);
                const glm::dvec3 hi = glm::max(boxes[i].center + boxes[i].half, boxes[j].center + boxes[j].half);
                const double together = (hi.x - lo.x) * (hi.y - lo.y) * (hi.z - lo.z);
                if (together <= 1.2 * (volume(boxes[i]) + volume(boxes[j])))
                {
                    boxes[i].center = (lo + hi) * 0.5;
                    boxes[i].half = (hi - lo) * 0.5;
                    boxes.erase(boxes.begin() + std::ptrdiff_t(j));
                    merged = true;
                }
            }
    }
}

/**
 * Boxes for one object's cells: solid from each column's highest cell down to the object's lowest, so a shell becomes the
 * object it wraps even where the floor it stands on took its underside.
 */
std::vector<std::pair<glm::ivec3, glm::ivec3>> objectBoxes(const std::vector<glm::ivec3>& comp, int U, bool fill)
{
    if (!fill)
    {
        std::unordered_set<uint64_t> cells;
        for (const glm::ivec3& c : comp)
            cells.insert(keyOf(c));
        const int order[3] = {(U + 1) % 3, (U + 2) % 3, U};
        return boxCells(std::move(cells), comp, order);
    }
    const int ua = (U + 1) % 3, va = (U + 2) % 3;
    int bottom = INT32_MAX;
    for (const glm::ivec3& c : comp)
        bottom = std::min(bottom, c[U]);
    std::map<std::pair<int, int>, std::pair<int, int>> columns;
    for (const glm::ivec3& c : comp)
    {
        auto [it, made] = columns.try_emplace({c[ua], c[va]}, bottom, c[U]);
        if (!made)
            it->second.second = std::max(it->second.second, c[U]);
    }
    std::unordered_set<uint64_t> solid;
    std::vector<glm::ivec3> list;
    for (const auto& [uv, range] : columns)
        for (int y = range.first; y <= range.second; ++y)
        {
            glm::ivec3 c;
            c[ua] = uv.first, c[va] = uv.second, c[U] = y;
            solid.insert(keyOf(c));
            list.push_back(c);
        }
    const int order[3] = {ua, va, U};
    return boxCells(std::move(solid), list, order);
}

/** The splat's UCX_ child name. */
std::string collisionName(const Node& splat)
{
    return "UCX_" + splat.name();
}

void addBox(geo::Mesh& mesh, const CollisionBox& b, const glm::dmat4& toLocal)
{
    geo::Index p[8];
    for (int i = 0; i < 8; ++i)
    {
        const glm::dvec3 s((i & 1) ? 1.0 : -1.0, (i & 2) ? 1.0 : -1.0, (i & 4) ? 1.0 : -1.0);
        const glm::dvec3 w = b.center + b.axes * (s * b.half);
        p[i] = mesh.addPoint(glm::dvec3(toLocal * glm::dvec4(w, 1.0)));
    }
    // Outward-facing quads of the cube whose corner i sits at bit signs (x, y, z).
    mesh.addFace({p[0], p[2], p[3], p[1]});
    mesh.addFace({p[4], p[5], p[7], p[6]});
    mesh.addFace({p[0], p[1], p[5], p[4]});
    mesh.addFace({p[2], p[6], p[7], p[3]});
    mesh.addFace({p[0], p[4], p[6], p[2]});
    mesh.addFace({p[1], p[3], p[7], p[5]});
}
} // namespace

std::vector<CollisionBox> collisionBoxes(const WorldSplats& w, const CollisionOptions& o, CollisionStats* stats)
{
    LILA_ZONE();
    const double cell = std::max(o.cell, 1.0);
    const int U = o.zUp ? 2 : 1;
    CollisionStats st;
    VoxelMap vox;
    for (size_t i = 0; i < w.position.size(); ++i)
    {
        if (w.opacity[i] < 0.25f || w.size[i] > o.maxSplatSize)
            continue;
        Voxel& v = vox[keyOf(glm::ivec3(glm::floor(w.position[i] / cell)))];
        v.weight += w.opacity[i];
        v.positionSum += w.position[i] * double(w.opacity[i]);
        if (w.flatness[i] < 0.4f)
        {
            v.flatWeight += w.opacity[i];
            v.axisWeight += w.normal[i] * w.normal[i] * w.opacity[i];
        }
    }
    for (auto it = vox.begin(); it != vox.end();)
    {
        if (it->second.weight < o.minDensity)
        {
            it = vox.erase(it);
            continue;
        }
        Voxel& v = it->second;
        if (v.flatWeight > 0.0f)
        {
            const glm::vec3 a = v.axisWeight / v.flatWeight;
            const int best = a.x >= a.y && a.x >= a.z ? 0 : a.y >= a.z ? 1 : 2;
            // Normals within about 25 degrees of the axis.
            if (a[best] > 0.82f)
                v.axis = int8_t(best);
        }
        ++it;
    }
    st.voxels = vox.size();
    auto coordOf = [](uint64_t k) {
        constexpr int bias = 1 << 20;
        return glm::ivec3(int((k >> 42) & 0x1fffff) - bias, int((k >> 21) & 0x1fffff) - bias, int(k & 0x1fffff) - bias);
    };

    std::vector<CollisionBox> out;
    const int close = std::max(1, int(std::lround(o.fillHoles / (2.0 * cell))));
    const double minCells = o.minPlaneArea * 10000.0 / (cell * cell);
    for (int a = 0; a < 3; ++a)
    {
        const int ua = (a + 1) % 3, va = (a + 2) % 3;
        std::map<int, std::vector<uint64_t>> slices;
        for (const auto& [k, v] : vox)
            if (v.axis == a)
                slices[coordOf(k)[a]].push_back(k);
        std::vector<std::pair<size_t, int>> order;
        for (const auto& [s, list] : slices)
            order.emplace_back(list.size(), s);
        std::sort(order.rbegin(), order.rend());
        std::unordered_set<int> taken;
        for (const auto& [count, s] : order)
        {
            if (taken.contains(s) || double(count) < minCells * 0.25)
                continue;
            std::vector<uint64_t> members;
            for (int d = -1; d <= 1; ++d)
                if (!taken.contains(s + d))
                    if (auto it = slices.find(s + d); it != slices.end())
                    {
                        members.insert(members.end(), it->second.begin(), it->second.end());
                        taken.insert(s + d);
                    }
            double wsum = 0.0, along = 0.0;
            glm::ivec2 lo(INT32_MAX), hi(INT32_MIN);
            for (uint64_t k : members)
            {
                const Voxel& v = vox.at(k);
                along += v.positionSum[a];
                wsum += v.weight;
                const glm::ivec3 c = coordOf(k);
                lo = glm::min(lo, glm::ivec2(c[ua], c[va]));
                hi = glm::max(hi, glm::ivec2(c[ua], c[va]));
            }
            const double surface = along / std::max(wsum, 1e-9);
            const int margin = close + 1;
            Grid2 g;
            g.w = hi.x - lo.x + 1 + 2 * margin;
            g.h = hi.y - lo.y + 1 + 2 * margin;
            g.v.assign(size_t(g.w) * size_t(g.h), 0);
            for (uint64_t k : members)
            {
                const glm::ivec3 c = coordOf(k);
                g.at(c[ua] - lo.x + margin, c[va] - lo.y + margin) = 1;
            }
            g = erode(dilate(g, close), close);
            fillEnclosed(g);
            Grid2 kept = g;
            std::fill(kept.v.begin(), kept.v.end(), uint8_t(0));
            for (const std::vector<int>& r : regions(g))
                if (double(r.size()) >= minCells)
                    for (int i : r)
                        kept.v[size_t(i)] = 1;
            // Slivers under a fifth of a square metre add boxes without stopping anyone.
            const std::vector<Rect> rects = rectangles(kept, std::max(4, int(2000.0 / (cell * cell))));
            if (!rects.empty())
                ++st.planes;
            for (const Rect& r : rects)
            {
                const double u0 = double(r.x0 - margin + lo.x) * cell, u1 = double(r.x1 + 1 - margin + lo.x) * cell;
                const double v0 = double(r.y0 - margin + lo.y) * cell, v1 = double(r.y1 + 1 - margin + lo.y) * cell;
                CollisionBox b;
                double from = surface - o.thickness * 0.5, to = surface + o.thickness * 0.5;
                if (a == U)
                {
                    // A floor has the room above it within a metre, a ceiling below.
                    double above = 0.0, below = 0.0;
                    const int reach = std::max(2, int(100.0 / cell));
                    const int sc = int(std::floor(surface / cell));
                    for (int y = r.y0; y <= r.y1; y += 2)
                        for (int x = r.x0; x <= r.x1; x += 2)
                            for (int d = 2; d <= reach; ++d)
                                for (int sign : {1, -1})
                                {
                                    glm::ivec3 c;
                                    c[a] = sc + sign * d, c[ua] = x - margin + lo.x, c[va] = y - margin + lo.y;
                                    if (auto it = vox.find(keyOf(c)); it != vox.end())
                                        (sign > 0 ? above : below) += it->second.weight;
                                }
                    if (above >= below)
                    {
                        b.kind = "floor";
                        from = surface - o.thickness, to = surface;
                        ++st.floors;
                    }
                    else
                    {
                        b.kind = "ceiling";
                        from = surface, to = surface + o.thickness;
                        ++st.ceilings;
                    }
                }
                else
                {
                    b.kind = "wall";
                    ++st.walls;
                }
                glm::dvec3 lo3, hi3;
                lo3[a] = from, hi3[a] = to;
                lo3[ua] = u0, hi3[ua] = u1;
                lo3[va] = v0, hi3[va] = v1;
                b.center = (lo3 + hi3) * 0.5;
                b.half = (hi3 - lo3) * 0.5;
                out.push_back(b);
                // Everything within 30 cm of this surface, and a cell past its edges, is explained by it.
                const int sc = int(std::floor(surface / cell));
                const int band = std::max(2, int(std::ceil(30.0 / cell)));
                for (int y = r.y0 - 1; y <= r.y1 + 1; ++y)
                    for (int x = r.x0 - 1; x <= r.x1 + 1; ++x)
                        for (int d = -band; d <= band; ++d)
                        {
                            glm::ivec3 c;
                            c[a] = sc + d, c[ua] = x - margin + lo.x, c[va] = y - margin + lo.y;
                            if (auto it = vox.find(keyOf(c)); it != vox.end())
                                it->second.explained = true;
                        }
            }
        }
    }

    joinSlabs(out, o, U);
    const size_t slabs = out.size();

    if (o.objects)
    {
        const int f = std::max(1, int(std::lround(o.objectCell / cell)));
        std::unordered_map<uint64_t, glm::ivec3> coarse;
        std::unordered_map<uint64_t, double> coarseWeight;
        std::unordered_map<uint64_t, size_t> coarseCount;
        for (const auto& [k, v] : vox)
            if (!v.explained)
            {
                const glm::ivec3 c = glm::ivec3(glm::floor(glm::dvec3(coordOf(k)) / double(f)));
                coarse.emplace(keyOf(c), c);
                coarseWeight[keyOf(c)] += v.weight;
                ++coarseCount[keyOf(c)];
            }
        // How dense a wall's or floor's voxels typically are: a cluster far fainter than that is blur at a capture's edge.
        std::vector<float> surfaceWeights;
        for (const auto& [k, v] : vox)
            if (v.explained)
                surfaceWeights.push_back(v.weight);
        float typical = 0.0f;
        if (!surfaceWeights.empty())
        {
            std::nth_element(surfaceWeights.begin(), surfaceWeights.begin() + std::ptrdiff_t(surfaceWeights.size() / 2), surfaceWeights.end());
            typical = surfaceWeights[surfaceWeights.size() / 2];
        }
        std::unordered_set<uint64_t> seen;
        for (const auto& [k0, c0] : coarse)
        {
            if (seen.contains(k0))
                continue;
            std::vector<glm::ivec3> comp, stack{c0};
            seen.insert(k0);
            while (!stack.empty())
            {
                const glm::ivec3 c = stack.back();
                stack.pop_back();
                comp.push_back(c);
                for (int dz = -1; dz <= 1; ++dz)
                    for (int dy = -1; dy <= 1; ++dy)
                        for (int dx = -1; dx <= 1; ++dx)
                        {
                            const glm::ivec3 n = c + glm::ivec3(dx, dy, dz);
                            const uint64_t nk = keyOf(n);
                            if (coarse.contains(nk) && seen.insert(nk).second)
                                stack.push_back(n);
                        }
            }
            if (int(comp.size()) < o.minObjectVoxels)
                continue;
            // Something furniture or car sized is filled solid. A larger cluster (clutter grown together, or noise around a
            // capture) keeps only its own cells, so filling it can never close off a room.
            glm::ivec3 lo3(INT32_MAX), hi3(INT32_MIN);
            for (const glm::ivec3& c : comp)
                lo3 = glm::min(lo3, c), hi3 = glm::max(hi3, c);
            const glm::dvec3 extent = glm::dvec3(hi3 - lo3 + 1) * double(f) * cell;
            // Furniture stands on a floor or leans on a wall; noise floats. A small cluster touching neither is dropped.
            CollisionBox bounds;
            bounds.center = (glm::dvec3(lo3) + glm::dvec3(hi3 + 1)) * 0.5 * double(f) * cell;
            bounds.half = extent * 0.5;
            bool supported = false, buried = false;
            for (size_t k = 0; k < slabs && !supported; ++k)
                supported = out[k].kind != "ceiling" && overlaps(bounds, out[k], 30.0);
            // Fuzz under a floor: below its top, inside its footprint.
            for (size_t k = 0; k < slabs && !buried; ++k)
            {
                const CollisionBox& fl = out[k];
                const int a1 = (U + 1) % 3, a2 = (U + 2) % 3;
                buried = fl.kind == "floor" && bounds.center[U] + bounds.half[U] <= fl.center[U] + fl.half[U] + 10.0 &&
                         std::abs(bounds.center[a1] - fl.center[a1]) + bounds.half[a1] <= fl.half[a1] + 20.0 &&
                         std::abs(bounds.center[a2] - fl.center[a2]) + bounds.half[a2] <= fl.half[a2] + 20.0;
            }
            double weight = 0.0;
            size_t occupied = 0;
            for (const glm::ivec3& c : comp)
            {
                weight += coarseWeight[keyOf(c)];
                occupied += coarseCount[keyOf(c)];
            }
            const double perVoxel = weight / double(std::max<size_t>(occupied, 1));
            const bool faint = typical > 0.0f && perVoxel < 0.35 * typical;
            if ((!supported && extent.x * extent.y * extent.z < 2.0e6) || buried || faint)
            {
                ++st.dropped;
                continue;
            }
            const int ua = (U + 1) % 3, va = (U + 2) % 3;
            const bool compact = extent[ua] <= 600.0 && extent[va] <= 600.0 && extent[U] <= 300.0;
            // An object that needs too many boxes at this size is boxed again at twice the size: up to eight times for a
            // compact one, once for the rest.
            std::vector<std::pair<glm::ivec3, glm::ivec3>> boxes;
            int scale = 1;
            for (std::vector<glm::ivec3> cells = comp;; scale *= 2)
            {
                boxes = objectBoxes(cells, U, compact);
                if (int(boxes.size()) <= o.maxBoxesPerObject || scale >= (compact ? 8 : 2))
                    break;
                std::unordered_set<uint64_t> seenCoarse;
                std::vector<glm::ivec3> coarser;
                for (const glm::ivec3& c : cells)
                {
                    const glm::ivec3 h = glm::ivec3(glm::floor(glm::dvec3(c) / 2.0));
                    if (seenCoarse.insert(keyOf(h)).second)
                        coarser.push_back(h);
                }
                cells.swap(coarser);
            }
            const double size = double(f * scale) * cell;
            std::vector<CollisionBox> parts;
            for (const auto& [lo, hi] : boxes)
            {
                CollisionBox b;
                b.kind = "object";
                const glm::dvec3 l = glm::dvec3(lo) * size, h = glm::dvec3(hi + 1) * size;
                b.center = (l + h) * 0.5;
                b.half = (h - l) * 0.5;
                parts.push_back(b);
            }
            mergeBoxes(parts);
            st.objects += parts.size();
            out.insert(out.end(), parts.begin(), parts.end());
        }
    }
    if (stats)
        *stats = st;
    return out;
}

CollisionReport collisionReport(const WorldSplats& w, const std::vector<CollisionBox>& boxes, bool zUp)
{
    LILA_ZONE();
    CollisionReport r;
    r.boxes = boxes.size();
    const BoxGrid grid(boxes);
    // Surface: small, flat, opaque splats, the ones a wall, floor or piece of furniture is made of.
    size_t surface = 0, covered = 0;
    const size_t step = std::max<size_t>(1, w.position.size() / 300'000);
    for (size_t i = 0; i < w.position.size(); i += step)
    {
        if (w.flatness[i] > 0.35f || w.opacity[i] < 0.5f || w.size[i] > 20.0f)
            continue;
        ++surface;
        covered += grid.inside(w.position[i], 10.0) ? 1 : 0;
    }
    r.coverage = surface ? double(covered) / double(surface) : 0.0;
    // Room to stand: points over the floors, 50 cm apart, at 50, 100 and 150 cm, and how many no box other than a floor holds.
    const int U = zUp ? 2 : 1, ua = (U + 1) % 3, va = (U + 2) % 3;
    size_t samples = 0, free = 0;
    for (const CollisionBox& f : boxes)
    {
        // Floors under a square metre are table tops, shelves and steps, not somewhere to stand.
        if (f.kind != "floor" || 4.0 * f.half[ua] * f.half[va] < 10000.0)
            continue;
        for (double a = f.center[ua] - f.half[ua] + 25.0; a < f.center[ua] + f.half[ua]; a += 50.0)
            for (double b = f.center[va] - f.half[va] + 25.0; b < f.center[va] + f.half[va]; b += 50.0)
                for (double h : {50.0, 100.0, 150.0})
                {
                    glm::dvec3 p;
                    p[ua] = a, p[va] = b, p[U] = f.center[U] + f.half[U] + h;
                    ++samples;
                    free += grid.inside(p, 0.0, "floor") ? 0 : 1;
                }
    }
    r.freeSpace = samples ? double(free) / double(samples) : 0.0;
    return r;
}

Node* collisionNode(Graph& g, const Node& splat)
{
    for (NodeId c : g.children(splat.id()))
        if (Node* n = g.node(c); n && n->type().isA("mesh") && n->name().starts_with("UCX_"))
            return n;
    return nullptr;
}

std::vector<CollisionShape> collisionShapes(Graph& g, const Node& node)
{
    std::vector<CollisionShape> out;
    g.evaluate();
    const scene::MeshPtr mesh = node.as<scene::MeshPtr>(scene::MeshNode::kOutMesh);
    if (!mesh)
        return out;
    const glm::dmat4 world = node.as<glm::dmat4>(Transform::kWorldMatrix);
    const geo::Mesh& m = *mesh;
    std::vector<geo::Index> parent(m.pointCapacity());
    std::iota(parent.begin(), parent.end(), geo::Index(0));
    auto find = [&](geo::Index x) {
        while (parent[x] != x)
            x = parent[x] = parent[parent[x]];
        return x;
    };
    for (geo::Index f = 0; f < m.faceCapacity(); ++f)
        if (m.faceValid(f))
        {
            const std::vector<geo::Index> pts = m.facePoints(f);
            for (size_t i = 1; i < pts.size(); ++i)
                parent[find(pts[i])] = find(pts[0]);
        }
    std::map<geo::Index, std::vector<geo::Index>> shellPoints;
    std::map<geo::Index, std::vector<geo::Index>> shellFaces;
    for (geo::Index p = 0; p < m.pointCapacity(); ++p)
        if (m.pointValid(p))
            shellPoints[find(p)].push_back(p);
    for (geo::Index f = 0; f < m.faceCapacity(); ++f)
        if (m.faceValid(f))
            shellFaces[find(m.facePoints(f)[0])].push_back(f);
    for (const auto& [root, pts] : shellPoints)
    {
        CollisionShape s;
        for (geo::Index p : pts)
            s.hull.push_back(glm::dvec3(world * glm::dvec4(m.position(p), 1.0)));
        const std::vector<geo::Index>& faces = shellFaces[root];
        if (pts.size() == 8 && faces.size() == 6)
        {
            const std::vector<geo::Index> q = m.facePoints(faces[0]);
            if (q.size() == 4)
            {
                auto wp = [&](geo::Index p) { return glm::dvec3(world * glm::dvec4(m.position(p), 1.0)); };
                glm::dvec3 e1 = wp(q[1]) - wp(q[0]), e2 = wp(q[3]) - wp(q[0]);
                if (glm::length(e1) > 1e-9 && glm::length(e2) > 1e-9)
                {
                    e1 = glm::normalize(e1);
                    e2 = glm::normalize(e2 - e1 * glm::dot(e2, e1));
                    const glm::dvec3 e3 = glm::cross(e1, e2);
                    const glm::dmat3 axes(e1, e2, e3);
                    glm::dvec3 lo(1e300), hi(-1e300);
                    for (const glm::dvec3& p : s.hull)
                    {
                        const glm::dvec3 l = glm::transpose(axes) * p;
                        lo = glm::min(lo, l);
                        hi = glm::max(hi, l);
                    }
                    // A box when every corner sits on its bounds' corners.
                    bool box = true;
                    const double tol = std::max(1e-3, glm::compMax(hi - lo) * 1e-3);
                    for (const glm::dvec3& p : s.hull)
                    {
                        const glm::dvec3 l = glm::transpose(axes) * p;
                        for (int k = 0; k < 3; ++k)
                            box = box && (std::abs(l[k] - lo[k]) < tol || std::abs(l[k] - hi[k]) < tol);
                    }
                    if (box)
                    {
                        s.isBox = true;
                        s.box.axes = axes;
                        s.box.center = axes * ((lo + hi) * 0.5);
                        s.box.half = (hi - lo) * 0.5;
                    }
                }
            }
        }
        out.push_back(std::move(s));
    }
    return out;
}

void registerCollisionCommand()
{
    using T = ArgType;
    ops::registerCommand({
        .name = "splatCollision",
        .doc = "Make collision for a Gaussian splat capture. Its walls, floors and ceilings become thin boxes that follow them, with "
               "windows and the ground under parked cars filled and doorways left open. What is left, such as furniture, cars, steps "
               "and kerbs, becomes solid boxes. The boxes go in one UCX_<splat> mesh under the splat, replacing any made before, so "
               "you can move, delete or add shapes before sending. It draws as a grey wireframe. Select it in the Outliner to edit it. Level the capture first with splatLevel, because the boxes "
               "follow the scene's axes. Returns counts by kind, coverage (the share of the capture's surface the boxes reach) and "
               "freeSpace (the share of room to stand over the floors that no box blocks).",
        .positionalDoc = "gaussianSplat",
        .flags = {{"cell", "", T::Float, 10.0, "Voxel size surfaces are found at, cm.", {}, "", 2.0, 100.0},
                  {"thickness", "t", T::Float, 20.0, "Wall and ceiling thickness, cm. Floors go this far down.", {}, "", 1.0},
                  {"fillHoles", "", T::Float, 30.0, "Close gaps in a surface narrower than this, cm.", {}, "", 0.0},
                  {"minPlaneArea", "", T::Float, 0.5, "Smallest wall, floor or ceiling, square metres.", {}, "", 0.0},
                  {"objects", "", T::Bool, true, "Boxes for what isn't wall, floor or ceiling."},
                  {"objectCell", "", T::Float, 30.0, "Voxel size of the object boxes, cm.", {}, "", 2.0, 200.0},
                  {"maxSplatSize", "", T::Float, 40.0, "Splats larger than this (cm) are blur and ignored.", {}, "", 1.0},
                  {"minDensity", "", T::Float, 0.5, "Summed opacity a voxel needs to be solid. Raise it for noisy captures.", {}, "", 0.0}},
        .run = [](const Args& a) -> json {
            Graph& g = Graph::current();
            Node* splat = nullptr;
            for (const std::string& name : a.objects())
                for (Node* n = g.find(name); n && !splat;)
                {
                    if (n->type().isA("gaussianSplat"))
                        splat = n;
                    const NodeId up = g.parent(n->id());
                    n = up == scene::kNoNode ? nullptr : g.node(up);
                }
            if (!splat)
                throw CommandError("splatCollision: name a Gaussian splat or select one");
            CollisionOptions o;
            o.cell = a.get<double>("cell", 10.0);
            o.thickness = a.get<double>("thickness", 20.0);
            o.fillHoles = a.get<double>("fillHoles", 30.0);
            o.minPlaneArea = a.get<double>("minPlaneArea", 0.5);
            o.objects = a.get<bool>("objects", true);
            o.objectCell = a.get<double>("objectCell", 30.0);
            o.maxSplatSize = a.get<double>("maxSplatSize", 40.0);
            o.minDensity = a.get<double>("minDensity", 0.5);
            o.zUp = scene::georef::sceneZUp();
            std::vector<CollisionBox> boxes;
            CollisionStats st;
            {
                progress::Scope scope("Making collision for " + splat->name(), 1.0);
                const WorldSplats w = worldSplats(g, *splat);
                progress::runOnWorker([&] { boxes = collisionBoxes(w, o, &st); });
            }
            if (boxes.empty())
                throw CommandError("splatCollision: found no surfaces. Lower minDensity or minPlaneArea, or check the capture is levelled");
            const glm::dmat4 toLocal = glm::inverse(splat->as<glm::dmat4>(Transform::kWorldMatrix));
            geo::Mesh mesh;
            for (const CollisionBox& b : boxes)
                addBox(mesh, b, toLocal);
            Graph::Batch batch(g);
            if (Node* old = collisionNode(g, *splat))
                g.deleteNode(old->id());
            Node* m = g.createNode(*scene::types::find("mesh"), collisionName(*splat), splat->id(), false);
            g.setValue({m->id(), scene::MeshNode::kInMesh, -1}, scene::MeshPtr(std::make_shared<geo::Mesh>(std::move(mesh))));
            // A grey wireframe over the capture rather than solid boxes hiding it; the Outliner still selects it.
            ops::execute("objectDisplay", {{"args", {m->path()}}, {"template", true}, {"renderable", false}});
            const CollisionReport report = collisionReport(splat::worldSplats(g, *splat), boxes, o.zUp);
            return {{"mesh", m->path()},
                    {"boxes", boxes.size()},
                    {"coverage", report.coverage},
                    {"freeSpace", report.freeSpace},
                    {"dropped", st.dropped},
                    {"floors", st.floors},
                    {"ceilings", st.ceilings},
                    {"walls", st.walls},
                    {"objects", st.objects},
                    {"voxels", st.voxels}};
        },
    });
}
} // namespace lila::splat
