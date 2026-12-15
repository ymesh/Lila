#include "retopo/Retopo.h"

#include "core/Profile.h"
#include "geo/Normals.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <map>
#include <optional>

namespace lila::retopo
{
namespace
{
/** The one other border edge at p, or kInvalid when there is none or the border branches there. */
Index nextBorderEdge(const geo::Mesh& m, Index p, Index from)
{
    Index next = geo::kInvalid;
    int count = 0;
    m.forEachPointEdge(p, [&](Index e) {
        if (e != from && m.isBoundaryEdge(e))
        {
            next = e;
            ++count;
        }
    });
    return count == 1 ? next : geo::kInvalid;
}

double turnDegrees(const glm::dvec3& a, const glm::dvec3& b, const glm::dvec3& c)
{
    glm::dvec3 u = b - a, v = c - b;
    double lu = glm::length(u), lv = glm::length(v);
    if (lu <= 0.0 || lv <= 0.0)
        return 0.0;
    return glm::degrees(std::acos(std::clamp(glm::dot(u, v) / (lu * lv), -1.0, 1.0)));
}
} // namespace

BorderRun walkBorder(const geo::Mesh& m, Index edge, double maxTurnDegrees)
{
    BorderRun run;
    if (edge >= m.edgeCapacity() || !m.edgeValid(edge) || !m.isBoundaryEdge(edge))
        return run;
    // Grows one way from `tip`, appending edges and the points they reach.
    auto grow = [&](Index tip, Index prevPoint, std::vector<Index>& edges, std::vector<Index>& points) {
        Index cur = edge;
        for (Index guard = 0; guard < m.edgeCapacity(); ++guard)
        {
            Index next = nextBorderEdge(m, tip, cur);
            if (next == geo::kInvalid)
                return false;
            Index far = m.edgeOtherPoint(next, tip);
            if (next == edge)
                return turnDegrees(m.position(prevPoint), m.position(tip), m.position(far)) <= maxTurnDegrees;
            if (turnDegrees(m.position(prevPoint), m.position(tip), m.position(far)) > maxTurnDegrees)
                return false;
            edges.push_back(next);
            points.push_back(far);
            prevPoint = tip;
            tip = far;
            cur = next;
        }
        return false;
    };
    Index a = m.edgePoint(edge, 0), b = m.edgePoint(edge, 1);
    std::vector<Index> fwdEdges, fwdPoints, backEdges, backPoints;
    if (grow(b, a, fwdEdges, fwdPoints))
    {
        // Back at the start edge: closed, and the last point reached is a.
        run.closed = true;
        fwdPoints.pop_back();
        run.edges = {edge};
        run.edges.insert(run.edges.end(), fwdEdges.begin(), fwdEdges.end());
        run.points = {a, b};
        run.points.insert(run.points.end(), fwdPoints.begin(), fwdPoints.end());
        return run;
    }
    grow(a, b, backEdges, backPoints);
    run.edges.assign(backEdges.rbegin(), backEdges.rend());
    run.edges.push_back(edge);
    run.edges.insert(run.edges.end(), fwdEdges.begin(), fwdEdges.end());
    run.points.assign(backPoints.rbegin(), backPoints.rend());
    run.points.push_back(a);
    run.points.push_back(b);
    run.points.insert(run.points.end(), fwdPoints.begin(), fwdPoints.end());
    return run;
}

namespace
{
/** A stretch of the target's outline: an open border or a hard crease. */
struct OutlineSegment
{
    Index a, b;
    bool border;
    std::array<glm::dvec3, 2> normals;
};

struct OutlineCorner
{
    Index point;
    double turn;
    std::vector<size_t> segments;
};

struct Outline
{
    std::vector<OutlineSegment> segments;
    std::vector<OutlineCorner> corners;
};

Outline outlineOf(const geo::Mesh& m, double creaseAngle)
{
    Outline out;
    const std::vector<glm::dvec3> normals = geo::faceNormals(m);
    const double creaseCos = std::cos(glm::radians(creaseAngle));
    std::map<Index, std::vector<size_t>> at;
    for (Index e = 0; e < m.edgeCapacity(); ++e)
    {
        if (!m.edgeValid(e))
            continue;
        std::vector<Index> faces;
        m.forEachEdgeCorner(e, [&](Index c) { faces.push_back(m.cornerFace(c)); });
        if (faces.empty() || faces.size() > 2)
            continue;
        const bool border = faces.size() == 1;
        if (!border && glm::dot(normals[faces[0]], normals[faces[1]]) > creaseCos)
            continue;
        for (int k : {0, 1})
            at[m.edgePoint(e, k)].push_back(out.segments.size());
        out.segments.push_back({m.edgePoint(e, 0), m.edgePoint(e, 1), border, {normals[faces.front()], normals[faces.back()]}});
    }
    for (const auto& [p, list] : at)
    {
        double turn = 180.0;
        if (list.size() == 2)
        {
            auto other = [&](size_t s) { return out.segments[s].a == p ? out.segments[s].b : out.segments[s].a; };
            turn = turnDegrees(m.position(other(list[0])), m.position(p), m.position(other(list[1])));
        }
        // A line's loose end is no corner.
        if (list.size() >= 2 && turn >= 10.0)
            out.corners.push_back({p, turn, list});
    }
    std::ranges::stable_sort(out.corners, [](const OutlineCorner& a, const OutlineCorner& b) { return a.turn > b.turn; });
    return out;
}

struct BorderPoint
{
    Index point;
    glm::dvec3 tangent, normal;
    double reach;
};

/** A face's normal, as long as twice its area. */
glm::dvec3 areaNormal(const geo::Mesh& m, const std::vector<Index>& pts)
{
    glm::dvec3 n(0.0);
    for (size_t k = 1; k + 1 < pts.size(); ++k)
        n += glm::cross(m.position(pts[k]) - m.position(pts[0]), m.position(pts[k + 1]) - m.position(pts[0]));
    return n;
}

/** How many of a face's corners turn against its normal. */
int dents(const geo::Mesh& m, const std::vector<Index>& pts)
{
    const glm::dvec3 n = areaNormal(m, pts);
    int count = 0;
    for (size_t k = 0; k < pts.size(); ++k)
    {
        const glm::dvec3 a = m.position(pts[k]), b = m.position(pts[(k + 1) % pts.size()]), c = m.position(pts[(k + 2) % pts.size()]);
        count += glm::dot(glm::cross(b - a, c - b), n) <= 0.0;
    }
    return count;
}

/** Moves p there unless that folds, dents or flattens a face, or leaves an edge a quarter of its length. */
bool moveIfSound(geo::Mesh& m, Index p, const glm::dvec3& to)
{
    const glm::dvec3 from = m.position(p);
    bool sound = true;
    m.forEachPointEdge(p, [&](Index e) {
        const glm::dvec3 q = m.position(m.edgeOtherPoint(e, p));
        sound = sound && glm::length(to - q) > 0.25 * glm::length(from - q);
    });
    for (Index f : m.pointFaces(p))
    {
        if (!sound)
            break;
        const std::vector<Index> pts = m.facePoints(f);
        const glm::dvec3 before = areaNormal(m, pts);
        const int dented = dents(m, pts);
        m.setPosition(p, to);
        const glm::dvec3 after = areaNormal(m, pts);
        sound = glm::dot(after, before) > 0.5 * glm::length(after) * glm::length(before) && glm::length(after) > 0.2 * glm::length(before) &&
                dents(m, pts) <= dented;
        m.setPosition(p, from);
    }
    if (sound)
        m.setPosition(p, to);
    return sound;
}

/** Places across a face: its middle, its edges' middles, and half way from the middle to each corner. */
void faceSamples(const geo::Mesh& m, const std::vector<Index>& pts, std::vector<glm::dvec3>& out)
{
    glm::dvec3 centre(0.0);
    for (Index p : pts)
        centre += m.position(p) / double(pts.size());
    out.push_back(centre);
    for (size_t k = 0; k < pts.size(); ++k)
    {
        const glm::dvec3 a = m.position(pts[k]), b = m.position(pts[(k + 1) % pts.size()]);
        out.push_back((a + b) * 0.5);
        out.push_back((a + centre) * 0.5);
    }
}

/** How far the faces around p are from the surface: the sum of their samples' squared distances. */
double gapAround(const geo::Mesh& m, Index p, const geo::MeshBvh& bvh)
{
    std::vector<glm::dvec3> samples;
    for (Index f : m.pointFaces(p))
        faceSamples(m, m.facePoints(f), samples);
    double sum = 0.0;
    for (const glm::dvec3& s : samples)
    {
        geo::BvhClosest c;
        if (bvh.closestPoint(s, c))
            sum += c.distance * c.distance;
    }
    return sum;
}

/** Where the surface's tangent planes under the faces around p meet best, so on a ridge or corner it is the ridge or corner. */
std::optional<glm::dvec3> planesMeet(const geo::Mesh& m, Index p, const std::vector<glm::dvec3>& targetNormals, const geo::MeshBvh& bvh)
{
    const glm::dvec3 at = m.position(p);
    glm::dmat3 a(0.0);
    glm::dvec3 b(0.0);
    int count = 0;
    for (Index f : m.pointFaces(p))
    {
        const std::vector<Index> pts = m.facePoints(f);
        const glm::dvec3 n = areaNormal(m, pts);
        std::vector<glm::dvec3> samples;
        faceSamples(m, pts, samples);
        for (const glm::dvec3& s : samples)
        {
            geo::BvhClosest c;
            if (!bvh.closestPoint(s, c) || c.face >= targetNormals.size())
                continue;
            const glm::dvec3 t = targetNormals[c.face];
            // The other side of a thin shell isn't the surface this face lies on.
            if (glm::dot(t, n) <= 0.0)
                continue;
            a += glm::outerProduct(t, t);
            b += t * glm::dot(t, c.point - at);
            ++count;
        }
    }
    if (count == 0)
        return std::nullopt;
    // Holds the directions the planes leave free.
    a += glm::dmat3(0.02 * count);
    return at + glm::inverse(a) * b;
}
} // namespace

BorderMatch matchBorder(geo::Mesh& m, const geo::Mesh& target, const BorderMatchOptions& o)
{
    LILA_ZONE();

    BorderMatch result;
    std::vector<BorderPoint> points;
    for (Index p = 0; p < m.pointCapacity(); ++p)
    {
        if (!m.pointValid(p) || (!o.active.empty() && !o.active[p]))
            continue;
        std::vector<Index> ends;
        double length = 0.0;
        m.forEachPointEdge(p, [&](Index e) {
            if (!m.isBoundaryEdge(e))
                return;
            ends.push_back(m.edgeOtherPoint(e, p));
            length += glm::length(m.position(ends.back()) - m.position(p));
        });
        if (ends.size() != 2)
            continue;
        glm::dvec3 normal(0.0);
        for (Index f : m.pointFaces(p))
            normal += areaNormal(m, m.facePoints(f));
        const glm::dvec3 along = m.position(ends[1]) - m.position(ends[0]);
        if (glm::length(normal) > 0.0 && glm::length(along) > 0.0)
            points.push_back({p, glm::normalize(along), glm::normalize(normal), 0.5 * length * o.reach});
    }
    result.points = points.size();
    if (points.empty())
        return result;
    const Outline outline = outlineOf(target, o.creaseAngle);
    if (outline.segments.empty())
    {
        result.outOfReach = points.size();
        return result;
    }

    // A crease running through the surface is easily not the outline meant, so it reaches less far than a border.
    auto reachOf = [](const BorderPoint& b, const OutlineSegment& s) { return s.border ? b.reach : 0.7 * b.reach; };
    // The thin side of a shell puts a second rim in reach, which faces the other way.
    auto facing = [](const BorderPoint& b, const OutlineSegment& s) {
        return std::max(glm::dot(b.normal, s.normals[0]), glm::dot(b.normal, s.normals[1])) >= 0.5;
    };
    // A point in reach of both edges of a right-angled corner is in reach of the corner.
    constexpr double kCornerReach = 1.42;
    std::vector<uint8_t> done(points.size(), 0);
    // Sharpest first. The slighter a corner, the closer a point has to be to it already.
    for (const OutlineCorner& c : outline.corners)
    {
        const glm::dvec3 at = target.position(c.point);
        size_t best = points.size();
        double bestDist = std::numeric_limits<double>::max();
        for (size_t i = 0; i < points.size(); ++i)
        {
            const double dist = glm::length(m.position(points[i].point) - at);
            if (done[i] || dist >= bestDist)
                continue;
            const bool fits = std::ranges::any_of(c.segments, [&](size_t s) {
                return facing(points[i], outline.segments[s]) && dist <= kCornerReach * reachOf(points[i], outline.segments[s]) * std::min(1.0, c.turn / 40.0);
            });
            if (fits)
            {
                best = i;
                bestDist = dist;
            }
        }
        if (best < points.size() && moveIfSound(m, points[best].point, at))
        {
            done[best] = 1;
            ++result.corners;
        }
    }
    for (size_t i = 0; i < points.size(); ++i)
    {
        if (done[i])
            continue;
        const glm::dvec3 from = m.position(points[i].point);
        double best = std::numeric_limits<double>::max();
        glm::dvec3 to = from;
        for (const OutlineSegment& s : outline.segments)
        {
            const glm::dvec3 a = target.position(s.a), d = target.position(s.b) - a;
            const double length = glm::length(d);
            if (length <= 0.0 || !facing(points[i], s) || std::abs(glm::dot(d / length, points[i].tangent)) < 0.4)
                continue;
            const glm::dvec3 q = a + d * std::clamp(glm::dot(from - a, d) / (length * length), 0.0, 1.0);
            const double dist = glm::length(q - from);
            if (dist <= reachOf(points[i], s) && dist < best)
            {
                best = dist;
                to = q;
            }
        }
        if (best == std::numeric_limits<double>::max())
            ++result.outOfReach;
        else if (moveIfSound(m, points[i].point, to))
            ++result.matched;
        else
            ++result.refused;
    }
    result.matched += result.corners;
    return result;
}

SurfaceFit fitToSurface(geo::Mesh& m, const geo::Mesh& target, const geo::MeshBvh& bvh, const SurfaceFitOptions& o)
{
    LILA_ZONE();

    SurfaceFit result;
    if (bvh.empty())
        return result;
    auto gap = [&] {
        double sum = 0.0;
        size_t count = 0;
        std::vector<glm::dvec3> samples;
        for (Index f = 0; f < m.faceCapacity(); ++f)
        {
            if (!m.faceValid(f))
                continue;
            samples.clear();
            faceSamples(m, m.facePoints(f), samples);
            for (const glm::dvec3& s : samples)
                if (geo::BvhClosest c; bvh.closestPoint(s, c))
                {
                    sum += c.distance * c.distance;
                    ++count;
                }
        }
        return count ? std::sqrt(sum / double(count)) : 0.0;
    };
    const std::vector<glm::dvec3> normals = geo::faceNormals(target);
    const std::vector<glm::dvec3> start(m.positions().begin(), m.positions().end());
    std::vector<double> reach(m.pointCapacity(), 0.0);
    for (Index p = 0; p < m.pointCapacity(); ++p)
    {
        if (!m.pointValid(p) || m.isBoundaryPoint(p) || m.pointFaces(p).empty() || (!o.active.empty() && !o.active[p]))
            continue;
        double length = 0.0;
        m.forEachPointEdge(p, [&](Index e) { length += glm::length(m.position(m.edgeOtherPoint(e, p)) - m.position(p)); });
        reach[p] = o.reach * length / std::max<double>(1.0, double(m.pointValence(p)));
    }

    result.gapBefore = gap();
    std::vector<uint8_t> active(m.pointCapacity(), 1), moved(m.pointCapacity(), 0);
    for (int pass = 0; pass < o.passes; ++pass)
    {
        std::vector<uint8_t> next(m.pointCapacity(), 0);
        bool any = false;
        for (Index p = 0; p < m.pointCapacity(); ++p)
        {
            if (reach[p] <= 0.0 || !active[p])
                continue;
            const std::optional<glm::dvec3> meet = planesMeet(m, p, normals, bvh);
            if (!meet)
                continue;
            const glm::dvec3 from = m.position(p);
            const double before = gapAround(m, p, bvh);
            for (double step : {1.0, 0.5, 0.25})
            {
                glm::dvec3 to = glm::mix(from, *meet, step);
                if (const double far = glm::length(to - start[p]); far > reach[p])
                    to = start[p] + (to - start[p]) * (reach[p] / far);
                geo::BvhClosest c;
                if (!bvh.closestPoint(to, c) || glm::length(c.point - from) < 0.002 * reach[p] || !moveIfSound(m, p, c.point))
                    continue;
                if (gapAround(m, p, bvh) < before * 0.999)
                {
                    moved[p] = 1;
                    any = true;
                    for (Index f : m.pointFaces(p))
                        for (Index q : m.facePoints(f))
                            next[q] = 1;
                    break;
                }
                m.setPosition(p, from);
            }
        }
        active = std::move(next);
        if (!any)
            break;
    }
    result.moved = size_t(std::ranges::count(moved, 1));
    result.gapAfter = gap();
    return result;
}
} // namespace lila::retopo
