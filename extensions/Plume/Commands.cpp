// Plume's commands: making domains and sources, simulating, caches, VDB sequences, flipbooks and presets.

#include "Plume.h"

#include <lila/Anim.h>
#include <lila/Command.h>
#include <lila/Graph.h>
#include <lila/Node.h>
#include <lila/Paths.h>
#include <lila/SceneFile.h>
#include <lila/Tasks.h>
#include <lila/Transform.h>

#include <filesystem>
#include <fstream>

using namespace lila;
using namespace lila::scene;

namespace plume
{
namespace
{
using T = ArgType;
namespace fs = std::filesystem;

Graph& graph() { return Graph::current(); }

/** The domain a call means: a named one, else the selected domain, or the domain a selected source feeds. */
NodeId domainArg(Graph& g, const Args& a, const char* command)
{
    std::vector<std::string> names;
    if (!a.positional.empty() && a.positional[0].is_string())
        names.push_back(a.positional[0].get<std::string>());
    else
        for (NodeId id : g.selection())
            names.push_back(g.path(id));
    for (const std::string& name : names)
    {
        Node* n = g.find(name);
        if (!n)
            throw CommandError(std::string(command) + ": no node named '" + name + "'");
        if (isDomain(*n))
            return n->id();
        if (std::vector<NodeId> ds = domainsOf(g, n->id()); !ds.empty())
            return ds.front();
        for (NodeId p = g.parent(n->id()); p != kNoNode; p = g.parent(p))
            if (isDomain(*g.node(p)))
                return p;
    }
    // One domain in the scene needs no naming.
    NodeId only = kNoNode;
    for (NodeId id : g.nodes())
        if (const Node* n = g.node(id); n && isDomain(*n))
        {
            if (only)
                throw CommandError(std::string(command) + ": name the Plume domain or select it");
            only = id;
        }
    if (!only)
        throw CommandError(std::string(command) + ": the scene has no Plume domain. Make one with plumeCreate");
    return only;
}

std::vector<NodeId> selectedMeshes(Graph& g)
{
    std::vector<NodeId> out;
    for (NodeId id : g.selection())
        if (const Node* n = g.node(id); n && n->type().isA("mesh"))
            out.push_back(id);
    return out;
}

void setValue(Graph& g, NodeId id, const char* attr, PlugValue v) { g.setValue({id, attrIndex(*g.node(id), attr)}, std::move(v)); }

int64_t playbackStart() { return int64_t(std::llround(anim::playback().minTime * fps())); }
int64_t playbackEnd() { return int64_t(std::llround(anim::playback().maxTime * fps())); }

fs::path defaultDir(const Node& domain)
{
    const fs::path scene = io::currentPath();
    const fs::path base = scene.empty() ? fs::temp_directory_path() / "Lila" : scene.parent_path();
    return base / "plume" / domain.name();
}

json statusJson(Graph& g, NodeId id)
{
    const Status s = status(g, id);
    return {{"domain", g.path(id)},
            {"device", s.device},
            {"deviceNote", s.deviceNote},
            {"cachedFrom", s.cachedFrom},
            {"cachedTo", s.cachedTo},
            {"simulating", s.simulating},
            {"msPerStep", s.msPerStep},
            {"cacheMB", double(s.cacheBytes) / (1024.0 * 1024.0)},
            {"resolution", {s.dims.x, s.dims.y, s.dims.z}},
            {"error", s.error}};
}

json frameStats(const Frame& f)
{
    const std::vector<float> density = f.decode(f.density), temperature = f.decode(f.temperature), flame = f.decode(f.flame);
    const std::vector<glm::vec3> velocity = f.decodeVelocity();
    double smoke = 0.0, heat = 0.0, fire = 0.0, speed = 0.0;
    glm::dvec3 centre(0.0);
    for (int k = 0; k < f.size.z; ++k)
        for (int j = 0; j < f.size.y; ++j)
            for (int i = 0; i < f.size.x; ++i)
            {
                const size_t c = f.at(i, j, k);
                smoke += density[c];
                heat += temperature[c];
                fire += flame[c];
                centre += double(density[c]) * glm::dvec3(f.cropToDomain() * glm::dvec4(i, j, k, 1.0));
                if (!velocity.empty())
                    speed = std::max(speed, double(glm::length(velocity[c])));
            }
    if (smoke > 0.0)
        centre /= smoke;
    return {{"frame", f.frame},
            {"crop", {f.size.x, f.size.y, f.size.z}},
            {"peakDensity", f.peakDensity},
            {"peakTemperature", f.peakTemperature},
            {"peakFlame", f.peakFlame},
            {"totalDensity", smoke},
            {"totalTemperature", heat},
            {"totalFlame", fire},
            {"centre", {centre.x, centre.y, centre.z}},
            {"topSpeed", speed}};
}

NodeId makeSource(Graph& g, const char* type, const std::string& name, NodeId domain)
{
    // Beside the domain, under its group: parented under it, the connection back into it would be a cycle.
    Node* n = g.createNode(*types::find(type), name, g.parent(domain));
    connectSource(g, n->id(), domain);
    return n->id();
}

/** A source shaped like a mesh: its volume, surface or points. */
void shapeFromMesh(Graph& g, NodeId source, NodeId mesh, int shape)
{
    setValue(g, source, "shape", int64_t(shape));
    setValue(g, source, "mesh", g.path(mesh));
}

json applyPreset(Graph& g, NodeId domain, const Preset& p, bool makeSources)
{
    applyAttrs(g, domain, p.domain);
    json out = {{"domain", g.path(domain)}, {"emitters", json::array()}, {"forces", json::array()}};
    if (!makeSources)
        return out;
    for (const json& e : p.emitters)
    {
        const NodeId id = makeSource(g, kEmitterType, e.value("name", std::string("plumeEmitter1")), domain);
        applyAttrs(g, id, e);
        out["emitters"].push_back(g.path(id));
    }
    for (const json& f : p.forces)
    {
        const NodeId id = makeSource(g, kForceType, f.value("name", std::string("plumeForce1")), domain);
        applyAttrs(g, id, f);
        out["forces"].push_back(g.path(id));
    }
    return out;
}

std::vector<std::string> presetIds()
{
    std::vector<std::string> ids;
    for (const Preset& p : presets())
        ids.push_back(p.id);
    return ids;
}

/** Simulates (or reads) every frame of a range and hands each to fn. */
void forFrames(Graph& g, NodeId id, int64_t start, int64_t end, const std::function<void(int64_t, const Frame&)>& fn)
{
    if (end < start)
        throw CommandError("plume: the end frame is before the start frame");
    progress::Scope scope("Plume frames", double(end - start + 1));
    for (int64_t f = start; f <= end; ++f)
    {
        progress::checkCancel();
        std::shared_ptr<const Frame> frame = frameAt(g, id, f);
        if (!frame)
            throw CommandError("plume: frame " + std::to_string(f) + " has nothing: check the start frame and the cache files");
        fn(f, *frame);
        scope.step(1.0);
    }
}
} // namespace

void registerCommands(ext::Context& ctx)
{
    ctx.registerCommand({
        .name = "plumeCreate",
        .doc = "Make a Plume domain (smoke, fire and explosion simulation) with an emitter, from a preset, at "
               "the world origin or from the selected meshes. Returns the domain and its sources.",
        .flags = {{"preset", "p", T::String, "smoke", "Starting setup.", presetIds()},
                  {"name", "n", T::String, "plume1", "Domain name."},
                  {"voxelSize", "vs", T::Float, nullptr, "Voxel size, cm. Defaults to the preset's.", {}, {}, 0.1},
                  {"position", "pos", T::Vec3, nullptr, "World position of the domain's floor."},
                  {"fromSelection", "fs", T::Bool, false, "Emit from the selected meshes instead of the preset's own shape."}},
        .run = [](const Args& a) -> json {
            Graph& g = graph();
            const Preset* p = findPreset(a.get<std::string>("preset", "smoke"));
            if (!p)
                throw CommandError("plumeCreate: no preset '" + a.get<std::string>("preset", "") + "'");
            std::vector<NodeId> meshes;
            if (a.get<bool>("fromSelection", false))
            {
                meshes = selectedMeshes(g);
                if (meshes.empty())
                    throw CommandError("plumeCreate: select the meshes to emit from");
            }
            const std::string name = a.get<std::string>("name", "plume1");
            // A group moves the domain and its sources together.
            const NodeId group = g.createNode(*types::find("transform"), name + "_grp")->id();
            const NodeId domain = g.createNode(*types::find(kDomainType), name, group)->id();
            if (a.has("position"))
                {
                const auto at = a.get<std::vector<double>>("position");
                if (at.size() != 3)
                    throw CommandError("plumeCreate: position is x, y, z");
                setValue(g, group, "translate", glm::dvec3(at[0], at[1], at[2]));
            }
            json out = applyPreset(g, domain, *p, meshes.empty());
            for (NodeId m : meshes)
            {
                // The preset's emitter settings, shaped like the mesh.
                const NodeId id = makeSource(g, kEmitterType, g.node(m)->name() + "_emitter", domain);
                if (!p->emitters.empty())
                {
                    json e = p->emitters.front();
                    e.erase("translate");
                    e.erase("shape");
                    applyAttrs(g, id, e);
                }
                shapeFromMesh(g, id, m, int(Shape::Mesh));
                out["emitters"].push_back(g.path(id));
            }
            if (a.has("voxelSize"))
                setValue(g, domain, "voxelSize", a.get<double>("voxelSize"));
            setValue(g, domain, "startFrame", playbackStart());
            g.select({domain});
            return out;
        },
    });

    auto addSource = [&ctx](const char* name, const char* type, const char* doc, const char* defaultName, std::vector<FlagDef> extra,
                            std::function<void(Graph&, NodeId, const Args&)> configure) {
        std::vector<FlagDef> flags = {{"name", "n", T::String, defaultName, "Name."},
                                      nodeFlag({"mesh", "m", T::String, nullptr, "A mesh to shape it like. Defaults to the selected meshes."}, "mesh"),
                                      {"meshShape", "ms", T::String, "volume", "With a mesh: its volume, a shell on its surface, or its points.",
                                       {"volume", "surface", "points"}}};
        for (FlagDef& f : extra)
            flags.push_back(std::move(f));
        ctx.registerCommand({
            .name = name,
            .doc = doc,
            .positionalDoc = "domain (default the selected or only one)",
            .flags = flags,
            .run = [name, type, configure](const Args& a) -> json {
                Graph& g = graph();
                std::vector<NodeId> meshes;
                if (a.has("mesh"))
                {
                    Node* m = g.find(a.get<std::string>("mesh"));
                    if (!m || !m->type().isA("mesh"))
                        throw CommandError(std::string(name) + ": no mesh named '" + a.get<std::string>("mesh") + "'");
                    meshes.push_back(m->id());
                }
                else
                    meshes = selectedMeshes(g);
                Args domainOnly = a;
                if (domainOnly.positional.empty())
                    domainOnly.positional = json::array();
                NodeId domain;
                {
                    // A selected mesh says nothing about the domain; look past it.
                    std::vector<NodeId> keep = g.selection();
                    std::vector<NodeId> others;
                    for (NodeId id : keep)
                        if (std::find(meshes.begin(), meshes.end(), id) == meshes.end())
                            others.push_back(id);
                    g.select(others);
                    try
                    {
                        domain = domainArg(g, domainOnly, name);
                    }
                    catch (...)
                    {
                        g.select(keep);
                        throw;
                    }
                    g.select(keep);
                }
                json out = json::array();
                const std::string base = a.get<std::string>("name", "plumeSource1");
                const std::string meshShape = a.get<std::string>("meshShape", "volume");
                const int shape = meshShape == "points" ? int(Shape::Points) : meshShape == "surface" ? int(Shape::MeshSurface) : int(Shape::Mesh);
                if (meshes.empty())
                {
                    const NodeId id = makeSource(g, type, base, domain);
                    configure(g, id, a);
                    out.push_back(g.path(id));
                }
                for (NodeId m : meshes)
                {
                    const NodeId id = makeSource(g, type, g.node(m)->name() + "_" + base, domain);
                    if (g.node(id)->type().attrIndex("shape") >= 0)
                        shapeFromMesh(g, id, m, shape);
                    configure(g, id, a);
                    out.push_back(g.path(id));
                }
                return out;
            },
        });
    };

    addSource("plumeAddEmitter", kEmitterType, "Add an emitter to a Plume domain: a shape, or the selected meshes. Returns the emitters.",
              "plumeEmitter1",
              {{"shape", "sh", T::String, nullptr, "Sphere, box or cylinder when no mesh is given.", {"sphere", "box", "cylinder"}},
               {"fuel", "f", T::Float, nullptr, "Fuel: makes it fire.", {}, {}, 0.0}},
              [](Graph& g, NodeId id, const Args& a) {
                  if (a.has("shape"))
                  {
                      const std::string s = a.get<std::string>("shape");
                      setValue(g, id, "shape", int64_t(s == "box" ? 1 : s == "cylinder" ? 2 : 0));
                  }
                  if (a.has("fuel"))
                      setValue(g, id, "fuel", a.get<double>("fuel"));
              });
    addSource("plumeAddCollider", kColliderType, "Add a collider to a Plume domain: a shape, or the selected meshes. Returns the colliders.",
              "plumeCollider1",
              {{"shape", "sh", T::String, nullptr, "Sphere, box or cylinder when no mesh is given.", {"sphere", "box", "cylinder"}}},
              [](Graph& g, NodeId id, const Args& a) {
                  if (a.has("shape"))
                  {
                      const std::string s = a.get<std::string>("shape");
                      setValue(g, id, "shape", int64_t(s == "box" ? 1 : s == "cylinder" ? 2 : 0));
                  }
              });
    addSource("plumeAddForce", kForceType, "Add a force to a Plume domain: directional, radial, vortex or turbulence. Returns the forces.",
              "plumeForce1",
              {{"kind", "k", T::String, "directional", "What it does.", {"directional", "radial", "vortex", "turbulence"}},
               {"strength", "s", T::Float, nullptr, "Acceleration, cm/s^2."}},
              [](Graph& g, NodeId id, const Args& a) {
                  const std::string k = a.get<std::string>("kind", "directional");
                  setValue(g, id, "kind", int64_t(k == "radial" ? 1 : k == "vortex" ? 2 : k == "turbulence" ? 3 : 0));
                  if (a.has("strength"))
                      setValue(g, id, "strength", a.get<double>("strength"));
              });

    ctx.registerCommand({
        .name = "plumeConnect",
        .doc = "Plug emitters, colliders or forces into a Plume domain. The last name is the domain.",
        .positionalDoc = "sources... domain (default the selection, domain last)",
        .run = [](const Args& a) -> json {
            Graph& g = graph();
            std::vector<std::string> names = a.objects();
            if (names.size() < 2)
                throw CommandError("plumeConnect: give sources and a domain");
            Node* d = g.find(names.back());
            if (!d || !isDomain(*d))
                throw CommandError("plumeConnect: '" + names.back() + "' is not a Plume domain");
            for (size_t i = 0; i + 1 < names.size(); ++i)
            {
                Node* s = g.find(names[i]);
                if (!s)
                    throw CommandError("plumeConnect: no node named '" + names[i] + "'");
                try
                {
                    connectSource(g, s->id(), d->id());
                }
                catch (const std::exception& e)
                {
                    throw CommandError(std::string("plumeConnect: ") + e.what());
                }
            }
            return true;
        },
    });

    ctx.registerCommand({
        .name = "plumeSimulate",
        .doc = "Simulate a Plume domain up to a frame (the current one by default), filling its cache. Returns its status.",
        .positionalDoc = "domain (default the selected or only one)",
        .flags = {{"frame", "f", T::Int, nullptr, "Last frame to simulate."}},
        .undoable = false,
        .run = [](const Args& a) -> json {
            Graph& g = graph();
            const NodeId id = domainArg(g, a, "plumeSimulate");
            const int64_t frame = a.has("frame") ? a.get<int64_t>("frame") : frameOf(g.time());
            try
            {
                simulateTo(g, id, frame);
            }
            catch (const progress::Cancelled&)
            {
                throw;
            }
            catch (const std::exception& e)
            {
                throw CommandError(std::string("plumeSimulate: ") + e.what());
            }
            return statusJson(g, id);
        },
    });

    ctx.registerCommand({
        .name = "plumeClearCache",
        .doc = "Throw away a Plume domain's simulated frames (every domain's with all), so it simulates again from the start.",
        .positionalDoc = "domain (default the selected or only one)",
        .flags = {{"all", "a", T::Bool, false, "Every domain."}},
        .undoable = false,
        .run = [](const Args& a) -> json {
            Graph& g = graph();
            clearCache(g, a.get<bool>("all", false) ? kNoNode : domainArg(g, a, "plumeClearCache"));
            return true;
        },
    });

    ctx.registerCommand({
        .name = "plumeInfo",
        .doc = "A Plume domain's status: where it simulates (GPU or CPU, and why), cached frames, time per step, memory, resolution.",
        .positionalDoc = "domain (default the selected or only one)",
        .flags = {{"frame", "f", T::Int, nullptr, "Also measure this frame, simulating it when needed: peaks, totals, centre and top speed."}},
        .undoable = false,
        .run = [](const Args& a) -> json {
            Graph& g = graph();
            const NodeId id = domainArg(g, a, "plumeInfo");
            json out = statusJson(g, id);
            if (a.has("frame"))
            {
                std::shared_ptr<const Frame> f = frameAt(g, id, a.get<int64_t>("frame"));
                out = statusJson(g, id);
                if (f)
                    out["frame"] = frameStats(*f);
            }
            return out;
        },
    });

    ctx.registerCommand({
        .name = "plumeExportVDB",
        .doc = "Write a Plume domain's frames as a VDB sequence (density, temperature, flames, vel grids), simulating them as "
               "needed. Returns the files written.",
        .positionalDoc = "domain (default the selected or only one)",
        .flags = {{"path", "p", T::String, nullptr, "File pattern with #### for the frame. Defaults to plume/<domain>/<domain>.####.vdb next to the scene."},
                  {"start", "s", T::Int, nullptr, "First frame. Defaults to the domain's start frame."},
                  {"end", "e", T::Int, nullptr, "Last frame. Defaults to the playback end."},
                  {"space", "sp", T::String, "world", "Where the files put it: in the world, or relative to the domain.", {"world", "domain"}}},
        .undoable = false,
        .run = [](const Args& a) -> json {
            Graph& g = graph();
            const NodeId id = domainArg(g, a, "plumeExportVDB");
            const Node& n = *g.node(id);
            std::string pattern = a.has("path") ? a.get<std::string>("path") : paths::toUtf8(defaultDir(n) / (n.name() + ".####.vdb"));
            if (framePath(pattern, 1) == fs::path(pattern))
                pattern = paths::toUtf8(fs::path(pattern).replace_extension()) + ".####.vdb";
            const int64_t start = a.has("start") ? a.get<int64_t>("start") : whole(n, "startFrame");
            const int64_t end = a.has("end") ? a.get<int64_t>("end") : playbackEnd();
            const VdbGrids names{str(n, "densityGrid"), str(n, "temperatureGrid"), str(n, "flameGrid"), str(n, "velocityGrid")};
            g.evaluate();
            const bool local = a.get<std::string>("space", "world") == "domain";
            const glm::dmat4 world = local ? glm::dmat4(1.0) : n.as<glm::dmat4>(Transform::kWorldMatrix);
            json files = json::array();
            forFrames(g, id, start, end, [&](int64_t f, const Frame& frame) {
                const fs::path file = framePath(pattern, f);
                writeVdb(file, frame, world, names);
                files.push_back(paths::toUtf8(file));
            });
            return {{"files", files}, {"pattern", pattern}, {"start", start}, {"end", end}};
        },
    });

    ctx.registerCommand({
        .name = "plumeBake",
        .doc = "Write a Plume domain's frames to a VDB sequence and play them from disk: the domain switches to the files source. "
               "Returns the pattern.",
        .positionalDoc = "domain (default the selected or only one)",
        .flags = {{"path", "p", T::String, nullptr, "File pattern with #### for the frame."},
                  {"start", "s", T::Int, nullptr, "First frame."},
                  {"end", "e", T::Int, nullptr, "Last frame."}},
        .run = [](const Args& a) -> json {
            Graph& g = graph();
            const NodeId id = domainArg(g, a, "plumeBake");
            // The domain places what it plays, so the files are relative to it.
            json call = {{"args", {g.path(id)}}, {"space", "domain"}};
            for (const char* f : {"path", "start", "end"})
                if (a.has(f))
                    call[f] = a.flags[f];
            const json written = ops::execute("plumeExportVDB", call);
            setValue(g, id, "cacheFiles", written["pattern"].get<std::string>());
            setValue(g, id, "frameOffset", int64_t(0));
            setValue(g, id, "fileScale", 1.0);
            setValue(g, id, "source", int64_t(Source::Files));
            return written;
        },
    });

    ctx.registerCommand({
        .name = "plumeExportFlipbook",
        .doc = "Render a Plume domain's frames into flipbook sheets for game sprites: lit colour with alpha, emissive, normals, "
               "motion vectors and six-way light, with a JSON of the layout. Returns the files and layout.",
        .positionalDoc = "domain (default the selected or only one)",
        .flags = {{"path", "p", T::String, nullptr, "Base path. Each sheet adds _Color, _Emissive, _Normal, _Motion, _LightA or _LightB. Defaults to next to the scene."},
                  {"start", "s", T::Int, nullptr, "First frame. Defaults to the domain's start frame."},
                  {"end", "e", T::Int, nullptr, "Last frame. Default start + 31."},
                  {"columns", "c", T::Int, 0, "Frames across; 0 picks a square-ish layout.", {}, {}, 0.0, 64.0},
                  {"rows", "r", T::Int, 0, "Frames down; 0 fits the frames.", {}, {}, 0.0, 64.0},
                  presetFlag({"cellSize", "cs", T::Int, 256, "Pixels per frame.", {}, {}, 16.0, 2048.0}, {64, 128, 256, 512, 1024}),
                  nodeFlag({"camera", "cam", T::String, nullptr, "Camera to view it from. Default looks along -Z (from the front)."}, "camera"),
                  {"view", "v", T::String, "front", "Without a camera: the side it is seen from.", {"front", "back", "left", "right", "top", "bottom"}},
                  {"loop", "l", T::Int, 0, "Frames at the end crossfaded into the start, so it loops.", {}, {}, 0.0},
                  {"motionScale", "mv", T::Float, 0.0, "Motion vector range in cell widths per frame; 0 fits the motion."},
                  {"channels", "ch", T::String, "all", "Sheets to write.", {"all", "color", "colorEmissive", "colorMotion"}},
                  {"format", "fmt", T::String, "png", "Image format.", {"png", "exr", "tga"}},
                  {"lightAzimuth", "laz", T::Float, 45.0, "Key light direction around the vertical, degrees."},
                  {"lightElevation", "lel", T::Float, 45.0, "Key light height, degrees.", {}, {}, -90.0, 90.0},
                  {"sixWay", "sw", T::Bool, true,
                   "With all channels: six-way light sheets, the smoke lit from the right, above and front (_LightA) and the left, below "
                   "and behind (_LightB), so a game lights it from any direction."}},
        .undoable = false,
        .run = [](const Args& a) -> json {
            Graph& g = graph();
            const NodeId id = domainArg(g, a, "plumeExportFlipbook");
            const Node& n = *g.node(id);
            FlipbookOptions o;
            o.start = a.has("start") ? a.get<int64_t>("start") : whole(n, "startFrame");
            o.end = a.has("end") ? a.get<int64_t>("end") : o.start + 31;
            o.columns = int(a.get<int64_t>("columns", 0));
            o.rows = int(a.get<int64_t>("rows", 0));
            o.cell = int(a.get<int64_t>("cellSize", 256));
            o.camera = a.get<std::string>("camera", "");
            const std::string view = a.get<std::string>("view", "front");
            o.axis = view == "back" ? glm::dvec3(0, 0, 1) : view == "left" ? glm::dvec3(1, 0, 0) : view == "right" ? glm::dvec3(-1, 0, 0)
                   : view == "top" ? glm::dvec3(0, -1, 0) : view == "bottom" ? glm::dvec3(0, 1, 0) : glm::dvec3(0, 0, -1);
            o.loopFrames = int(a.get<int64_t>("loop", 0));
            o.motionScale = a.get<double>("motionScale", 0.0);
            const std::string ch = a.get<std::string>("channels", "all");
            o.emissive = ch == "all" || ch == "colorEmissive";
            o.normal = ch == "all";
            o.motion = ch == "all" || ch == "colorMotion";
            o.sixWay = ch == "all" && a.get<bool>("sixWay", true);
            o.format = a.get<std::string>("format", "png");
            o.lightAzimuth = a.get<double>("lightAzimuth", 45.0);
            o.lightElevation = a.get<double>("lightElevation", 45.0);
            const fs::path base = a.has("path") ? paths::fromUtf8(a.get<std::string>("path")) : defaultDir(n) / (n.name() + "_flipbook");
            try
            {
                return renderFlipbook(g, id, base, o);
            }
            catch (const progress::Cancelled&)
            {
                throw;
            }
            catch (const std::exception& e)
            {
                throw CommandError(std::string("plumeExportFlipbook: ") + e.what());
            }
        },
    });

    ctx.registerCommand({
        .name = "plumeExportBox",
        .doc = "Write a Plume domain's frames as a box volume for a game to ray march: one BGRA8 atlas per frame, back to back in one "
               "file, Z slices tiled across each (R the square root of density over peakDensity, G heat), with a JSON of the layout and "
               "the box's world corner and edges. Returns the layout.",
        .positionalDoc = "domain (default the selected or only one)",
        .flags = {{"path", "p", T::String, nullptr, "The file. Defaults to <domain>.box next to the scene."},
                  {"start", "s", T::Int, nullptr, "First frame. Defaults to the domain's start frame."},
                  {"end", "e", T::Int, nullptr, "Last frame. Default start + 59."},
                  {"resolution", "res", T::Int, 64, "Voxels along the box's longest side.", {}, {}, 8.0, 256.0}},
        .undoable = false,
        .run = [](const Args& a) -> json {
            Graph& g = graph();
            const NodeId id = domainArg(g, a, "plumeExportBox");
            g.evaluate();
            const Node& n = *g.node(id);
            const int64_t start = a.has("start") ? a.get<int64_t>("start") : whole(n, "startFrame");
            const int64_t end = a.has("end") ? a.get<int64_t>("end") : start + 59;
            std::vector<std::shared_ptr<const Frame>> frames;
            forFrames(g, id, start, end, [&](int64_t, const Frame& f) { frames.push_back(std::make_shared<Frame>(f)); });
            const fs::path file = a.has("path") ? paths::fromUtf8(a.get<std::string>("path")) : defaultDir(n) / (n.name() + ".box");
            BoxAtlas b;
            try
            {
                b = writeBoxAtlas(frames, n.as<glm::dmat4>(Transform::kWorldMatrix), lookOf(n), int(a.get<int64_t>("resolution", 64)), file);
            }
            catch (const progress::Cancelled&)
            {
                throw;
            }
            catch (const std::exception& e)
            {
                throw CommandError(std::string("plumeExportBox: ") + e.what());
            }
            const auto vec = [](const glm::dvec3& v) { return json::array({v.x, v.y, v.z}); };
            json out = {{"file", paths::toUtf8(file)},
                        {"dims", {b.dims.x, b.dims.y, b.dims.z}},
                        {"columns", b.columns},
                        {"rows", b.rows},
                        {"width", b.width},
                        {"height", b.height},
                        {"frames", b.frames},
                        {"frameRate", fps()},
                        {"peakDensity", b.peakDensity},
                        {"corner", vec(b.corner)},
                        {"axes", json::array({vec(b.axes[0]), vec(b.axes[1]), vec(b.axes[2])})}};
            fs::path meta = file;
            meta += ".json";
            std::ofstream(meta) << out.dump(2);
            out["json"] = paths::toUtf8(meta);
            return out;
        },
    });

    ctx.registerCommand({
        .name = "plumePresets",
        .doc = "The Plume presets: id, label and what each makes.",
        .undoable = false,
        .run = [](const Args&) -> json {
            json out = json::array();
            for (const Preset& p : presets())
                out.push_back({{"id", p.id}, {"label", p.label}, {"doc", p.doc}});
            return out;
        },
    });

    ctx.registerCommand({
        .name = "plumeApplyPreset",
        .doc = "Set a Plume domain from a preset. With sources, also add the preset's emitters and forces.",
        .positionalDoc = "domain (default the selected or only one)",
        .flags = {{"preset", "p", T::String, "smoke", "The preset.", presetIds()},
                  {"sources", "s", T::Bool, false, "Also add the preset's emitters and forces."}},
        .run = [](const Args& a) -> json {
            Graph& g = graph();
            const NodeId id = domainArg(g, a, "plumeApplyPreset");
            const Preset* p = findPreset(a.get<std::string>("preset", "smoke"));
            if (!p)
                throw CommandError("plumeApplyPreset: no preset '" + a.get<std::string>("preset", "") + "'");
            return applyPreset(g, id, *p, a.get<bool>("sources", false));
        },
    });
}
} // namespace plume
