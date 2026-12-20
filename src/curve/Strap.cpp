#include "curve/Strap.h"

#include "core/Profile.h"
#include "curve/CurveBoolean.h"
#include "curve/Fit.h"
#include "curve/Tessellate.h"
#include "geo/Ops.h"

#include <glm/gtc/constants.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtx/norm.hpp>

#include <algorithm>
#include <cmath>
#include <limits>
#include <random>

namespace lila::curve
{
namespace strapimpl
{
namespace
{
using D3 = glm::dvec3;
using D2 = glm::dvec2;

double newellAlong(const std::vector<D3>& pts, const D3& n)
{
    D3 a(0.0);
    for (size_t i = 0; i < pts.size(); ++i)
        a += glm::cross(pts[i], pts[(i + 1) % pts.size()]);
    return glm::dot(a, n);
}

void dropRepeats(std::vector<D3>& pts, bool closed)
{
    std::vector<D3> out;
    for (const D3& p : pts)
        if (out.empty() || glm::distance(out.back(), p) > 1e-7)
            out.push_back(p);
    while (closed && out.size() > 1 && glm::distance(out.front(), out.back()) <= 1e-7)
        out.pop_back();
    pts = std::move(out);
}

Spline polySpline(std::vector<D3> pts, bool closed)
{
    Spline s;
    s.kind = Kind::Poly;
    s.closed = closed;
    s.points = std::move(pts);
    s.normalize();
    return s;
}

struct PlaneBasis
{
    D3 origin, u, v, n;
    D2 to2(const D3& p) const { return {glm::dot(p - origin, u), glm::dot(p - origin, v)}; }
    D3 to3(const D2& p) const { return origin + u * p.x + v * p.y; }
};

PlaneBasis basisOf(const D3& origin, const D3& n)
{
    D3 ref = std::abs(n.x) < 0.9 ? D3(1, 0, 0) : D3(0, 1, 0);
    D3 u = glm::normalize(glm::cross(n, ref));
    return {origin, u, glm::cross(n, u), n};
}

double cross2(const D2& a, const D2& b) { return a.x * b.y - a.y * b.x; }

/** Andrew's monotone chain, counter-clockwise. */
std::vector<D2> hull(std::vector<D2> p)
{
    std::ranges::sort(p, [](const D2& a, const D2& b) { return a.x < b.x || (a.x == b.x && a.y < b.y); });
    if (p.size() < 3)
        return p;
    std::vector<D2> h(2 * p.size());
    size_t k = 0;
    for (size_t i = 0; i < p.size(); ++i)
    {
        while (k >= 2 && cross2(h[k - 1] - h[k - 2], p[i] - h[k - 2]) <= 0.0)
            --k;
        h[k++] = p[i];
    }
    for (size_t i = p.size() - 1, t = k + 1; i > 0; --i)
    {
        while (k >= t && cross2(h[k - 1] - h[k - 2], p[i - 1] - h[k - 2]) <= 0.0)
            --k;
        h[k++] = p[i - 1];
    }
    h.resize(k - 1);
    return h;
}

/** p is on the inside of the line a to b (left of it, about n), or on it. */
bool insideOf(const D3& a, const D3& b, const D3& p, const D3& n) { return glm::dot(glm::cross(b - a, p - a), n) >= -1e-9 * (1.0 + glm::length2(b - a)); }

/**
 * A strap pulled round a counter-clockwise loop: from a point it runs straight to the furthest point ahead it reaches in a
 * line no longer than span without cutting into the loop, so hollows narrower than span are bridged straight. It starts on an
 * extreme point, which any strap touches.
 */
std::vector<D3> spanHollows(const std::vector<D3>& loop, const D3& n, double span)
{
    const size_t m = loop.size();
    if (m < 4)
        return loop;
    const D3 u = glm::abs(n.x) < 0.9 ? glm::normalize(glm::cross(n, D3(1, 0, 0))) : glm::normalize(glm::cross(n, D3(0, 1, 0)));
    size_t first = 0;
    for (size_t k = 1; k < m; ++k)
        if (glm::dot(loop[k], u) > glm::dot(loop[first], u))
            first = k;
    // Bridges shorter than span can still skip a long way round a deep, narrow pocket; this bounds the search.
    const double window = span * 8.0;
    std::vector<D3> out;
    for (size_t at = 0; at < m;)
    {
        const D3& a = loop[(first + at) % m];
        out.push_back(a);
        size_t best = 1;
        double arc = glm::distance(a, loop[(first + at + 1) % m]);
        for (size_t step = 2; at + step <= m && step < m && arc <= window; ++step)
        {
            const D3& b = loop[(first + at + step) % m];
            arc += glm::distance(loop[(first + at + step - 1) % m], b);
            if (glm::distance(a, b) > span)
                continue;
            bool clear = true;
            for (size_t k = 1; k < step && clear; ++k)
                clear = insideOf(a, b, loop[(first + at + k) % m], n);
            if (clear)
                best = step;
        }
        at += best;
    }
    return out;
}

/**
 * Points moved out by distance square to their edges (tangent x up is out), mitred at corners so straight runs stay
 * distance off. Very sharp corners are held to three times the distance.
 */
std::vector<D3> offsetOut(const std::vector<D3>& p, bool closed, const D3& up, double distance)
{
    const size_t m = p.size();
    std::vector<D3> out = p;
    auto edgeOut = [&](size_t i, size_t j) {
        D3 o = glm::cross(p[j] - p[i], up);
        return glm::length(o) > 1e-12 ? glm::normalize(o) : D3(0.0);
    };
    for (size_t i = 0; i < m; ++i)
    {
        const bool hasIn = closed || i > 0, hasOut = closed || i + 1 < m;
        const D3 nIn = hasIn ? edgeOut((i + m - 1) % m, i) : D3(0.0);
        const D3 nOut = hasOut ? edgeOut(i, (i + 1) % m) : D3(0.0);
        D3 dir = nIn + nOut;
        if (glm::length(dir) < 1e-9)
            dir = hasIn ? nIn : nOut;
        if (glm::length(dir) < 1e-12)
            continue;
        dir = glm::normalize(dir);
        const double c = std::max(hasIn ? glm::dot(dir, nIn) : glm::dot(dir, nOut), 1.0 / 3.0);
        out[i] += dir * (distance / c);
    }
    return out;
}

bool insidePolygon(const std::vector<D2>& poly, const D2& p)
{
    bool in = false;
    for (size_t i = 0, j = poly.size() - 1; i < poly.size(); j = i++)
        if ((poly[i].y > p.y) != (poly[j].y > p.y) && p.x < (poly[j].x - poly[i].x) * (p.y - poly[i].y) / (poly[j].y - poly[i].y) + poly[i].x)
            in = !in;
    return in;
}

bool overlaps(const std::vector<D2>& a, const std::vector<D2>& b)
{
    return std::ranges::any_of(a, [&](const D2& p) { return insidePolygon(b, p); }) || std::ranges::any_of(b, [&](const D2& p) { return insidePolygon(a, p); });
}

/**
 * The loops widened to what the strap spans across its width: cuts in planes either side of the slash's, those touching the
 * loops flattened onto its plane and joined with them, so the strap rides over whatever rises under its edges.
 */
Splines widthEnvelope(std::span<const geo::SectionMesh> meshes, const D3& origin, const D3& n, const Splines& loops, double width)
{
    // Planes no more than half a cm apart across the width, so a ridge between two of them can't poke through.
    const int kSteps = std::clamp(int(std::ceil(width * 0.5 / 0.5)), 3, 12);
    const PlaneBasis pb = basisOf(origin, n);
    std::vector<std::vector<D2>> flat;
    for (const Spline& s : loops)
    {
        flat.emplace_back();
        for (const D3& p : s.points)
            flat.back().push_back(pb.to2(p));
    }
    std::vector<Splines> operands;
    for (const Spline& s : loops)
        operands.push_back({s});
    const size_t mainCount = flat.size();
    for (int side : {-1, 1})
        for (int k = 1; k <= kSteps; ++k)
        {
            const double d = side * width * 0.5 * k / kSteps;
            for (geo::SectionChain& c : geo::sectionChains(meshes, origin + n * d, n))
            {
                dropRepeats(c.points, c.closed);
                if (!c.closed || c.points.size() < 3)
                    continue;
                std::vector<D2> f;
                for (const D3& p : c.points)
                    f.push_back(pb.to2(p));
                if (!std::any_of(flat.begin(), flat.begin() + std::ptrdiff_t(mainCount), [&](const std::vector<D2>& m) { return overlaps(m, f); }))
                    continue;
                std::vector<D3> onPlane;
                for (const D2& q : f)
                    onPlane.push_back(pb.to3(q));
                if (newellAlong(onPlane, n) < 0.0)
                    std::ranges::reverse(onPlane);
                operands.push_back({polySpline(std::move(onPlane), true)});
            }
        }
    if (operands.size() == loops.size())
        return loops;
    CurveBooleanOptions bo;
    bo.op = BooleanOp::Union;
    bo.normal = n;
    Splines out;
    for (const Spline& s : curveBoolean(operands, bo).curves)
    {
        if (!s.closed)
            continue;
        std::vector<D3> pts = tessellate(s).points;
        dropRepeats(pts, true);
        if (pts.size() >= 3 && newellAlong(pts, n) > 0.0)
            out.push_back(polySpline(std::move(pts), true));
    }
    return out.empty() ? loops : out;
}

/** Long runs split so no piece is longer than step; the points already there, corners among them, stay. */
std::vector<D3> subdivide(const std::vector<D3>& p, bool closed, double step)
{
    std::vector<D3> out;
    const size_t segs = closed ? p.size() : p.size() - 1;
    for (size_t i = 0; i < segs; ++i)
    {
        const D3& a = p[i];
        const D3& b = p[(i + 1) % p.size()];
        const int pieces = std::max(1, int(std::ceil(glm::distance(a, b) / step)));
        for (int k = 0; k < pieces; ++k)
            out.push_back(glm::mix(a, b, double(k) / pieces));
    }
    if (!closed)
        out.push_back(p.back());
    return out;
}

double angleBetween(const D3& a, const D3& b) { return std::atan2(glm::length(glm::cross(a, b)), glm::dot(a, b)); }

/**
 * A curve through the facets of a path whose outside is tangent x up. Outward bends are passed through, bulging off the
 * chords, and inward ones are cut across, so it never goes inside the path it was given. Bends sharper than limit (radians)
 * stay corners, and a run much longer than its neighbours is a flat side and stays straight.
 */
Spline roundFacets(std::vector<D3> p, bool closed, const D3& up, double limit)
{
    constexpr double kStraight = 1e-6, kFlatRatio = 2.5;
    const size_t n = p.size(), segs = closed ? n : n - 1;
    if (n < 3 || limit <= 0.0)
        return polySpline(std::move(p), closed);
    std::vector<D3> dir(segs);
    std::vector<double> len(segs);
    for (size_t i = 0; i < segs; ++i)
    {
        dir[i] = p[(i + 1) % n] - p[i];
        len[i] = glm::length(dir[i]);
        dir[i] /= len[i];
    }
    std::vector<uint8_t> flat(segs, 0);
    for (size_t i = 0; i < segs; ++i)
    {
        const double before = closed || i > 0 ? len[(i + segs - 1) % segs] : 0.0;
        const double after = closed || i + 1 < segs ? len[(i + 1) % segs] : 0.0;
        flat[i] = len[i] > kFlatRatio * std::max(before, after);
    }

    struct Anchor
    {
        D3 at, in, out;
    };
    std::vector<Anchor> anchors;
    auto add = [&](const Anchor& a) {
        if (!anchors.empty() && glm::distance(anchors.back().at, a.at) < 1e-7)
            anchors.back().out = a.out;
        else
            anchors.push_back(a);
    };
    for (size_t i = 0; i < n; ++i)
    {
        if (!closed && (i == 0 || i + 1 == n))
        {
            const D3& d = i == 0 ? dir.front() : dir.back();
            add({p[i], d, d});
            continue;
        }
        const size_t prev = (i + segs - 1) % segs;
        const D3 &a = dir[prev], &b = dir[i];
        if (angleBetween(a, b) > limit)
            add({p[i], a, b});
        else if (glm::dot(glm::cross(a, b), up) >= 0.0)
        {
            // The tangent there of the circle through the point and its neighbours.
            const D3 t = flat[prev] ? a : flat[i] ? b : glm::normalize(a * len[i] + b * len[prev]);
            add({p[i], t, t});
        }
        else
        {
            const double cut = std::min(len[prev], len[i]) * 0.5;
            add({p[i] - a * cut, a, a});
            add({p[i] + b * cut, b, b});
        }
    }
    if (closed && anchors.size() > 1 && glm::distance(anchors.front().at, anchors.back().at) < 1e-7)
    {
        anchors.front().in = anchors.back().in;
        anchors.pop_back();
    }

    const size_t count = anchors.size();
    Spline s;
    s.kind = Kind::Bezier;
    s.closed = closed;
    s.handleL.resize(count);
    s.handleR.resize(count);
    for (const Anchor& a : anchors)
    {
        s.points.push_back(a.at);
        const HandleType type = angleBetween(a.in, a.out) > kStraight ? HandleType::Free : HandleType::Aligned;
        s.typeL.push_back(type);
        s.typeR.push_back(type);
    }
    if (!closed)
    {
        s.handleL.front() = s.points.front();
        s.handleR.back() = s.points.back();
    }
    bool curved = false;
    for (size_t i = 0; i < (closed ? count : count - 1); ++i)
    {
        const size_t j = (i + 1) % count;
        const D3 chord = anchors[j].at - anchors[i].at;
        // Handles this long make an arc of a circle when both ends leave the chord by the same angle.
        auto reach = [&](const D3& t) { return 2.0 * glm::length(chord) / (3.0 * (1.0 + std::max(0.0, glm::dot(t, glm::normalize(chord))))); };
        s.handleR[i] = anchors[i].at + anchors[i].out * reach(anchors[i].out);
        s.handleL[j] = anchors[j].at - anchors[j].in * reach(anchors[j].in);
        curved = curved || angleBetween(anchors[i].out, chord) > kStraight || angleBetween(anchors[j].in, chord) > kStraight;
    }
    if (!curved)
        return polySpline(std::move(p), closed);
    s.normalize();
    return s;
}

/** The unit normal of the face nearest p (by centroid), world space; zero with no faces. */
D3 surfaceNormalNear(std::span<const geo::SectionMesh> meshes, const D3& p)
{
    D3 best(0.0);
    double bestDist = std::numeric_limits<double>::max();
    for (const geo::SectionMesh& sm : meshes)
    {
        const glm::dmat4 toLocal = glm::inverse(sm.world);
        const D3 local = D3(toLocal * glm::dvec4(p, 1.0));
        const glm::dmat3 normalToWorld = glm::transpose(glm::dmat3(toLocal));
        for (geo::Index f = 0; f < sm.mesh->faceCapacity(); ++f)
            if (sm.mesh->faceValid(f))
                if (const double d = glm::distance2(sm.mesh->faceCentroid(f), local); d < bestDist)
                {
                    bestDist = d;
                    const D3 nw = normalToWorld * sm.mesh->faceAreaVector(f);
                    best = glm::length(nw) > 1e-12 ? glm::normalize(nw) : D3(0.0);
                }
    }
    return best;
}

/** Outward in-plane direction at each point of an open run: tangent x up. */
std::vector<D3> sideNormals(const std::vector<D3>& p, const D3& up)
{
    std::vector<D3> out(p.size(), D3(0.0));
    for (size_t i = 0; i < p.size(); ++i)
    {
        D3 t = p[std::min(i + 1, p.size() - 1)] - p[i > 0 ? i - 1 : 0];
        D3 s = glm::cross(t, up);
        out[i] = glm::length(s) > 1e-12 ? glm::normalize(s) : D3(0.0);
    }
    return out;
}

/** Corner points of the band's cross-section, x across the width, y outward. */
Profile bandProfile(double width, double thickness, double bevel)
{
    const double w = width * 0.5, h = thickness * 0.5;
    const double c = std::min({bevel, w * 0.9, h * 0.9});
    if (c <= 1e-6)
        return rectProfile(width, thickness);
    Profile p;
    p.points = {D3(-w + c, -h, 0), D3(w - c, -h, 0), D3(w, -h + c, 0), D3(w, h - c, 0),
                D3(w - c, h, 0),   D3(-w + c, h, 0), D3(-w, h - c, 0), D3(-w, -h + c, 0)};
    p.hard.assign(p.points.size(), 1);
    return p;
}

void tagFaces(geo::Mesh& m, StrapPart part)
{
    auto v = m.faceAttrs().getOrAdd<int32_t>("strapPart");
    for (geo::Index f = 0; f < m.faceCapacity(); ++f)
        if (m.faceValid(f))
            v[f] = int32_t(part);
}

/** A bead of unit radius, z from -halfLength to halfLength along the strap. */
geo::Mesh beadMesh(const StrapOptions& o, double halfLength)
{
    const int rings = std::clamp(o.beadRings, 2, 64) + std::clamp(o.beadRings, 2, 64) % 2;
    const double soft = std::clamp(o.beadRounding, 0.0, 1.0);
    std::vector<D3> outline = {D3(0, 0, -halfLength)};
    const bool square = o.beadShape == BeadShape::Cylinder && soft < 0.02;
    if (square)
        outline.insert(outline.end(), {D3(1, 0, -halfLength), D3(1, 0, halfLength)});
    for (int k = 0; k <= rings && !square; ++k)
    {
        const double t = 2.0 * k / rings - 1.0;
        double z = std::sin(t * glm::half_pi<double>()), r = k % rings ? std::cos(t * glm::half_pi<double>()) : 0.0;
        if (o.beadShape == BeadShape::Bicone)
        {
            constexpr double kEndRadius = 0.3;
            z = t * (0.4 + 0.6 * std::abs(t));
            r = 1.0 - (1.0 - kEndRadius) * (std::sqrt(z * z + soft * soft) - soft) / (std::sqrt(1.0 + soft * soft) - soft);
        }
        else if (o.beadShape == BeadShape::Cylinder)
        {
            // A superellipse: square at no rounding, round at full.
            z = std::copysign(std::pow(std::abs(z), soft), z);
            r = std::pow(r, soft);
        }
        if (r > 1e-3 && glm::distance(outline.back(), D3(r, 0, z * halfLength)) > 1e-6)
            outline.push_back(D3(r, 0, z * halfLength));
    }
    outline.push_back(D3(0, 0, halfLength));
    RevolveOptions ro;
    ro.axis = D3(0, 0, 1);
    ro.segments = std::clamp(o.beadSides, 3, 64);
    return revolve(polylineFrom(outline, false), ro);
}

/** The bead's 0 to 1 UVs (u around, v along) put on the strap's strip; length is the bead's own, cm. */
void placeBeadUvs(geo::Mesh& m, const StripUv& uv, double length)
{
    const bool along = uv.layout == UvLayout::Along;
    for (glm::vec2& c : m.cornerAttrs().get<glm::vec2>(geo::attr::uvName(0)))
    {
        const double around = c.x, run = c.y;
        c = along ? uv.rect.at(run, around) : uv.rect.at(around, run);
        if (uv.perCm > 0.0)
            c[along ? 0 : 1] = float((along ? uv.rect.lo.x : uv.rect.lo.y) + run * length * uv.perCm);
    }
}

/** A custom bead centred, its axis on z and its widest side across at unit radius. Returns its length in those units. */
double fitBead(geo::Mesh& m, const StrapBead& bead, BeadAxis axis)
{
    const int a = int(axis);
    glm::dmat3 turn(0.0);
    for (int k = 0; k < 3; ++k)
        turn[(a + k) % 3][(2 + k) % 3] = 1.0;
    m = *bead.mesh;
    geo::transformMesh(m, glm::dmat4(turn * bead.linear));
    const geo::Bounds b = m.bounds();
    const D3 size = b.max - b.min;
    const double across = std::max(size.x, size.y);
    if (across < 1e-9 || size.z < 1e-9)
        return 0.0;
    const double scale = 2.0 / across;
    geo::transformMesh(m, glm::scale(glm::dmat4(1.0), D3(scale)) * glm::translate(glm::dmat4(1.0), -b.center()));
    return size.z * scale;
}

/** Beads in a row along the centre line, each resting on the surface width / 2 below it. */
void addBeads(StrapResult& r, const Polyline& centre, const D3& up, const StrapOptions& o)
{
    constexpr size_t kMost = 20000;
    const double radius = std::max(o.width, 1e-3) * 0.5;

    struct Kind
    {
        geo::Mesh mesh;
        double length;
    };
    std::vector<Kind> kinds;
    if (o.beadShape == BeadShape::Custom)
    {
        for (const StrapBead& b : o.beads)
            if (b.mesh && b.mesh->numFaces() > 0)
                if (Kind k; (k.length = fitBead(k.mesh, b, o.beadAxis)) > 0.0)
                    kinds.push_back(std::move(k));
        if (kinds.empty())
        {
            r.warnings.push_back("custom beads need a mesh: select one with the strap and run Use Mesh as Bead");
            return;
        }
    }
    else
    {
        const double length = 2.0 * std::max(o.beadLength, 0.01);
        kinds.push_back({beadMesh(o, length * 0.5), length});
        placeBeadUvs(kinds.front().mesh, o.uv, length * radius);
    }

    struct Bead
    {
        size_t kind;
        double scale, length;
        StrapPart part;
    };
    const double L = centre.length, gap = std::max(0.0, o.beadGap), at = std::clamp(o.buckleAt, 0.0, 1.0) * L;
    std::vector<Bead> beads;
    double used = 0.0;
    bool large = o.buckle;
    std::minstd_rand random(uint32_t(o.beadSeed));
    while (beads.size() < kMost)
    {
        const size_t k = beads.size();
        Bead b{.kind = k % kinds.size(), .scale = 1.0, .length = 0.0, .part = StrapPart::Body};
        const double roll = double(random() - random.min()) / double(random.max() - random.min());
        b.scale += std::clamp(o.beadVariation, 0.0, 0.9) * (roll * 2.0 - 1.0);
        const double plain = kinds[b.kind].length * b.scale * radius;
        // A loop is laid out from its large bead; an open strap puts it where the row reaches that point.
        if (large && (centre.closed || used + plain >= at - 1e-9))
        {
            b.scale *= std::max(o.buckleScale, 0.05);
            b.part = StrapPart::Buckle;
            large = false;
        }
        else if (o.accentEvery > 0 && (k + 1) % size_t(o.accentEvery) == 0)
        {
            b.scale *= std::max(o.accentScale, 0.05);
            b.part = StrapPart::Accent;
        }
        b.length = kinds[b.kind].length * b.scale * radius;
        if (used + b.length + (centre.closed ? gap : 0.0) > L + 1e-9)
            break;
        used += b.length + gap;
        beads.push_back(b);
    }
    if (beads.empty())
    {
        r.warnings.push_back("the strap is too short for a bead");
        return;
    }
    if (beads.size() == kMost)
        r.warnings.push_back("stopped at " + std::to_string(kMost) + " beads");

    const size_t gaps = centre.closed ? beads.size() : beads.size() - 1;
    const double slack = std::max(0.0, L - (centre.closed ? used : used - gap));
    const double step = gap + (gaps ? slack / double(gaps) : 0.0);
    double s = centre.closed ? at - beads.front().length * 0.5 : gaps ? 0.0 : slack * 0.5;
    auto pointAt = [&](double d) { return centre.pointAtLength(centre.closed ? std::fmod(d + 2.0 * L, L) : d); };
    for (const Bead& b : beads)
    {
        const D3 mid = pointAt(s + b.length * 0.5);
        D3 along = pointAt(s + b.length) - pointAt(s);
        s += b.length + step;
        along -= up * glm::dot(along, up);
        if (glm::length(along) < 1e-12)
            continue;
        along = glm::normalize(along);
        const D3 out = glm::cross(along, up);
        const double size = radius * b.scale;
        glm::dmat4 place(1.0);
        place[0] = glm::dvec4(up * size, 0.0);
        place[1] = glm::dvec4(out * size, 0.0);
        place[2] = glm::dvec4(along * size, 0.0);
        place[3] = glm::dvec4(mid + out * (size - radius), 1.0);
        geo::Mesh m = kinds[b.kind].mesh;
        geo::transformMesh(m, place);
        tagFaces(m, b.part);
        r.mesh.append(m);
    }
}
} // namespace
} // namespace strapimpl

using D3 = glm::dvec3;

D3 StrapSlash::normal() const
{
    // Points on both rays at the same depth: with a ray's direction they span the plane, perspective or orthographic.
    const D3 a = start + glm::normalize(startDir) * 100.0, b = end + glm::normalize(endDir) * 100.0;
    D3 n = glm::cross(b - a, startDir);
    return glm::length(n) > 1e-12 ? glm::normalize(n) : D3(0.0);
}

bool StrapSlash::between(const D3& p) const
{
    const D3 n = normal();
    const double s1 = glm::dot(glm::cross(startDir, p - start), n);
    const double s2 = glm::dot(glm::cross(endDir, p - end), n);
    if (s1 * s2 > 0.0)
        return false;
    const D3 d1 = glm::normalize(startDir), d2 = glm::normalize(endDir);
    const D3 w = start - end;
    const double b = glm::dot(d1, d2), den = 1.0 - b * b;
    if (den < 1e-9)
        return true;
    // Converging rays meet at the eye; the mirrored wedge behind it is not what was slashed.
    const double t1 = (b * glm::dot(d2, w) - glm::dot(d1, w)) / den;
    const D3 eye = start + d1 * t1;
    return glm::dot(p - eye, d1 + d2) > 0.0;
}

StrapPathResult strapPath(std::span<const geo::SectionMesh> meshes, const StrapSlash& slash, const StrapPathOptions& o)
{
    LILA_ZONE();

    StrapPathResult r;
    const D3 n = slash.normal();
    if (glm::length(n) < 0.5)
    {
        r.warning = "the slash has no length";
        return r;
    }
    r.up = n;
    std::vector<geo::SectionChain> chains = geo::sectionChains(meshes, slash.start, n);
    Splines loops;
    std::vector<D3> open;
    double openLength = 0.0;
    for (geo::SectionChain& c : chains)
    {
        if (!std::ranges::any_of(c.points, [&](const D3& p) { return slash.between(p); }))
            continue;
        strapimpl::dropRepeats(c.points, c.closed);
        if (c.closed && c.points.size() >= 3)
        {
            if (strapimpl::newellAlong(c.points, n) < 0.0)
                std::ranges::reverse(c.points);
            loops.push_back(strapimpl::polySpline(std::move(c.points), true));
        }
        else if (!c.closed && c.points.size() >= 2)
        {
            double len = 0.0;
            for (size_t i = 1; i < c.points.size(); ++i)
                len += glm::distance(c.points[i - 1], c.points[i]);
            if (len > openLength)
            {
                openLength = len;
                open = std::move(c.points);
            }
        }
    }
    r.loops = int(loops.size());
    if (!loops.empty() && o.width > 0.0)
        loops = strapimpl::widthEnvelope(meshes, slash.start, n, loops, o.width);

    std::vector<D3> pts;
    bool closed = true;
    if (!loops.empty())
    {
        const strapimpl::PlaneBasis pb = strapimpl::basisOf(slash.start, n);
        auto hullLoop = [&] {
            std::vector<strapimpl::D2> flat;
            for (const Spline& s : loops)
                for (const D3& p : s.points)
                    flat.push_back(pb.to2(p));
            std::vector<D3> out;
            for (const strapimpl::D2& p : strapimpl::hull(std::move(flat)))
                out.push_back(pb.to3(p));
            return out;
        };
        if (loops.size() > 1 || o.taut)
            pts = hullLoop();
        else if (o.bridge > 0.0)
            pts = strapimpl::spanHollows(loops.front().points, n, o.bridge * 2.0);
        else
            pts = loops.front().points;
    }
    else if (!open.empty())
    {
        closed = false;
        // The outside of an open run is the side its faces point to, or the side facing the eye when they're edge on.
        const D3 toEye = -glm::normalize(slash.startDir + slash.endDir);
        std::vector<D3> side = strapimpl::sideNormals(open, n);
        double facing = 0.0, eyeward = 0.0;
        for (size_t i = 0; i < open.size(); ++i)
        {
            facing += glm::dot(side[i], strapimpl::surfaceNormalNear(meshes, open[i]));
            eyeward += glm::dot(side[i], toEye);
        }
        if ((std::abs(facing) > 1e-6 ? facing : eyeward) < 0.0)
            std::ranges::reverse(open);
        pts = std::move(open);
        if (o.bridge > 0.0 || o.taut)
            r.warning = "bridge and taut need a closed loop, so the open cut is followed as it is";
    }
    else
    {
        r.warning = chains.empty() ? "the slash misses the meshes" : "nothing between the slash's ends";
        return r;
    }

    strapimpl::dropRepeats(pts, closed);
    if (o.tolerance > 0.0)
    {
        std::vector<D3> kept;
        for (size_t i : simplifyIndices(pts, o.tolerance, closed))
            kept.push_back(pts[i]);
        pts = std::move(kept);
    }
    if (pts.size() < (closed ? 3u : 2u))
    {
        r.warning = "the cut is too small for a strap";
        return r;
    }
    if (closed && strapimpl::newellAlong(pts, n) < 0.0)
        std::ranges::reverse(pts);
    // Simplifying cuts chords up to the tolerance into curved surfaces; lifting by it as well keeps the strap outside.
    if (const double lift = std::max(0.0, o.gap) + std::max(0.0, o.tolerance); lift > 0.0)
        pts = strapimpl::offsetOut(pts, closed, n, lift);
    strapimpl::dropRepeats(pts, closed);
    r.path = strapimpl::roundFacets(std::move(pts), closed, n, o.cornerAngle);
    return r;
}

StrapResult makeStrap(const Spline& path, const StrapOptions& o)
{
    LILA_ZONE();

    StrapResult r;
    Polyline pl = tessellate(path);
    if (pl.size() < 2)
    {
        r.warnings.push_back("the path is too short");
        return r;
    }
    D3 up = o.up;
    if (pl.closed)
    {
        D3 a(0.0);
        for (size_t i = 0; i < pl.size(); ++i)
            a += glm::cross(pl.points[i], pl.points[(i + 1) % pl.size()]);
        up = a;
    }
    else if (glm::length(up) < 1e-12)
        up = planeNormal(pl.points, 1e-3);
    if (glm::length(up) < 1e-12)
    {
        up = D3(0, 1, 0);
        r.warnings.push_back("the path has no plane, so its outside is a guess");
    }
    up = glm::normalize(o.flip ? -up : up);

    const bool rope = o.style == StrapStyle::Rope;
    const double width = std::max(o.width, 1e-3);
    const bool beads = o.style == StrapStyle::Beads;
    const double thickness = rope || beads ? width : std::max(o.thickness, 1e-4);
    FrameOptions fo;
    fo.mode = FrameMode::FixedUp;
    fo.up = up;

    // Profiles are centred on the path; moving it out by half the thickness puts the underside on the surface.
    std::vector<D3> lifted = strapimpl::offsetOut(pl.points, pl.closed, up, thickness * 0.5);
    // Rope twists between rings, so a long straight run needs rings along it or the strands wring flat.
    if (rope)
        lifted = strapimpl::subdivide(lifted, pl.closed, std::max(std::min(o.lay / 12.0, width * 0.5), 0.05));
    Polyline centre = polylineFrom(lifted, pl.closed);
    Path p = makePath(centre, frames(centre, fo));
    r.length = p.length;

    SweepOptions so;
    so.uv = o.uv;
    if (!pl.closed)
        so.startCap = so.endCap = CapMode::Ngon;

    if (beads)
    {
        if (o.cordWidth > 0.0)
        {
            r.mesh = sweep(circleProfile(8, width * 0.5 * std::min(o.cordWidth, 1.0)), p, so).mesh;
            strapimpl::tagFaces(r.mesh, StrapPart::Cord);
        }
        strapimpl::addBeads(r, centre, up, o);
        return r;
    }
    if (rope)
    {
        const int strands = std::clamp(o.strands, 1, 12);
        const double R = width * 0.5;
        // Touching strands round the centre fill the rope's width; a little overlap hides the seam between them.
        const double rs = strands == 1 ? R : R / (1.0 + 1.0 / std::sin(glm::pi<double>() / strands)) * 1.1;
        const double d = strands == 1 ? 0.0 : R - rs;
        double turns = p.length / std::max(o.lay, 0.1);
        if (p.closed)
            turns = std::max(1.0, std::round(turns));
        const double rate = glm::two_pi<double>() * turns / std::max(p.length, 1e-9);
        so.twist = [rate](double s) { return s * rate; };
        for (int k = 0; k < strands; ++k)
        {
            const double a = glm::two_pi<double>() * k / strands;
            Profile prof = circleProfile(std::clamp(o.strandSides, 3, 64), rs);
            for (D3& q : prof.points)
                q += D3(std::cos(a) * d, std::sin(a) * d, 0.0);
            r.mesh.append(sweep(prof, p, so).mesh);
        }
    }
    else
        r.mesh = sweep(strapimpl::bandProfile(width, thickness, o.bevel), p, so).mesh;
    strapimpl::tagFaces(r.mesh, StrapPart::Body);

    if (o.buckle && o.buckleLength > 0.0)
    {
        const double len = std::min(o.buckleLength, p.length * 0.5);
        double s0 = std::clamp(o.buckleAt, 0.0, 1.0) * p.length;
        if (!p.closed)
            s0 = std::clamp(s0, len * 0.5, p.length - len * 0.5);
        double frac = 0.0;
        const size_t seg = centre.segmentAt(s0, &frac);
        const D3 at = centre.pointAtLength(s0);
        const D3 t = glm::normalize(centre.tangent(seg) * (1.0 - frac) + centre.tangent((seg + 1) % centre.size()) * frac);
        const double scale = std::max(o.buckleScale, 1.0);
        // The buckle's underside sits level with the strap's, so it stands out from the surface rather than into it.
        const double height = rope ? width * scale : thickness + 2.0 * std::max(thickness, width * 0.08);
        const D3 out = glm::normalize(glm::cross(t, up));
        const D3 mid = at + out * ((height - thickness) * 0.5);
        std::vector<D3> ends = {mid - t * (len * 0.5), mid + t * (len * 0.5)};
        Polyline bl = polylineFrom(ends, false);
        Path bp = makePath(bl, frames(bl, fo));
        SweepOptions bo;
        bo.startCap = bo.endCap = CapMode::Ngon;
        bo.uv = o.uv;
        geo::Mesh block = sweep(rope ? circleProfile(std::clamp(o.strandSides * 2, 6, 64), width * 0.5 * scale) : strapimpl::bandProfile(width * scale, height, o.bevel), bp, bo).mesh;
        strapimpl::tagFaces(block, StrapPart::Buckle);
        r.mesh.append(block);
    }
    return r;
}
} // namespace lila::curve
