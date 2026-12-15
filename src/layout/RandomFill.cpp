#include "layout/RandomFill.h"

#include "core/Profile.h"
#include "core/Progress.h"

#include <glm/gtc/constants.hpp>

#include <algorithm>
#include <map>
#include <limits>
#include <unordered_map>
#include <set>
#include <tuple>
#include <cmath>
#include <numeric>
#include <random>

namespace lila::layout
{
namespace
{
/** A side's sum of normals must keep this share of its area for it to be cut: a side bent further has no flat frame. */
constexpr double kFlatEnough = 0.85;
/** At or above this, a side counts as flat and its cuts are drawn straight. */
constexpr double kFlat = 0.999;

struct UnionFind
{
    std::vector<Index> parent;
    explicit UnionFind(size_t n) : parent(n) { std::iota(parent.begin(), parent.end(), Index(0)); }
    Index find(Index i)
    {
        while (parent[i] != i)
            i = parent[i] = parent[parent[i]];
        return i;
    }
    void join(Index a, Index b) { parent[find(a)] = find(b); }
};

/** A side: faces between sharp edges, with a plane frame its cuts are laid out in. */
struct Side
{
    std::vector<Index> faces;
    glm::dvec3 origin{0.0}, n{0.0, 1.0, 0.0}, u{1.0, 0.0, 0.0}, v{0.0, 0.0, 1.0};
    glm::dvec2 lo{0.0}, hi{0.0};
    double above = 0.0; // the highest point over the plane, where cut rays start
    bool flat = false;
};

struct Rect
{
    glm::dvec2 lo, hi;
    int depth = 0;
};

double dihedral(const geo::Mesh& m, Index e)
{
    Index f[2] = {kInvalid, kInvalid};
    int count = 0;
    m.forEachEdgeCorner(e, [&](Index c) {
        if (count < 2)
            f[count] = m.cornerFace(c);
        ++count;
    });
    if (count != 2)
        return 180.0;
    const double d = std::clamp(glm::dot(m.faceNormal(f[0]), m.faceNormal(f[1])), -1.0, 1.0);
    return glm::degrees(std::acos(d));
}

/**
 * The segments with collinear ones that overlap or touch joined into one: touching shells (planks side by side) share
 * edges, and a line drawn twice over itself would fight the first.
 */
std::vector<std::pair<glm::dvec3, glm::dvec3>> mergedSegments(const std::vector<std::pair<glm::dvec3, glm::dvec3>>& segments, double tolerance)
{
    struct Span
    {
        double lo, hi;
        glm::dvec3 dir, base;
    };
    std::map<std::tuple<int64_t, int64_t, int64_t, int64_t, int64_t, int64_t>, std::vector<Span>> lines;
    const double cell = std::max(tolerance, 1e-9);
    for (const auto& [a, b] : segments)
    {
        glm::dvec3 d = b - a;
        const double len = glm::length(d);
        if (len < 1e-12)
            continue;
        d /= len;
        // One direction per line, so a segment and its reverse land together.
        const int major = std::abs(d.x) >= std::abs(d.y) && std::abs(d.x) >= std::abs(d.z) ? 0 : std::abs(d.y) >= std::abs(d.z) ? 1 : 2;
        if (d[major] < 0.0)
            d = -d;
        const glm::dvec3 base = a - d * glm::dot(a, d);
        auto q = [](double v, double step) { return int64_t(std::llround(v / step)); };
        const auto key = std::make_tuple(q(d.x, 1e-3), q(d.y, 1e-3), q(d.z, 1e-3), q(base.x, cell), q(base.y, cell), q(base.z, cell));
        const double ta = glm::dot(a, d), tb = glm::dot(b, d);
        lines[key].push_back({std::min(ta, tb), std::max(ta, tb), d, base});
    }
    std::vector<std::pair<glm::dvec3, glm::dvec3>> out;
    for (auto& [key, spans] : lines)
    {
        std::sort(spans.begin(), spans.end(), [](const Span& x, const Span& y) { return x.lo < y.lo; });
        Span run = spans.front();
        auto emit = [&](const Span& s) { out.push_back({s.base + s.dir * s.lo, s.base + s.dir * s.hi}); };
        for (size_t i = 1; i < spans.size(); ++i)
        {
            if (spans[i].lo <= run.hi + tolerance)
                run.hi = std::max(run.hi, spans[i].hi);
            else
            {
                emit(run);
                run = spans[i];
            }
        }
        emit(run);
    }
    return out;
}

/** Lays the side's plane frame along its points' main direction, so panels line up with its shape. */
bool frameSide(const geo::Mesh& m, Side& s)
{
    glm::dvec3 areaSum(0.0), centre(0.0);
    double area = 0.0;
    std::vector<Index> pts;
    for (Index f : s.faces)
    {
        const glm::dvec3 av = m.faceAreaVector(f);
        areaSum += av;
        area += glm::length(av);
        centre += m.faceCentroid(f) * glm::length(av);
        for (Index p : m.facePoints(f))
            pts.push_back(p);
    }
    if (area <= 0.0)
        return false;
    std::sort(pts.begin(), pts.end());
    pts.erase(std::unique(pts.begin(), pts.end()), pts.end());
    const double flatness = glm::length(areaSum) / area;
    if (flatness < kFlatEnough)
        return false;
    s.flat = flatness >= kFlat;
    s.n = glm::normalize(areaSum);
    s.origin = centre / area;
    const glm::dvec3 any = std::abs(s.n.x) < 0.9 ? glm::dvec3(1, 0, 0) : glm::dvec3(0, 1, 0);
    const glm::dvec3 a = glm::normalize(glm::cross(s.n, any)), b = glm::cross(s.n, a);
    // The 2D covariance of the points in the plane; its main eigenvector is the side's long direction.
    double xx = 0.0, xy = 0.0, yy = 0.0;
    for (Index p : pts)
    {
        const glm::dvec3 d = m.position(p) - s.origin;
        const double x = glm::dot(d, a), y = glm::dot(d, b);
        xx += x * x;
        xy += x * y;
        yy += y * y;
    }
    const double angle = 0.5 * std::atan2(2.0 * xy, xx - yy);
    s.u = std::cos(angle) * a + std::sin(angle) * b;
    s.v = glm::cross(s.n, s.u);
    s.lo = glm::dvec2(std::numeric_limits<double>::max());
    s.hi = glm::dvec2(std::numeric_limits<double>::lowest());
    for (Index p : pts)
    {
        const glm::dvec3 d = m.position(p) - s.origin;
        const glm::dvec2 q(glm::dot(d, s.u), glm::dot(d, s.v));
        s.lo = glm::min(s.lo, q);
        s.hi = glm::max(s.hi, q);
        s.above = std::max(s.above, glm::dot(d, s.n));
    }
    return glm::all(glm::greaterThan(s.hi - s.lo, glm::dvec2(0.0)));
}
} // namespace

/**
 * Adds the polylines to an empty layout as runs in one go: lines meet where an end lies on another line (a T) or where
 * ends coincide, and run on through points where exactly two meet in line. Far faster than drawing each as a stroke,
 * which retraces and re-crosses every line drawn so far.
 */
void addLines(PanelLayout& layout, const EditContext& ctx, const std::vector<std::vector<glm::dvec3>>& lines, uint32_t set,
              double cornerAngle, EditResult& out)
{
    const double tol = std::max(ctx.tolerance * 0.25, 1e-9);
    struct Seg
    {
        glm::dvec3 a, b;
        size_t line;
        std::vector<double> splits; // params where another line's end lies on this segment
    };
    std::vector<Seg> segs;
    std::vector<glm::dvec3> ends;
    for (size_t li = 0; li < lines.size(); ++li)
    {
        const std::vector<glm::dvec3>& l = lines[li];
        for (size_t k = 0; k + 1 < l.size(); ++k)
            if (glm::distance(l[k], l[k + 1]) > tol)
                segs.push_back({l[k], l[k + 1], li, {}});
        if (l.size() >= 2)
        {
            ends.push_back(l.front());
            ends.push_back(l.back());
        }
    }
    if (segs.empty())
        return;

    // Segments by grid cell, so each end only tests the segments near it.
    glm::dvec3 lo(std::numeric_limits<double>::max()), hi(std::numeric_limits<double>::lowest());
    for (const Seg& s : segs)
    {
        lo = glm::min(lo, glm::min(s.a, s.b));
        hi = glm::max(hi, glm::max(s.a, s.b));
    }
    const double cellSize = std::max(glm::length(hi - lo) / 64.0, tol * 4.0);
    auto cellOf = [&](const glm::dvec3& p) { return glm::ivec3(glm::floor((p - lo) / cellSize)); };
    auto keyOf = [](const glm::ivec3& c) { return (uint64_t(uint32_t(c.x) & 0x1fffff) << 42) | (uint64_t(uint32_t(c.y) & 0x1fffff) << 21) | uint64_t(uint32_t(c.z) & 0x1fffff); };
    std::unordered_map<uint64_t, std::vector<size_t>> grid;
    for (size_t i = 0; i < segs.size(); ++i)
    {
        const glm::ivec3 c0 = cellOf(glm::min(segs[i].a, segs[i].b) - tol), c1 = cellOf(glm::max(segs[i].a, segs[i].b) + tol);
        for (int x = c0.x; x <= c1.x; ++x)
            for (int y = c0.y; y <= c1.y; ++y)
                for (int z = c0.z; z <= c1.z; ++z)
                    grid[keyOf({x, y, z})].push_back(i);
    }
    for (const glm::dvec3& p : ends)
    {
        auto it = grid.find(keyOf(cellOf(p)));
        if (it == grid.end())
            continue;
        for (size_t i : it->second)
        {
            Seg& s = segs[i];
            const glm::dvec3 ab = s.b - s.a;
            const double len2 = glm::dot(ab, ab);
            const double t = glm::dot(p - s.a, ab) / len2;
            const double edge = tol / std::sqrt(len2);
            if (t > edge && t < 1.0 - edge && glm::distance(s.a + ab * t, p) <= tol)
                s.splits.push_back(t);
        }
    }

    // Points within tolerance are one node.
    std::vector<glm::dvec3> nodes;
    std::unordered_map<uint64_t, std::vector<uint32_t>> nodeGrid;
    auto nodeAt = [&](const glm::dvec3& p) -> uint32_t {
        const glm::ivec3 c = cellOf(p);
        for (int x = -1; x <= 1; ++x)
            for (int y = -1; y <= 1; ++y)
                for (int z = -1; z <= 1; ++z)
                    if (auto it = nodeGrid.find(keyOf(c + glm::ivec3(x, y, z))); it != nodeGrid.end())
                        for (uint32_t n : it->second)
                            if (glm::distance(nodes[n], p) <= tol)
                                return n;
        nodes.push_back(p);
        nodeGrid[keyOf(c)].push_back(uint32_t(nodes.size() - 1));
        return uint32_t(nodes.size() - 1);
    };
    std::vector<std::vector<uint32_t>> adj;
    std::set<std::pair<uint32_t, uint32_t>> edges;
    for (Seg& s : segs)
    {
        std::sort(s.splits.begin(), s.splits.end());
        uint32_t prev = nodeAt(s.a);
        auto link = [&](uint32_t n) {
            if (n == prev)
                return;
            if (edges.insert({std::min(prev, n), std::max(prev, n)}).second)
            {
                adj.resize(nodes.size());
                adj[prev].push_back(n);
                adj[n].push_back(prev);
            }
            prev = n;
        };
        for (double t : s.splits)
            link(nodeAt(s.a + (s.b - s.a) * t));
        link(nodeAt(s.b));
    }
    adj.resize(nodes.size());

    // Nodes where lines meet, end, or turn sharply become junctions; the rest are points along a run.
    const double cosCorner = std::cos(glm::radians(cornerAngle));
    auto turnsSharply = [&](uint32_t n) {
        const glm::dvec3 in = glm::normalize(nodes[n] - nodes[adj[n][0]]), out = glm::normalize(nodes[adj[n][1]] - nodes[n]);
        return glm::dot(in, out) < cosCorner;
    };
    std::vector<uint32_t> junctionOf(nodes.size(), 0);
    auto makeJunction = [&](uint32_t n, bool corner) {
        if (junctionOf[n])
            return junctionOf[n];
        Junction j;
        j.id = layout.newId();
        j.at = ctx.surface.anchorAt(nodes[n]);
        j.corner = corner;
        layout.junctions.push_back(j);
        return junctionOf[n] = j.id;
    };
    for (uint32_t n = 0; n < nodes.size(); ++n)
        if (adj[n].size() != 2)
            makeJunction(n, false);
        else if (turnsSharply(n))
            makeJunction(n, true);

    std::set<std::pair<uint32_t, uint32_t>> walked;
    auto walk = [&](uint32_t from, uint32_t next) {
        Run r;
        r.id = layout.newId();
        r.a = junctionOf[from];
        r.set = set;
        uint32_t prev = from, cur = next;
        walked.insert({std::min(prev, cur), std::max(prev, cur)});
        while (!junctionOf[cur])
        {
            r.controls.push_back(ctx.surface.anchorAt(nodes[cur]));
            const uint32_t nxt = adj[cur][0] == prev ? adj[cur][1] : adj[cur][0];
            prev = cur;
            cur = nxt;
            walked.insert({std::min(prev, cur), std::max(prev, cur)});
        }
        r.b = junctionOf[cur];
        layout.runs.push_back(std::move(r));
        out.runs.push_back(layout.runs.back().id);
        out.changed = true;
    };
    for (uint32_t n = 0; n < nodes.size(); ++n)
        if (junctionOf[n])
            for (uint32_t m : adj[n])
                if (!walked.contains({std::min(n, m), std::max(n, m)}))
                    walk(n, m);
    // Closed loops with no junction on them (a ring of smooth turns): one point becomes the junction.
    for (uint32_t n = 0; n < nodes.size(); ++n)
        if (!junctionOf[n] && adj[n].size() == 2 && !walked.contains({std::min(n, adj[n][0]), std::max(n, adj[n][0])}))
        {
            makeJunction(n, false);
            walk(n, adj[n][0]);
        }
}

uint32_t panelLineSet(PanelLayout& layout)
{
    for (const LineSet& s : layout.sets)
        if (s.name == kPanelLineSet)
            return s.id;
    LineSet s;
    s.id = layout.newId();
    s.name = kPanelLineSet;
    s.width = 0.0;
    s.depth = 0.0;
    s.output = Output::None;
    layout.sets.push_back(s);
    return s.id;
}

EditResult fillRandom(PanelLayout& layout, const EditContext& given, const RandomFillOptions& opts)
{
    LILA_ZONE();

    // Hundreds of strokes in a row: each run's path is traced once and reused until the run changes.
    PathCache cache;
    EditContext ctx = given;
    if (!ctx.paths)
        ctx.paths = &cache;

    const geo::Mesh& m = ctx.surface.mesh();
    EditResult out;
    // With a mirror the layout makes the other half itself, so lines go only on the drawn half.
    const int axis = layout.mirrorAxis;
    const double drawnSide = layout.mirrorSide >= 0 ? 1.0 : -1.0;
    auto drawn = [&](const glm::dvec3& p) { return axis < 0 || p[axis] * drawnSide >= -ctx.tolerance * 0.5; };
    const uint32_t set = opts.set ? opts.set : panelLineSet(layout);
    // The default spacing scans every run, and every path lookup asks for it; the fill's lines don't change it.
    if (ctx.spacing <= 0.0)
        ctx.spacing = defaultSpacing(layout, ctx.surface);
    StrokeOptions straight;
    straight.straight = true;
    straight.set = set;
    // Into an empty layout the lines are built in one go at the end; added to drawn lines, each goes in as a stroke.
    const bool direct = layout.runs.empty();
    std::vector<std::vector<glm::dvec3>> lines;
    auto drawOne = [&](std::span<const glm::dvec3> pts, const StrokeOptions& o) {
        if (pts.size() < 2)
            return;
        if (direct)
        {
            lines.push_back(o.straight ? std::vector<glm::dvec3>{pts.front(), pts.back()} : std::vector<glm::dvec3>(pts.begin(), pts.end()));
            return;
        }
        EditResult r = addStroke(layout, ctx, pts, o);
        if (r.changed)
        {
            out.changed = true;
            out.runs.insert(out.runs.end(), r.runs.begin(), r.runs.end());
        }
    };
    // Each stretch on the drawn half, cut where it crosses the mirror plane.
    auto draw = [&](std::span<const glm::dvec3> pts, const StrokeOptions& o) {
        if (axis < 0)
            return drawOne(pts, o);
        std::vector<glm::dvec3> piece;
        for (size_t i = 0; i < pts.size(); ++i)
        {
            if (drawn(pts[i]))
            {
                if (piece.empty() && i > 0)
                {
                    const glm::dvec3 a = pts[i - 1], b = pts[i];
                    const double t = a[axis] / (a[axis] - b[axis]);
                    piece.push_back(ctx.surface.project(glm::mix(a, b, std::clamp(t, 0.0, 1.0))).point);
                }
                piece.push_back(pts[i]);
            }
            else if (!piece.empty())
            {
                const glm::dvec3 a = pts[i - 1], b = pts[i];
                const double t = a[axis] / (a[axis] - b[axis]);
                piece.push_back(ctx.surface.project(glm::mix(a, b, std::clamp(t, 0.0, 1.0))).point);
                drawOne(piece, o);
                piece.clear();
            }
        }
        drawOne(piece, o);
    };

    std::vector<std::pair<glm::dvec3, glm::dvec3>> sharp;
    UnionFind sides(m.faceCapacity());
    for (Index e = 0; e < m.edgeCapacity(); ++e)
    {
        if (!m.edgeValid(e))
            continue;
        if (dihedral(m, e) < opts.sharpAngle)
        {
            Index f[2] = {kInvalid, kInvalid};
            int i = 0;
            m.forEachEdgeCorner(e, [&](Index c) {
                if (i < 2)
                    f[i++] = m.cornerFace(c);
            });
            sides.join(f[0], f[1]);
        }
        else if (opts.outlineSharpEdges)
        {
            const glm::dvec3 a = m.position(m.edgePoint(e, 0)), b = m.position(m.edgePoint(e, 1));
            if (drawn(a) || drawn(b))
                sharp.push_back({a, b});
        }
    }
    // The sides are the work; the outline counts as one more.
    progress::Scope bar("Random panels", 1.0, progress::Cancellable);
    for (const auto& [a, b] : mergedSegments(sharp, ctx.tolerance))
    {
        bar.checkCancel();
        const glm::dvec3 ends[2] = {a, b};
        draw(ends, straight);
    }

    std::vector<Side> list;
    std::vector<int> sideOf(m.faceCapacity(), -1);
    {
        std::vector<int> byRoot(m.faceCapacity(), -1);
        for (Index f = 0; f < m.faceCapacity(); ++f)
        {
            if (!m.faceValid(f))
                continue;
            int& s = byRoot[sides.find(f)];
            if (s < 0)
            {
                s = int(list.size());
                list.emplace_back();
            }
            list[s].faces.push_back(f);
            sideOf[f] = s;
        }
    }

    std::mt19937 rng(opts.seed);
    std::uniform_real_distribution<double> unit(0.0, 1.0);
    const double spacing = ctx.spacing > 0.0 ? ctx.spacing : ctx.tolerance;
    int curved = 0;
    bar.setTotal(double(list.size() + 1));
    bar.set(1.0);
    for (size_t si = 0; si < list.size(); ++si)
    {
        bar.step();
        bar.checkCancel();
        Side& s = list[si];
        if (!frameSide(m, s))
        {
            ++curved;
            continue;
        }
        StrokeOptions o;
        o.straight = s.flat;
        o.set = set;
        const glm::dvec2 extent = s.hi - s.lo;
        const glm::dvec2 minSide = std::clamp(opts.minPanel, 0.01, 0.5) * extent;

        // A ray down onto the side at plane spot q; empty when it lands on another side or misses.
        auto onSide = [&](const glm::dvec2& q) -> std::optional<glm::dvec3> {
            // A ray straight down a mesh edge can slip between its two triangles, so a miss is tried again nudged aside.
            const double nudge = ctx.tolerance * 0.01;
            for (const glm::dvec2 d : {glm::dvec2(0.0), glm::dvec2(nudge, nudge * 0.5), glm::dvec2(-nudge * 0.5, -nudge)})
            {
                const glm::dvec3 from = s.origin + s.u * (q.x + d.x) + s.v * (q.y + d.y) + s.n * (s.above + ctx.tolerance * 4.0);
                const std::optional<SurfaceHit> hit = ctx.surface.raycast(from, -s.n);
                if (hit && hit->face < sideOf.size() && sideOf[hit->face] == int(si))
                    return hit->point;
            }
            return std::nullopt;
        };
        // Where the side ends between an inside spot and an outside one, so a cut's end lands on the border's line.
        auto edgeBetween = [&](glm::dvec2 in, glm::dvec2 out, glm::dvec3 at) {
            for (int k = 0; k < 24 && glm::distance(in, out) > ctx.tolerance * 0.05; ++k)
            {
                const glm::dvec2 mid = 0.5 * (in + out);
                if (const std::optional<glm::dvec3> p = onSide(mid))
                {
                    in = mid;
                    at = *p;
                }
                else
                    out = mid;
            }
            return at;
        };

        // Each cut is sampled across the side by rays, keeping the longest stretch on this side, its ends found exactly.
        auto cut = [&](const glm::dvec2& a, const glm::dvec2& b) {
            const int samples = std::max(2, int(std::ceil(glm::length(b - a) / std::max(spacing, 1e-9))) + 1);
            auto spot = [&](int i) { return glm::mix(a, b, double(i) / double(samples - 1)); };
            int bestFirst = 0, bestCount = 0, first = 0, count = 0;
            std::vector<glm::dvec3> hits(static_cast<size_t>(samples));
            for (int i = 0; i < samples; ++i)
            {
                if (const std::optional<glm::dvec3> p = onSide(spot(i)))
                {
                    hits[size_t(i)] = *p;
                    if (count++ == 0)
                        first = i;
                }
                else
                    count = 0;
                if (count > bestCount)
                {
                    bestCount = count;
                    bestFirst = first;
                }
            }
            if (bestCount < 2)
                return;
            const int last = bestFirst + bestCount - 1;
            std::vector<glm::dvec3> pts(hits.begin() + bestFirst, hits.begin() + last + 1);
            if (bestFirst > 0)
                pts.front() = edgeBetween(spot(bestFirst), spot(bestFirst - 1), pts.front());
            if (last < samples - 1)
                pts.back() = edgeBetween(spot(last), spot(last + 1), pts.back());
            draw(pts, o);
        };

        std::vector<Rect> todo{{s.lo, s.hi, 0}};
        while (!todo.empty())
        {
            Rect r = todo.back();
            todo.pop_back();
            const glm::dvec2 size = r.hi - r.lo;
            const bool canU = size.x >= 2.0 * minSide.x, canV = size.y >= 2.0 * minSide.y;
            if (r.depth >= opts.levels || (!canU && !canV) || (r.depth > 0 && unit(rng) > opts.splitChance))
                continue;
            // The longer side is cut more often, so panels lean towards squares.
            const int dim = canU && canV ? (unit(rng) < size.x / (size.x + size.y) ? 0 : 1) : canU ? 0 : 1;
            const double lo = r.lo[dim] + minSide[dim], hi = r.hi[dim] - minSide[dim];
            const double at = lo + (hi - lo) * unit(rng);
            glm::dvec2 a = r.lo, b = r.hi;
            a[dim] = b[dim] = at;
            cut(a, b);
            Rect first = r, second = r;
            first.hi[dim] = second.lo[dim] = at;
            first.depth = second.depth = r.depth + 1;
            todo.push_back(first);
            todo.push_back(second);
        }
    }
    if (direct)
        addLines(layout, ctx, lines, set, StrokeOptions{}.cornerAngle, out);
    if (curved > 0)
        out.note = std::to_string(curved) + (curved == 1 ? " rounded side (a cylinder or sphere) has" : " rounded sides (cylinders or spheres) have") +
                   " no random lines, since only flat sides are cut. Draw lines on them with the Layout Pencil if you want panels there.";
    std::sort(out.runs.begin(), out.runs.end());
    out.runs.erase(std::unique(out.runs.begin(), out.runs.end()), out.runs.end());
    return out;
}
} // namespace lila::layout
