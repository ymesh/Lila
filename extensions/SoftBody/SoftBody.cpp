// Soft Bodies: meshes simulated as NeDO deformables (lila::nedo::Deformable). Solids become a lattice of tets with the
// mesh embedded in it; open or thin meshes become shells. Results bake to a mesh cache or into the mesh itself.

#include <lila/Actions.h>
#include <lila/Anim.h>
#include <lila/Command.h>
#include <lila/Deformer.h>
#include <lila/Extension.h>
#include <lila/Graph.h>
#include <lila/Log.h>
#include <lila/Menus.h>
#include <lila/Mesh.h>
#include <lila/Nedo.h>
#include <lila/Node.h>
#include <lila/Tasks.h>
#include <lila/Transform.h>

#include "nedo/Deformable.h"

#include <glm/gtc/matrix_transform.hpp>

#include <algorithm>
#include <cmath>
#include <map>
#include <memory>
#include <random>
#include <set>

using namespace lila;
using namespace lila::scene;
using namespace lila::ui;
using json = nlohmann::json;

namespace softbody
{
namespace
{
using T = ArgType;
constexpr double kCmPerM = 100.0;

/** A mesh in the world, metres: its points and triangles. */
struct Source
{
    Node* node = nullptr;
    glm::dmat4 world{1.0};
    MeshPtr mesh;
    std::vector<glm::vec3> points;
    std::vector<std::array<int, 3>> tris;
    glm::vec3 lo{1e30f}, hi{-1e30f};
};

Source readMesh(Graph& g, const std::string& name, const char* cmd)
{
    Source s;
    s.node = g.find(name);
    if (!s.node || !s.node->type().isA("mesh"))
        throw CommandError(std::string(cmd) + ": " + name + " is not a mesh");
    s.mesh = s.node->as<MeshPtr>(MeshNode::kOutMesh);
    if (!s.mesh || s.mesh->empty())
        throw CommandError(std::string(cmd) + ": " + name + " has no geometry");
    s.world = s.node->as<glm::dmat4>(Transform::kWorldMatrix);
    const geo::Mesh& m = *s.mesh;
    s.points.resize(m.pointCapacity());
    for (geo::Index p = 0; p < m.pointCapacity(); ++p)
    {
        const glm::vec3 w = glm::vec3(glm::dvec3(s.world * glm::dvec4(m.position(p), 1.0)) / kCmPerM);
        s.points[p] = w;
        s.lo = glm::min(s.lo, w);
        s.hi = glm::max(s.hi, w);
    }
    for (geo::Index f = 0; f < m.faceCapacity(); ++f)
    {
        if (!m.faceValid(f))
            continue;
        const std::vector<geo::Index> c = m.faceCorners(f);
        for (size_t k = 1; k + 1 < c.size(); ++k)
            s.tris.push_back({int(m.cornerPoint(c[0])), int(m.cornerPoint(c[k])), int(m.cornerPoint(c[k + 1]))});
    }
    return s;
}

/** True when every edge has exactly two triangles: a closed surface a lattice can fill. */
bool closed(const Source& s)
{
    std::map<std::pair<int, int>, int> count;
    for (const auto& t : s.tris)
        for (int k = 0; k < 3; ++k)
            ++count[{std::min(t[size_t(k)], t[size_t((k + 1) % 3)]), std::max(t[size_t(k)], t[size_t((k + 1) % 3)])}];
    for (const auto& [e, c] : count)
        if (c != 2)
            return false;
    return !count.empty();
}

struct Preset
{
    const char* name;
    const char* doc;
    nedo::Material m;
};

const std::vector<Preset>& softPresets()
{
    static const std::vector<Preset> p = {
        {"jelly", "Wobbly and heavy: jelly, slime, a water balloon.", {.youngs = 3e3f, .poisson = 0.45f, .density = 1000.f, .damping = 2e-3f}},
        {"rubber", "Springy and firm: a rubber ball, a tyre, a squeaky toy.", {.youngs = 2e5f, .poisson = 0.45f, .density = 1100.f, .damping = 5e-4f}},
        {"plush", "Light and squashy: plush toys, cushions, a mascot.", {.youngs = 8e3f, .poisson = 0.25f, .density = 80.f, .damping = 1e-2f}},
        {"foam", "Light and stiff: foam blocks, sponges, padding.", {.youngs = 3e4f, .poisson = 0.1f, .density = 40.f, .damping = 5e-3f}},
        {"flesh", "Soft tissue for secondary motion: bellies, cheeks, tails.", {.youngs = 1e4f, .poisson = 0.45f, .density = 1000.f, .damping = 4e-3f}},
    };
    return p;
}

const std::vector<Preset>& crushPresets()
{
    static const std::vector<Preset> p = {
        {"metal", "Thin sheet metal: cans, barrels, panels, corrugated roofing.",
         {.youngs = 2e6f, .poisson = 0.3f, .density = 2000.f, .stretch = 3e5f, .bend = 5e-2f, .areal = 2.f, .yield = 0.01f,
          .hardening = 0.2f, .yieldAngle = 0.03f}},
        {"plastic", "Bottles, crates, buckets.",
         {.youngs = 3e5f, .poisson = 0.35f, .density = 1000.f, .stretch = 5e4f, .bend = 5e-3f, .areal = 0.8f, .yield = 0.04f,
          .hardening = 0.5f, .yieldAngle = 0.06f}},
        {"cardboard", "Boxes and paper cups: folds sharply where it gives.",
         {.youngs = 1e5f, .poisson = 0.2f, .density = 300.f, .stretch = 2e4f, .bend = 2e-3f, .areal = 0.4f, .yield = 0.03f,
          .hardening = 0.1f, .yieldAngle = 0.04f}},
        {"clay", "Soft solids that keep any dent: clay, putty, dough.",
         {.youngs = 1e5f, .poisson = 0.4f, .density = 1500.f, .yield = 0.05f, .hardening = 0.f}},
    };
    return p;
}

std::vector<std::string> names(const std::vector<Preset>& ps)
{
    std::vector<std::string> out;
    for (const Preset& p : ps)
        out.push_back(p.name);
    return out;
}

const nedo::Material& presetArg(const std::vector<Preset>& ps, const std::string& name, const char* cmd)
{
    for (const Preset& p : ps)
        if (name == p.name)
            return p.m;
    throw CommandError(std::string(cmd) + ": unknown preset '" + name + "'");
}

/** The named meshes (default: the selection minus the colliders) and the colliders, as world distance grids. */
std::vector<std::string> targets(const Args& a, const char* cmd)
{
    std::vector<std::string> out = a.objects();
    if (out.empty())
        for (NodeId id : Graph::current().selection())
            if (const Node* n = Graph::current().node(id); n && n->type().isA("mesh"))
                out.push_back(n->path());
    if (out.empty())
        throw CommandError(std::string(cmd) + ": select a mesh");
    return out;
}

/**
 * Colliders as distance grids built where they stand now. A collider that moves rigidly over the frames (an animated
 * prop, or a Jolt body from Stagehand or Destruction baked to its transform) follows through its world matrix.
 */
struct Colliders
{
    std::vector<nedo::DistanceGrid> grids;
    std::vector<Node*> nodes;
    std::vector<glm::dmat4> start;
    /** World to grid at the graph's current time. */
    std::vector<nedo::Collider> list() const
    {
        std::vector<nedo::Collider> c;
        for (size_t k = 0; k < grids.size(); ++k)
        {
            const glm::dmat4 now = nodes[k]->as<glm::dmat4>(Transform::kWorldMatrix);
            // Points move by now * start^-1 in cm; the grid is in metres, so the translation is scaled down.
            glm::dmat4 toStart = start[k] * glm::inverse(now);
            toStart[3] = glm::dvec4(glm::dvec3(toStart[3]) / kCmPerM, 1.0);
            c.push_back({&grids[k], glm::mat4(toStart)});
        }
        return c;
    }
};

Colliders readColliders(Graph& g, const Args& a, const char* cmd)
{
    Colliders c;
    if (!a.has("colliders"))
        return c;
    for (const json& j : a.flags["colliders"])
    {
        if (!j.is_string())
            throw CommandError(std::string(cmd) + ": colliders are mesh names");
        const Source s = readMesh(g, j.get<std::string>(), cmd);
        c.nodes.push_back(s.node);
        c.start.push_back(s.world);
        const float extent = glm::length(s.hi - s.lo);
        c.grids.push_back(nedo::DistanceGrid::fromTriangles(s.points, s.tris, std::clamp(extent / 100.f, 0.005f, 0.05f), 0.05f));
    }
    return c;
}

void requireWeights(const char* cmd)
{
    if (!nedo::shipped())
        throw CommandError(std::string(cmd) + ": the NeDO weights are missing (resources/models/nedo.lilanet)");
}

/** World metres to the mesh's own space in cm, through its world matrix at that time. */
std::vector<glm::dvec3> toLocal(const std::vector<glm::vec3>& world, const glm::dmat4& worldMatrix)
{
    const glm::dmat4 inv = glm::inverse(worldMatrix);
    std::vector<glm::dvec3> out(world.size());
    for (size_t i = 0; i < world.size(); ++i)
        out[i] = glm::dvec3(inv * glm::dvec4(glm::dvec3(world[i]) * kCmPerM, 1.0));
    return out;
}

/** Writes positions into the mesh itself when nothing feeds it, else bakes them as a one-sample mesh cache. */
std::string keepShape(Graph& g, Node& node, const std::vector<glm::dvec3>& local, const std::string& cacheName)
{
    if (!g.source({node.id(), MeshNode::kInMesh}))
    {
        auto copy = std::make_shared<geo::Mesh>(*node.as<MeshPtr>(MeshNode::kOutMesh));
        for (size_t i = 0; i < local.size() && i < copy->pointCapacity(); ++i)
            copy->setPosition(geo::Index(i), local[i]);
        g.setValue({node.id(), MeshNode::kInMesh, -1}, MeshPtr(copy));
        return node.path();
    }
    auto samples = std::make_shared<MeshCacheSamples>();
    samples->add(g.time(), local);
    return g.node(meshCache::create(g, node.id(), samples, cacheName))->name();
}

/** Lattice cell for a solid, metres: the flag (cm), else a twelfth of its smallest side, kept to 0.5 to 20 cm. */
float cellOf(const Args& a, const Source& s)
{
    if (a.has("cell"))
        return float(a.get<double>("cell") / kCmPerM);
    const glm::vec3 size = s.hi - s.lo;
    return std::clamp(std::min({size.x, size.y, size.z}) / 6.f, 0.005f, 0.2f);
}

/**
 * The ground for a lattice-borne solid: y = 0 lowered by how far the lattice reaches below the mesh, so the mesh itself
 * (not the lattice padding round it) comes to rest on the ground. Off when the floor flag is.
 */
float latticeFloor(const Args& a, const nedo::TetLattice& lattice, const Source& s)
{
    if (!a.get<bool>("floor"))
        return -std::numeric_limits<float>::infinity();
    float lowest = s.lo.y;
    for (const glm::vec3& p : lattice.points)
        lowest = std::min(lowest, p.y);
    return lowest - s.lo.y;
}

/**
 * Splits elements into chunks the cracks or tears may run between (Voronoi cells round seeds picked among the elements,
 * denser near the impact), so a hit breaks a mesh into about that many pieces rather than at every overstretched element.
 */
template <size_t K>
std::vector<int> fractureChunks(const std::vector<glm::vec3>& points, const std::vector<std::array<int, K>>& elements,
                                const glm::vec3& impact, int chunks, float diagonal)
{
    const size_t n = elements.size();
    std::vector<glm::vec3> centroid(n);
    std::vector<double> weight(n);
    const float near = 0.2f * diagonal;
    for (size_t t = 0; t < n; ++t)
    {
        glm::vec3 c(0.f);
        for (int v : elements[t])
            c += points[size_t(v)] / float(K);
        centroid[t] = c;
        const float d = glm::length(c - impact);
        weight[t] = 1.0 / double(d * d + near * near);
    }
    std::mt19937 rng(1);
    std::vector<glm::vec3> seeds;
    const size_t want = size_t(std::clamp(chunks, 1, int(n)));
    while (seeds.size() < want)
    {
        std::discrete_distribution<size_t> pick(weight.begin(), weight.end());
        const size_t t = pick(rng);
        seeds.push_back(centroid[t]);
        weight[t] = 0.0;
    }
    std::vector<int> group(n, 0);
    for (size_t t = 0; t < n; ++t)
    {
        float best = 1e30f;
        for (size_t k = 0; k < seeds.size(); ++k)
            if (const float d = glm::length(centroid[t] - seeds[k]); d < best)
            {
                best = d;
                group[t] = int(k);
            }
    }
    return group;
}

// ------------------------------------------------------------------------------------------------ softBody

json runSoftBody(const Args& a)
{
    constexpr const char* cmd = "softBody";
    requireWeights(cmd);
    Graph& g = Graph::current();
    g.evaluate();
    const nedo::Material& mat = presetArg(softPresets(), a.get<std::string>("preset"), cmd);
    const Colliders colliders = readColliders(g, a, cmd);
    const int frames = int(std::clamp<int64_t>(a.get<int64_t>("frames"), 1, 10000));
    const std::string mode = a.get<std::string>("mode");
    const std::string pin = a.get<std::string>("pin");
    const anim::Playback& pb = anim::playback();
    const double start = g.time();
    json out = json::array();
    for (const std::string& name : targets(a, cmd))
    {
        Source s = readMesh(g, name, cmd);
        const nedo::TetLattice lattice = nedo::TetLattice::fill(s.points, s.tris, cellOf(a, s));
        if (lattice.tets.empty())
            throw CommandError(std::string(cmd) + ": " + name + " encloses no volume (try a smaller cell, or crushMesh for thin meshes)");
        nedo::Settings set;
        set.floorY = latticeFloor(a, lattice, s);
        set.iterations = int(a.get<int64_t>("iterations"));
        nedo::Material m = mat;
        if (a.has("stiffness"))
            m.youngs *= float(a.get<double>("stiffness"));
        nedo::Deformable body;
        std::string err;
        if (!body.reset(lattice.points, {}, lattice.tets, m, set, &err))
            throw CommandError(std::string(cmd) + ": " + err);
        body.setColliders(colliders.list());

        // Pinned lattice nodes ride the mesh's own animation (secondary motion); the rest is free.
        std::vector<int> pinned;
        const float span = s.hi.y - s.lo.y;
        for (size_t i = 0; i < lattice.points.size(); ++i)
        {
            const float y = lattice.points[i].y;
            if ((pin == "bottom" && y < s.lo.y + 0.15f * span) || (pin == "top" && y > s.hi.y - 0.15f * span) || pin == "all")
                pinned.push_back(int(i));
        }
        const glm::dmat4 world0 = s.world, inv0 = glm::inverse(world0);
        auto samples = std::make_shared<MeshCacheSamples>();
        std::vector<glm::vec3> embedded;
        for (int f = 0; f <= frames; ++f)
        {
            const double t = start + double(f) / pb.fps;
            glm::dmat4 world = world0;
            if (!pinned.empty() || mode == "cache" || !colliders.nodes.empty())
            {
                g.setTime(t);
                g.evaluate();
                world = s.node->as<glm::dmat4>(Transform::kWorldMatrix);
            }
            if (f > 0)
            {
                body.setColliders(colliders.list());
                std::vector<nedo::Pin> pins;
                const glm::dmat4 carry = world * inv0;
                for (int i : pinned)
                    pins.push_back({i, glm::vec3(glm::dvec3(carry * glm::dvec4(glm::dvec3(lattice.points[size_t(i)]) * kCmPerM, 1.0)) / kCmPerM)});
                body.setPins(pins);
                body.step();
            }
            embedded = lattice.embed(body.positions());
            if (mode == "cache")
                samples->add(t, toLocal(embedded, world));
        }
        g.setTime(start);
        g.evaluate();
        if (mode == "cache")
            out.push_back(g.node(meshCache::create(g, s.node->id(), samples, "SoftBody"))->name());
        else
            out.push_back(keepShape(g, *s.node, toLocal(embedded, world0), "SoftBodyShape"));
    }
    return out;
}

// ------------------------------------------------------------------------------------------------ crushMesh

json runCrush(const Args& a)
{
    constexpr const char* cmd = "crushMesh";
    requireWeights(cmd);
    Graph& g = Graph::current();
    g.evaluate();
    const nedo::Material& mat = presetArg(crushPresets(), a.get<std::string>("material"), cmd);
    const double amount = std::clamp(a.get<double>("amount"), 0.0, 0.95);
    const std::string from = a.get<std::string>("from");
    json out = json::array();
    for (const std::string& name : targets(a, cmd))
    {
        Source s = readMesh(g, name, cmd);
        const std::string as = a.get<std::string>("as");
        const bool shell = as == "shell" || (as == "auto" && !closed(s));
        // The press works along y; meshes crushed from a side are turned so that side faces up, and back after.
        glm::mat4 turn(1.f);
        if (from == "side")
            turn = glm::rotate(glm::mat4(1.f), glm::radians(90.f), glm::vec3(0, 0, 1));
        else if (from == "front")
            turn = glm::rotate(glm::mat4(1.f), glm::radians(-90.f), glm::vec3(1, 0, 0));
        std::vector<glm::vec3> pts(s.points.size());
        glm::vec3 lo(1e30f), hi(-1e30f);
        for (size_t i = 0; i < pts.size(); ++i)
        {
            pts[i] = glm::vec3(turn * glm::vec4(s.points[i], 1.f));
            lo = glm::min(lo, pts[i]);
            hi = glm::max(hi, pts[i]);
        }
        nedo::TetLattice lattice;
        if (!shell)
        {
            Source turned = s;
            turned.points = pts;
            turned.lo = lo;
            turned.hi = hi;
            lattice = nedo::TetLattice::fill(pts, s.tris, cellOf(a, turned));
        }
        nedo::Settings set;
        // The ground under the mesh, or under the lattice padding round it, so nothing starts inside the ground.
        set.floorY = lo.y;
        for (const glm::vec3& p : lattice.points)
            set.floorY = std::min(set.floorY, p.y);
        set.iterations = int(a.get<int64_t>("iterations"));
        set.thickness = std::max(0.002f, 0.01f * glm::length(hi - lo));
        nedo::Deformable body;
        std::string err;
        const bool ok = shell ? body.reset(pts, s.tris, {}, mat, set, &err) : body.reset(lattice.points, {}, lattice.tets, mat, set, &err);
        if (!ok)
            throw CommandError(std::string(cmd) + ": " + err);
        // A plate wider than the mesh comes down to the crushed height, holds, and lifts away.
        const glm::vec3 size = hi - lo;
        const float half = 2.f * std::max(size.x, size.z);
        std::vector<glm::vec3> platePts;
        std::vector<std::array<int, 3>> plateTris;
        const glm::vec3 plo(-half, 0.f, -half), phi(half, std::max(0.05f, 0.5f * size.y), half);
        for (int i = 0; i < 8; ++i)
            platePts.push_back({(i & 1) ? phi.x : plo.x, (i & 2) ? phi.y : plo.y, (i & 4) ? phi.z : plo.z});
        const int q[6][4] = {{0, 4, 6, 2}, {1, 3, 7, 5}, {0, 1, 5, 4}, {2, 6, 7, 3}, {0, 2, 3, 1}, {4, 5, 7, 6}};
        for (const auto& f : q)
        {
            plateTris.push_back({f[0], f[1], f[2]});
            plateTris.push_back({f[0], f[2], f[3]});
        }
        const nedo::DistanceGrid plate = nedo::DistanceGrid::fromTriangles(platePts, plateTris, std::max(0.005f, half / 60.f), 0.02f);
        const glm::vec3 centre = 0.5f * (lo + hi);
        const float top = hi.y + 0.02f * size.y, bottom = hi.y - float(amount) * size.y;
        const int press = 60, hold = 20, lift = 30, settle = 30;
        for (int f = 0; f < press + hold + lift + settle; ++f)
        {
            float y;
            if (f < press)
                y = top + (bottom - top) * float(f + 1) / float(press);
            else if (f < press + hold)
                y = bottom;
            else if (f < press + hold + lift)
                y = bottom + (top + size.y - bottom) * float(f - press - hold) / float(lift);
            else
                y = top + 10.f * size.y;
            body.setColliders({{&plate, glm::translate(glm::mat4(1.f), -glm::vec3(centre.x, y, centre.z))}});
            body.step();
        }
        std::vector<glm::vec3> result = shell ? body.positions() : lattice.embed(body.positions());
        const glm::mat4 back = glm::inverse(turn);
        for (glm::vec3& p : result)
            p = glm::vec3(back * glm::vec4(p, 1.f));
        out.push_back(keepShape(g, *s.node, toLocal(result, s.world), "Crush"));
    }
    return out;
}

// ------------------------------------------------------------------------------------------------ shatter

/** Tears an open mesh (a sheet, a flag, a banner) from a hit: edges stretched past the strength split, and the
 *  pieces' motion bakes onto a new mesh split along the tears. */
json runTear(const Args& a, Source& s)
{
    constexpr const char* cmd = "shatter";
    Graph& g = Graph::current();
    nedo::Material m;
    m.stretch = 2000.f;
    m.bend = 1e-4f;
    m.areal = 0.3f;
    m.tear = float(1.0 + a.get<double>("strength"));
    nedo::Settings set;
    set.floorY = a.get<bool>("floor") ? 0.f : -std::numeric_limits<float>::infinity();
    set.iterations = int(a.get<int64_t>("iterations"));
    nedo::Deformable body;
    std::string err;
    if (!body.reset(s.points, s.tris, {}, m, set, &err))
        throw CommandError(std::string(cmd) + ": " + err);
    // The top edge holds the sheet while the hit pulls the struck area away.
    std::vector<nedo::Pin> pins;
    const float top = s.hi.y - 0.02f * (s.hi.y - s.lo.y);
    if (a.get<bool>("pinTop"))
        for (size_t i = 0; i < s.points.size(); ++i)
            if (s.points[i].y >= top)
                pins.push_back({int(i), s.points[i]});
    glm::vec3 impact = 0.5f * (s.lo + s.hi);
    if (a.has("impact"))
    {
        const json& j = a.flags["impact"];
        impact = glm::vec3(float(j[0].get<double>()), float(j[1].get<double>()), float(j[2].get<double>())) / float(kCmPerM);
    }
    body.setFractureGroups(fractureChunks(s.points, s.tris, impact, int(a.get<int64_t>("pieces")), glm::length(s.hi - s.lo)));
    const float radius = 0.25f * glm::length(s.hi - s.lo);
    const float speed = float(a.get<double>("speed") / kCmPerM);
    glm::vec3 dir(0.f, 0.f, -1.f);
    if (a.has("direction"))
    {
        const json& j = a.flags["direction"];
        dir = glm::normalize(glm::vec3(float(j[0].get<double>()), float(j[1].get<double>()), float(j[2].get<double>())));
    }
    const int frames = int(std::clamp<int64_t>(a.get<int64_t>("frames"), 1, 2000));
    const int pull = std::max(1, frames / 3);
    std::vector<std::vector<glm::vec3>> history;
    for (int f = 0; f < frames; ++f)
    {
        std::vector<nedo::Pin> p = pins;
        if (f < pull)
            for (size_t i = 0; i < s.points.size(); ++i)
                if (const float d = glm::length(s.points[i] - impact); d < radius)
                    p.push_back({int(i), s.points[i] + dir * speed * float(f + 1) / 60.f * (1.f - d / radius)});
        body.setPins(p);
        body.step();
        history.push_back(body.positions());
    }
    // The final topology plays back over every frame; a vertex split off later stands in for its original before.
    const std::vector<int>& origin = body.origin();
    const std::vector<glm::vec3>& last = body.positions();
    const std::vector<std::array<int, 3>>& tris = body.shells();
    std::vector<geo::Index> sizes(tris.size(), 3), idx;
    for (const auto& t : tris)
        for (int c : t)
            idx.push_back(geo::Index(c));
    // The new mesh sits at the origin, its points in world cm.
    const glm::dmat4 inv(1.0);
    auto local = [&](const std::vector<glm::vec3>& frame) {
        std::vector<glm::dvec3> out(last.size());
        for (size_t v = 0; v < last.size(); ++v)
        {
            const glm::vec3 p = v < frame.size() ? frame[v] : frame[size_t(origin[v])];
            out[v] = glm::dvec3(inv * glm::dvec4(glm::dvec3(p) * kCmPerM, 1.0));
        }
        return out;
    };
    const geo::Mesh built = geo::Mesh::fromPolygons(local(history.front()), sizes, idx);
    Node* outNode = g.createNode(*types::find("mesh"), s.node->name() + "_torn", kNoNode, true);
    g.setValue({outNode->id(), MeshNode::kInMesh, -1}, MeshPtr(std::make_shared<geo::Mesh>(built)));
    auto samples = std::make_shared<MeshCacheSamples>();
    const anim::Playback& pb = anim::playback();
    for (size_t f = 0; f < history.size(); ++f)
        samples->add(g.time() + double(f) / pb.fps, local(history[f]));
    const std::string cache = g.node(meshCache::create(g, outNode->id(), samples, "Tear"))->name();
    g.setValue({s.node->id(), Transform::kVisibility}, false);
    int pieces = 0;
    body.pieces(&pieces);
    return {{"mesh", outNode->path()}, {"cache", cache}, {"pieces", pieces}};
}

json runShatter(const Args& a)
{
    constexpr const char* cmd = "shatter";
    requireWeights(cmd);
    Graph& g = Graph::current();
    g.evaluate();
    const std::vector<std::string> meshes = targets(a, cmd);
    if (meshes.size() != 1)
        throw CommandError(std::string(cmd) + ": one mesh at a time");
    Source s = readMesh(g, meshes.front(), cmd);
    if (!closed(s))
        return runTear(a, s);
    nedo::TetLattice lattice = nedo::TetLattice::fill(s.points, s.tris, cellOf(a, s));
    if (lattice.tets.empty())
        throw CommandError(std::string(cmd) + ": " + s.node->name() + " encloses no volume");
    nedo::Material m{.youngs = 5e5f, .poisson = 0.2f, .density = 2500.f, .damping = 1e-3f};
    m.fracture = float(1.0 + a.get<double>("strength"));
    nedo::Settings set;
    set.floorY = latticeFloor(a, lattice, s);
    set.iterations = int(a.get<int64_t>("iterations"));
    nedo::Deformable body;
    std::string err;
    if (!body.reset(lattice.points, {}, lattice.tets, m, set, &err))
        throw CommandError(std::string(cmd) + ": " + err);
    // The hit: lattice nodes near the impact start moving at speed, away from it into the body.
    glm::vec3 impact = 0.5f * (s.lo + s.hi);
    if (a.has("impact"))
    {
        const json& j = a.flags["impact"];
        impact = glm::vec3(float(j[0].get<double>()), float(j[1].get<double>()), float(j[2].get<double>())) / float(kCmPerM);
    }
    const glm::vec3 centre = 0.5f * (s.lo + s.hi);
    const glm::vec3 dir = glm::length(centre - impact) > 1e-4f ? glm::normalize(centre - impact) : glm::vec3(0, -1, 0);
    body.setFractureGroups(fractureChunks(lattice.points, lattice.tets, impact, int(a.get<int64_t>("pieces")), glm::length(s.hi - s.lo)));
    const float radius = 0.15f * glm::length(s.hi - s.lo);
    const float speed = float(a.get<double>("speed") / kCmPerM);
    std::vector<glm::vec3> x = body.positions(), v(x.size(), glm::vec3(0.f));
    body.setPositions(x);
    {
        // Deformable keeps velocities private to the solve, so the hit is a first frame of pins moving the struck nodes.
        std::vector<nedo::Pin> pins;
        for (size_t i = 0; i < x.size(); ++i)
            if (glm::length(x[i] - impact) < radius)
                pins.push_back({int(i), x[i] + dir * speed / 60.f * (1.f - glm::length(x[i] - impact) / radius)});
        body.setPins(pins);
        body.step();
        body.setPins({});
    }
    const int frames = int(std::clamp<int64_t>(a.get<int64_t>("frames"), 1, 2000));
    std::vector<std::vector<glm::vec3>> history;
    for (int f = 0; f < frames; ++f)
    {
        body.step();
        history.push_back(body.positions());
    }
    // The broken lattice gives each render point its tet's piece; render triangles across pieces are split there.
    int pieceCount = 0;
    const std::vector<int> piece = body.pieces(&pieceCount);
    const auto& tets = body.tets();
    std::vector<int> pointPiece(lattice.pointTet.size(), 0);
    for (size_t i = 0; i < pointPiece.size(); ++i)
        if (lattice.pointTet[i] >= 0)
            pointPiece[i] = piece[size_t(tets[size_t(lattice.pointTet[i])][0])];
    // A triangle goes to the piece most of its corners are in; corners from other pieces get a copy in that piece.
    std::map<std::pair<int, int>, int> copyOf;
    std::vector<int> srcPoint;
    std::vector<int> srcPiece;
    std::vector<std::array<int, 3>> tris;
    auto pointIn = [&](int p, int pc) {
        auto [it, fresh] = copyOf.try_emplace({p, pc}, int(srcPoint.size()));
        if (fresh)
        {
            srcPoint.push_back(p);
            srcPiece.push_back(pc);
        }
        return it->second;
    };
    for (const auto& t : s.tris)
    {
        std::map<int, int> votes;
        for (int c : t)
            ++votes[pointPiece[size_t(c)]];
        const int pc = std::max_element(votes.begin(), votes.end(), [](auto& l, auto& r) { return l.second < r.second; })->first;
        tris.push_back({pointIn(t[0], pc), pointIn(t[1], pc), pointIn(t[2], pc)});
    }
    // Each copy follows the tet it sits in when that tet is in its piece; otherwise the nearest tet of its piece.
    std::vector<int> embedTet(srcPoint.size());
    for (size_t k = 0; k < srcPoint.size(); ++k)
        embedTet[k] = lattice.pointTet[size_t(srcPoint[k])];
    const std::vector<int>& origin = body.origin();
    std::vector<glm::dvec3> positions(srcPoint.size());
    auto framePositions = [&](const std::vector<glm::vec3>& lat) {
        for (size_t k = 0; k < srcPoint.size(); ++k)
        {
            const int t = embedTet[k];
            if (t < 0)
                continue;
            const auto& v = tets[size_t(t)];
            const glm::vec4& w = lattice.pointWeights[size_t(srcPoint[k])];
            // Frames from before a break have fewer nodes: a node split off later stands in as its original.
            auto at = [&](int i) { return size_t(i) < lat.size() ? lat[size_t(i)] : lat[size_t(origin[size_t(i)])]; };
            const glm::vec3 p = at(v[0]) * w.x + at(v[1]) * w.y + at(v[2]) * w.z + at(v[3]) * w.w;
            positions[k] = glm::dvec3(p) * kCmPerM; // the new mesh sits at the origin, its points in world cm
        }
        return positions;
    };
    std::vector<geo::Index> sizes(tris.size(), 3), idx;
    for (const auto& t : tris)
        for (int c : t)
            idx.push_back(geo::Index(c));
    const geo::Mesh built = geo::Mesh::fromPolygons(framePositions(lattice.points), sizes, idx);
    Node* outNode = g.createNode(*types::find("mesh"), s.node->name() + "_shattered", kNoNode, true);
    g.setValue({outNode->id(), MeshNode::kInMesh, -1}, MeshPtr(std::make_shared<geo::Mesh>(built)));
    auto samples = std::make_shared<MeshCacheSamples>();
    const anim::Playback& pb = anim::playback();
    for (size_t f = 0; f < history.size(); ++f)
        samples->add(g.time() + double(f) / pb.fps, framePositions(history[f]));
    const std::string cache = g.node(meshCache::create(g, outNode->id(), samples, "Shatter"))->name();
    g.setValue({s.node->id(), Transform::kVisibility}, false);
    return {{"mesh", outNode->path()}, {"cache", cache}, {"pieces", pieceCount}};
}
} // namespace

void registerCommands(ext::Context& ctx)
{
    ctx.registerCommand({
        .name = "softBody",
        .doc = "Simulate meshes as soft solids: they fall, squash on the floor and colliders, and wobble back. The mesh rides a "
               "lattice of tets the NeDO solver moves.\n\n"
               "mode='cache' bakes the motion as a meshCache deformer over the frames from now. Pin a part to make it follow the "
               "mesh's own animation, for secondary motion. mode='settle' keeps the shape it comes to rest in. Returns the "
               "caches or meshes.",
        .positionalDoc = "meshes (default the selection)",
        .flags = {{"preset", "p", T::String, "jelly", "How it feels.", names(softPresets())},
                  {"mode", "m", T::String, "cache", "cache or settle.", {"cache", "settle"}},
                  {"frames", "f", T::Int, int64_t(120), "Frames to simulate.", {}, {}, 1.0, 10000.0},
                  {"pin", "pn", T::String, "none",
                   "Lattice part held to the mesh's own animation: none, bottom, top or all (all moves it rigidly).",
                   {"none", "bottom", "top", "all"}},
                  {"stiffness", "st", T::Float, nullptr, "Multiplier on the preset's stiffness.", {}, {}, 0.01, 100.0},
                  {"cell", "c", T::Float, nullptr, "Lattice spacing, cm. Default: a sixth of the mesh's thinnest side.", {}, {}, 0.1},
                  {"colliders", "col", T::List, json(), "Meshes it hits. Ones that move rigidly over the frames (animated props, settled physics bodies) push it as they go."},
                  {"floor", "fl", T::Bool, true, "A ground at y = 0."},
                  {"iterations", "it", T::Int, int64_t(5), "Solver iterations per step: more holds stiff presets better.", {}, {}, 1.0, 100.0}},
        .run = runSoftBody,
        .examples = {"softBody('Mochi', preset='plush')", "softBody('Belly', preset='flesh', pin='top')",
                     "softBody('Crate', preset='foam', mode='settle', colliders=['Ramp'])"},
    });

    ctx.registerCommand({
        .name = "crushMesh",
        .doc = "Crush or dent a mesh with a press and keep the result as its shape: crushed cans, dented barrels, folded "
               "boxes, bent sheet metal. Closed meshes crush as solids, open ones as sheets.\n\n"
               "A plate comes down by amount of the mesh's height, holds and lifts away, and what yielded stays. Returns the "
               "meshes, or the caches holding the shape when the mesh has construction history.",
        .positionalDoc = "meshes (default the selection)",
        .flags = {{"amount", "a", T::Float, 0.4, "How far the plate comes down, as a share of the mesh's height.", {}, {}, 0.0, 0.95},
                  {"material", "mt", T::String, "metal", "What it is made of.", names(crushPresets())},
                  {"from", "fr", T::String, "top", "Where the press comes from: top, side or front.", {"top", "side", "front"}},
                  {"as", "", T::String, "auto", "solid, shell, or auto (closed meshes are solids).", {"auto", "solid", "shell"}},
                  {"cell", "c", T::Float, nullptr, "Lattice spacing for solids, cm.", {}, {}, 0.1},
                  {"iterations", "it", T::Int, int64_t(10), "Solver iterations per step.", {}, {}, 1.0, 100.0}},
        .run = runCrush,
        .examples = {"crushMesh('Can', amount=0.5)", "crushMesh('Barrel', material='metal', from='side', amount=0.2)",
                     "crushMesh('Box', material='cardboard')"},
    });

    ctx.registerCommand({
        .name = "shatter",
        .doc = "Break a mesh from a hit. A closed mesh cracks like glass, ceramic or stone where it strains past its strength, "
               "and the pieces fly and fall. An open mesh (a sheet, a flag, a banner) tears instead. Simulated with the NeDO "
               "solver.\n\n"
               "Makes a new mesh, split along the cracks, with the motion as a meshCache deformer, and hides the original. For "
               "rigid pieces held by breakable links (walls, buildings), use breakApart. Returns the mesh, the cache and the "
               "number of pieces.",
        .positionalDoc = "mesh (default the selection)",
        .flags = {{"impact", "i", T::Vec3, nullptr, "Where it is hit, world space cm. Default: its centre from above."},
                  {"speed", "sp", T::Float, 800.0, "How fast the hit drives in, cm/s.", {}, {}, 0.0},
                  {"strength", "s", T::Float, 0.05, "Stretch it takes before cracking: 0.02 glass, 0.05 ceramic, 0.2 stone.", {}, {}, 0.001, 2.0},
                  {"frames", "f", T::Int, int64_t(90), "Frames to simulate.", {}, {}, 1.0, 2000.0},
                  {"pieces", "pc", T::Int, int64_t(30), "About how many pieces it can break or tear into, smaller near the impact.", {}, {}, 1.0, 10000.0},
                  {"cell", "c", T::Float, nullptr, "Lattice spacing, cm: smaller makes smaller pieces.", {}, {}, 0.1},
                  {"floor", "fl", T::Bool, true, "A ground at y = 0."},
                  {"direction", "dir", T::Vec3, nullptr, "Open meshes: the way the hit pulls the cloth. Default -z."},
                  {"pinTop", "pt", T::Bool, true, "Open meshes: hold the top edge, like a hung banner."},
                  {"iterations", "it", T::Int, int64_t(10), "Solver iterations per step.", {}, {}, 1.0, 100.0}},
        .run = runShatter,
        .examples = {"shatter('Vase', impact=[0, 40, 10], strength=0.03)", "shatter('Plate', speed=1500)",
                     "shatter('Banner', strength=0.3, speed=600)"},
    });
}

void registerUi(ext::Context& ctx)
{
    const struct
    {
        const char* id;
        const char* label;
        const char* command;
        const char* doc;
        const char* icon;
        std::vector<std::string> keywords;
    } items[] = {
        {"softbody.softBody", "Soft Body", "softBody", "Simulate the selection as a soft solid and bake the wobble or the settled shape.",
         "droplet", {"jiggle", "jelly", "squash", "wobble", "plush", "secondary motion", "soft body", "tet", "volume", "nedo"}},
        {"softbody.crush", "Crush", "crushMesh", "Crush or dent the selection with a press and keep the shape.", "arrows-minimize",
         {"dent", "crush", "squash", "crumple", "crumpled", "bent", "damage", "can", "barrel", "plasticity"}},
        {"softbody.shatter", "Shatter", "shatter", "Break the selection from a hit: solids crack like glass or ceramic, sheets tear.",
         "bolt", {"glass", "brittle", "fracture", "crack", "break", "shatter", "ceramic", "vase", "destruction", "tear", "rip", "cloth", "banner"}},
    };
    // Destruction and Soft Bodies share the Effects menu; whichever loads first makes it.
    if (!menus::menuRegistry().contains("Effects"))
        menus::addMenu(ctx, {.id = "Effects", .title = "Effects", .before = "Rig", .sets = {"Effects", "Level", "Animate"}});
    menus::addItem(ctx, {.id = "softbody.menu", .menu = "Effects", .kind = menus::Kind::Submenu, .label = "Soft Bodies"});
    for (const auto& it : items)
    {
        actions::add(ctx, {.id = it.id, .label = it.label, .category = "Soft Bodies", .doc = it.doc,
                           .command = it.command, .call = json::object(), .icon = it.icon, .keywords = it.keywords});
        menus::addItem(ctx, {.id = std::string(it.id) + ".menu", .menu = "Effects/Soft Bodies", .action = it.id});
    }
    menus::addItem(ctx, {.id = "softbody.shatter.destruction", .menu = "Effects/Destruction", .action = "softbody.shatter"});
    menus::addItem(ctx, {.id = "softbody.crush.mesh", .menu = "Mesh", .action = "softbody.crush"});
    // The Tailor workspace is where cloth and other NeDO simulations are set up, and it doesn't show the Effects menu.
    menus::addItem(ctx, {.id = "softbody.menu.tailor", .menu = "Tailor", .kind = menus::Kind::Submenu, .label = "Soft Bodies"});
    for (const auto& it : items)
        menus::addItem(ctx, {.id = std::string(it.id) + ".tailorMenu", .menu = "Tailor/Soft Bodies", .action = it.id});
}
} // namespace softbody

LILA_EXTENSION_EXPORT int lilaExtensionInit(lila::ext::Context& ctx)
{
    softbody::registerCommands(ctx);
    softbody::registerUi(ctx);
    return 0;
}
