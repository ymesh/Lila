// Plume's node types: the domain, and the emitters, colliders and forces that plug into it.

#include "Plume.h"

#include <lila/Graph.h>
#include <lila/Node.h>
#include <lila/Plug.h>
#include <lila/Relocate.h>

#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <variant>

using namespace lila;
using namespace lila::scene;

namespace plume
{
namespace
{
AttrDef number(const char* name, double def, const char* doc, uint32_t extra = 0)
{
    return {.name = name, .type = PlugType::Float, .defaultValue = def, .flags = AttrInput | AttrStorable | extra, .doc = doc};
}
AttrDef keyable(const char* name, double def, const char* doc) { return number(name, def, doc, AttrKeyable); }
AttrDef integer(const char* name, int64_t def, const char* doc)
{
    return {.name = name, .type = PlugType::Int, .defaultValue = def, .flags = AttrInput | AttrStorable, .doc = doc};
}
AttrDef limited(AttrDef a, std::optional<double> lo, std::optional<double> hi = {})
{
    a.minValue = lo;
    a.maxValue = hi;
    return a;
}
AttrDef boolean(const char* name, bool def, const char* doc)
{
    return {.name = name, .type = PlugType::Bool, .defaultValue = def, .flags = AttrInput | AttrStorable, .doc = doc};
}
AttrDef text(const char* name, const char* def, const char* doc, uint32_t extra = 0)
{
    return {.name = name, .type = PlugType::String, .defaultValue = std::string(def), .flags = AttrInput | AttrStorable | extra, .doc = doc};
}
AttrDef choice(const char* name, int64_t def, std::vector<std::string> names, const char* doc)
{
    return {.name = name, .type = PlugType::Enum, .defaultValue = def, .flags = AttrInput | AttrStorable, .enumNames = std::move(names), .doc = doc};
}
AttrDef vector3(const char* name, glm::dvec3 def, const char* doc, uint32_t extra = 0)
{
    AttrDef a{.name = name, .type = PlugType::Vec3, .defaultValue = def, .flags = AttrInput | AttrStorable | extra, .doc = doc};
    const std::string n = name;
    a.childNames = {n + "X", n + "Y", n + "Z"};
    return a;
}
AttrDef color(const char* name, glm::dvec3 def, const char* doc) { return vector3(name, def, doc, AttrColor); }
AttrDef sources(const char* name, const char* doc)
{
    return {.name = name, .type = PlugType::Int, .defaultValue = int64_t(0), .flags = AttrInput | AttrArray | AttrHidden, .doc = doc};
}
AttrDef outPlug()
{
    return {.name = kOutAttr, .type = PlugType::Int, .defaultValue = int64_t(0), .flags = AttrOutput | AttrHidden,
            .doc = "Connect into a Plume domain's emitters, colliders or forces."};
}

const std::vector<std::string> kShapes = {"sphere", "box", "cylinder", "mesh", "meshSurface", "points"};

std::vector<AttrDef> shapeAttrs(const char* role)
{
    (void)role;
    return {
        choice("shape", 0, kShapes, "A sphere, box or cylinder. From a mesh, its closed volume, a shell around its surface or a sphere at each point."),
        limited(number("radius", 15.0, "Radius of the sphere, cylinder and points, or the shell's thickness around a mesh surface, cm."), 0.0),
        limited(number("height", 30.0, "Cylinder height along local Y, cm."), 0.0),
        vector3("size", {30.0, 30.0, 30.0}, "Box size, cm."),
        text("mesh", "", "The mesh for the mesh, mesh surface and points shapes: any mesh, its geometry nodes included."),
    };
}

const char* arrayFor(const Node& source)
{
    if (source.type().isA(kEmitterType))
        return "emitters";
    if (source.type().isA(kColliderType))
        return "colliders";
    if (source.type().isA(kForceType))
        return "forces";
    return nullptr;
}
} // namespace

int attrIndex(const Node& n, const char* name)
{
    const int i = n.type().attrIndex(name);
    if (i < 0)
        throw std::invalid_argument(std::string("plume: ") + n.name() + " has no attribute " + name);
    return i;
}
template <class V> V read(const Node& n, const char* name)
{
    try
    {
        return n.as<V>(attrIndex(n, name));
    }
    catch (const std::bad_variant_access&)
    {
        throw std::invalid_argument(std::string("plume: ") + n.name() + "." + name + " holds the wrong kind of value");
    }
}
double num(const Node& n, const char* name) { return read<double>(n, name); }
int64_t whole(const Node& n, const char* name) { return read<int64_t>(n, name); }
bool flag(const Node& n, const char* name) { return read<bool>(n, name); }
glm::dvec3 vec(const Node& n, const char* name) { return read<glm::dvec3>(n, name); }
std::string str(const Node& n, const char* name) { return read<std::string>(n, name); }

bool isDomain(const Node& n) { return n.type().isA(kDomainType); }

std::vector<NodeId> connected(Graph& g, NodeId domain, const char* array)
{
    std::vector<NodeId> out;
    const Node* d = g.node(domain);
    if (!d)
        return out;
    const int idx = d->type().attrIndex(array);
    if (idx < 0)
        return out;
    for (const PlugRef& e : g.elements({domain, idx}))
        if (std::optional<PlugRef> src = g.source(e); src && g.node(src->node))
            if (std::find(out.begin(), out.end(), src->node) == out.end())
                out.push_back(src->node);
    return out;
}

std::vector<NodeId> domainsOf(Graph& g, NodeId source)
{
    std::vector<NodeId> out;
    for (const auto& [src, dst] : g.connections())
        if (src.node == source && g.node(dst.node) && isDomain(*g.node(dst.node)))
            if (std::find(out.begin(), out.end(), dst.node) == out.end())
                out.push_back(dst.node);
    return out;
}

void connectSource(Graph& g, NodeId source, NodeId domain)
{
    Node* s = g.node(source);
    Node* d = g.node(domain);
    if (!s || !d || !isDomain(*d))
        throw std::invalid_argument("plume: connect a source to a Plume domain");
    const char* array = arrayFor(*s);
    if (!array)
        throw std::invalid_argument("plume: " + s->name() + " is not a Plume emitter, collider or force");
    for (NodeId existing : connected(g, domain, array))
        if (existing == source)
            return;
    g.connect({source, attrIndex(*s, kOutAttr), -1}, {domain, attrIndex(*d, array), -1});
}

Box domainBox(const Node& domain)
{
    Box b;
    b.voxel = std::max(num(domain, "voxelSize"), 0.05);
    const glm::dvec3 size = glm::max(vec(domain, "size"), glm::dvec3(b.voxel));
    b.dims = solverDims(glm::ivec3(glm::ceil(size / b.voxel - 1e-6)));
    const glm::dvec3 extent = glm::dvec3(b.dims) * b.voxel;
    b.lo = glm::dvec3(-extent.x * 0.5, 0.0, -extent.z * 0.5);
    b.hi = b.lo + extent;
    return b;
}

Look lookOf(const Node& d)
{
    Look l;
    l.smokeColor = glm::vec3(vec(d, "smokeColor"));
    l.smokeDensity = float(num(d, "smokeDensity") * 0.01);
    l.absorption = float(std::clamp(num(d, "smokeAbsorption"), 0.0, 1.0));
    l.anisotropy = float(std::clamp(num(d, "anisotropy"), -0.95, 0.95));
    l.fireSource = FireSource(whole(d, "fireSource"));
    l.fireIntensity = float(num(d, "fireIntensity"));
    l.fireTemperature = float(num(d, "fireTemperature"));
    l.fireTint = glm::vec3(vec(d, "fireTint"));
    l.temperatureRange = float(std::max(num(d, "temperatureRange"), 1e-3));
    return l;
}

bool registerTypes(ext::Context& ctx)
{
    const NodeType* transform = types::find("transform");
    if (!transform)
        return false;

    NodeType domain{.name = kDomainType,
                    .base = transform,
                    .dag = true,
                    .doc = "Plume: a box of air where smoke, fire and explosions simulate. Emitters, colliders and forces plug into it.",
                    .icon = "flame",
                    .create = transform->create};
    domain.ownAttrs = {
        boolean("enabled", true, "Simulate and draw."),
        choice("source", 0, {"simulate", "files"}, "Simulate here, or play a VDB sequence (from Plume, EmberGen or Houdini)."),
        vector3("size", {200.0, 300.0, 200.0}, "Domain size, cm: centred on the node in X and Z, rising from it in Y."),
        limited(number("voxelSize", 4.0, "Voxel edge, cm. Halving it is eight times the voxels and roughly ten times the time."), 0.1),
        integer("startFrame", 1, "Frame the simulation starts on, empty."),
        limited(integer("substeps", 1, "Solver steps per frame. Raise for fast explosions."), 1.0, 16.0),
        limited(number("timeScale", 1.0, "Simulated seconds per scene second: below 1 is slow motion."), 0.01, 10.0),
        choice("device", 0, {"auto", "gpu", "cpu"}, "Where it simulates. Auto uses the GPU when Lila draws, the CPU in batch."),
        boolean("closedFloor", true, "The bottom face is a floor smoke spreads along. When off, it is open air."),
        boolean("closedSides", false, "The side faces are walls. When off, smoke leaves through them."),
        choice("advection", 1, {"semiLagrangian", "macCormack"}, "MacCormack keeps more detail. Semi-Lagrangian is softer and a little faster."),
        choice("quality", 1, {"draft", "balanced", "accurate"}, "Pressure solve effort: accurate keeps volume better in fast motion."),
        number("buoyancy", 160.0, "Lift from heat, cm/s^2 per unit of temperature."),
        number("smokeWeight", 10.0, "Smoke sinking, cm/s^2 per unit of density."),
        vector3("wind", {0.0, 0.0, 0.0}, "Air drift, cm/s, world space."),
        limited(number("windInfluence", 0.0, "How fast the air takes up the wind, per second."), 0.0),
        limited(number("vorticity", 0.3, "Swirl kept from being smoothed away."), 0.0),
        limited(number("turbulence", 0.0, "Curl-noise stirring where there is smoke or heat, cm/s^2."), 0.0),
        limited(number("turbulenceScale", 30.0, "Size of the stirring, cm."), 1.0),
        limited(number("turbulenceSpeed", 0.5, "How fast the stirring changes, per second."), 0.0),
        limited(number("smokeDissipation", 0.05, "Smoke lost per second."), 0.0),
        limited(number("cooling", 0.6, "Heat lost per second."), 0.0),
        limited(number("velocityDamping", 0.05, "Motion lost per second."), 0.0),
        limited(number("fuelDissipation", 0.2, "Unburnt fuel lost per second."), 0.0),
        limited(number("ignition", 0.3, "Temperature fuel burns at."), 0.0),
        limited(number("burnRate", 4.0, "Share of hot fuel burnt per second."), 0.0),
        number("burnHeat", 3.0, "Temperature gained per unit of fuel burnt."),
        limited(number("burnSmoke", 0.6, "Smoke made per unit of fuel burnt: soot."), 0.0),
        limited(number("expansion", 2.0, "Gas made by burning, pushing outward: the blast of an explosion."), 0.0),
        limited(number("flameDecay", 6.0, "Flame lost per second: lower is taller flames."), 0.0),
        limited(number("flameGain", 6.0, "Flame per unit of fuel burnt."), 0.0),
        integer("seed", 1, "Noise seed: the same seed gives the same result on every machine."),
        color("smokeColor", {0.55, 0.55, 0.55}, "Smoke colour: the light it scatters."),
        limited(number("smokeDensity", 10.0, "How thick smoke is, per metre at density 1."), 0.0),
        limited(number("smokeAbsorption", 0.3, "Share of the light smoke swallows rather than scatters: high is sooty."), 0.0, 1.0),
        limited(number("anisotropy", 0.2, "Scattering direction: above 0 glows toward a light behind it."), -0.95, 0.95),
        choice("fireSource", 0, {"flame", "temperature"}, "What glows: the flame (licks at the base), or all hot gas."),
        limited(number("fireIntensity", 1.0, "Fire brightness."), 0.0),
        limited(number("fireTemperature", 2600.0, "Black-body temperature of the hottest fire, Kelvin: 1800 deep orange, 2600 yellow at the core."), 800.0, 12000.0),
        color("fireTint", {1.0, 1.0, 1.0}, "Tint on the fire's colour."),
        limited(number("temperatureRange", 3.0, "Temperature that glows fully when fire source is temperature."), 0.001),
        boolean("display", true, "Draw the volume in the viewport."),
        text("cacheFiles", "", "VDB sequence for the files source: a path with #### (or $F4) where the frame number goes.", AttrFile),
        integer("frameOffset", 0, "Added to the scene frame to pick the file."),
        limited(number("fileScale", 1.0, "Scale of the files' units to cm: 100 for files in metres."), 1e-4),
        text("densityGrid", "density", "Smoke grid in the files."),
        text("temperatureGrid", "temperature", "Temperature grid in the files."),
        text("flameGrid", "flames", "Flame grid in the files (EmberGen: flames, Houdini: flame or heat)."),
        text("velocityGrid", "vel", "Velocity grid in the files."),
        text("graph", "", "Node graph that shapes the simulation. Make and edit it from the Plume toolkit."),
        sources("emitters", "Emitters feeding this domain."),
        sources("colliders", "Colliders in this domain."),
        sources("forces", "Forces acting in this domain."),
    };

    NodeType emitter{.name = kEmitterType,
                     .base = transform,
                     .dag = true,
                     .doc = "Plume emitter: puts smoke, fuel, heat and motion into the domains it plugs into.",
                     .icon = "flame",
                     .create = transform->create};
    emitter.ownAttrs = shapeAttrs("emitter");
    for (AttrDef a : std::vector<AttrDef>{
             boolean("enabled", true, "Emit."),
             boolean("solo", false, "Only the soloed emitters emit."),
             choice("mode", 0, {"set", "add"}, "Set raises the domain to these values inside the shape. Add pours them in per second."),
             limited(keyable("smoke", 1.0, "Smoke density."), 0.0),
             limited(keyable("fuel", 0.0, "Fuel: burns where it is hot enough, making flame, heat, soot and expansion."), 0.0),
             limited(keyable("temperature", 1.0, "Heat: lifts and ignites fuel."), 0.0),
             vector3("velocity", {0.0, 0.0, 0.0}, "Velocity given to the air inside, cm/s, world space.", AttrKeyable),
             keyable("normalSpeed", 0.0, "Outward speed from the shape's centre (or each point), cm/s: an explosion's push."),
             limited(number("inheritVelocity", 1.0, "Share of the emitter's own motion handed to the air."), 0.0),
             limited(keyable("noise", 0.3, "Breakup of the emission: 0 even, 1 patchy."), 0.0, 1.0),
             limited(number("noiseScale", 15.0, "Size of the breakup, cm."), 0.1),
             limited(number("noiseSpeed", 1.0, "How fast the breakup changes, per second."), 0.0),
             limited(number("pulse", 0.0, "Pulses per second. 0 emits steadily."), 0.0),
             limited(number("pulseDuty", 0.5, "Share of each pulse spent emitting."), 0.0, 1.0),
             boolean("useFrameRange", false, "Emit only from start frame to end frame."),
             integer("emitStart", 1, "First frame it emits on when the frame range is used."),
             integer("emitEnd", 10, "Last frame it emits on when the frame range is used."),
             limited(keyable("strength", 1.0, "Overall weight: key it for bursts and fades."), 0.0),
             integer("seed", 1, "Breakup noise seed."),
             outPlug(),
         })
        emitter.ownAttrs.push_back(std::move(a));

    NodeType collider{.name = kColliderType,
                      .base = transform,
                      .dag = true,
                      .doc = "Plume collider: a solid the smoke flows around. Animate it to push the air.",
                      .icon = "cube",
                      .create = transform->create};
    collider.ownAttrs = shapeAttrs("collider");
    collider.ownAttrs.push_back(boolean("enabled", true, "Collide."));
    collider.ownAttrs.push_back(boolean("solo", false, "Only the soloed colliders collide."));
    collider.ownAttrs.push_back(outPlug());

    NodeType force{.name = kForceType,
                   .base = transform,
                   .dag = true,
                   .doc = "Plume force: pushes the air in a direction, away from or toward a point, around an axis, or stirs it.",
                   .icon = "wind",
                   .create = transform->create};
    force.ownAttrs = {
        boolean("enabled", true, "Act."),
        boolean("solo", false, "Only the soloed forces act."),
        choice("kind", 0, {"directional", "radial", "vortex", "turbulence"},
               "Along the node's Y axis, out from its centre (negative strength pulls in), around its Y axis, or curl-noise stirring."),
        keyable("strength", 200.0, "Acceleration, cm/s^2."),
        limited(number("radius", 0.0, "Reach, cm. 0 reaches the whole domain."), 0.0),
        limited(number("falloff", 1.0, "0 full strength to the edge, 1 fades smoothly from the centre."), 0.0, 1.0),
        limited(number("noiseScale", 30.0, "Turbulence size, cm."), 1.0),
        integer("seed", 1, "Turbulence seed."),
        outPlug(),
    };

    relocate::registerWorldAttrs(kDomainType, {.directions = {"wind"}});
    relocate::registerWorldAttrs(kEmitterType, {.directions = {"velocity"}});
    relocate::registerNeutral(kColliderType);
    relocate::registerNeutral(kForceType);
    for (NodeType* t : {&domain, &emitter, &collider, &force})
        if (!types::registerType(ctx, std::move(*t)))
            return false;
    return true;
}
} // namespace plume
