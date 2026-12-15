// Settlement: road and sidewalk meshes swept along the road network's cross-sections, junction patches with curb
// returns at the corners, and crosswalk stripes.

#include "Streetscape.h"

#include <lila/MeshOps.h>
#include <lila/Profile.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <map>
#include <unordered_map>
#include <memory>
#include <numeric>

namespace settlement
{
namespace
{
inline Vec2 roadFlat(const glm::dvec3& p) { return {p.x, p.z}; }
/** The kerb side a driver has on the right, seen from above with Y up. */
inline Vec2 rightSide(Vec2 d) { return {-d.y, d.x}; }

/** Points along a polyline no further apart than seg, the polyline's own corners kept. */
std::vector<glm::dvec3> resample(const std::vector<glm::dvec3>& pts, double seg)
{
    std::vector<glm::dvec3> out;
    for (size_t k = 0; k + 1 < pts.size(); ++k)
    {
        const int n = std::max(1, int(std::ceil(glm::length(roadFlat(pts[k + 1]) - roadFlat(pts[k])) / seg)));
        for (int i = 0; i < n; ++i)
            out.push_back(pts[k] + (pts[k + 1] - pts[k]) * (double(i) / n));
    }
    if (!pts.empty())
        out.push_back(pts.back());
    return out;
}

/** Mitred right-hand offsets per point: the unit side times the mitre length. */
std::vector<Vec2> mitres(const std::vector<glm::dvec3>& pts)
{
    std::vector<Vec2> out(pts.size(), Vec2(0.0));
    auto dirAt = [&](size_t a, size_t b) {
        const Vec2 d = roadFlat(pts[b]) - roadFlat(pts[a]);
        const double len = glm::length(d);
        return len > 1e-9 ? d / len : Vec2(0.0);
    };
    for (size_t k = 0; k < pts.size(); ++k)
    {
        const Vec2 d0 = k > 0 ? dirAt(k - 1, k) : Vec2(0.0), d1 = k + 1 < pts.size() ? dirAt(k, k + 1) : Vec2(0.0);
        Vec2 d = d0 + d1;
        if (glm::length(d) < 1e-9)
            d = glm::length(d1) > 0.0 ? d1 : d0;
        if (glm::length(d) < 1e-9)
            continue;
        d /= glm::length(d);
        const Vec2 n = rightSide(d);
        const Vec2 ref = glm::length(d1) > 0.0 ? rightSide(d1) : rightSide(d0);
        const double c = std::max(glm::dot(n, ref), 0.5); // mitres longer than 2x are clipped
        out[k] = n / c;
    }
    return out;
}

/**
 * Unfolds a line drawn beside centre (point for point) where it loops round the inside of a bend tighter than its offset:
 * the points between where it crosses itself go to the crossing, and any left running backwards go to their neighbour, so
 * a ribbon between the two pinches instead of folding over itself.
 */
void unfold(std::vector<Vec2>& side, const std::vector<Vec2>& centre)
{
    const size_t n = side.size();
    if (n < 4)
        return;
    double reach = 0.0;
    for (size_t i = 0; i < n; ++i)
        reach = std::max(reach, glm::length(side[i] - centre[i]));
    // A loop closes within a few offsets of centre line; past that, crossings are other parts of the road.
    const double window = 4.0 * reach + 1.0;
    for (size_t i = 0; i + 2 < n; ++i)
    {
        const Vec2 p = side[i], r = side[i + 1] - p;
        double along = 0.0;
        size_t hit = 0;
        Vec2 at(0.0);
        for (size_t j = i + 2; j + 1 < n && along <= window; ++j)
        {
            along += glm::length(centre[j] - centre[j - 1]);
            const Vec2 q = side[j], sq = side[j + 1] - q;
            const double den = cross(r, sq);
            if (std::abs(den) < 1e-12)
                continue;
            const double t = cross(q - p, sq) / den, u = cross(q - p, r) / den;
            if (t >= 0.0 && t < 1.0 && u > 0.0 && u <= 1.0)
            {
                hit = j;
                at = p + r * t;
            }
        }
        if (hit == 0)
            continue;
        for (size_t k = i + 1; k <= hit; ++k)
            side[k] = at;
        i = hit - 1;
    }
    // Steps nearly square to the centre line count too: they leave slivers that fold at the slightest turn.
    auto backwards = [&](size_t i) {
        const Vec2 a = side[i + 1] - side[i], b = centre[i + 1] - centre[i];
        return glm::dot(a, b) < 0.1 * glm::length(a) * glm::length(b);
    };
    for (size_t i = n - 1; i-- > 0;)
        if (backwards(i))
            side[i] = side[i + 1];
    for (size_t i = 0; i + 1 < n; ++i)
        if (backwards(i))
            side[i + 1] = side[i];
}

/**
 * Points off out along the mitred sides, unfolded round the inside of bends tighter than off.
 */
std::vector<Vec2> offsetRoadEdge(const std::vector<glm::dvec3>& pts, const std::vector<Vec2>& side, double off)
{
    std::vector<Vec2> out(pts.size());
    for (size_t i = 0; i < pts.size(); ++i)
        out[i] = roadFlat(pts[i]) + side[i] * off;
    if (std::abs(off) < 1e-6)
        return out;
    std::vector<Vec2> centre(pts.size());
    for (size_t i = 0; i < pts.size(); ++i)
        centre[i] = roadFlat(pts[i]);
    unfold(out, centre);
    return out;
}

/**
 * The back edge of a curb return: the curb line moved out to the sidewalk's width, from back0 to back1 (the sidewalks'
 * own back corners), pinched where the corner is tighter than the sidewalk is wide. Empty where the corner cannot have one.
 */
std::vector<Vec2> returnBack(const std::vector<Vec2>& kerb, Vec2 back0, Vec2 back1)
{
    const size_t n = kerb.size();
    std::vector<Vec2> out(kerb);
    if (n < 2)
        return out;
    out.front() = back0;
    out.back() = back1;
    const double w0 = glm::length(back0 - kerb.front()), w1 = glm::length(back1 - kerb.back());
    const double turn = cross(kerb[1] - kerb[0], back0 - kerb[0]) >= 0.0 ? 1.0 : -1.0;
    // Ends on opposite sides of the curb: roads meeting at too sharp an angle for their trimmed ends, which overlap.
    if (cross(kerb.back() - kerb[n - 2], back1 - kerb.back()) * turn <= 0.0)
        return {};
    for (size_t i = 1; i + 1 < n; ++i)
    {
        const Vec2 d = kerb[i + 1] - kerb[i - 1];
        const double len = glm::length(d);
        if (len > 1e-9)
            out[i] = kerb[i] + Vec2(-d.y, d.x) / len * (turn * glm::mix(w0, w1, double(i) / double(n - 1)));
    }
    unfold(out, kerb);
    return out;
}

double areaXZ(std::span<const glm::dvec3> pts)
{
    double a = 0.0;
    for (size_t k = 0; k < pts.size(); ++k)
    {
        const glm::dvec3 &p = pts[k], &q = pts[(k + 1) % pts.size()];
        a += p.x * q.z - q.x * p.z;
    }
    return 0.5 * a;
}

/** Builds one welded mesh with its per-face attributes, written once every face is in. */
struct MeshBuilder
{
    explicit MeshBuilder(geo::Mesh& m) : mesh(m) {}

