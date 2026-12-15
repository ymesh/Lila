#include "retopo/Construct.h"

#include "core/Profile.h"
#include "geo/Ops.h"
#include "geo/Topology.h"

#include <algorithm>
#include <array>
#include <limits>

namespace lila::retopo
{
std::vector<RegionBorder> borderRuns(const RegionBorder& border, std::span<const uint8_t> keep)
{
    const size_t n = border.points.size();
    const size_t kept = size_t(std::count_if(keep.begin(), keep.begin() + std::ptrdiff_t(std::min(n, keep.size())), [](uint8_t k) { return k != 0; }));
    if (kept == n)
        return {border};
    std::vector<RegionBorder> out;
    if (kept == 0)
        return out;
    // A closed loop is walked from a dropped point, so a run across its start stays in one piece.
    size_t start = 0;
    if (border.closed)
        while (keep[start])
            ++start;
    RegionBorder run;
    run.closed = false;
    auto flush = [&] {
        if (run.points.size() >= 2)
            out.push_back(run);
        run.points.clear();
    };
    for (size_t k = 0; k < n; ++k)
    {
        size_t i = (start + k) % n;
        if (keep[i])
            run.points.push_back(border.points[i]);
        else
            flush();
    }
    flush();
    return out;
}

std::vector<uint8_t> overRetopo(std::span<const glm::dvec3> points, std::span<const glm::dvec3> normals, const geo::Mesh& retopo, double reach)
{
    LILA_ZONE();

    std::vector<uint8_t> over(points.size(), 0);
    if (retopo.numFaces() == 0)
        return over;
    geo::MeshBvh bvh(retopo);
    for (size_t v = 0; v < points.size() && v < normals.size(); ++v)
    {
        // Covered when a retopo face lies straight above or below it: a ray off a point past the border misses.
        const glm::dvec3 n = normals[v];
        geo::BvhHit hit;
        over[v] = bvh.raycast(points[v], n, hit, reach) || bvh.raycast(points[v], -n, hit, reach);
    }
    return over;
}

void dropSmallShells(geo::Mesh& mesh, size_t minFaces)
{
    std::vector<uint8_t> seen(mesh.faceCapacity(), 0);
    std::vector<Index> drop;
    for (Index seed = 0; seed < mesh.faceCapacity(); ++seed)
    {
        if (!mesh.faceValid(seed) || seen[seed])
            continue;
        std::vector<Index> shell, stack{seed};
        seen[seed] = 1;
        while (!stack.empty())
        {
            Index f = stack.back();
            stack.pop_back();
            shell.push_back(f);
            mesh.forEachFaceCorner(f, [&](Index c) {
                Index g = mesh.oppositeFace(mesh.cornerEdge(c), f);
                if (g != geo::kInvalid && !seen[g])
                {
                    seen[g] = 1;
                    stack.push_back(g);
                }
            });
        }
        if (shell.size() < minFaces)
            drop.insert(drop.end(), shell.begin(), shell.end());
    }
    geo::deleteFaces(mesh, drop);
}

std::vector<uint8_t> openingLoops(const geo::Mesh& mesh, std::span<const geo::EdgePath> loops)
{
    // Pieces of the mesh, by point.
    std::vector<int> piece(mesh.pointCapacity(), -1);
    int pieces = 0;
    for (Index seed = 0; seed < mesh.pointCapacity(); ++seed)
    {
        if (!mesh.pointValid(seed) || piece[seed] >= 0)
            continue;
        std::vector<Index> stack{seed};
        piece[seed] = pieces;
        while (!stack.empty())
        {
            Index p = stack.back();
            stack.pop_back();
            mesh.forEachPointEdge(p, [&](Index e) {
                Index q = mesh.edgeOtherPoint(e, p);
                if (piece[q] < 0)
                {
                    piece[q] = pieces;
                    stack.push_back(q);
                }
            });
        }
        ++pieces;
    }
    // Each piece's longest border is its outside; the others are openings in it.
    std::vector<double> length(loops.size(), 0.0);
    std::vector<int> longest(size_t(pieces), -1);
    for (size_t l = 0; l < loops.size(); ++l)
    {
        const std::vector<Index>& pts = loops[l].points;
        for (size_t i = 0; i + 1 < pts.size() + (loops[l].closed ? 1 : 0); ++i)
            length[l] += glm::length(mesh.position(pts[(i + 1) % pts.size()]) - mesh.position(pts[i]));
        if (pts.empty())
            continue;
        int& best = longest[size_t(piece[pts.front()])];
        if (best < 0 || length[l] > length[size_t(best)])
            best = int(l);
    }
    std::vector<uint8_t> out(loops.size(), 0);
    for (size_t l = 0; l < loops.size(); ++l)
        out[l] = loops[l].closed && !loops[l].points.empty() && longest[size_t(piece[loops[l].points.front()])] != int(l);
    return out;
}

void dropInsideOpenings(geo::Mesh& mesh, std::span<const RegionBorder> openings)
{
    std::vector<Index> drop;
    for (const RegionBorder& b : openings)
    {
        const size_t n = b.points.size();
        if (n < 3)
            continue;
        // The opening seen along its own normal (Newell), as a polygon in its plane.
        glm::dvec3 centre(0.0), normal(0.0);
        for (size_t i = 0; i < n; ++i)
        {
            const glm::dvec3& p = b.points[i];
            const glm::dvec3& q = b.points[(i + 1) % n];
            centre += p;
            normal += glm::dvec3((p.y - q.y) * (p.z + q.z), (p.z - q.z) * (p.x + q.x), (p.x - q.x) * (p.y + q.y));
        }
        centre /= double(n);
        if (glm::length(normal) < 1e-12)
            continue;
        normal = glm::normalize(normal);
        const glm::dvec3 u = glm::normalize(glm::abs(normal.x) < 0.9 ? glm::cross(normal, glm::dvec3(1, 0, 0)) : glm::cross(normal, glm::dvec3(0, 1, 0)));
        const glm::dvec3 v = glm::cross(normal, u);
        std::vector<glm::dvec2> poly;
        double radius = 0.0;
        for (const glm::dvec3& p : b.points)
        {
            poly.push_back({glm::dot(p - centre, u), glm::dot(p - centre, v)});
            radius = std::max(radius, glm::length(p - centre));
        }
        for (Index f = 0; f < mesh.faceCapacity(); ++f)
        {
            if (!mesh.faceValid(f))
                continue;
            const glm::dvec3 c = mesh.faceCentroid(f);
            const glm::dvec3 d = c - centre;
            if (glm::length(d) > radius || std::abs(glm::dot(d, normal)) > radius * 0.5)
                continue;
            const glm::dvec2 at(glm::dot(d, u), glm::dot(d, v));
            bool inside = false;
            for (size_t i = 0, j = n - 1; i < n; j = i++)
                if ((poly[i].y > at.y) != (poly[j].y > at.y) &&
                    at.x < (poly[j].x - poly[i].x) * (at.y - poly[i].y) / (poly[j].y - poly[i].y) + poly[i].x)
                    inside = !inside;
            if (inside)
                drop.push_back(f);
        }
    }
    geo::deleteFaces(mesh, drop);
}

bool closeGap(geo::Mesh& mesh, std::span<const Index> loop)
{
    std::vector<Index> pts(loop.begin(), loop.end());
    // The cap runs each border edge against the face already on it.
    if (const Index e = mesh.findEdge(pts[0], pts[1]); e != geo::kInvalid)
    {
        bool forward = false;
        mesh.forEachEdgeCorner(e, [&](Index c) { forward = mesh.cornerPoint(c) == pts[0]; });
        if (forward)
            std::reverse(pts.begin(), pts.end());
    }
    if (mesh.addFace(pts) != geo::kInvalid)
        return true;
    // A loop that touches itself takes a fan round a new middle point instead.
    glm::dvec3 centre(0.0);
    for (Index p : pts)
        centre += mesh.position(p);
    const Index mid = mesh.addPoint(centre / double(pts.size()));
    bool any = false;
    for (size_t i = 0; i < pts.size(); ++i)
        any |= mesh.addFace({pts[i], pts[(i + 1) % pts.size()], mid}) != geo::kInvalid;
    return any;
}


namespace
{
/** The faces using any of these points. */
std::vector<uint8_t> facesAround(const geo::Mesh& mesh, std::span<const Index> points)
{
    std::vector<uint8_t> out(mesh.faceCapacity(), 0);
    for (Index p : points)
        mesh.forEachPointEdge(p, [&](Index e) { mesh.forEachEdgeCorner(e, [&](Index c) { out[mesh.cornerFace(c)] = 1; }); });
    return out;
}
} // namespace

int growBorders(geo::Mesh& retopo, const geo::MeshBvh& reference, double edgeLength, const std::optional<geo::SymmetryPlane>& symmetry, int maxRows)
{
    LILA_ZONE();

    struct Front
    {
        std::vector<Index> points;
        /** Per point: stopped for good, against other faces or at a fold. */
        std::vector<uint8_t> stopped;
        bool active = true;
    };
    const std::vector<geo::EdgePath> loops = geo::boundaryLoops(retopo);
    const std::vector<uint8_t> opening = openingLoops(retopo, loops);
    std::vector<Front> fronts;
    for (size_t l = 0; l < loops.size(); ++l)
        if (loops[l].closed && !opening[l] && loops[l].points.size() >= 3)
            fronts.push_back({loops[l].points, std::vector<uint8_t>(loops[l].points.size(), 0)});

    int rows = 0;
    for (int row = 0; row < maxRows; ++row)
    {
        bool grew = false;
        // Every front grows a row per round, so fronts heading for each other meet about halfway.
        const geo::MeshBvh current(retopo);
        for (Front& front : fronts)
        {
            if (!front.active)
                continue;
            const std::vector<Index>& ring = front.points;
            const size_t n = ring.size();
            std::vector<double> length(n);
            double mean = 0.0;
            for (size_t i = 0; i < n; ++i)
                mean += length[i] = glm::length(retopo.position(ring[(i + 1) % n]) - retopo.position(ring[i]));
            mean /= double(n);
            if (mean >= edgeLength * 0.85)
            {
                front.active = false;
                continue;
            }
            // Off the border at right angles, along the faces' own surface, one local edge length out.
            std::vector<glm::dvec3> away(n, glm::dvec3(0.0));
            for (size_t i = 0; i < n; ++i)
            {
                const Index e = retopo.findEdge(ring[i], ring[(i + 1) % n]);
                if (e == geo::kInvalid)
                    continue;
                Index face = geo::kInvalid;
                retopo.forEachEdgeCorner(e, [&](Index c) { face = retopo.cornerFace(c); });
                if (face == geo::kInvalid)
                    continue;
                const glm::dvec3 a = retopo.position(ring[i]), b = retopo.position(ring[(i + 1) % n]);
                glm::dvec3 d = glm::cross(b - a, retopo.faceNormal(face));
                if (glm::dot(d, 0.5 * (a + b) - retopo.faceCentroid(face)) < 0.0)
                    d = -d;
                if (glm::length(d) > 1e-12)
                {
                    away[i] += glm::normalize(d);
                    away[(i + 1) % n] += glm::normalize(d);
                }
            }
            const std::vector<uint8_t> own = facesAround(retopo, ring);
            std::vector<glm::dvec3> next(n);
            std::vector<uint8_t> moves(n, 0);
            for (size_t i = 0; i < n; ++i)
            {
                if (front.stopped[i] || glm::length(away[i]) < 1e-12)
                    continue;
                const glm::dvec3 p = retopo.position(ring[i]);
                const double step = 0.5 * (length[i] + length[(i + n - 1) % n]);
                geo::BvhClosest c;
                if (!reference.closestPoint(p + glm::normalize(away[i]) * step, c))
                    continue;
                glm::dvec3 q = c.point;
                // A point on the symmetry plane stays on it, so the mirror halves still meet.
                if (symmetry && std::abs(symmetry->distance(p)) < edgeLength * 1e-3)
                    q = symmetry->project(q);
                // A point running into other retopo faces stops there for good; the rest of its front carries on.
                geo::BvhClosest hit;
                if (glm::length(q - p) < step * 0.3 || (current.closestPoint(q, hit, step * 0.75) && hit.face < own.size() && !own[hit.face]))
                {
                    front.stopped[i] = 1;
                    continue;
                }
                next[i] = q;
                moves[i] = 1;
            }
            // Neighbours whose new row would fold over itself, as round a tight corner, stop too.
            for (size_t i = 0; i < n; ++i)
            {
                const size_t j = (i + 1) % n;
                if (!moves[i] || !moves[j])
                    continue;
                const glm::dvec3 was = retopo.position(ring[j]) - retopo.position(ring[i]);
                const glm::dvec3 now = next[j] - next[i];
                if (glm::dot(was, now) <= 0.0 || glm::length(now) < length[i] * 0.3)
                {
                    moves[j] = 0;
                    front.stopped[j] = 1;
                }
            }
            if (std::count(moves.begin(), moves.end(), uint8_t(1)) < 2)
            {
                front.active = false;
                continue;
            }
            std::vector<Index> added(ring);
            for (size_t i = 0; i < n; ++i)
                if (moves[i])
                    added[i] = retopo.addPoint(next[i]);
            for (size_t i = 0; i < n; ++i)
            {
                const size_t j = (i + 1) % n;
                if (!moves[i] && !moves[j])
                    continue;
                const Index a = ring[i], b = ring[j];
                // The new face runs the shared edge against the face already on it.
                bool forward = false;
                if (const Index e = retopo.findEdge(a, b); e != geo::kInvalid)
                    retopo.forEachEdgeCorner(e, [&](Index c) { forward = retopo.cornerPoint(c) == a; });
                // Where only one end moves, the step down to the stopped end is a triangle.
                std::vector<Index> face = forward ? std::vector<Index>{b, a} : std::vector<Index>{a, b};
                const Index na = added[i], nb = added[j];
                if (forward)
                {
                    if (moves[i])
                        face.push_back(na);
                    if (moves[j])
                        face.push_back(nb);
                }
                else
                {
                    if (moves[j])
                        face.push_back(nb);
                    if (moves[i])
                        face.push_back(na);
                }
                retopo.addFace(face);
            }
            front.points = std::move(added);
            grew = true;
        }
        if (!grew)
            break;
        ++rows;
    }
    return rows;
}

namespace
{
/** Arc length along a chain of points, 0 to 1 at each point. */
std::vector<double> chainParams(const geo::Mesh& mesh, std::span<const Index> chain)
{
    std::vector<double> t(chain.size(), 0.0);
    for (size_t i = 1; i < chain.size(); ++i)
        t[i] = t[i - 1] + glm::length(mesh.position(chain[i]) - mesh.position(chain[i - 1]));
    if (t.back() > 0.0)
        for (double& v : t)
            v /= t.back();
    return t;
}

/**
 * Joins two border chains with one row of faces: quads where both advance together, a triangle where one has more
 * points. Nothing is added when the chains are farther apart than a few edges.
 */
bool zipChains(geo::Mesh& mesh, std::vector<Index> a, std::vector<Index> b, double edgeLength)
{
    auto at = [&](Index p) { return mesh.position(p); };
    if (glm::length(at(a.front()) - at(b.front())) + glm::length(at(a.back()) - at(b.back())) >
        glm::length(at(a.front()) - at(b.back())) + glm::length(at(a.back()) - at(b.front())))
        std::reverse(b.begin(), b.end());
    // Each chain is cut back to the stretch across from the other, so the strip's ends run straight across the gap.
    auto nearest = [&](const std::vector<Index>& chain, Index to) {
        size_t best = 0;
        double d = std::numeric_limits<double>::max();
        for (size_t k = 0; k < chain.size(); ++k)
            if (double l = glm::length(at(chain[k]) - at(to)); l < d)
            {
                d = l;
                best = k;
            }
        return best;
    };
    auto trim = [&](std::vector<Index>& chain, const std::vector<Index>& other) {
        size_t s0 = nearest(chain, other.front()), s1 = nearest(chain, other.back());
        if (s0 > s1)
            std::swap(s0, s1);
        chain = std::vector<Index>(chain.begin() + std::ptrdiff_t(s0), chain.begin() + std::ptrdiff_t(s1) + 1);
    };
    trim(a, b);
    trim(b, a);
    if (a.size() < 2 || b.size() < 2)
        return false;
    const std::vector<double> ta = chainParams(mesh, a), tb = chainParams(mesh, b);
    std::vector<std::vector<Index>> faces;
    // A quad whose corners nearly line up (the two chains running along each other) goes in as the two triangles that
    // split it best instead.
    auto minAngle = [&](std::initializer_list<Index> f) {
        std::vector<Index> v(f);
        double worst = 180.0;
        for (size_t k = 0; k < v.size(); ++k)
        {
            const glm::dvec3 p = at(v[(k + v.size() - 1) % v.size()]), q = at(v[k]), r = at(v[(k + 1) % v.size()]);
            const glm::dvec3 u = p - q, w = r - q;
            if (glm::length(u) > 1e-12 && glm::length(w) > 1e-12)
                worst = std::min(worst, glm::degrees(std::acos(std::clamp(glm::dot(u, w) / (glm::length(u) * glm::length(w)), -1.0, 1.0))));
        }
        return worst;
    };
    auto pushQuad = [&](std::array<Index, 4> q) {
        if (minAngle({q[0], q[1], q[2], q[3]}) >= 15.0)
        {
            faces.push_back({q[0], q[1], q[2], q[3]});
            return;
        }
        const double d02 = std::min(minAngle({q[0], q[1], q[2]}), minAngle({q[0], q[2], q[3]}));
        const double d13 = std::min(minAngle({q[0], q[1], q[3]}), minAngle({q[1], q[2], q[3]}));
        if (d02 >= d13)
        {
            faces.push_back({q[0], q[1], q[2]});
            faces.push_back({q[0], q[2], q[3]});
        }
        else
        {
            faces.push_back({q[0], q[1], q[3]});
            faces.push_back({q[1], q[2], q[3]});
        }
    };
    size_t i = 0, j = 0;
    while (i + 1 < a.size() || j + 1 < b.size())
    {
        const bool canA = i + 1 < a.size(), canB = j + 1 < b.size();
        const double nextA = canA ? ta[i + 1] : 2.0, nextB = canB ? tb[j + 1] : 2.0;
        if (canA && canB && std::abs(nextA - nextB) < 0.5 * std::min(ta[i + 1] - ta[i], tb[j + 1] - tb[j]))
        {
            pushQuad({a[i], a[i + 1], b[j + 1], b[j]});
            ++i;
            ++j;
        }
        else if (nextA <= nextB)
        {
            faces.push_back({a[i], a[i + 1], b[j]});
            ++i;
        }
        else
        {
            faces.push_back({a[i], b[j + 1], b[j]});
            ++j;
        }
    }
    // A strip with a face much longer than the edges around it isn't a gap between neighbours.
    for (const std::vector<Index>& f : faces)
        for (size_t k = 0; k < f.size(); ++k)
            if (glm::length(at(f[(k + 1) % f.size()]) - at(f[k])) > edgeLength * 4.0)
                return false;
    // The strip runs a's edges against the faces already on them.
    bool forward = false;
    if (const Index e = mesh.findEdge(a[0], a[1]); e != geo::kInvalid)
        mesh.forEachEdgeCorner(e, [&](Index c) { forward = mesh.cornerPoint(c) == a[0]; });
    bool any = false;
    for (std::vector<Index>& f : faces)
    {
        if (forward)
            std::reverse(f.begin(), f.end());
        any |= mesh.addFace(f) != geo::kInvalid;
    }
    return any;
}
} // namespace

int bridgeFacingBorders(geo::Mesh& retopo, double edgeLength, std::span<const uint8_t> openingPoint)
{
    LILA_ZONE();

    auto isOpening = [&](const geo::EdgePath& l) {
        return std::all_of(l.points.begin(), l.points.end(), [&](Index p) { return p < openingPoint.size() && openingPoint[p]; });
    };
    int bridged = 0;
    // One bridge at a time: each one changes the borders the next is found on.
    for (int round = 0; round < 64; ++round)
    {
        const std::vector<geo::EdgePath> loops = geo::boundaryLoops(retopo);
        // Per border point: the nearest point of another border within reach.
        std::vector<int> loopOf(retopo.pointCapacity(), -1);
        for (size_t l = 0; l < loops.size(); ++l)
            if (loops[l].closed && !isOpening(loops[l]))
                for (Index p : loops[l].points)
                    loopOf[p] = int(l);
        std::vector<std::vector<int>> facing(loops.size());
        for (size_t l = 0; l < loops.size(); ++l)
        {
            facing[l].assign(loops[l].points.size(), -1);
            if (!loops[l].closed || isOpening(loops[l]))
                continue;
            const size_t n = loops[l].points.size();
            for (size_t i = 0; i < n; ++i)
            {
                const glm::dvec3 p = retopo.position(loops[l].points[i]);
                const double local = 0.5 * (glm::length(retopo.position(loops[l].points[(i + 1) % n]) - p) +
                                            glm::length(retopo.position(loops[l].points[(i + n - 1) % n]) - p));
                double best = std::max(local, edgeLength) * 2.5;
                for (size_t k = 0; k < loops.size(); ++k)
                {
                    if (k == l || loopOf[loops[k].points.front()] != int(k))
                        continue;
                    for (Index q : loops[k].points)
                        if (double d = glm::length(retopo.position(q) - p); d < best)
                        {
                            best = d;
                            facing[l][i] = int(k);
                        }
                }
            }
        }
        // The longest run of points on a that face b, in order along a.
        auto run = [&](size_t a, int b) {
            const size_t n = loops[a].points.size();
            std::vector<Index> best, cur;
            size_t start = 0;
            while (start < n && facing[a][start] == b)
                ++start;
            if (start == n)
            {
                // Faces it all round: no ends to start a strip from.
                return best;
            }
            for (size_t k = 1; k <= n; ++k)
            {
                const size_t i = (start + k) % n;
                if (facing[a][i] == b)
                    cur.push_back(loops[a].points[i]);
                else
                {
                    if (cur.size() > best.size())
                        best = cur;
                    cur.clear();
                }
            }
            if (cur.size() > best.size())
                best = cur;
            return best;
        };
        bool done = false;
        for (size_t a = 0; a < loops.size() && !done; ++a)
            for (size_t b = a + 1; b < loops.size() && !done; ++b)
            {
                std::vector<Index> pa = run(a, int(b)), pb = run(b, int(a));
                if (pa.size() < 3 || pb.size() < 3)
                    continue;
                if (zipChains(retopo, pa, pb, edgeLength))
                {
                    ++bridged;
                    done = true;
                }
            }
        if (!done)
            break;
    }
    return bridged;
}
} // namespace lila::retopo
