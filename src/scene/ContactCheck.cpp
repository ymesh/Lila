#include "scene/ContactCheck.h"

#include "core/Profile.h"
#include "geo/Bvh.h"
#include "geo/Intersect.h"
#include "ops/Command.h"
#include "scene/Graph.h"
#include "scene/MeshNodes.h"
#include "scene/Transform.h"

#include <glm/gtc/matrix_inverse.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <optional>
#include <limits>
#include <tbb/parallel_for.h>

#include <algorithm>
#include <cmath>
#include <format>
#include <memory>
#include <set>

namespace lila::scene::contacts
{
namespace
{
struct Part
{
    NodeId node = kNoNode;
    std::string path;
    MeshPtr mesh;
    glm::dmat4 world{1.0};
    geo::Bounds box; // world
    std::unique_ptr<geo::MeshBvh> bvh;
    bool closed = false;
    bool focus = true;
    double volume = 0.0; // of the world box, to name the smaller of a pair
};

glm::dvec3 xform(const glm::dmat4& m, const glm::dvec3& p) { return glm::dvec3(m * glm::dvec4(p, 1.0)); }

geo::Bounds worldBox(const geo::Mesh& m, const glm::dmat4& w)
{
    geo::Bounds out;
    const geo::Bounds b = m.bounds();
    for (int c = 0; c < 8; ++c)
        out.extend(xform(w, glm::dvec3(c & 1 ? b.max.x : b.min.x, c & 2 ? b.max.y : b.min.y, c & 4 ? b.max.z : b.min.z)));
    return out;
}

bool closedMesh(const geo::Mesh& m)
{
    for (geo::Index e = 0; e < m.edgeCapacity(); ++e)
        if (m.edgeValid(e) && m.edgeFaceCount(e) != 2)
            return false;
    return true;
}

/** Nearest world distance from any of from's points to to's surface, up to limit (beyond it, limit). */
double nearestPoint(const Part& from, const Part& to, double limit)
{
    const glm::dmat4 toLocal = glm::inverse(to.world);
    geo::Bounds reach = to.box;
    reach.min -= glm::dvec3(limit);
    reach.max += glm::dvec3(limit);
    const geo::Mesh& m = *from.mesh;
    double best = limit;
    for (geo::Index p = 0; p < m.pointCapacity(); ++p)
    {
        if (!m.pointValid(p))
            continue;
        const glm::dvec3 w = xform(from.world, m.position(p));
        if (glm::any(glm::lessThan(w, reach.min)) || glm::any(glm::greaterThan(w, reach.max)))
            continue;
        geo::BvhClosest hit;
        // The object-space search radius is generous under scale; the world distance below is what counts.
        if (!to.bvh->closestPoint(xform(toLocal, w), hit))
            continue;
        best = std::min(best, glm::distance(w, xform(to.world, hit.point)));
    }
    return best;
}

/** Whether a world point is inside a closed part: odd crossings along a ray. */
bool insidePart(const Part& part, const glm::dvec3& world)
{
    const glm::dmat4 toLocal = glm::inverse(part.world);
    glm::dvec3 o = xform(toLocal, world);
    // An oblique direction keeps the ray off edges and vertices of axis-aligned models.
    const glm::dvec3 dir = glm::normalize(glm::dvec3(0.5773, 0.5774, 0.5775));
    int crossings = 0;
    const double eps = 1e-7 * (1.0 + glm::length(part.mesh->bounds().size()));
    for (int i = 0; i < 4096; ++i)
    {
        geo::BvhHit hit;
        if (!part.bvh->raycast(o, dir, hit))
            break;
        ++crossings;
        o = hit.point + dir * eps;
    }
    return crossings % 2 == 1;
}

/** Whether any of from's points lies inside closed part `into` by more than touch: surfaces that meet only along a face or edge do not. */
bool penetrates(const Part& from, const Part& into, double touch)
{
    const glm::dmat4 toLocal = glm::inverse(into.world);
    auto inside = [&](const glm::dvec3& local) {
        const glm::dvec3 w = xform(from.world, local);
        if (glm::any(glm::lessThan(w, into.box.min)) || glm::any(glm::greaterThan(w, into.box.max)))
            return false;
        geo::BvhClosest hit;
        if (!into.bvh->closestPoint(xform(toLocal, w), hit) || glm::distance(w, xform(into.world, hit.point)) <= touch)
            return false;
        return insidePart(into, w);
    };
    const geo::Mesh& m = *from.mesh;
    for (geo::Index p = 0; p < m.pointCapacity(); ++p)
        if (m.pointValid(p) && inside(m.position(p)))
            return true;
    // Boxes side by side with flush tops and bottoms overlap with every corner on the other's faces: their face centres
    // are inside.
    for (geo::Index f = 0; f < m.faceCapacity(); ++f)
        if (m.faceValid(f) && inside(m.faceCentroid(f)))
            return true;
    return false;
}

/**
 * Whether two closed parts whose surfaces cross share some volume: just off a crossing segment, on the side both
 * surfaces face away from, a point is inside both. Parts that only rest on each other cross along their touching faces,
 * where that point is inside one at most. ab is where they cross, in a's space.
 */
bool overlapAtCrossing(const Part& a, const Part& b, const geo::MeshIntersection& ab, double touch)
{
    const glm::dmat3 na = glm::inverseTranspose(glm::dmat3(a.world));
    const glm::dmat3 nb = glm::inverseTranspose(glm::dmat3(b.world));
    const double step = std::max(touch * 4.0, 1e-3 * glm::length(a.box.size() + b.box.size()));
    int probes = 0;
    for (const geo::IntersectionPolyline& line : ab.lines)
        for (size_t k = 0; k + 1 < line.points.size() || (line.closed && k < line.points.size()); ++k)
        {
            // A few probes per line are enough; a long seam has many segments.
            if (++probes > 64)
                return false;
            const glm::dvec3 mid = xform(a.world, (line.points[k] + line.points[(k + 1) % line.points.size()]) * 0.5);
            const glm::dvec3 into = -(glm::normalize(na * a.mesh->faceNormal(line.facesA[k])) + glm::normalize(nb * b.mesh->faceNormal(line.facesB[k])));
            if (glm::length(into) < 1e-3)
                continue;
            const glm::dvec3 probe = mid + glm::normalize(into) * step;
            if (insidePart(a, probe) && insidePart(b, probe))
                return true;
        }
    return false;
}

/**
 * Whether from has points on both sides of open part `across`, each further than touch: it passes through the sheet
 * rather than resting on it. Only points straight over the sheet's faces count, so the side is meaningful.
 */
bool straddles(const Part& from, const Part& across, double touch)
{
    const glm::dmat4 toLocal = glm::inverse(across.world);
    const geo::Mesh& m = *from.mesh;
    bool above = false, below = false;
    for (geo::Index p = 0; p < m.pointCapacity() && !(above && below); ++p)
    {
        if (!m.pointValid(p))
            continue;
        const glm::dvec3 w = xform(from.world, m.position(p));
        geo::BvhClosest hit;
        if (!across.bvh->closestPoint(xform(toLocal, w), hit) || glm::any(glm::lessThan(hit.bary, glm::dvec3(1e-6))))
            continue;
        const glm::dvec3 at = xform(across.world, hit.point);
        if (glm::distance(w, at) <= touch)
            continue;
        const glm::dvec3 n = glm::dvec3(glm::inverseTranspose(glm::dmat3(across.world)) * across.mesh->faceNormal(hit.face));
        (glm::dot(w - at, n) > 0 ? above : below) = true;
    }
    return above && below;
}

std::vector<Part> gather(const Args& a)
{
    Graph& g = Graph::current();
    g.evaluate();
    std::vector<NodeId> ids;
    std::set<NodeId> focus;
    if (!a.positional.empty() || !g.selection().empty())
        for (const std::string& name : a.objects())
        {
            Node* n = g.find(name);
            if (!n)
                throw CommandError("contactCheck: no node named '" + name + "'");
            focus.insert(n->id());
        }
    if (a.get<bool>("only"))
        ids.assign(focus.begin(), focus.end());
    else
    {
        ids.assign(focus.begin(), focus.end());
        for (NodeId id : g.nodes())
            if (Node* n = g.node(id); n && !focus.contains(id) && n->type().isA("mesh") && effectivelyVisible(g, id))
                ids.push_back(id);
    }
    std::vector<Part> parts;
    for (NodeId id : ids)
    {
        Node* n = g.node(id);
        if (!n->type().isA("mesh"))
            continue;
        MeshPtr m = n->as<MeshPtr>(MeshNode::kOutMesh);
        if (!m || m->numFaces() == 0)
            continue;
        Part p{.node = id, .path = n->path(), .mesh = m, .world = n->as<glm::dmat4>(Transform::kWorldMatrix)};
        // With named meshes, only pairs that involve one of them count, unless only= limits the check to them.
        p.focus = focus.empty() || a.get<bool>("only") || focus.contains(id);
        p.box = worldBox(*m, p.world);
        const glm::dvec3 s = p.box.size();
        p.volume = std::max(s.x, 1e-6) * std::max(s.y, 1e-6) * std::max(s.z, 1e-6);
        parts.push_back(std::move(p));
    }
    return parts;
}

/** A visible mesh as a Part with its tree built, or nothing when it has no faces. */
std::optional<Part> partOf(Node& n)
{
    if (!n.type().isA("mesh"))
        return std::nullopt;
    MeshPtr m = n.as<MeshPtr>(MeshNode::kOutMesh);
    if (!m || m->numFaces() == 0)
        return std::nullopt;
    Part p{.node = n.id(), .path = n.path(), .mesh = m, .world = n.as<glm::dmat4>(Transform::kWorldMatrix)};
    p.box = worldBox(*m, p.world);
    p.bvh = std::make_unique<geo::MeshBvh>(*m);
    return p;
}

/** How far from's points travel along unit world direction d before meeting into's surface; infinity if never. */
double castPoints(const Part& from, const Part& into, const glm::dvec3& d)
{
    const glm::dmat4 toLocal = glm::inverse(into.world);
    // Not normalised: a hit's t along this local direction is the world distance.
    const glm::dvec3 dl = glm::dvec3(toLocal * glm::dvec4(d, 0.0));
    const geo::Mesh& m = *from.mesh;
    double best = std::numeric_limits<double>::infinity();
    for (geo::Index p = 0; p < m.pointCapacity(); ++p)
    {
        if (!m.pointValid(p))
            continue;
        geo::BvhHit hit;
        if (into.bvh->raycast(xform(toLocal, xform(from.world, m.position(p))), dl, hit, best))
            best = std::min(best, hit.t);
    }
    return best;
}

/** How far mover can slide along unit world direction d before touching one of others, and which; infinity if nothing is in the way. */
std::pair<double, const Part*> sweep(const Part& mover, const std::vector<Part>& others, const glm::dvec3& d)
{
    std::pair<double, const Part*> best{std::numeric_limits<double>::infinity(), nullptr};
    for (const Part& o : others)
    {
        const double t = std::min(castPoints(mover, o, d), castPoints(o, mover, -d));
        if (t < best.first)
            best = {t, &o};
    }
    return best;
}
} // namespace

std::vector<Contact> check(const Args& a)
{
    LILA_ZONE();

    const double gap = std::max(0.0, a.get<double>("gap", 1.0));
    const double touch = std::max(0.0, a.get<double>("tolerance", 0.01));
    std::vector<Part> parts = gather(a);

    std::vector<std::pair<size_t, size_t>> pairs;
    for (size_t i = 0; i < parts.size(); ++i)
        for (size_t j = i + 1; j < parts.size(); ++j)
        {
            if (!parts[i].focus && !parts[j].focus)
                continue;
            bool near = true;
            for (int k = 0; k < 3; ++k)
                near &= parts[i].box.min[k] <= parts[j].box.max[k] + gap && parts[i].box.max[k] + gap >= parts[j].box.min[k];
            if (near)
                pairs.push_back({i, j});
        }
    std::vector<uint8_t> used(parts.size(), 0);
    for (auto [i, j] : pairs)
        used[i] = used[j] = 1;
    tbb::parallel_for(size_t(0), parts.size(), [&](size_t i) {
        if (!used[i])
            return;
        parts[i].bvh = std::make_unique<geo::MeshBvh>(*parts[i].mesh);
        parts[i].closed = closedMesh(*parts[i].mesh);
    });

    std::vector<Contact> found(pairs.size());
    tbb::parallel_for(size_t(0), pairs.size(), [&](size_t k) {
        auto [i, j] = pairs[k];
        const Part& p = parts[i];
        const Part& q = parts[j];
        Contact c{.a = p.path, .b = q.path};
        const glm::dmat4 qToP = glm::inverse(p.world) * q.world;
        const geo::MeshIntersection crossing = geo::intersectMeshes(*p.bvh, *q.bvh, qToP);
        const bool cross = !crossing.lines.empty();
        // Meshes resting on each other cross only along their touching faces; they intersect when one reaches into or through the other.
        auto reaches = [&](const Part& from, const Part& into) { return into.closed ? penetrates(from, into, touch) : straddles(from, into, touch); };
        const bool bothClosed = p.closed && q.closed;
        if (cross && ((bothClosed && overlapAtCrossing(p, q, crossing, touch)) || reaches(q, p) || reaches(p, q)))
        {
            c.kind = Kind::Intersecting;
            found[k] = std::move(c);
            return;
        }
        // With no crossing, one point clearly inside means all of it is.
        if (p.closed && penetrates(q, p, touch))
        {
            c.kind = Kind::Inside;
            c.inner = 1;
            found[k] = std::move(c);
            return;
        }
        if (q.closed && penetrates(p, q, touch))
        {
            c.kind = Kind::Inside;
            c.inner = 0;
            found[k] = std::move(c);
            return;
        }
        double d = std::min(nearestPoint(q, p, gap + touch), nearestPoint(p, q, gap + touch));
        if (d <= touch)
            c.kind = Kind::Contact;
        else if (d <= gap)
            c.kind = Kind::Gap;
        else
            return;
        c.distance = d;
        found[k] = std::move(c);
    });
    std::vector<Contact> out;
    for (size_t k = 0; k < found.size(); ++k)
        if (found[k].kind != Kind::None)
        {
            Contact c = std::move(found[k]);
            c.smaller = parts[pairs[k].first].volume <= parts[pairs[k].second].volume ? 0 : 1;
            out.push_back(std::move(c));
        }
    std::stable_sort(out.begin(), out.end(), [](const Contact& x, const Contact& y) { return int(x.kind) < int(y.kind); });
    return out;
}

const char* kindName(Kind k)
{
    switch (k)
    {
    case Kind::Intersecting: return "intersecting";
    case Kind::Inside: return "inside";
    case Kind::Contact: return "contact";
    case Kind::Gap: return "gap";
    case Kind::None: break;
    }
    return "none";
}

void registerCommands()
{
    using T = ArgType;
    ops::registerCommand({
        .name = "moveToContact",
        .doc = "Slide an object until it touches another: on= sets it down on one object, drop=True lets it fall onto whatever is "
               "below, against= pushes it along direction= into one. gap= stops short by that many cm. Returns how far it moved "
               "and what it touches. One undo step.",
        .positionalDoc = "object",
        .flags = {{"on", "", T::String, nullptr, "Object to rest on. It is lifted above that object first, then lowered."},
                  {"drop", "", T::Bool, false, "Fall onto the first visible mesh below."},
                  {"against", "", T::String, nullptr, "Object to push against along direction=."},
                  {"direction", "dir", T::Vec3, nullptr, "World direction to move (default down, (0, -1, 0))."},
                  {"gap", "", T::Float, 0.0, "Distance to stop short, cm.", {}, {}, 0.0},
                  {"center", "", T::Bool, false, "First centre it over the on= or against= object, across the direction of travel."}},
        .run = [](const Args& a) -> json {
            Graph& g = Graph::current();
            g.evaluate();
            auto objs = a.objects();
            if (objs.empty())
                throw CommandError("moveToContact: name the object to move");
            Node* moving = g.find(objs.back());
            if (!moving)
                throw CommandError("moveToContact: no node named '" + objs.back() + "'");
            std::optional<Part> mover = partOf(*moving);
            if (!mover)
                throw CommandError("moveToContact: " + objs.back() + " has no mesh to place");
            const std::string targetName = a.get<std::string>("on", a.get<std::string>("against", ""));
            if (targetName.empty() && !a.get<bool>("drop"))
                throw CommandError("moveToContact: give on=, against= or drop=True");
            if (a.has("against") && !a.has("direction"))
                throw CommandError("moveToContact: against= needs direction=");
            glm::dvec3 d = a.has("direction") ? glm::dvec3(a.flags["direction"][0].get<double>(), a.flags["direction"][1].get<double>(),
                                                           a.flags["direction"][2].get<double>())
                                              : glm::dvec3(0.0, -1.0, 0.0);
            if (glm::length(d) < 1e-9)
                throw CommandError("moveToContact: direction= must not be zero");
            d = glm::normalize(d);

            std::vector<Part> others;
            if (!targetName.empty())
            {
                Node* t = g.find(targetName);
                if (!t)
                    throw CommandError("moveToContact: no node named '" + targetName + "'");
                std::optional<Part> p = partOf(*t);
                if (!p)
                    throw CommandError("moveToContact: " + targetName + " has no mesh");
                others.push_back(std::move(*p));
            }
            else
                for (NodeId id : g.nodes())
                    if (Node* n = g.node(id); n && id != moving->id() && n->type().isA("mesh") && effectivelyVisible(g, id))
                        if (std::optional<Part> p = partOf(*n))
                            others.push_back(std::move(*p));

            glm::dvec3 shift(0.0);
            if (!targetName.empty())
            {
                const geo::Bounds& tb = others.front().box;
                const geo::Bounds& mb = mover->box;
                if (a.get<bool>("center"))
                {
                    const glm::dvec3 offset = tb.center() - mb.center();
                    shift += offset - d * glm::dot(offset, d);
                }
                // Start clear of it: back off along the direction until the boxes no longer overlap that way.
                auto reach = [&](const geo::Bounds& b, double sign) {
                    double best = -1e300;
                    for (int c = 0; c < 8; ++c)
                        best = std::max(best, sign * glm::dot(glm::dvec3(c & 1 ? b.max.x : b.min.x, c & 2 ? b.max.y : b.min.y, c & 4 ? b.max.z : b.min.z), d));
                    return best;
                };
                const double overlap = reach(mb, 1.0) + reach(tb, -1.0);
                if (overlap > -1e-6)
                    shift -= d * (overlap + 1.0);
            }
            mover->world = glm::translate(glm::dmat4(1.0), shift) * mover->world;
            auto [distance, hit] = sweep(*mover, others, d);
            if (!hit)
                throw CommandError("moveToContact: nothing to touch in that direction");
            const double travel = std::max(0.0, distance - a.get<double>("gap", 0.0));
            const glm::dvec3 by = shift + d * travel;
            ops::execute("move", {{"args", {moving->path()}}, {"by", {by.x, by.y, by.z}}, {"space", "world"}});
            return {{"object", moving->path()}, {"by", {by.x, by.y, by.z}}, {"touching", hit->path}};
        },
        .examples = {"moveToContact('Crate', on='Floor', center=True)", "moveToContact('Lamp', drop=True)", "moveToContact('Shelf', against='Wall', direction=(0, 0, -1), gap=0.5)"},
    });
    ops::registerCommand({
        .name = "contactCheck",
        .doc = "Pairs of meshes that cross each other, sit one inside the other, touch, or stand less than gap= apart. Pairs "
               "further apart are left out. Named or selected meshes are checked against every visible mesh, and with none given "
               "every visible mesh is checked against the others. Changes nothing.\n\n"
               "Distance is measured from each mesh's points to the other's surface. Closed meshes cross when a point, face centre "
               "or edge of one runs inside the other.",
        .positionalDoc = "[mesh...]",
        .flags = {{"gap", "", T::Float, 1.0, "Pairs apart by up to this many cm are reported as a gap.", {}, {}, 0.0},
                  {"tolerance", "t", T::Float, 0.01, "Pairs apart by up to this many cm count as touching.", {}, {}, 0.0},
                  {"only", "", T::Bool, false, "Check the named or selected meshes against each other only."}},
        .undoable = false,
        .run = [](const Args& a) -> json {
            json out = json::array();
            for (const Contact& c : check(a))
            {
                json e = {{"a", c.a}, {"b", c.b}, {"kind", kindName(c.kind)}};
                if (c.kind == Kind::Contact || c.kind == Kind::Gap)
                    e["distance"] = std::round(c.distance * 1e4) / 1e4;
                if (c.kind == Kind::Inside)
                    e["inner"] = c.inner ? c.b : c.a;
                e["smaller"] = c.smaller ? c.b : c.a;
                out.push_back(std::move(e));
            }
            return out;
        },
        .examples = {"contactCheck(gap=0.5)  # props floating up to 5 mm off the floor or a table"},
    });
}
} // namespace lila::scene::contacts