    geo::Mesh& mesh;
    std::vector<int32_t> part, surface, line, junction;
    std::map<std::array<int64_t, 3>, geo::Index> welded;

    /** Points closer than a millimetre are one point, so the pieces share edges and shade smooth across them. */
    geo::Index point(const glm::dvec3& q)
    {
        const std::array<int64_t, 3> key{std::llround(q.x * 10.0), std::llround(q.y * 10.0), std::llround(q.z * 10.0)};
        const auto [it, added] = welded.try_emplace(key, 0);
        if (added)
            it->second = mesh.addPoint(q);
        return it->second;
    }

    /** A face facing up (clockwise in x, z), or for walls as given. Returns its area from above, m2. */
    double face(std::vector<glm::dvec3> pts, RoadPart p, Surface s, int lineId, int junctionId, bool wall = false)
    {
        const double a = areaXZ(pts);
        if (!wall && a > 0.0)
            std::reverse(pts.begin(), pts.end());
        std::vector<geo::Index> ids;
        for (const glm::dvec3& q : pts)
            if (const geo::Index id = point(q); std::find(ids.begin(), ids.end(), id) == ids.end())
                ids.push_back(id);
        if (ids.size() < 3 || mesh.addFace(ids) == geo::kInvalid)
            return 0.0;
        part.push_back(int32_t(p));
        surface.push_back(int32_t(s));
        line.push_back(lineId);
        junction.push_back(junctionId);
        return wall ? 0.0 : std::abs(a) / kM2;
    }

