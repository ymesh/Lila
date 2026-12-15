// Sampling the scene into solver inputs: the domain's settings and its emitters, colliders and forces in domain space.

#include "Plume.h"
#include "Program.h"

#include <lila/GeometryNodes.h>
#include <lila/Graph.h>
#include <lila/Mesh.h>
#include <lila/Simulation.h>
#include <lila/Transform.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <functional>
#include <map>
#include <tbb/parallel_for.h>
#include <tuple>
#include <mutex>

using namespace lila;
using namespace lila::scene;

namespace plume
{
namespace
{
struct Hasher
{
    uint64_t h = 1469598103934665603ull;
    template <class T> void add(const T& v) { h = sim::hashBytes(&v, sizeof(T), h); }
    void add(const glm::dmat4& m) { h = sim::hashBytes(&m, sizeof m, h); }
    void add(const std::string& s) { h = sim::hashBytes(s.data(), s.size(), h); }
};

glm::dmat4 worldOf(const Node& n) { return n.as<glm::dmat4>(Transform::kWorldMatrix); }

double averageScale(const glm::dmat4& m) { return std::cbrt(std::max(std::abs(glm::determinant(glm::dmat3(m))), 1e-18)); }

/** Narrow-band signed distance of a mesh in its own space, kept while the mesh snapshot and voxel size stay. */
std::shared_ptr<const Sdf> meshSdf(const MeshPtr& mesh, double voxel, int band = 3)
{
    static std::mutex mutex;
    static std::map<std::tuple<const geo::Mesh*, int64_t, int>, std::pair<std::weak_ptr<const geo::Mesh>, std::shared_ptr<const Sdf>>> cache;
    const auto key = std::make_tuple(static_cast<const geo::Mesh*>(mesh.get()), int64_t(std::llround(voxel * 1000.0)), band);
    {
        std::lock_guard lock(mutex);
        std::erase_if(cache, [](const auto& e) { return e.second.first.expired(); });
        if (auto it = cache.find(key); it != cache.end())
            return it->second.second;
    }
    gn::Volume v = gn::meshToSdf(*mesh, voxel, band);
    auto sdf = std::make_shared<Sdf>();
    sdf->dims = v.dims;
    sdf->worldToIndex = glm::inverse(v.indexToWorld);
    sdf->values = std::move(v.values);
    sdf->background = v.background;
    std::lock_guard lock(mutex);
    cache[key] = {mesh, sdf};
    return sdf;
}

/** Calls f with each node of a group and of the groups inside it. */
void eachNode(const gn::Group& group, const std::function<void(const gn::GNode&)>& f)
{
    for (const gn::GNode& n : group.nodes)
        f(n);
    for (const auto& [name, inner] : group.subgroups)
        eachNode(gn::Group::fromJson(inner), f);
}

/** Distance to each mesh at every voxel centre, kept while the meshes, their placement and the grid stay. */
std::shared_ptr<const std::vector<glm::vec4>> meshField(Graph& g, const std::vector<std::string>& meshes, const glm::dmat4& domainWorld, const Params& p, uint64_t& hash)
{
    struct Placed
    {
        std::shared_ptr<const Sdf> sdf;
        glm::dmat4 toMesh;
        double scale;
    };
    std::vector<Placed> placed;
    Hasher h;
    h.add(p.dims);
    h.add(p.voxel);
    h.add(p.origin);
    for (const std::string& path : meshes)
    {
        const Node* n = g.find(path);
        const MeshPtr mesh = n && n->type().isA("mesh") ? n->as<MeshPtr>(MeshNode::kOutMesh) : nullptr;
        if (!mesh || mesh->numPoints() == 0)
            throw std::invalid_argument("plume: the graph's mesh " + path + " is empty");
        Placed m;
        m.toMesh = glm::inverse(worldOf(*n)) * domainWorld;
        m.scale = averageScale(glm::inverse(m.toMesh));
        m.sdf = meshSdf(mesh, std::max(p.voxel / std::max(m.scale, 1e-9), 1e-3), 8);
        h.add(reinterpret_cast<uintptr_t>(mesh.get()));
        h.add(m.toMesh);
        placed.push_back(std::move(m));
    }
    hash = h.h;
    static std::mutex mutex;
    static std::vector<std::pair<uint64_t, std::shared_ptr<const std::vector<glm::vec4>>>> recent;
    {
        std::lock_guard lock(mutex);
        for (const auto& [key, field] : recent)
            if (key == h.h)
                return field;
    }
    auto field = std::make_shared<std::vector<glm::vec4>>(size_t(p.dims.x) * p.dims.y * p.dims.z, glm::vec4(1e6f));
    tbb::parallel_for(0, p.dims.z, [&](int k) {
        size_t at = size_t(k) * p.dims.x * p.dims.y;
        for (int j = 0; j < p.dims.y; ++j)
            for (int i = 0; i < p.dims.x; ++i, ++at)
            {
                const glm::dvec4 x(p.origin + (glm::dvec3(i, j, k) + 0.5) * p.voxel, 1.0);
                for (size_t m = 0; m < placed.size(); ++m)
                    (*field)[at][int(m)] = float(placed[m].sdf->sample(glm::dvec3(placed[m].toMesh * x)) * placed[m].scale);
            }
    });
    std::lock_guard lock(mutex);
    recent.emplace_back(h.h, field);
    if (recent.size() > 4)
        recent.erase(recent.begin());
    return field;
}

MeshPtr meshOf(Graph& g, const std::string& name, const Node*& node)
{
    node = name.empty() ? nullptr : g.find(name);
    if (!node || !node->type().isA("mesh"))
        return nullptr;
    return node->as<MeshPtr>(MeshNode::kOutMesh);
}

/** A source's region in domain space; false when its mesh is missing (then it is skipped). */
bool regionOf(Graph& g, const Node& n, const glm::dmat4& domainWorld, double voxel, Region& r, Hasher& h)
{
    r.shape = Shape(whole(n, "shape"));
    r.radius = num(n, "radius");
    r.height = num(n, "height");
    r.size = vec(n, "size");
    glm::dmat4 shapeWorld = worldOf(n);
    if (r.shape == Shape::Mesh || r.shape == Shape::MeshSurface || r.shape == Shape::Points)
    {
        const Node* meshNode = nullptr;
        MeshPtr mesh = meshOf(g, str(n, "mesh"), meshNode);
        if (!mesh || mesh->numPoints() == 0)
            return false;
        shapeWorld = worldOf(*meshNode);
        h.add(reinterpret_cast<uintptr_t>(mesh.get()));
        if (r.shape == Shape::Points)
        {
            const glm::dmat4 toDomain = glm::inverse(domainWorld) * shapeWorld;
            r.points.reserve(mesh->numPoints());
            for (const glm::dvec3& p : mesh->positions())
                r.points.push_back(glm::dvec3(toDomain * glm::dvec4(p, 1.0)));
            for (const glm::dvec3& p : r.points)
                h.add(p);
        }
        else
        {
            const glm::dmat4 toShape = glm::inverse(shapeWorld) * domainWorld;
            const double meshToDomain = averageScale(glm::inverse(toShape));
            r.sdf = meshSdf(mesh, std::max(voxel / std::max(meshToDomain, 1e-9), 1e-3));
        }
    }
    r.toShape = glm::inverse(shapeWorld) * domainWorld;
    r.scale = averageScale(glm::inverse(r.toShape));
    h.add(int(r.shape));
    h.add(r.radius);
    h.add(r.height);
    h.add(r.size);
    h.add(r.toShape);
    return true;
}
} // namespace

std::vector<NodeId> inputNodes(Graph& g, NodeId domain)
{
    std::vector<NodeId> out{domain};
    for (const char* array : {"emitters", "colliders", "forces"})
        for (NodeId s : connected(g, domain, array))
        {
            out.push_back(s);
            if (const Node* n = g.node(s); n && n->type().attrIndex("mesh") >= 0)
                if (const Node* m = g.find(str(*n, "mesh")))
                    out.push_back(m->id());
        }
    // The objects its graph follows.
    if (const Node* d = g.node(domain))
        if (const Node* groupNode = gn::findGroupNode(g, str(*d, "graph")))
        {
            out.push_back(groupNode->id());
            eachNode(gn::readGroup(*groupNode), [&](const gn::GNode& n) {
                const char* names = n.type == "PlumeObject" ? "object" : n.type == "PlumeMesh" ? "mesh" : nullptr;
                if (names && n.values.contains(names) && n.values[names].is_string())
                    if (const Node* o = g.find(n.values[names].get<std::string>()))
                        out.push_back(o->id());
            });
        }
    return out;
}

FrameInputs sampleInputs(Graph& g, NodeId domainId, int64_t frame)
{
    const Node* d = g.node(domainId);
    if (!d || !isDomain(*d))
        throw std::invalid_argument("plume: not a Plume domain");
    FrameInputs fi;
    Hasher h;
    const Box box = domainBox(*d);
    const glm::dmat4 W = worldOf(*d);
    const glm::dmat3 toLocal = glm::inverse(glm::dmat3(W));
    Params& p = fi.params;
    p.dims = box.dims;
    p.voxel = box.voxel;
    p.origin = box.lo;
    const glm::dvec3 up = toLocal * glm::dvec3(0, 1, 0);
    p.up = glm::length(up) > 1e-9 ? glm::normalize(up) : glm::dvec3(0, 1, 0);
    p.closedFloor = flag(*d, "closedFloor");
    p.closedSides = flag(*d, "closedSides");
    p.advection = Advection(whole(*d, "advection"));
    p.pressureCycles = std::array<int, 3>{2, 3, 6}[std::clamp<int64_t>(whole(*d, "quality"), 0, 2)];
    p.buoyancy = num(*d, "buoyancy");
    p.smokeWeight = num(*d, "smokeWeight");
    p.wind = toLocal * vec(*d, "wind");
    p.windInfluence = num(*d, "windInfluence");
    p.vorticity = num(*d, "vorticity");
    p.turbulence = num(*d, "turbulence");
    p.turbulenceScale = num(*d, "turbulenceScale");
    p.turbulenceSpeed = num(*d, "turbulenceSpeed");
    p.smokeDissipation = num(*d, "smokeDissipation");
    p.cooling = num(*d, "cooling");
    p.velocityDamping = num(*d, "velocityDamping");
    p.fuelDissipation = num(*d, "fuelDissipation");
    p.ignition = num(*d, "ignition");
    p.burnRate = num(*d, "burnRate");
    p.burnHeat = num(*d, "burnHeat");
    p.burnSmoke = num(*d, "burnSmoke");
    p.expansion = num(*d, "expansion");
    p.flameDecay = num(*d, "flameDecay");
    p.flameGain = num(*d, "flameGain");
    p.seed = uint64_t(whole(*d, "seed"));
    fi.substeps = int(std::clamp<int64_t>(whole(*d, "substeps"), 1, 16));
    fi.dt = num(*d, "timeScale") / (fps() * fi.substeps);
    // Every setting that changes the result, in declaration order.
    h.add(p.dims);
    h.add(p.voxel);
    h.add(p.origin);
    h.add(p.up);
    for (double v : {double(p.closedFloor), double(p.closedSides), double(p.advection), double(p.pressureCycles), p.buoyancy, p.smokeWeight,
                     p.wind.x, p.wind.y, p.wind.z, p.windInfluence, p.vorticity, p.turbulence, p.turbulenceScale, p.turbulenceSpeed,
                     p.smokeDissipation, p.cooling, p.velocityDamping, p.fuelDissipation, p.ignition, p.burnRate, p.burnHeat, p.burnSmoke,
                     p.expansion, p.flameDecay, p.flameGain, double(p.seed), double(fi.substeps), fi.dt, double(whole(*d, "startFrame"))})
        h.add(v);

    // Solo: when any source of a kind is soloed, only those count.
    bool soloed = false;
    const auto active = [&](const Node& n) { return flag(n, "enabled") && (!soloed || flag(n, "solo")); };
    const auto begin = [&](const char* array) {
        soloed = false;
        for (NodeId id : connected(g, domainId, array))
            if (const Node* n = g.node(id); n && flag(*n, "enabled") && flag(*n, "solo"))
                soloed = true;
    };
    const double seconds = double(frame) / fps();
    int index = 0;
    begin("emitters");
    for (NodeId id : connected(g, domainId, "emitters"))
    {
        const Node* n = g.node(id);
        ++index;
        if (!n || !n->type().isA(kEmitterType) || !active(*n))
            continue;
        Emitter e;
        if (!regionOf(g, *n, W, p.voxel, e.region, h))
            continue;
        e.add = whole(*n, "mode") == 1;
        e.smoke = num(*n, "smoke");
        e.fuel = num(*n, "fuel");
        e.temperature = num(*n, "temperature");
        e.velocity = toLocal * vec(*n, "velocity");
        e.normalSpeed = num(*n, "normalSpeed");
        e.noise = num(*n, "noise");
        e.noiseScale = num(*n, "noiseScale");
        e.noiseSpeed = num(*n, "noiseSpeed");
        e.seed = sim::hashBytes(&index, sizeof index, uint64_t(whole(*n, "seed")) * 0x9e3779b97f4a7c15ull + p.seed);
        double strength = num(*n, "strength");
        if (flag(*n, "useFrameRange") && (frame < whole(*n, "emitStart") || frame > whole(*n, "emitEnd")))
            strength = 0.0;
        if (const double pulse = num(*n, "pulse"); pulse > 0.0)
        {
            const double phase = seconds * pulse - std::floor(seconds * pulse);
            if (phase >= num(*n, "pulseDuty"))
                strength = 0.0;
        }
        e.strength = strength;
        for (double v : {double(e.add), e.smoke, e.fuel, e.temperature, e.velocity.x, e.velocity.y, e.velocity.z, e.normalSpeed, e.noise,
                         e.noiseScale, e.noiseSpeed, double(e.seed), e.strength, num(*n, "inheritVelocity")})
            h.add(v);
        fi.inputs.emitters.push_back(std::move(e));
        fi.emitterWorld.push_back(glm::dvec3(worldOf(*n)[3]));
        fi.inherit.push_back(num(*n, "inheritVelocity"));
    }
    begin("colliders");
    for (NodeId id : connected(g, domainId, "colliders"))
    {
        const Node* n = g.node(id);
        if (!n || !n->type().isA(kColliderType) || !active(*n))
            continue;
        Collider c;
        if (regionOf(g, *n, W, p.voxel, c.region, h))
            fi.inputs.colliders.push_back(std::move(c));
    }
    begin("forces");
    for (NodeId id : connected(g, domainId, "forces"))
    {
        const Node* n = g.node(id);
        if (!n || !n->type().isA(kForceType) || !active(*n))
            continue;
        Force f;
        const glm::dmat4 toDomain = glm::inverse(W) * worldOf(*n);
        f.kind = ForceKind(whole(*n, "kind"));
        f.centre = glm::dvec3(toDomain[3]);
        const glm::dvec3 axis = glm::dvec3(toDomain * glm::dvec4(0, 1, 0, 0));
        f.axis = glm::length(axis) > 1e-9 ? glm::normalize(axis) : glm::dvec3(0, 1, 0);
        f.strength = num(*n, "strength");
        f.radius = num(*n, "radius") * averageScale(toDomain);
        f.falloff = num(*n, "falloff");
        f.scale = num(*n, "noiseScale");
        f.seed = uint64_t(whole(*n, "seed")) ^ p.seed;
        for (double v : {double(f.kind), f.centre.x, f.centre.y, f.centre.z, f.axis.x, f.axis.y, f.axis.z, f.strength, f.radius, f.falloff, f.scale,
                         double(f.seed)})
            h.add(v);
        fi.inputs.forces.push_back(f);
    }
    if (const std::string graph = str(*d, "graph"); !graph.empty())
    {
        const Node* groupNode = gn::findGroupNode(g, graph);
        if (!groupNode)
            throw std::invalid_argument("plume: no graph named '" + graph + "'");
        auto values = std::make_shared<ProgramValues>();
        std::shared_ptr<const Program> program = compileGraph(g, gn::readGroup(*groupNode), d, *values);
        if (!program->empty())
        {
            values->frame = frame;
            h.add(program->hash);
            h.add(values->hash);
            if (!program->meshes.empty())
            {
                uint64_t meshes = 0;
                values->meshField = meshField(g, program->meshes, W, p, meshes);
                h.add(meshes);
            }
            fi.inputs.carried = program->carried;
            fi.inputs.program = std::move(program);
            fi.inputs.values = std::move(values);
        }
    }
    fi.hash = h.h;
    return fi;
}

Inputs lerpInputs(const Inputs& a, const Inputs& b, double t)
{
    Inputs out = b;
    auto lerpMatrix = [&](const glm::dmat4& ma, const glm::dmat4& mb) {
        // Interpolate the shape's placement in domain space (the inverse), where motion is a plain blend of positions.
        const glm::dmat4 fa = glm::inverse(ma), fb = glm::inverse(mb);
        glm::dmat4 f;
        for (int c = 0; c < 4; ++c)
            f[c] = glm::mix(fa[c], fb[c], t);
        return glm::inverse(f);
    };
    if (a.emitters.size() == b.emitters.size())
        for (size_t i = 0; i < b.emitters.size(); ++i)
        {
            const Region& ra = a.emitters[i].region;
            Region& rb = out.emitters[i].region;
            if (ra.shape != rb.shape)
                continue;
            rb.toShape = lerpMatrix(ra.toShape, rb.toShape);
            if (ra.points.size() == rb.points.size())
                for (size_t k = 0; k < rb.points.size(); ++k)
                    rb.points[k] = glm::mix(ra.points[k], rb.points[k], t);
            out.emitters[i].strength = glm::mix(a.emitters[i].strength, b.emitters[i].strength, t);
        }
    if (a.colliders.size() == b.colliders.size())
        for (size_t i = 0; i < b.colliders.size(); ++i)
            if (a.colliders[i].region.shape == b.colliders[i].region.shape)
                out.colliders[i].region.toShape = lerpMatrix(a.colliders[i].region.toShape, b.colliders[i].region.toShape);
    if (a.forces.size() == b.forces.size())
        for (size_t i = 0; i < b.forces.size(); ++i)
            out.forces[i].centre = glm::mix(a.forces[i].centre, b.forces[i].centre, t);
    return out;
}
} // namespace plume
