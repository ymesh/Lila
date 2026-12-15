// Settlement: the ground a street mesh leaves bare inside its streets' width, found with polygon booleans.

#include "SettlementCore.h"

#include <lila/Profile.h>

#include <clipper2/clipper.h>
#include <tbb/parallel_for.h>
#include <tbb/parallel_invoke.h>

#include <algorithm>
#include <array>
#include <cmath>

namespace settlement
{
namespace
{
namespace C = Clipper2Lib;

/** Clipper works in integers: tenths of a millimetre. */
constexpr double kScale = 100.0;

C::Paths64 toPaths(const std::vector<std::vector<Vec2>>& rings)
{
    C::Paths64 out;
    out.reserve(rings.size());
    for (const std::vector<Vec2>& r : rings)
    {
        if (r.size() < 3)
            continue;
        C::Path64 p;
        p.reserve(r.size());
        for (const Vec2& q : r)
            p.push_back({int64_t(std::llround(q.x * kScale)), int64_t(std::llround(q.y * kScale))});
        // Every ring counter-clockwise, so a non-zero union treats them all as solid.
        if (C::Area(p) < 0.0)
            std::reverse(p.begin(), p.end());
        out.push_back(std::move(p));
    }
    return out;
}

/**
 * The region as rings without holes: a part with a hole (covered ground inside a gap) is halved across its longer side,
 * over and over, until no piece has one, so paving a piece's outline never covers what the hole left out.
 */
void holeFree(const C::Paths64& region, double minArea, int depth, std::vector<std::vector<Vec2>>& out)
{
    bool holes = false;
    for (const C::Path64& p : region)
        holes = holes || C::Area(p) < 0.0;
    if (holes && depth < 24)
    {
        const C::Rect64 b = C::GetBounds(region);
        const bool wide = b.right - b.left >= b.bottom - b.top;
        const int64_t mid = wide ? (b.left + b.right) / 2 : (b.top + b.bottom) / 2;
        const C::Rect64 halves[2] = {wide ? C::Rect64(b.left - 1, b.top - 1, mid, b.bottom + 1) : C::Rect64(b.left - 1, b.top - 1, b.right + 1, mid),
                                     wide ? C::Rect64(mid, b.top - 1, b.right + 1, b.bottom + 1) : C::Rect64(b.left - 1, mid, b.right + 1, b.bottom + 1)};
        for (const C::Rect64& h : halves)
            holeFree(C::Intersect(region, C::Paths64{h.AsPath()}, C::FillRule::NonZero), minArea, depth + 1, out);
        return;
    }
    for (const C::Path64& raw : region)
    {
        // Collinear and repeated points would let the ear clipping that triangulates a piece cut an ear outside it.
        const C::Path64 p = C::TrimCollinear(raw);
        const double a = C::Area(p) / (kScale * kScale);
        if (p.size() < 3 || a < minArea)
            continue;
        std::vector<Vec2> r;
        r.reserve(p.size());
        for (const C::Point64& q : p)
            r.push_back({double(q.x) / kScale, double(q.y) / kScale});
        out.push_back(std::move(r));
    }
}

std::vector<std::vector<Vec2>> outers(const C::Paths64& paths, double minArea)
{
    std::vector<std::vector<Vec2>> out;
    holeFree(paths, minArea, 0, out);
    return out;
}
/** Twice the signed area of a, b, c: exact in integers (coordinates stay well under 2^31). */
int64_t turn(const C::Point64& a, const C::Point64& b, const C::Point64& c)
{
    return (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x);
}

/**
 * Ear clipping, exact: an ear is cut only when no other corner lies in it or on its edges, so no triangle reaches past
 * the ring. Counter-clockwise in, triangles out; a ring it cannot finish (self-touching) gives what it cut so far.
 */
void earClipGap(C::Path64 ring, std::vector<std::vector<Vec2>>& out, double minThick = 0.05)
{
    auto vec = [](const C::Point64& q) { return Vec2(double(q.x) / kScale, double(q.y) / kScale); };
    // Slivers thinner than half a millimetre are dropped: rounding along an edge, not a crack anyone could see.
    auto keep = [&](const C::Point64& a, const C::Point64& b, const C::Point64& c) {
        const Vec2 p = vec(a), q = vec(b), r = vec(c);
        const double longest = std::max({glm::length(q - p), glm::length(r - q), glm::length(p - r)});
        if (longest > 0.0 && std::abs(cross(q - p, r - p)) / longest >= minThick)
            out.push_back({p, q, r});
    };
    // Where no ear is clear (near-collinear corners, a ring touching itself) the rules relax step by step: a corner on an
    // ear's edge no longer blocks it, then a flat corner may be cut, then any corner turning the right way.
    size_t guard = ring.size() * ring.size() + 8;
    int relax = 0;
    while (ring.size() > 3 && guard-- > 0)
    {
        bool cut = false;
        for (size_t k = 0; k < ring.size() && !cut; ++k)
        {
            const size_t n = ring.size();
            const C::Point64 &a = ring[(k + n - 1) % n], &b = ring[k], &c = ring[(k + 1) % n];
            const int64_t t = turn(a, b, c);
            if (t < 0 || (t == 0 && relax < 2))
                continue;
            bool blocked = false;
            for (size_t j = 0; j < n && !blocked && relax < 3; ++j)
            {
                if (j == k || j == (k + n - 1) % n || j == (k + 1) % n)
                    continue;
                const C::Point64& p = ring[j];
                if ((p.x == a.x && p.y == a.y) || (p.x == c.x && p.y == c.y) || (p.x == b.x && p.y == b.y))
                    continue;
                blocked = relax == 0 ? turn(a, b, p) >= 0 && turn(b, c, p) >= 0 && turn(c, a, p) >= 0
                                     : turn(a, b, p) > 0 && turn(b, c, p) > 0 && turn(c, a, p) > 0;
            }
            if (blocked)
                continue;
            keep(a, b, c);
            ring.erase(ring.begin() + std::ptrdiff_t(k));
            cut = true;
        }
        if (cut)
            relax = 0;
        else if (++relax > 3)
            return;
    }
    if (ring.size() == 3 && turn(ring[0], ring[1], ring[2]) > 0)
        keep(ring[0], ring[1], ring[2]);
}

/**
 * A counter-clockwise ring as triangles: convex pieces fan from a corner; a concave one is halved across its longer side
 * until its pieces are convex, and only past that depth clipped by ears.
 */
void convexFan(const C::Path64& raw, int depth, std::vector<std::vector<Vec2>>& out)
{
    const C::Path64 ring = C::TrimCollinear(raw);
    const size_t n = ring.size();
    if (n < 3)
        return;
    bool convex = true;
    for (size_t k = 0; k < n && convex; ++k)
        convex = turn(ring[k], ring[(k + 1) % n], ring[(k + 2) % n]) >= 0;
    if (convex)
    {
        for (size_t k = 1; k + 1 < n; ++k)
            earClipGap({ring[0], ring[k], ring[k + 1]}, out);
        return;
    }
    if (depth >= 12)
    {
        earClipGap(ring, out);
        return;
    }
    const C::Rect64 b = C::GetBounds(ring);
    const bool wide = b.right - b.left >= b.bottom - b.top;
    const int64_t mid = wide ? (b.left + b.right) / 2 : (b.top + b.bottom) / 2;
    const C::Rect64 halves[2] = {wide ? C::Rect64(b.left - 1, b.top - 1, mid, b.bottom + 1) : C::Rect64(b.left - 1, b.top - 1, b.right + 1, mid),
                                 wide ? C::Rect64(mid, b.top - 1, b.right + 1, b.bottom + 1) : C::Rect64(b.left - 1, mid, b.right + 1, b.bottom + 1)};
    for (const C::Rect64& h : halves)
        for (C::Path64 p : C::RectClip(h, C::Paths64{ring}))
        {
            if (C::Area(p) < 0.0)
                std::reverse(p.begin(), p.end());
            convexFan(p, depth + 1, out);
        }
}

/** Hole-free rings cut on a grid of cell from origin, each over its own bounds. */
std::vector<std::vector<Vec2>> gridPieces(const std::vector<std::vector<Vec2>>& rings, double cell, double minArea, Vec2 origin = Vec2(0.0))
{
    std::vector<std::vector<Vec2>> pieces, out;
    const int64_t step = std::max<int64_t>(1, int64_t(cell * kScale));
    const int64_t ox = std::llround(origin.x * kScale), oy = std::llround(origin.y * kScale);
    auto floorTo = [&](int64_t v, int64_t o) { return v - (((v - o) % step) + step) % step; };
    for (const C::Path64& ring : toPaths(rings))
    {
        const C::Rect64 b = C::GetBounds(ring);
        if (floorTo(b.left, ox) == floorTo(b.right - 1, ox) && floorTo(b.top, oy) == floorTo(b.bottom - 1, oy))
        {
            holeFree(C::Paths64{ring}, minArea, 0, pieces);
            continue;
        }
        for (int64_t x = floorTo(b.left, ox); x < b.right; x += step)
            for (int64_t y = floorTo(b.top, oy); y < b.bottom; y += step)
                holeFree(C::RectClip(C::Rect64(x, y, x + step, y + step), C::Paths64{ring}), minArea, 0, pieces);
    }
    // Triangles, so nothing downstream has to triangulate a concave piece.
    for (const C::Path64& p : toPaths(pieces))
        convexFan(p, 0, out);
    return out;
}
} // namespace

StreetGaps streetGaps(const std::vector<std::vector<Vec2>>& footprint, const std::vector<std::vector<Vec2>>& carriageway,
                      const std::vector<std::vector<Vec2>>& covered, double minArea, double cell)
{
    LILA_ZONE();

    const C::Paths64 foot = C::Union(toPaths(footprint), C::FillRule::NonZero);
    const C::Paths64 cover = C::Union(toPaths(covered), C::FillRule::NonZero);
    const C::Paths64 bare = C::Difference(foot, cover, C::FillRule::NonZero);
    if (bare.empty())
        return {};
    const C::Paths64 road = C::Union(toPaths(carriageway), C::FillRule::NonZero);
    StreetGaps out;
    const C::Paths64 inRoad = C::Intersect(bare, road, C::FillRule::NonZero), offRoad = C::Difference(bare, road, C::FillRule::NonZero);
    out.carriageway = outers(inRoad, minArea);
    out.sidewalk = outers(offRoad, minArea);
    out.carriagewayPieces = gridPieces(out.carriageway, cell, 0.5 * minArea);
    out.sidewalkPieces = gridPieces(out.sidewalk, cell, 0.5 * minArea);
    return out;
}

namespace
{
/** Whether segments ab and cd cross at a point inside both (touching at an end does not count). */
bool crosses(const C::Point64& a, const C::Point64& b, const C::Point64& c, const C::Point64& d)
{
    const int64_t d1 = turn(a, b, c), d2 = turn(a, b, d), d3 = turn(c, d, a), d4 = turn(c, d, b);
    return ((d1 > 0 && d2 < 0) || (d1 < 0 && d2 > 0)) && ((d3 > 0 && d4 < 0) || (d3 < 0 && d4 > 0));
}

/** Splices hole into ring through a bridge from the hole's corner to the nearest ring corner it can see. */
void bridgeHole(C::Path64& ring, const C::Path64& hole, const C::Paths64& rings, const C::Paths64& holes)
{
    auto clear = [&](const C::Point64& a, const C::Point64& b) {
        for (const C::Paths64* set : {&rings, &holes})
            for (const C::Path64& p : *set)
                for (size_t i = 0; i < p.size(); ++i)
                    if (crosses(a, b, p[i], p[(i + 1) % p.size()]))
                        return false;
        return true;
    };
    double best = std::numeric_limits<double>::max();
    size_t bi = 0, bj = 0;
    bool found = false;
    for (size_t j = 0; j < hole.size(); ++j)
        for (size_t i = 0; i < ring.size(); ++i)
        {
            const double dx = double(ring[i].x - hole[j].x), dy = double(ring[i].y - hole[j].y), d = dx * dx + dy * dy;
            if (d < best && clear(ring[i], hole[j]))
            {
                best = d;
                bi = i;
                bj = j;
                found = true;
            }
        }
    if (!found)
        return;
    C::Path64 out(ring.begin(), ring.begin() + std::ptrdiff_t(bi) + 1);
    for (size_t k = 0; k <= hole.size(); ++k)
        out.push_back(hole[(bj + k) % hole.size()]);
    out.insert(out.end(), ring.begin() + std::ptrdiff_t(bi), ring.end());
    ring = std::move(out);
}

/**
 * A ring split at each corner it passes twice: spikes fall away as flat pieces, a lobe wound the right way is a ring and
 * one wound the other way a hole.
 */
void splitRingAtTouches(C::Path64 ring, C::Paths64& rings, C::Paths64& holes)
{
    std::vector<C::Path64> stack{std::move(ring)};
    while (!stack.empty())
    {
        C::Path64 r = std::move(stack.back());
        stack.pop_back();
        size_t i = 0, j = 0;
        for (size_t a = 0; a < r.size() && j == 0; ++a)
            for (size_t c = a + 1; c < r.size(); ++c)
                if (r[a].x == r[c].x && r[a].y == r[c].y)
                {
                    i = a;
                    j = c;
                    break;
                }
        if (j == 0)
        {
            const double area = C::Area(r);
            if (r.size() >= 3 && area != 0.0)
                (area > 0.0 ? rings : holes).push_back(std::move(r));
            continue;
        }
        C::Path64 lobe(r.begin() + std::ptrdiff_t(i), r.begin() + std::ptrdiff_t(j)), rest(r.begin(), r.begin() + std::ptrdiff_t(i));
        rest.insert(rest.end(), r.begin() + std::ptrdiff_t(j), r.end());
        for (C::Path64* q : {&lobe, &rest})
            if (q->size() >= 3)
                stack.push_back(std::move(*q));
    }
}

/** One cell's piece of a region as counter-clockwise triangles, clipped by ears with no point added, so the cell's sides keep
 * only the points its neighbours share; a hole is bridged into the ring round it first. */
void pieceTriangles(const C::Paths64& region, std::vector<std::array<Vec2, 3>>& out)
{
    std::vector<std::vector<Vec2>> tris;
    C::Paths64 rings, holes;
    for (C::Path64 p : region)
    {
        p.erase(std::unique(p.begin(), p.end(), [](const C::Point64& a, const C::Point64& c) { return a.x == c.x && a.y == c.y; }), p.end());
        while (p.size() > 1 && p.front().x == p.back().x && p.front().y == p.back().y)
            p.pop_back();
        if (p.size() < 3)
            continue;
        splitRingAtTouches(std::move(p), rings, holes);
    }
    for (const C::Path64& h : holes)
        for (C::Path64& r : rings)
            if (C::PointInPolygon(h.front(), r) == C::PointInPolygonResult::IsInside)
            {
                bridgeHole(r, h, rings, holes);
                break;
            }
    for (const C::Path64& r : rings)
        earClipGap(r, tris, 0.0);
    for (const std::vector<Vec2>& t : tris)
        if (t.size() == 3)
            out.push_back({t[0], t[1], t[2]});
}

/**
 * A region (holes allowed) as counter-clockwise triangles, each inside one cell of the grid: halved on grid lines until it
 * is. With diagonal (1 from each cell's low corner to its high one, 2 the other way) a cell's piece is also cut on the
 * diagonal the ground is drawn with, so a top draped at its corners lies parallel to the ground under it.
 */
void cellTriangles(const C::Paths64& region, int64_t step, int64_t ox, int64_t oy, int diagonal, int depth, std::vector<std::array<Vec2, 3>>& out)
{
    if (region.empty())
        return;
    const C::Rect64 b = C::GetBounds(region);
    auto cellOf = [&](int64_t v, int64_t o) { return (v - o) >= 0 ? (v - o) / step : -((o - v + step - 1) / step); };
    const int64_t cx0 = cellOf(b.left, ox), cx1 = cellOf(b.right - 1, ox), cy0 = cellOf(b.top, oy), cy1 = cellOf(b.bottom - 1, oy);
    if ((cx0 == cx1 && cy0 == cy1) || depth > 40)
    {
        if (diagonal == 0 || depth > 40)
        {
            pieceTriangles(region, out);
            return;
        }
        const int64_t x0 = ox + cx0 * step, y0 = oy + cy0 * step, x1 = x0 + step, y1 = y0 + step;
        const std::array<C::Path64, 2> halves = diagonal == 1 ? std::array<C::Path64, 2>{C::Path64{{x0, y0}, {x1, y0}, {x1, y1}}, C::Path64{{x0, y0}, {x1, y1}, {x0, y1}}}
                                                  : std::array<C::Path64, 2>{C::Path64{{x0, y0}, {x1, y0}, {x0, y1}}, C::Path64{{x1, y0}, {x1, y1}, {x0, y1}}};
        for (const C::Path64& h : halves)
            pieceTriangles(C::Intersect(region, C::Paths64{h}, C::FillRule::NonZero), out);
        return;
    }
    C::Rect64 halves[2];
    if (cx1 - cx0 >= cy1 - cy0)
    {
        const int64_t x = ox + ((cx0 + cx1 + 1) / 2) * step;
        halves[0] = C::Rect64(b.left - 1, b.top - 1, x, b.bottom + 1);
        halves[1] = C::Rect64(x, b.top - 1, b.right + 1, b.bottom + 1);
    }
    else
    {
        const int64_t y = oy + ((cy0 + cy1 + 1) / 2) * step;
        halves[0] = C::Rect64(b.left - 1, b.top - 1, b.right + 1, y);
        halves[1] = C::Rect64(b.left - 1, y, b.right + 1, b.bottom + 1);
    }
    // The top levels split across threads, each half into its own list, joined in order so the triangles come out the same
    // as on one thread.
    if (depth < 10)
    {
        std::vector<std::array<Vec2, 3>> parts[2];
        tbb::parallel_invoke([&] { cellTriangles(C::Intersect(region, C::Paths64{halves[0].AsPath()}, C::FillRule::NonZero), step, ox, oy, diagonal, depth + 1, parts[0]); },
                             [&] { cellTriangles(C::Intersect(region, C::Paths64{halves[1].AsPath()}, C::FillRule::NonZero), step, ox, oy, diagonal, depth + 1, parts[1]); });
        for (auto& part : parts)
            out.insert(out.end(), part.begin(), part.end());
        return;
    }
    for (const C::Rect64& h : halves)
        cellTriangles(C::Intersect(region, C::Paths64{h.AsPath()}, C::FillRule::NonZero), step, ox, oy, diagonal, depth + 1, out);
}

/** cm2: pieces and holes smaller than this are crumbs left by the booleans. */
constexpr double kCrumb = 100.0;

/** The paths less every piece and hole under minArea (cm2): a dropped hole is filled. */
C::Paths64 withoutCrumbs(const C::Paths64& p, double minArea)
{
    LILA_ZONE();
    C::Paths64 out;
    for (const C::Path64& q : p)
        if (std::abs(C::Area(q)) >= minArea * kScale * kScale)
            out.push_back(q);
    return C::Union(out, C::FillRule::NonZero);
}

C::Paths64 inflate(const C::Paths64& p, double cm)
{
    LILA_ZONE();
    return C::InflatePaths(p, cm * kScale, C::JoinType::Round, C::EndType::Polygon, 2.0, 0.5 * kScale);
}
} // namespace

namespace
{
/** The street tops of in, only the parts inside clip (cell-aligned) when it is given. */
StreetRegions streetRegionsIn(const StreetRegionInput& in, const C::Rect64* clip)
{
    LILA_ZONE();

    const C::FillRule nz = C::FillRule::NonZero;
    C::Paths64 carriage = C::Union(toPaths(in.carriage), nz);
    // The footprint's holes are the blocks; one too small for a lot is an island, raised and paved or planted.
    C::PolyTree64 tree;
    {
        C::Clipper64 c;
        c.AddSubject(toPaths(in.footprint));
        c.Execute(C::ClipType::Union, nz, tree);
    }
    C::Paths64 foot, islands;
    std::function<void(const C::PolyPath64&)> walk = [&](const C::PolyPath64& node) {
        for (const auto& child : node)
        {
            const C::Path64& p = child->Polygon();
            if (child->IsHole())
            {
                if (std::abs(C::Area(p)) < in.islandArea * kScale * kScale)
                {
                    C::Path64 solid = p;
                    std::reverse(solid.begin(), solid.end());
                    islands.push_back(std::move(solid));
                }
                else
                    foot.push_back(p);
            }
            else
                foot.push_back(p);
            walk(*child);
        }
    };
    walk(tree);
    foot = C::Union(foot, islands, nz);
    // Curb returns: the carriageway closed round each junction, inside the footprint so a corner never reaches a lot.
    if (in.fillet > 0.0 && !in.filletZones.empty())
    {
        const C::Paths64 closed = inflate(inflate(carriage, in.fillet), -in.fillet);
        const C::Paths64 add = C::Intersect(C::Intersect(C::Difference(closed, carriage, nz), C::Union(toPaths(in.filletZones), nz), nz), foot, nz);
        carriage = C::Union(carriage, add, nz);
    }
    C::Paths64 walkway = C::Difference(foot, carriage, nz);
    // Slivers and points narrower than twice sliver are cut back to where the sidewalk has its width.
    if (in.sliver > 0.0)
    {
        const C::Paths64 body = inflate(inflate(walkway, -in.sliver), in.sliver);
        walkway = C::Intersect(walkway, inflate(body, 1.05 * in.sliver), nz);
        // Needles left on the body (where a curb return leaves its curb) are cut back to it.
        const C::Paths64 core = inflate(inflate(walkway, -4.0), 4.0);
        walkway = C::Intersect(walkway, inflate(core, 4.5), nz);
    }
    // Crumbs (pieces and holes under a hand's breadth) and near-straight corners go, so nothing left is too thin to
    // triangulate. What was cut, closed or dropped goes to the road, so the two meet on the same points everywhere.
    walkway = withoutCrumbs(C::SimplifyPaths(walkway, 0.2 * kScale), kCrumb);
    carriage = withoutCrumbs(C::Difference(foot, walkway, nz), kCrumb);
    C::Paths64 grass;
    for (const C::Path64& isl : islands)
        for (const C::Path64& core : inflate(C::Paths64{isl}, -in.plantInset))
            if (C::Area(core) > in.plantArea * kScale * kScale)
                grass.push_back(core);
    grass = C::Intersect(walkway, grass, nz);
    C::Paths64 paved = grass.empty() ? walkway : C::Difference(walkway, grass, nz);

    if (clip)
    {
        const C::Paths64 box{clip->AsPath()};
        carriage = C::Intersect(carriage, box, nz);
        paved = C::Intersect(paved, box, nz);
        grass = C::Intersect(grass, box, nz);
    }
    StreetRegions out;
    const int64_t step = std::max<int64_t>(1, int64_t(in.cell * kScale));
    const int64_t ox = std::llround(in.origin.x * kScale), oy = std::llround(in.origin.y * kScale);
    C::Paths64 left = carriage;
    for (const auto& [surface, zone] : in.surfaces)
    {
        const C::Paths64 part = withoutCrumbs(C::Intersect(left, C::Union(toPaths(zone), nz), nz), 2.0);
        if (part.empty())
            continue;
        left = C::Difference(left, part, nz);
        const size_t from = out.road.size();
        cellTriangles(part, step, ox, oy, in.diagonal, 0, out.road);
        out.roadSurface.resize(out.road.size(), surface);
        (void)from;
    }
    cellTriangles(left, step, ox, oy, in.diagonal, 0, out.road);
    out.roadSurface.resize(out.road.size(), in.defaultSurface);
    cellTriangles(paved, step, ox, oy, in.diagonal, 0, out.walk);
    out.walkGrass.resize(out.walk.size(), 0);
    cellTriangles(grass, step, ox, oy, in.diagonal, 0, out.walk);
    out.walkGrass.resize(out.walk.size(), 1);
    return out;
}

/**
 * The rings whose bounds reach into box, cut to it. Every ring is solid (toPaths turns them all counter-clockwise), so a
 * ring that runs far past the box, such as a long street, comes in as only its part in the box.
 */
std::vector<std::vector<Vec2>> ringsNear(const std::vector<std::vector<Vec2>>& rings, const std::vector<std::pair<Vec2, Vec2>>& bounds, Vec2 lo, Vec2 hi)
{
    std::vector<std::vector<Vec2>> out, cut;
    for (size_t i = 0; i < rings.size(); ++i)
    {
        const auto& [a, b] = bounds[i];
        if (b.x < lo.x || a.x > hi.x || b.y < lo.y || a.y > hi.y)
            continue;
        (a.x >= lo.x && a.y >= lo.y && b.x <= hi.x && b.y <= hi.y ? out : cut).push_back(rings[i]);
    }
    if (cut.empty())
        return out;
    const C::Rect64 box(std::llround(lo.x * kScale), std::llround(lo.y * kScale), std::llround(hi.x * kScale), std::llround(hi.y * kScale));
    for (const C::Path64& p : C::RectClip(box, toPaths(cut)))
    {
        std::vector<Vec2> ring;
        ring.reserve(p.size());
        for (const C::Point64& q : p)
            ring.push_back({double(q.x) / kScale, double(q.y) / kScale});
        out.push_back(std::move(ring));
    }
    return out;
}

std::vector<std::pair<Vec2, Vec2>> boundsOf(const std::vector<std::vector<Vec2>>& rings)
{
    std::vector<std::pair<Vec2, Vec2>> out(rings.size(), {Vec2(1e300), Vec2(-1e300)});
    for (size_t i = 0; i < rings.size(); ++i)
        for (const Vec2& p : rings[i])
        {
            out[i].first = glm::min(out[i].first, p);
            out[i].second = glm::max(out[i].second, p);
        }
    return out;
}
} // namespace

StreetRegions streetRegions(const StreetRegionInput& in)
{
    LILA_ZONE();

    // A town is cut in tiles on the cell grid, in parallel: each tile sees the streets within a margin past it (wider than any
    // curb return, sliver or island) and keeps only its own tops, so the tiles meet on cell lines.
    constexpr double kMargin = 5000.0;
    const std::vector<std::pair<Vec2, Vec2>> footBounds = boundsOf(in.footprint);
    Vec2 lo(1e300), hi(-1e300);
    for (const auto& [a, b] : footBounds)
    {
        lo = glm::min(lo, a);
        hi = glm::max(hi, b);
    }
    const double cell = std::max(1.0, in.cell);
    const double tile = std::max(cell, std::round(in.tile / cell) * cell);
    if (in.tile <= 0.0 || footBounds.empty() || (hi.x - lo.x <= 1.5 * tile && hi.y - lo.y <= 1.5 * tile))
        return streetRegionsIn(in, nullptr);
    const int64_t tx0 = int64_t(std::floor((lo.x - in.origin.x) / tile)), tx1 = int64_t(std::floor((hi.x - in.origin.x) / tile));
    const int64_t ty0 = int64_t(std::floor((lo.y - in.origin.y) / tile)), ty1 = int64_t(std::floor((hi.y - in.origin.y) / tile));
    const std::vector<std::pair<Vec2, Vec2>> carriageBounds = boundsOf(in.carriage), filletBounds = boundsOf(in.filletZones);
    std::vector<std::vector<std::pair<Vec2, Vec2>>> surfaceBounds;
    for (const auto& [surface, zone] : in.surfaces)
        surfaceBounds.push_back(boundsOf(zone));
    const size_t nx = size_t(tx1 - tx0 + 1), ny = size_t(ty1 - ty0 + 1);
    std::vector<StreetRegions> tiles(nx * ny);
    // The settings without the rings, which each tile picks for itself.
    StreetRegionInput shell = in;
    shell.carriage.clear(), shell.footprint.clear(), shell.filletZones.clear();
    for (auto& [surface, zone] : shell.surfaces)
        zone.clear();
    tbb::parallel_for(size_t(0), tiles.size(), [&](size_t k) {
        const double x0 = in.origin.x + double(tx0 + int64_t(k % nx)) * tile, y0 = in.origin.y + double(ty0 + int64_t(k / nx)) * tile;
        const Vec2 near0(x0 - kMargin, y0 - kMargin), near1(x0 + tile + kMargin, y0 + tile + kMargin);
        StreetRegionInput t = shell;
        t.footprint = ringsNear(in.footprint, footBounds, near0, near1);
        if (t.footprint.empty())
            return;
        t.carriage = ringsNear(in.carriage, carriageBounds, near0, near1);
        t.filletZones = ringsNear(in.filletZones, filletBounds, near0, near1);
        for (size_t z = 0; z < t.surfaces.size(); ++z)
            t.surfaces[z].second = ringsNear(in.surfaces[z].second, surfaceBounds[z], near0, near1);
        const C::Rect64 clip(std::llround(x0 * kScale), std::llround(y0 * kScale), std::llround((x0 + tile) * kScale), std::llround((y0 + tile) * kScale));
        tiles[k] = streetRegionsIn(t, &clip);
    });
    StreetRegions out;
    for (StreetRegions& t : tiles)
    {
        out.road.insert(out.road.end(), t.road.begin(), t.road.end());
        out.roadSurface.insert(out.roadSurface.end(), t.roadSurface.begin(), t.roadSurface.end());
        out.walk.insert(out.walk.end(), t.walk.begin(), t.walk.end());
        out.walkGrass.insert(out.walkGrass.end(), t.walkGrass.begin(), t.walkGrass.end());
    }
    return out;
}

namespace
{
Polygon largestOf(const C::Paths64& pieces)
{
    const C::Path64* best = nullptr;
    double bestArea = 0.0;
    for (const C::Path64& p : pieces)
        if (const double ar = C::Area(p); ar > bestArea)
        {
            bestArea = ar;
            best = &p;
        }
    Polygon out;
    if (!best)
        return out;
    for (const C::Point64& q : C::TrimCollinear(*best))
        out.pts.push_back({double(q.x) / kScale, double(q.y) / kScale});
    return out;
}
} // namespace

Polygon largestOutside(const Polygon& a, const std::vector<std::vector<Vec2>>& cut)
{
    return largestOf(C::Difference(toPaths({a.pts}), C::Union(toPaths(cut), C::FillRule::NonZero), C::FillRule::NonZero));
}

std::vector<Polygon> piecesInside(const Polygon& a, const Polygon& within)
{
    std::vector<Polygon> out;
    for (const C::Path64& p : C::Intersect(toPaths({a.pts}), toPaths({within.pts}), C::FillRule::NonZero))
    {
        if (C::Area(p) <= 0.0)
            continue;
        Polygon q;
        for (const C::Point64& v : C::TrimCollinear(p))
            q.pts.push_back({double(v.x) / kScale, double(v.y) / kScale});
        if (q.size() >= 3)
            out.push_back(std::move(q));
    }
    return out;
}

Polygon largestInside(const Polygon& a, const Polygon& within)
{
    return largestOf(C::Intersect(toPaths({a.pts}), toPaths({within.pts}), C::FillRule::NonZero));
}
} // namespace settlement