    void finish()
    {
        const std::pair<const char*, std::vector<int32_t>*> layers[] = {{"part", &part}, {"surface", &surface}, {"line", &line}, {"junction", &junction}};
        for (const auto& [name, values] : layers)
            mesh.faceAttrs().add(name, geo::AttrType::Int);
        for (const auto& [name, values] : layers)
        {
            std::span<int32_t> out = mesh.faceAttrs().get<int32_t>(name);
            std::copy(values->begin(), values->begin() + std::min(values->size(), out.size()), out.begin());
        }
        // Smooth over the draped ground, hard along curbs and skirts.
        geo::setHardEdgesByAngle(mesh, 40.0);
    }
};

/** A quadratic corner from a to b whose tangents run along da and db (both pointing away from the junction). */
std::vector<Vec2> corner(Vec2 a, Vec2 da, Vec2 b, Vec2 db, int steps)
{
    // The control point is where the two kerb lines meet, behind both ends; otherwise the corner is straight.
    Vec2 c = 0.5 * (a + b);
    const double den = cross(da, db);
    if (std::abs(den) > 1e-6)
    {
        const double t = cross(b - a, db) / den, s = cross(b - a, da) / den;
        if (t < 0.0 && s < 0.0)
            c = a + da * t;
    }
    std::vector<Vec2> out;
    for (int i = 0; i <= steps; ++i)
    {
        const double t = double(i) / steps;
        out.push_back((1 - t) * (1 - t) * a + 2 * (1 - t) * t * c + t * t * b);
    }
    return out;
}
} // namespace

const char* surfaceName(Surface s)
{
    switch (s)
    {
    case Surface::Asphalt: return "asphalt";
    case Surface::Cobble: return "cobble";
    case Surface::Earth: return "earth";
    case Surface::Paving: return "paving";
    }
    return "asphalt";
}

bool parseSurface(std::string_view name, Surface* out)
{
    for (Surface s : {Surface::Asphalt, Surface::Cobble, Surface::Earth, Surface::Paving})
        if (name == surfaceName(s))
        {
            *out = s;
            return true;
        }
    return false;
}

bool medievalStyle(const Layout& l)
{
    const std::string& n = l.profile.name;
    return n == "hamlet" || n == "streetVillage" || n.find("medieval") != std::string::npos || n.find("castrum") != std::string::npos ||
           n.find("medina") != std::string::npos || n.find("fantasy") != std::string::npos;
}

Surface streetSurface(const Layout& l, StreetClass c, const RoadProfile& p)
{
    if (medievalStyle(l))
        return c <= StreetClass::Collector ? Surface::Cobble : Surface::Earth;
    if (p.lanes == 0)
        return Surface::Paving;
    if (p.name == "track")
        return Surface::Earth;
    return Surface::Asphalt;
}

RoadSection roadSection(const Layout& l, const StreetLine& line, bool allowKerbless)
{
    const RoadProfile& p = l.roads[size_t(line.profile)];
    RoadSection s;
    s.surface = streetSurface(l, line.cls, p);
    const double f = p.width() > 1e-6 ? line.width / p.width() : 1.0;
    s.median = p.median * f;
    s.carriage = 0.5 * (p.lanes * p.laneWidth + p.median) * f + p.parking * f;
    s.sidewalk = p.sidewalk * f;
    s.verge = p.verge * f;
    if (p.lanes == 0)
    {
        // Footpaths and stairs: all of it is walked on.
        s.carriage = s.verge = s.median = 0.0;
        s.sidewalk = 0.5 * line.width;
    }
    if (allowKerbless && medievalStyle(l))
    {
        s.kerbless = true;
        s.carriage = 0.5 * line.width;
        s.sidewalk = s.verge = s.median = 0.0;
    }
    return s;
}

RoadMeshes roadMeshes(const Layout& l, const RoadNetwork& net, const Ground& ground, const RoadMeshOptions& o)
{
    LILA_ZONE();

    RoadMeshes out;
    MeshBuilder roads{out.roads}, walks{out.sidewalks}, marks{out.markings};
    const double seg = std::max(std::min(o.segment, ground.isPlane() ? o.segment : std::max(ground.cellSize(), 50.0)), 10.0);
    std::vector<RoadSection> sections;
    for (const StreetLine& line : net.lines)
        {
        RoadSection sec = roadSection(l, line, !o.forceSurface);
        if (o.forceSurface)
            sec.surface = o.surface;
        sections.push_back(sec);
    }

    // Roads: each band of the cross-section swept between consecutive samples.
    for (size_t k = 0; k < net.lines.size(); ++k)
    {
        const StreetLine& line = net.lines[k];
        const RoadSection& s = sections[k];
        if (line.pts.size() < 2)
            continue;
        const std::vector<glm::dvec3> pts = resample(line.pts, seg);
        const std::vector<Vec2> side = mitres(pts);
        std::map<double, std::vector<Vec2>> lines;
        auto at = [&](size_t i, double off, double up) {
            auto it = lines.find(off);
            if (it == lines.end())
                it = lines.emplace(off, offsetRoadEdge(pts, side, off)).first;
            const Vec2 q = it->second[i];
            const double h = line.surface ? pts[i].y : ground.surfaceHeight(q);
            return glm::dvec3(q.x, h + o.lift + up, q.y);
        };
        auto band = [&](MeshBuilder& m, double a, double b, double upA, double upB, RoadPart part, Surface surf) {
            double area = 0.0;
            for (size_t i = 0; i + 1 < pts.size(); ++i)
                area += m.face({at(i, a, upA), at(i + 1, a, upA), at(i + 1, b, upB), at(i, b, upB)}, part, surf, int(k), -1);
            return area;
        };
        // A vertical face at offset off from lo to hi, facing the right-hand side when facing is positive.
        auto wall = [&](MeshBuilder& mb, double off, double lo, double hi, double facing, RoadPart part, Surface surf) {
            for (size_t i = 0; i + 1 < pts.size(); ++i)
            {
                std::vector<glm::dvec3> q = {at(i, off, lo), at(i + 1, off, lo), at(i + 1, off, hi), at(i, off, hi)};
                if (facing < 0.0)
                    std::reverse(q.begin(), q.end());
                mb.face(q, part, surf, int(k), -1, true);
            }
        };
        const double skirtDown = -o.lift - o.skirt;
        if (s.kerbless)
        {
            out.roadArea += band(roads, -s.carriage, 0.0, 0.0, -o.gutter, RoadPart::Carriageway, s.surface);
            out.roadArea += band(roads, 0.0, s.carriage, -o.gutter, 0.0, RoadPart::Carriageway, s.surface);
            if (o.skirt > 0.0)
                for (double sign : {-1.0, 1.0})
                    wall(roads, sign * s.carriage, skirtDown, 0.0, sign, RoadPart::Skirt, s.surface);
            continue;
        }
        const double m = 0.5 * s.median;
        if (s.carriage > m)
        {
            out.roadArea += band(roads, -s.carriage, -m, 0.0, 0.0, RoadPart::Carriageway, s.surface);
            out.roadArea += band(roads, m, s.carriage, 0.0, 0.0, RoadPart::Carriageway, s.surface);
        }
        if (m > 0.0)
        {
            out.sidewalkArea += band(walks, -m, m, o.curb, o.curb, RoadPart::Median, Surface::Paving);
            wall(walks, -m, 0.0, o.curb, -1.0, RoadPart::Curb, Surface::Paving);
            wall(walks, m, 0.0, o.curb, 1.0, RoadPart::Curb, Surface::Paving);
        }
        const bool raised = s.sidewalk > 0.0;
        const double kerbUp = raised ? o.curb : 0.0;
        for (double sign : {-1.0, 1.0})
        {
            const double in = sign * s.carriage, mid = sign * (s.carriage + s.sidewalk), outer = sign * s.half();
            if (raised)
            {
                out.sidewalkArea += band(walks, in, mid, o.curb, o.curb, RoadPart::Sidewalk, Surface::Paving);
                if (s.carriage > 0.0)
                    wall(walks, in, 0.0, o.curb, -sign, RoadPart::Curb, Surface::Paving);
            }
            if (s.verge > 0.0)
                out.sidewalkArea += band(walks, mid, outer, kerbUp, kerbUp, RoadPart::Verge, Surface::Earth);
            // The outer edge reaches down past the ground, so no gap opens where the ground beside falls away.
            if (o.skirt > 0.0)
            {
                const double edge = s.verge > 0.0 ? outer : raised ? mid : in;
                if (raised || s.verge > 0.0)
                    wall(walks, edge, skirtDown, kerbUp, sign, RoadPart::Skirt, s.verge > 0.0 ? Surface::Earth : Surface::Paving);
                else
                    wall(roads, edge, skirtDown, 0.0, sign, RoadPart::Skirt, s.surface);
            }
        }
    }

    // The street graph edge a road end meets its junction by, and which of its ends (0: a) is there: -1 without trims.
    // A street running straight through a junction meets it by two edges, so the one leaving along the end's direction.
    std::map<std::pair<int, uint64_t>, std::vector<std::pair<int, int>>> edgesAt;
    if (o.trims && o.carriageHalf)
        for (size_t e = 0; e < l.graph.edges.size() && e < o.trims->size(); ++e)
            if (l.graph.isStreet(int(e)))
            {
                const StreetEdge& x = l.graph.edges[e];
                edgesAt[{x.a, x.street}].push_back({int(e), 0});
                edgesAt[{x.b, x.street}].push_back({int(e), 1});
            }
    auto mouthEdge = [&](const RoadEnd& e) -> std::pair<int, int> {
        const StreetLine& line = net.lines[size_t(e.line)];
        const int node = e.start ? line.startNode : line.endNode;
        const auto it = edgesAt.find({node, line.street});
        if (it == edgesAt.end())
            return {-1, 0};
        const Vec2 want = roadFlat(e.out), at = l.graph.nodes[size_t(node)].p;
        std::pair<int, int> best{-1, 0};
        double bestDot = -2.0;
        for (const auto& [edge, side] : it->second)
        {
            const StreetEdge& x = l.graph.edges[size_t(edge)];
            const Vec2 d = l.graph.nodes[size_t(side == 0 ? x.b : x.a)].p - at;
            const double len = glm::length(d), dot = len > 1e-9 ? glm::dot(d / len, glm::length(want) > 1e-9 ? glm::normalize(want) : want) : -2.0;
            if (dot > bestDot)
            {
                bestDot = dot;
                best = {edge, side};
            }
        }
        return best;
    };

    /** A crossing laid so far, as a box in plan: centre, unit axes and half extents along them. */
    struct Box
    {
        Vec2 c{0.0}, u{0.0}, v{0.0};
        double hu = 0.0, hv = 0.0;
    };
    std::vector<Box> crossings;
    auto overlaps = [](const Box& a, const Box& b) {
        for (const Vec2 axis : {a.u, a.v, b.u, b.v})
        {
            const double ra = a.hu * std::abs(glm::dot(a.u, axis)) + a.hv * std::abs(glm::dot(a.v, axis));
            const double rb = b.hu * std::abs(glm::dot(b.u, axis)) + b.hv * std::abs(glm::dot(b.v, axis));
            if (std::abs(glm::dot(b.c - a.c, axis)) > ra + rb)
                return false;
        }
        return true;
    };

    // Junctions: a patch over the mouth of every road, rounded at the corners, and a curb return where both sides have
    // a sidewalk.
    for (size_t ji = 0; ji < net.junctions.size(); ++ji)
    {
        const Junction& j = net.junctions[ji];
        if (j.ends.size() < 3)
            continue;
        std::vector<int> order(j.ends.size());
        std::iota(order.begin(), order.end(), 0);
        auto dirOf = [&](int e) {
            const Vec2 d = roadFlat(j.ends[size_t(e)].out);
            return glm::length(d) > 1e-9 ? d / glm::length(d) : Vec2(1.0, 0.0);
        };
        std::sort(order.begin(), order.end(), [&](int a, int b) {
            const Vec2 da = dirOf(a), db = dirOf(b);
            return std::atan2(da.y, da.x) < std::atan2(db.y, db.x);
        });
        auto h = [&](Vec2 q, double up) { return glm::dvec3(q.x, ground.surfaceHeight(q) + o.lift + up, q.y); };
        bool anyKerbless = false;
        std::vector<Vec2> ring;
        for (size_t i = 0; i < order.size(); ++i)
        {
            const int a = order[i], b = order[(i + 1) % order.size()];
            const RoadEnd &ea = j.ends[size_t(a)], &eb = j.ends[size_t(b)];
            const RoadSection &sa = sections[size_t(ea.line)], &sb = sections[size_t(eb.line)];
            anyKerbless |= sa.kerbless;
            const Vec2 da = dirOf(a), db = dirOf(b), pa = roadFlat(ea.p), pb = roadFlat(eb.p);
            const double ca = sa.carriage > 0.0 ? sa.carriage : sa.half(), cb = sb.carriage > 0.0 ? sb.carriage : sb.half();
            ring.push_back(pa - rightSide(da) * ca);
            const std::vector<Vec2> kerb = corner(pa + rightSide(da) * ca, da, pb - rightSide(db) * cb, db, 6);
            ring.insert(ring.end(), kerb.begin(), kerb.end() - 1);

            const bool returns = !sa.kerbless && !sb.kerbless && sa.sidewalk > 0.0 && sb.sidewalk > 0.0 && sa.carriage > 0.0 && sb.carriage > 0.0;
            if (!returns)
                continue;
            const std::vector<Vec2> back = returnBack(kerb, pa + rightSide(da) * (sa.carriage + sa.sidewalk), pb - rightSide(db) * (sb.carriage + sb.sidewalk));
            if (back.empty())
                continue;
            double area = 0.0;
            for (size_t t = 0; t + 1 < kerb.size(); ++t)
            {
                area += walks.face({h(kerb[t], o.curb), h(kerb[t + 1], o.curb), h(back[t + 1], o.curb), h(back[t], o.curb)}, RoadPart::CurbReturn,
                                   Surface::Paving, -1, int(ji));
                walks.face({h(kerb[t], 0.0), h(kerb[t + 1], 0.0), h(kerb[t + 1], o.curb), h(kerb[t], o.curb)}, RoadPart::Curb, Surface::Paving, -1,
                           int(ji), true);
                if (o.skirt > 0.0 && glm::length(back[t + 1] - back[t]) > 1e-6)
                {
                    // Same winding as the curb above, which faces the road: reversed, the skirt faces away from it.
                    std::vector<glm::dvec3> q = {h(back[t], -o.lift - o.skirt), h(back[t + 1], -o.lift - o.skirt), h(back[t + 1], o.curb), h(back[t], o.curb)};
                    std::reverse(q.begin(), q.end());
                    walks.face(q, RoadPart::Skirt, Surface::Paving, -1, int(ji), true);
                }
            }
            out.curbReturnArea += area;
            ++out.curbReturns;
        }
        const Vec2 c = roadFlat(j.p);
        const Surface surf = anyKerbless ? (o.forceSurface ? o.surface : Surface::Cobble) : (o.forceSurface ? o.surface : Surface::Asphalt);
        for (size_t t = 0; t < ring.size(); ++t)
            out.junctionArea += roads.face({h(c, 0.0), h(ring[t], 0.0), h(ring[(t + 1) % ring.size()], 0.0)}, RoadPart::Junction, surf, -1, int(ji));

        // Zebra bars along the road over the mouth of each controlled approach, in from the stop line.
        for (const Crosswalk& cw : j.crosswalks)
        {
            const RoadEnd& e = j.ends[size_t(cw.end)];
            const RoadSection& s = sections[size_t(e.line)];
            if (s.kerbless || s.carriage <= 0.0)
                continue;
            Vec2 d = dirOf(cw.end), p0 = roadFlat(e.p);
            double carriage = s.carriage;
            if (const auto [edge, side] = mouthEdge(e); edge >= 0)
            {
                // Where the street mesh's own strip starts, along the street edge that meets this junction.
                const StreetEdge& x = l.graph.edges[size_t(edge)];
                const Vec2 a = l.graph.nodes[size_t(side == 0 ? x.a : x.b)].p, b = l.graph.nodes[size_t(side == 0 ? x.b : x.a)].p;
                d = glm::normalize(b - a);
                p0 = a + d * ((*o.trims)[size_t(edge)][size_t(side)] + 50.0);
                // Held off the curbs, so no stripe runs under a curb return.
                carriage = std::max(0.0, (*o.carriageHalf)[size_t(edge)] - 40.0);
            }
            const Vec2 n = rightSide(d);
            const double depth = 300.0, bar = 50.0;
            double from = 100.0;
            if (o.onCarriageway)
            {
                // Out along the road until the whole crossing lies on the carriageway; one that never does is left out.
                auto clear = [&](double f) {
                    for (double u : {0.0, 0.25, 0.5, 0.75, 1.0})
                        for (double v : {-1.0, -0.5, 0.0, 0.5, 1.0})
                            if (!o.onCarriageway(p0 + d * (f + u * depth) + n * (v * carriage)))
                                return false;
                    return true;
                };
                while (from < 1000.0 && !clear(from))
                    from += 100.0;
                if (from >= 1000.0)
                    continue;
            }
            // Mouths close together (a cluster of short streets) would lay crossings over each other: the first one stays.
            const Box box{p0 + d * (from + 0.5 * depth), d, n, 0.5 * depth + 50.0, carriage};
            if (std::any_of(crossings.begin(), crossings.end(), [&](const Box& other) { return overlaps(box, other); }))
                continue;
            crossings.push_back(box);
            out.crosswalks.push_back({h(p0 + d * (from + 0.5 * depth), 1.0), 2.0 * carriage, depth,
                                      glm::degrees(std::atan2(d.x, d.y)), int(ji)});
            if (!o.markings)
                continue;
            for (double x = -carriage + 0.5 * bar; x + 0.5 * bar <= carriage; x += 2.0 * bar)
            {
                const Vec2 a = p0 + d * from + n * (x - 0.5 * bar), b = a + n * bar;
                // Draped in short pieces, so the bar follows the road over a crest instead of cutting under it.
                const int pieces = std::max(1, int(std::ceil(depth / 25.0))), across = std::max(1, int(std::ceil(bar / 25.0)));
                for (int k = 0; k < pieces; ++k)
                    for (int m = 0; m < across; ++m)
                    {
                        const Vec2 s0 = d * (depth * k / pieces), s1 = d * (depth * (k + 1) / pieces);
                        const Vec2 l0 = a + (b - a) * (double(m) / across), l1 = a + (b - a) * (double(m + 1) / across);
                        out.markingArea += marks.face({h(l0 + s0, 2.0), h(l1 + s0, 2.0), h(l1 + s1, 2.0), h(l0 + s1, 2.0)}, RoadPart::Marking,
                                                      Surface::Asphalt, e.line, int(ji));
                    }
            }
        }
    }
    roads.finish();
    walks.finish();
    marks.finish();
    return out;
}
std::function<bool(Vec2)> overTopFaces(const geo::Mesh& m)
{
    struct Index
    {
        std::vector<std::vector<Vec2>> rings;
        std::unordered_map<int64_t, std::vector<uint32_t>> bins;
    };
    constexpr double kCell = 1000.0;
    auto keyOf = [](int x, int z) { return (int64_t(x) << 32) ^ int64_t(uint32_t(z)); };
    auto index = std::make_shared<Index>();
    for (geo::Index f = 0; f < m.faceCapacity(); ++f)
    {
        if (!m.faceValid(f) || m.faceNormal(f).y < 0.5)
            continue;
        std::vector<Vec2> ring;
        Vec2 lo(1e30), hi(-1e30);
        for (geo::Index p : m.facePoints(f))
        {
            const Vec2 q = roadFlat(m.position(p));
            ring.push_back(q);
            lo = glm::min(lo, q);
            hi = glm::max(hi, q);
        }
        const uint32_t id = uint32_t(index->rings.size());
        index->rings.push_back(std::move(ring));
        for (int x = int(std::floor(lo.x / kCell)); x <= int(std::floor(hi.x / kCell)); ++x)
            for (int z = int(std::floor(lo.y / kCell)); z <= int(std::floor(hi.y / kCell)); ++z)
                index->bins[keyOf(x, z)].push_back(id);
    }
    return [index, keyOf](Vec2 p) {
        const auto it = index->bins.find(keyOf(int(std::floor(p.x / kCell)), int(std::floor(p.y / kCell))));
        if (it == index->bins.end())
            return false;
        for (uint32_t i : it->second)
        {
            const std::vector<Vec2>& r = index->rings[i];
            bool in = false;
            for (size_t a = 0, b = r.size() - 1; a < r.size(); b = a++)
                if ((r[a].y > p.y) != (r[b].y > p.y) && p.x < (r[b].x - r[a].x) * (p.y - r[a].y) / (r[b].y - r[a].y) + r[a].x)
                    in = !in;
            if (in)
                return true;
        }
        return false;
    };
}

StreetMeshes streetMeshes(const Layout& l, const Ground& ground, double segment, const std::set<uint64_t>& skip, int forceMaterial)
{
    LILA_ZONE();

    OutputOptions oo;
    oo.segment = segment;
    oo.ground = oo.lots = oo.envelopes = false;
    MeshParts parts = toMeshes(l, ground, oo);
    const geo::Mesh& streets = parts.streets;
    // The street mesh's materials: Settlement_Sidewalk, _Grass (planted islands) and _Curb (curb faces and skirts).
    constexpr int32_t kSidewalk = 1, kGrass = 5, kCurb = 9;
    const std::span<const int32_t> street = streets.faceAttrs().get<int32_t>("street"), cls = streets.faceAttrs().get<int32_t>("class"),
                                   path = streets.faceAttrs().get<int32_t>("path"), material = streets.faceAttrs().get<int32_t>("material");
    struct Out
    {
        geo::Mesh* mesh;
        std::map<std::array<int64_t, 3>, geo::Index> welded;
        std::vector<int32_t> street, cls, path, material;
    };
    StreetMeshes result;
    result.trims = std::move(parts.trims);
    result.carriageHalf = std::move(parts.carriageHalf);
    Out roads{&result.roads}, walks{&result.sidewalks};
    for (geo::Index f = 0; f < streets.faceCapacity(); ++f)
    {
        if (!streets.faceValid(f))
            continue;
        const int32_t e = street[f];
        if (!skip.empty() && e >= 0 && size_t(e) < l.graph.edges.size() && skip.contains(l.graph.edges[size_t(e)].street))
            continue;
        const bool upright = std::abs(streets.faceNormal(f).y) < 0.5;
        const bool walk = material[f] == kSidewalk || material[f] == kGrass || material[f] == kCurb;
        Out& o = walk ? walks : roads;
        std::vector<geo::Index> ids;
        for (geo::Index p : streets.facePoints(f))
        {
            const glm::dvec3& q = streets.position(p);
            const std::array<int64_t, 3> key{std::llround(q.x * 10.0), std::llround(q.y * 10.0), std::llround(q.z * 10.0)};
            const auto [it, added] = o.welded.try_emplace(key, 0);
            if (added)
                it->second = o.mesh->addPoint(q);
            if (std::find(ids.begin(), ids.end(), it->second) == ids.end())
                ids.push_back(it->second);
        }
        if (ids.size() < 3 || o.mesh->addFace(ids) == geo::kInvalid)
            continue;
        o.street.push_back(e);
        o.cls.push_back(cls[f]);
        o.path.push_back(path[f]);
        o.material.push_back(!walk && !upright && forceMaterial >= 0 ? forceMaterial : material[f]);
    }
    for (Out* o : {&roads, &walks})
    {
        const std::pair<const char*, std::vector<int32_t>*> layers[] = {{"street", &o->street}, {"class", &o->cls}, {"path", &o->path}, {"material", &o->material}};
        for (const auto& [name, values] : layers)
            o->mesh->faceAttrs().add(name, geo::AttrType::Int);
        for (const auto& [name, values] : layers)
        {
            std::span<int32_t> dst = o->mesh->faceAttrs().get<int32_t>(name);
            std::copy(values->begin(), values->begin() + std::min(values->size(), dst.size()), dst.begin());
        }
        o->mesh->materialNames() = streets.materialNames();
        // Smooth over the draped ground, hard along curbs and skirts.
        geo::setHardEdgesByAngle(*o->mesh, 40.0);
    }
    return result;
}
} // namespace settlement
