#include "retopo/RetopoCommands.h"

#include "ops/Command.h"
#include "ops/CommandOptions.h"
#include "ops/OptionPresets.h"
#include "ops/Undo.h"
#include "core/Log.h"
#include "core/Profile.h"
#include "core/Progress.h"
#include "curve/CurveNodes.h"
#include "curve/Tessellate.h"
#include "geo/Knife.h"
#include "geo/Ops.h"
#include "geo/Symmetry.h"
#include "geo/Topology.h"
#include "retopo/CommandArgs.h"
#include "retopo/Construct.h"
#include "retopo/LiveRelax.h"
#include "retopo/Retopo.h"
#include "retopo/TopologyCommands.h"
#include "scene/Components.h"
#include "scene/Diagnostics.h"
#include "scene/Duplicate.h"
#include "scene/Graph.h"
#include "scene/Instancing.h"
#include "scene/MeshNodes.h"
#include "scene/NodeBounds.h"
#include "scene/Modifiers.h"
#include "scene/PerObject.h"

#include <glm/gtc/matrix_inverse.hpp>
#include <tbb/parallel_for.h>

#include <algorithm>
#include <format>
#include <map>
#include <optional>
#include <set>

namespace lila::retopo
{
namespace
{
using scene::Graph;
using scene::MeshNode;
using scene::MeshPtr;
using scene::Node;
using scene::PlugRef;
using scene::Transform;

/** The mesh's drawn result, moved into another node's object space. */
geo::Mesh meshInSpaceOf(const Node& src, const Node& space)
{
    Graph::current().evaluate();
    MeshPtr m = src.as<MeshPtr>(MeshNode::kOutMesh);
    if (!m)
        return {};
    geo::Mesh out = *m;
    out.compact();
    glm::dmat4 x = glm::inverse(worldOf(space)) * worldOf(src);
    for (glm::dvec3& p : out.positions())
        p = glm::dvec3(x * glm::dvec4(p, 1.0));
    return out;
}


void logBorderMatch(const Node& n, const BorderMatch& r)
{
    if (r.points == 0)
        log::warn("retopoConform {}: no border to match", n.path());
    else if (r.matched == 0)
        log::warn("retopoConform {}: border not matched, {} points with no reference border or crease near, {} left to avoid a fold", n.path(),
                  r.outOfReach, r.refused);
    else
        log::info("retopoConform {}: {} of {} border points matched, {} on corners, {} with no reference border near, {} left to avoid a fold",
                  n.path(), r.matched, r.points, r.corners, r.outOfReach, r.refused);
}

double symmetryTolerance(const geo::Mesh& m) { return std::max(1e-4, glm::length(m.bounds().size()) * 1e-5); }

std::vector<FlagDef> flagsWith(std::vector<FlagDef> base, std::vector<FlagDef> more)
{
    base.insert(base.end(), std::make_move_iterator(more.begin()), std::make_move_iterator(more.end()));
    return base;
}

std::vector<FlagDef> repairFlags()
{
    using T = ArgType;
    std::vector<FlagDef> flags = {
        {"mode", "", T::String, "repair",
         "select selects the problems instead of fixing them. Points, edges and faces are each selected in their own "
         "component mode, and the mode switches to whichever kind has the most. The log lists the counts per check. "
         "repair fixes them.",
         {"select", "repair"}},
    };
    static const char* docs[kIssueCount] = {
        "Points closer than the tolerance to another (repair welds them).",
        "Edges shorter than the tolerance (repair collapses them).",
        "Faces built on exactly the points of another face (repair deletes the extra copy).",
        "Faces thinner than the tolerance (repair merges each into the face across its longest edge).",
        "Edges shared by three or more faces (repair splits the extra faces off).",
        "Vertices where separate fans of faces meet, like a bowtie (repair gives each fan its own vertex).",
        "Edges on an open border (repair fills each hole with a face). Off by default: open meshes are often meant to be.",
        "Triangles (repair joins neighbouring pairs into quads where they make good ones).",
        "Faces with more than four sides (repair triangulates them and joins the triangles back into convex quads where they fit).",
        "Faces with a corner bending inward (repair cuts them into convex quads and triangles).",
        "Faces with no area in the first uv set. Repair only reports them: they need a new unwrap.",
        "Faces wound against the rest of their shell, or closed shells facing inward (repair turns them).",
    };
    RepairOptions defaults;
    for (size_t i = 0; i < kIssueCount; ++i)
        flags.push_back({issueName(MeshIssue(i)), "", T::Bool, defaults.checks[i], docs[i]});
    flags.push_back({"tolerance", "", T::Float, -1.0, "Distance under which points coincide and edges and faces count as zero size, cm. Negative scales with the mesh."});
    flags.push_back({"removeLoose", "", T::Bool, true, "Repair also removes points and edges left without faces."});
    return flags;
}

/** What checkMeshes looks for, one entry per issue it lists. */
struct SceneCheck
{
    const char* flag;
    const char* doc;
    const char* one;
    const char* many;
    std::vector<MeshIssue> issues;
    scene::diagnostics::Severity severity = scene::diagnostics::Severity::Warning;
};

const std::vector<SceneCheck>& sceneChecks()
{
    static const std::vector<SceneCheck> list = {
        {"nonManifold", "Edges with three or more faces, and points where parts touch at a single vertex.", "non-manifold edge or point",
         "non-manifold edges or points", {MeshIssue::NonManifoldEdge, MeshIssue::NonManifoldPoint}},
        {"lamina", "Faces built on exactly the points of another face.", "lamina face", "lamina faces", {MeshIssue::Lamina}},
        {"zeroAreaFaces", "Faces with no area.", "zero-area face", "zero-area faces", {MeshIssue::ZeroAreaFace}},
        {"zeroLengthEdges", "Edges with no length.", "zero-length edge", "zero-length edges", {MeshIssue::ZeroLengthEdge}},
        {"flippedNormals", "Faces wound against the rest of their shell, or closed shells facing inward.", "flipped face", "flipped faces", {MeshIssue::Flipped}},
        {"ngons", "Faces with more than four sides. Listed as info: they are often meant to be there.", "n-gon", "n-gons", {MeshIssue::Ngon},
         scene::diagnostics::Severity::Info},
    };
    return list;
}

/** Python that runs meshRepair on one mesh with only these checks on. */
std::string repairCall(const std::string& path, const char* mode, const std::vector<MeshIssue>& on)
{
    std::string s = "from lila import ops\nops.meshRepair(" + json(path).dump() + ", mode='" + mode + "', removeLoose=False";
    for (size_t i = 0; i < kIssueCount; ++i)
        s += std::format(", {}={}", issueName(MeshIssue(i)), std::ranges::find(on, MeshIssue(i)) != on.end() ? "True" : "False");
    return s + ")";
}

/** The meshes checkMeshes goes through: those given or under what is given, else every one in the scene. Instances count once. */
std::vector<scene::NodeId> meshesToCheck(Graph& g, const Args& a)
{
    std::vector<scene::NodeId> candidates;
    if (a.positional.empty())
        for (scene::NodeId id : g.nodes())
            candidates.push_back(id);
    else
        for (const std::string& name : scene::meshObjects(a, "checkMeshes"))
            candidates.push_back(meshArg(name, "checkMeshes").id());
    std::vector<scene::NodeId> out;
    std::set<scene::NodeId> seen;
    for (scene::NodeId id : candidates)
    {
        const Node* n = g.node(id);
        // A lattice's inner walls share edges by design.
        if (!n || !n->type().isA("mesh") || n->type().isA("lattice"))
            continue;
        if (seen.insert(scene::instancing::root(g, id)).second)
            out.push_back(id);
    }
    return out;
}

json checkMeshes(const Args& a)
{
    LILA_ZONE();

    constexpr const char* kSource = "checkMeshes";
    Graph& g = Graph::current();
    RepairOptions options;
    options.checks.fill(false);
    std::vector<const SceneCheck*> checks;
    for (const SceneCheck& c : sceneChecks())
        if (a.get<bool>(c.flag, true))
        {
            checks.push_back(&c);
            for (MeshIssue i : c.issues)
                options.set(i, true);
        }

    const std::vector<scene::NodeId> meshes = meshesToCheck(g, a);
    struct Job
    {
        scene::NodeId id;
        MeshPtr mesh;
        std::vector<Index> counts; // per check
    };
    std::vector<Job> found, batch;
    progress::Scope scope("Checking Meshes", double(meshes.size()), progress::Cancellable);
    size_t batchEdges = 0;
    auto flush = [&] {
        tbb::parallel_for(size_t(0), batch.size(), [&](size_t i) {
            const MeshIssues issues = findIssues(*batch[i].mesh, options);
            for (const SceneCheck* c : checks)
            {
                Index n = 0;
                for (MeshIssue k : c->issues)
                    n += issues.count(k);
                batch[i].counts.push_back(n);
            }
            scope.step();
        });
        for (Job& j : batch)
        {
            j.mesh.reset();
            if (std::ranges::any_of(j.counts, [](Index n) { return n > 0; }))
                found.push_back(std::move(j));
        }
        batch.clear();
        batchEdges = 0;
    };
    for (scene::NodeId id : meshes)
    {
        scope.checkCancel();
        MeshPtr mesh = scene::modifiers::cage(g, id);
        if (!mesh)
        {
            scope.step();
            continue;
        }
        // Batches stay small enough that a scene bigger than memory never has many of its meshes held at once.
        batchEdges += mesh->numEdges();
        batch.push_back({id, std::move(mesh), {}});
        if (batch.size() >= 256 || batchEdges > 4'000'000)
            flush();
    }
    flush();
    scope.checkCancel();

    scene::diagnostics::clear(kSource);
    json out = json::object();
    for (const Job& j : found)
    {
        const std::string path = g.fullPath(j.id);
        for (size_t i = 0; i < checks.size(); ++i)
        {
            if (!j.counts[i])
                continue;
            const SceneCheck& c = *checks[i];
            scene::diagnostics::Issue issue;
            issue.source = kSource;
            issue.severity = c.severity;
            issue.target = path;
            issue.object = path;
            issue.node = j.id;
            issue.message = std::format("{} {}", j.counts[i], j.counts[i] == 1 ? c.one : c.many);
            issue.select = repairCall(path, "select", c.issues);
            issue.fix = repairCall(path, "repair", c.issues);
            scene::diagnostics::report(std::move(issue));
            out[path][c.flag] = j.counts[i];
        }
    }
    log::info("checkMeshes: {} of {} meshes have issues", found.size(), meshes.size());
    return out;
}

std::vector<FlagDef> sceneCheckFlags()
{
    std::vector<FlagDef> flags;
    for (const SceneCheck& c : sceneChecks())
        flags.push_back({c.flag, "", ArgType::Bool, true, c.doc});
    return flags;
}

/** Replaces the component selection with the issues found and shows the kind with the most of them (faces win ties). */
void selectIssues(Graph& g, const std::vector<scene::NodeId>& meshes, std::map<scene::NodeId, scene::components::Ids> sets[3])
{
    std::vector<scene::NodeId> unselected;
    for (scene::NodeId id : meshes)
        if (std::find(g.selection().begin(), g.selection().end(), id) == g.selection().end())
            unselected.push_back(id);
    if (!unselected.empty())
        g.select(unselected, scene::SelectMode::Add);
    size_t total[3] = {};
    for (int k = 0; k < 3; ++k)
        for (auto& [id, ids] : sets[k])
            total[k] += ids.size();
    using scene::ComponentMode;
    ComponentMode mode = ComponentMode::Face;
    if (total[1] > total[2] && total[1] >= total[0])
        mode = ComponentMode::Edge;
    else if (total[0] > total[2] && total[0] > total[1])
        mode = ComponentMode::Vertex;
    scene::components::setAll(std::move(sets[0]), std::move(sets[1]), std::move(sets[2]));
    if (total[0] + total[1] + total[2] > 0)
        scene::components::setModeUndoable(mode);
}

json metricsJson(const QualityMetrics& q)
{
    return {{"faces", q.faces},
            {"quads", q.quads},
            {"triangles", q.triangles},
            {"ngons", q.ngons},
            {"quadPercent", q.quadPercent},
            {"valence", q.valence},
            {"irregular", q.irregular},
            {"maxAngleDeviation", q.maxAngleDeviation},
            {"meanAngleDeviation", q.meanAngleDeviation},
            {"maxDistance", q.maxDistance},
            {"meanDistance", q.meanDistance}};
}

std::vector<glm::dvec3> vecList(const json& j, const char* cmd)
{
    std::vector<glm::dvec3> out;
    if (!j.is_array())
        throw CommandError(std::string(cmd) + ": expected a list of [x, y, z]");
    for (const json& v : j)
    {
        if (!v.is_array() || v.size() != 3)
            throw CommandError(std::string(cmd) + ": expected a list of [x, y, z]");
        out.emplace_back(v[0].get<double>(), v[1].get<double>(), v[2].get<double>());
    }
    return out;
}

/**
 * Guide polylines in the source's object space: the curves and the mesh edge chains of the nodes in nodesFlag, or point
 * lists given directly in world space in pointsFlag.
 */
std::vector<std::vector<glm::dvec3>> guidesFor(const Args& a, const Node& src, const char* nodesFlag = "guides", const char* pointsFlag = "guidePoints")
{
    std::vector<std::vector<glm::dvec3>> out;
    glm::dmat4 toLocal = glm::inverse(worldOf(src));
    if (a.has(nodesFlag))
        for (const json& g : a.flags[nodesFlag])
        {
            if (!g.is_string())
                continue;
            Node* c = Graph::current().find(g.get<std::string>());
            if (c && c->type().isA("curve"))
            {
                Graph::current().evaluate();
                for (const curve::Spline& sp : curve::splinesOf(c->value(curve::CurveShape::kWorldSpace)))
                {
                    const curve::Polyline pl = curve::tessellate(sp);
                    std::vector<glm::dvec3> line;
                    for (const glm::dvec3& p : pl.points)
                        line.push_back(glm::dvec3(toLocal * glm::dvec4(p, 1.0)));
                    if (pl.closed && !line.empty())
                        line.push_back(line.front());
                    if (line.size() >= 2)
                        out.push_back(std::move(line));
                }
                continue;
            }
            Node& n = meshArg(g.get<std::string>(), "quadRemesh");
            geo::Mesh m = meshInSpaceOf(n, src);
            std::vector<Index> edges;
            for (Index e = 0; e < m.edgeCapacity(); ++e)
                if (m.edgeValid(e))
                    edges.push_back(e);
            for (const geo::EdgePath& path : geo::chainEdges(m, edges))
            {
                std::vector<glm::dvec3> line;
                for (Index p : path.points)
                    line.push_back(m.position(p));
                if (path.closed && !path.points.empty())
                    line.push_back(m.position(path.points.front()));
                if (line.size() >= 2)
                    out.push_back(std::move(line));
            }
        }
    if (a.has(pointsFlag))
        for (const json& g : a.flags[pointsFlag])
        {
            std::vector<glm::dvec3> line;
            for (const glm::dvec3& p : vecList(g, "quadRemesh"))
                line.push_back(glm::dvec3(toLocal * glm::dvec4(p, 1.0)));
            if (line.size() >= 2)
                out.push_back(std::move(line));
        }
    return out;
}

/** Density handles from a list of {position: world [x, y, z], radius, scale}, in the source's object space. */
std::vector<DensityHandle> densityHandlesFor(const json& list, const Node& src, const char* cmd)
{
    const glm::dmat4 toLocal = glm::inverse(worldOf(src));
    const double radiusScale = std::cbrt(std::abs(glm::determinant(glm::dmat3(toLocal))));
    std::vector<DensityHandle> out;
    for (const json& j : list)
    {
        if (!j.is_object() || !j.contains("position") || !j.contains("radius"))
            throw CommandError(std::string(cmd) + ": each density handle is {position: [x, y, z], radius, scale}");
        const glm::dvec3 at = vecList(json::array({j["position"]}), cmd).front();
        out.push_back({glm::dvec3(toLocal * glm::dvec4(at, 1.0)), j["radius"].get<double>() * radiusScale, j.value("scale", 1.0)});
    }
    return out;
}

/** Poles from a list of {position: world [x, y, z], valence}, in the source's object space. */
std::vector<Pole> polesFor(const json& list, const Node& src, const char* cmd)
{
    glm::dmat4 toLocal = glm::inverse(worldOf(src));
    std::vector<Pole> out;
    for (const json& j : list)
    {
        if (!j.is_object() || !j.contains("position"))
            throw CommandError(std::string(cmd) + ": each pole is {position: [x, y, z], valence: 3 or 5}");
        std::vector<glm::dvec3> at = vecList(json::array({j["position"]}), cmd);
        int valence = j.value("valence", 3);
        if (valence < 2 || valence > 8)
            throw CommandError(std::string(cmd) + ": a pole's valence is 2 to 8");
        out.push_back({glm::dvec3(toLocal * glm::dvec4(at.front(), 1.0)), valence});
    }
    return out;
}

json polesJson(const std::vector<Pole>& poles, const Node& src)
{
    glm::dmat4 world = worldOf(src);
    json out = json::array();
    for (const Pole& p : poles)
    {
        glm::dvec3 w = glm::dvec3(world * glm::dvec4(p.position, 1.0));
        out.push_back({{"position", {w.x, w.y, w.z}}, {"valence", p.valence}});
    }
    return out;
}

/** Starting settings for what the mesh is for; a preset only sets flags the call leaves at their default. */
struct RemeshPreset
{
    const char* name;
    const char* label;
    const char* tip;
    json values;
};

const std::vector<RemeshPreset>& remeshPresets()
{
    static const std::vector<RemeshPreset> presets = {
        {"gameCharacter", "Game Character", "8K faces, extra faces and no poles at joints, 12 edges round fingers.",
         {{"targetFaces", 8000}, {"adaptivity", 0.25}, {"jointDensity", 0.5}, {"jointPoleAvoidance", 30.0}, {"edgesAround", 12}, {"sharpAngle", 40.0}}},
        {"midPoly", "Mid-Poly", "20K faces, joints as Game Character, 16 edges round fingers.",
         {{"targetFaces", 20000}, {"adaptivity", 0.3}, {"jointDensity", 0.5}, {"jointPoleAvoidance", 30.0}, {"edgesAround", 16}, {"sharpAngle", 40.0}}},
        {"hero", "Hero", "40K faces, twice the extra faces at joints, 24 edges round fingers.",
         {{"targetFaces", 40000}, {"adaptivity", 0.35}, {"jointDensity", 1.0}, {"jointPoleAvoidance", 30.0}, {"edgesAround", 24}, {"sharpAngle", 40.0}}},
        {"stylized", "Stylized", "5K faces, even spacing for broad shapes, joints as Game Character.",
         {{"targetFaces", 5000}, {"adaptivity", 0.15}, {"jointDensity", 0.5}, {"jointPoleAvoidance", 30.0}, {"edgesAround", 10}, {"sharpAngle", 40.0}}},
        {"hardSurface", "Hard Surface", "6K faces, dense at curves, loops on hard edges and creases over 30 degrees. Joint handling is off.",
         {{"targetFaces", 6000}, {"adaptivity", 0.5}, {"jointDensity", 0.0}, {"jointPoleAvoidance", 0.0}, {"edgesAround", 8}, {"sharpAngle", 30.0}, {"useHardEdges", true}}},
        {"prop", "Prop", "3K faces, dense at curves. Joint handling is off.",
         {{"targetFaces", 3000}, {"adaptivity", 0.4}, {"jointDensity", 0.0}, {"jointPoleAvoidance", 0.0}, {"edgesAround", 8}, {"sharpAngle", 40.0}}},
    };
    return presets;
}

/** The flags quadRemesh and retopoPoles share; quadRemesh picks its symmetry and method unless told otherwise. */
std::vector<FlagDef> remeshFlags(const char* symmetry = "off", const char* method = "flow");

/** The call with its preset's settings in place of the flags it left at their defaults. */
Args withPreset(const Args& a, const char* cmd)
{
    const std::string name = a.get<std::string>("preset", "none");
    if (name == "none")
        return a;
    const auto& presets = remeshPresets();
    json values;
    if (auto it = std::find_if(presets.begin(), presets.end(), [&](const RemeshPreset& p) { return name == p.name; }); it != presets.end())
        values = it->values;
    else if (auto saved = ops::options::presets::find("quadRemesh", name))
        values = saved->values;
    else
        throw CommandError(std::string(cmd) + ": unknown preset " + name);
    Args out = a;
    // Against the command's own defaults: quadRemesh's symmetry default differs from the shared list's.
    const CommandDef* def = ops::find(cmd);
    for (const FlagDef& f : def ? def->flags : remeshFlags())
        if (f.name != "preset" && values.contains(f.name) && (!a.flags.contains(f.name) || a.flags[f.name] == f.defaultValue))
            out.flags[f.name] = values[f.name];
    return out;
}

std::vector<FlagDef> remeshFlags(const char* symmetry, const char* method)
{
    using T = ArgType;
    return {{"preset", "", T::String, "none",
             "Starting settings for what the mesh is for: gameCharacter, midPoly, hero, stylized, hardSurface, prop. Can also be the name of a preset "
             "saved from the option box. Flags set to other than their default win."},
            {"method", "", T::String, method,
             "With flow, quads follow the shape and loops run unbroken between a few poles. patches splits a closed mesh along its creases and fills "
             "each patch with rows, for hard surfaces. auto tries both on hard-surface meshes and uses the better one for each part, and uses flow "
             "otherwise. grid is a straight grid over an open sheet seen from one side (terrain tiles, panels), flow otherwise.",
             {"auto", "flow", "patches", "grid"}},
            {"targetFaces", "", T::Int, 3000, "Approximate face count.", {}, {}, 8.0},
            {"countTolerance", "", T::Float, 0.1, "Retry at a corrected size until the face count is within this fraction of targetFaces; 0 takes the first try.", {}, {}, 0.0, 1.0},
            {"timeout", "", T::Float, 0.0, "Seconds before giving up with an error saying how far it got, leaving the scene as it was; 0 waits until done or aborted.", {}, {}, 0.0},
            {"targetEdgeLength", "", T::Float, 0.0, "Edge length, cm. Overrides targetFaces when positive.", {}, {}, 0.0},
            {"adaptivity", "", T::Float, 0.25, "0 uniform, 1 much denser where curved. Painted point 'density' multiplies it.", {}, {}, 0.0, 1.0},
            {"useHardEdges", "", T::Bool, true, "Follow edges marked hard."},
            {"sharpAngle", "", T::Float, 40.0, "Also follow creases sharper than this, degrees. Negative turns it off.", {}, {}, {}, 180.0},
            std::string_view(symmetry) == "auto"
                ? FlagDef{"symmetry", "", T::String, symmetry,
                          "auto mirrors across the axis the mesh is symmetric across through its origin, and remeshes it whole when there is "
                          "none. x, y or z: remesh half and mirror across that plane, exactly symmetric. off: no mirroring.",
                          {"auto", "off", "x", "y", "z"}}
                : FlagDef{"symmetry", "", T::String, symmetry,
                          "off, x, y or z: remesh half and mirror, exactly symmetric. The mesh has to be symmetric across that plane through its origin.",
                          {"off", "x", "y", "z"}},
            {"middleSmoothing", "", T::Float, 0.0,
             "With symmetry, fills a groove along the middle edge loop (a sternum, a spine) so the rows cross it level: 0 follows "
             "the source, 1 smooths six faces either side.",
             {}},
            nodeFlag({"guides", "", T::List, nullptr,
                      "Curves, or meshes whose edges trace lines, that the edge flow turns to follow. Draw them on the mesh with Curves > "
                      "Pencil Curve (S draws on the surface)."},
                     "curve|mesh"),
            {"guidePoints", "", T::List, nullptr, "Guide polylines as lists of world [x, y, z]."},
            nodeFlag({"featureGuides", "", T::List, nullptr,
                      "Curves, or meshes whose edges trace lines, that get an edge loop laid exactly on them, like a hard edge. Draw them "
                      "as for guides."},
                     "curve|mesh"),
            {"featureGuidePoints", "", T::List, nullptr, "Feature guide polylines as lists of world [x, y, z]."},
            {"densityHandles", "", T::List, nullptr,
             "Local face size as {position: world [x, y, z], radius, scale}: scale times the edge length at the centre (0.35 to 2.8), easing out to the radius."},
            {"pureQuads", "", T::Bool, true, "All quads. False allows a few triangles and pentagons."},
            {"jointDensity", "", T::Float, 0.0, "Extra faces at joints, armpits and finger webs, where the mesh bends: 0 none, 1 about three times as dense there.", {}, {}, 0.0, 1.0},
            {"jointDensityReach", "", T::Float, 6.0, "How far Joint Density's extra faces reach from a fold, in faces. Lower keeps them tight to the joint.", {}, {}, 1.0, 12.0},
            {"jointPoleAvoidance", "", T::Float, 30.0, "Keeps poles out of joints, armpits and finger webs. Higher pushes them further onto flatter parts. 0 is off.", {}, {}, 0.0, 100.0},
            {"edgesAround", "", T::Int, 12, "Thin round parts of a closed shape, like fingers, get at least this many edges round them, at the cost of faces elsewhere; 0 off.", {}, {}, 0.0, 64.0},
            {"resolveGaps", "", T::Bool, true, "Finer where the surface comes close to itself across a gap (a ball in a pocket), so the gap isn't bridged. It adds faces."},
            {"poles", "", T::List, nullptr,
             "The poles the edge flow turns at, as {position: world [x, y, z], valence: 3 or 5}, and nowhere else. Start from "
             "retopoPoles. On a closed shell (4 - valence) must sum to what retopoPoles reports."}};
}

QuadRemeshOptions remeshOptions(const Args& given, const Node& src, const char* cmd)
{
    const Args a = withPreset(given, cmd);
    QuadRemeshOptions o;
    const std::string method = a.get<std::string>("method", "flow");
    if (method != "auto" && method != "flow" && method != "patches" && method != "grid")
        throw CommandError(std::string(cmd) + ": method must be auto, flow, patches or grid");
    o.method = method == "grid" ? RemeshMethod::Grid : method == "patches" ? RemeshMethod::Patches : method == "auto" ? RemeshMethod::Auto : RemeshMethod::Flow;
    o.targetFaces = std::max(8, a.get<int>("targetFaces", 3000));
    o.countTolerance = std::clamp(a.get<double>("countTolerance", 0.1), 0.0, 1.0);
    o.timeout = std::max(0.0, a.get<double>("timeout", 0.0));
    o.targetEdgeLength = a.get<double>("targetEdgeLength", 0.0);
    o.adaptivity = std::clamp(a.get<double>("adaptivity", 0.25), 0.0, 1.0);
    o.useHardEdges = a.get<bool>("useHardEdges", true);
    o.sharpAngle = a.get<double>("sharpAngle", 40.0);
    std::string sym = a.get<std::string>("symmetry", "off");
    o.autoSymmetry = sym == "auto" && std::string_view(cmd) == "quadRemesh";
    if (!o.autoSymmetry && sym != "off" && (sym.size() != 1 || sym[0] < 'x' || sym[0] > 'z'))
        throw CommandError(std::string(cmd) + ": symmetry must be off, x, y or z");
    o.symmetryAxis = o.autoSymmetry || sym == "off" ? -1 : sym[0] - 'x';
    o.middleSmoothing = std::clamp(a.get<double>("middleSmoothing", 0.0), 0.0, 1.0);
    o.guides = guidesFor(a, src);
    o.featureGuides = guidesFor(a, src, "featureGuides", "featureGuidePoints");
    if (a.has("densityHandles") && !a.flags["densityHandles"].is_null())
        o.densityHandles = densityHandlesFor(a.flags["densityHandles"], src, cmd);
    o.pureQuads = a.get<bool>("pureQuads", true);
    o.resolveGaps = a.get<bool>("resolveGaps", true);
    o.edgesAround = std::clamp(a.get<int>("edgesAround", 12), 0, 64);
    o.jointDensity = std::clamp(a.get<double>("jointDensity", 0.0), 0.0, 1.0);
    o.jointDensityReach = std::clamp(a.get<double>("jointDensityReach", 6.0), 1.0, 12.0);
    o.jointPoleAvoidance = std::clamp(a.get<double>("jointPoleAvoidance", 30.0), 0.0, 100.0);
    if (a.has("poles") && !a.flags["poles"].is_null())
        o.poles = polesFor(a.flags["poles"], src, cmd);
    return o;
}

void copyTransform(Graph& g, const Node& from, const Node& to)
{
    for (int attr : {Transform::kTranslate, Transform::kRotate, Transform::kScale, Transform::kRotatePivot, Transform::kScalePivot,
                     Transform::kRotatePivotTranslate, Transform::kScalePivotTranslate, Transform::kRotateOrder})
        g.setValue({to.id(), attr, -1}, g.storedValue({from.id(), attr, -1}));
}

/** Points of the component selection on a node, as a mask over the base mesh's point capacity; empty when none. */
std::vector<uint8_t> selectedPointMask(scene::NodeId node, const geo::Mesh& base)
{
    if (scene::components::mode() == scene::ComponentMode::Object)
        return {};
    scene::components::Ids pts = scene::components::pointsOf(node);
    if (pts.empty())
        return {};
    return geo::makeMask(base.pointCapacity(), pts);
}

// Retopo Draw edits

/** Existing point within tol of p (object space), or a new one. */
Index pointAt(geo::Mesh& m, const glm::dvec3& p, double tol)
{
    Index best = geo::kInvalid;
    double bestD = tol * tol;
    for (Index q = 0; q < m.pointCapacity(); ++q)
        if (m.pointValid(q))
        {
            glm::dvec3 d = m.position(q) - p;
            double d2 = glm::dot(d, d);
            if (d2 <= bestD)
            {
                bestD = d2;
                best = q;
            }
        }
    return best != geo::kInvalid ? best : m.addPoint(p);
}

/** Adds a face, flipped if needed so it winds against the faces it shares edges with. */
Index addOrientedFace(geo::Mesh& m, std::vector<Index> pts)
{
    std::vector<Index> sorted = pts;
    std::sort(sorted.begin(), sorted.end());
    if (pts.size() < 3 || std::adjacent_find(sorted.begin(), sorted.end()) != sorted.end())
        return geo::kInvalid;
    bool sameWay = false;
    for (size_t k = 0; k < pts.size(); ++k)
    {
        Index a = pts[k], b = pts[(k + 1) % pts.size()];
        Index e = m.findEdge(a, b);
        if (e == geo::kInvalid)
            continue;
        if (m.edgeFaceCount(e) >= 2)
            return geo::kInvalid;
        m.forEachEdgeCorner(e, [&](Index c) { sameWay |= m.cornerPoint(c) == a; });
    }
    if (sameWay)
        std::reverse(pts.begin(), pts.end());
    for (Index f = 0; f < m.faceCapacity(); ++f)
        if (m.faceValid(f) && m.faceSize(f) == pts.size())
        {
            std::vector<Index> fp = m.facePoints(f);
            std::sort(fp.begin(), fp.end());
            if (fp == sorted)
                return geo::kInvalid;
        }
    return m.addFace(pts);
}

/** Minimum corner angle of a polygon, degrees. */
double polygonMinAngle(const geo::Mesh& m, std::span<const Index> pts)
{
    double worst = 180.0;
    for (size_t i = 0; i < pts.size(); ++i)
    {
        const glm::dvec3 b = m.position(pts[i]);
        const glm::dvec3 u = m.position(pts[(i + pts.size() - 1) % pts.size()]) - b, v = m.position(pts[(i + 1) % pts.size()]) - b;
        if (glm::length(u) > 1e-12 && glm::length(v) > 1e-12)
            worst = std::min(worst, glm::degrees(std::acos(std::clamp(glm::dot(u, v) / (glm::length(u) * glm::length(v)), -1.0, 1.0))));
    }
    return worst;
}

/** The quads an even polygon splits into with the best worst corner, by cutting a quad off it at a time. */
std::vector<std::vector<Index>> bestQuads(const geo::Mesh& m, const std::vector<Index>& poly, double& worst)
{
    if (poly.size() == 4)
    {
        worst = polygonMinAngle(m, poly);
        return {poly};
    }
    std::vector<std::vector<Index>> best;
    worst = -1.0;
    for (size_t i = 0; i < poly.size(); ++i)
    {
        std::vector<Index> quad, rest;
        for (size_t k = 0; k < 4; ++k)
            quad.push_back(poly[(i + k) % poly.size()]);
        for (size_t k = 3; k <= poly.size(); ++k)
            rest.push_back(poly[(i + k) % poly.size()]);
        double restWorst = 0.0;
        std::vector<std::vector<Index>> split = bestQuads(m, rest, restWorst);
        const double w = std::min(polygonMinAngle(m, quad), restWorst);
        if (w > worst)
        {
            worst = w;
            split.push_back(quad);
            best = std::move(split);
        }
    }
    return best;
}

/**
 * Merges each new pentagon with a neighbouring triangle or pentagon and splits the pair into quads, where the quads come
 * out no worse than 25 degrees at a corner. Faces below handFaces are the artist's and stay.
 */
void mergeNewPentagons(geo::Mesh& m, Index handFaces)
{
    for (Index f = handFaces; f < m.faceCapacity(); ++f)
    {
        if (!m.faceValid(f) || m.faceSize(f) != 5)
            continue;
        const std::vector<Index> a = m.facePoints(f);
        for (size_t k = 0; k < a.size(); ++k)
        {
            const Index u = a[k], v = a[(k + 1) % a.size()];
            const Index e = m.findEdge(u, v);
            if (e == geo::kInvalid || m.edgeFaceCount(e) != 2)
                continue;
            Index g = geo::kInvalid;
            m.forEachEdgeCorner(e, [&](Index c) {
                if (m.cornerFace(c) != f)
                    g = m.cornerFace(c);
            });
            if (g == geo::kInvalid || g < handFaces || (m.faceSize(g) != 3 && m.faceSize(g) != 5))
                continue;
            std::vector<Index> b = m.facePoints(g);
            // One shared edge only, or the merged outline would run back over itself.
            if (std::count_if(b.begin(), b.end(), [&](Index p) { return std::find(a.begin(), a.end(), p) != a.end(); }) != 2)
                continue;
            std::vector<Index> merged;
            for (size_t i = 0; i < a.size(); ++i)
                merged.push_back(a[(k + 1 + i) % a.size()]);
            const size_t at = size_t(std::find(b.begin(), b.end(), u) - b.begin());
            for (size_t i = 1; i + 1 < b.size(); ++i)
                merged.push_back(b[(at + i) % b.size()]);
            double worst = 0.0;
            const std::vector<std::vector<Index>> quads = bestQuads(m, merged, worst);
            if (worst < 25.0)
                continue;
            // The split's inner edges must not raise any point to six edges or more.
            std::map<Index, int> gain{{u, -1}, {v, -1}};
            for (const std::vector<Index>& q : quads)
                for (size_t i = 0; i < 4; ++i)
                {
                    const Index p0 = q[i], p1 = q[(i + 1) % 4];
                    const size_t i0 = size_t(std::find(merged.begin(), merged.end(), p0) - merged.begin());
                    if (merged[(i0 + 1) % merged.size()] != p1 && merged[(i0 + merged.size() - 1) % merged.size()] != p1)
                        ++gain[p0];
                }
            if (std::any_of(gain.begin(), gain.end(), [&](const auto& g2) { return g2.second > 0 && int(m.pointValence(g2.first)) + g2.second >= 6; }))
                continue;
            m.removeFace(f);
            m.removeFace(g);
            for (const std::vector<Index>& q : quads)
                m.addFace(q);
            break;
        }
    }
    m.removeAllLoose();
}

/**
 * Welds a new point into any other point of one of its faces closer than minLength (a built point when there is one),
 * so a seam point the stitch left a hair from its partner doesn't leave a sliver or folded face.
 */
void weldShortEdges(geo::Mesh& m, Index handPoints, double minLength)
{
    std::vector<Index> target(m.pointCapacity(), geo::kInvalid);
    std::vector<uint8_t> touched(m.pointCapacity(), 0);
    bool any = false;
    for (Index f = 0; f < m.faceCapacity(); ++f)
    {
        if (!m.faceValid(f))
            continue;
        const std::vector<Index> pts = m.facePoints(f);
        for (size_t i = 0; i < pts.size(); ++i)
            for (size_t j = i + 1; j < pts.size(); ++j)
            {
                Index a = pts[i], b = pts[j];
                if ((a < handPoints && b < handPoints) || touched[a] || touched[b])
                    continue;
                if (glm::length(m.position(a) - m.position(b)) >= minLength)
                    continue;
                if (a < handPoints || (b >= handPoints && a < b))
                    std::swap(a, b);
                target[a] = b;
                touched[a] = touched[b] = 1;
                any = true;
            }
    }
    if (any)
    {
        geo::weldPoints(m, target);
        m.removeAllLoose();
    }
}

/**
 * Evens out the faces where the remesh, the grown rows and the zipped strips meet: thin or odd-sided faces and two rings
 * of points round them, on the reference. Points the artist built (below handPoints) stay put.
 */
void relaxSeams(geo::Mesh& m, const geo::Mesh& reference, const glm::dmat4& refToRetopo, Index handPoints, double edge)
{
    std::vector<uint8_t> active(m.pointCapacity(), 0);
    for (Index f = 0; f < m.faceCapacity(); ++f)
    {
        if (!m.faceValid(f))
            continue;
        const std::vector<Index> pts = m.facePoints(f);
        double worst = 180.0;
        for (size_t i = 0; i < pts.size(); ++i)
        {
            const glm::dvec3 a = m.position(pts[(i + pts.size() - 1) % pts.size()]), b = m.position(pts[i]), c = m.position(pts[(i + 1) % pts.size()]);
            const glm::dvec3 u = a - b, v = c - b;
            if (glm::length(u) > 1e-12 && glm::length(v) > 1e-12)
                worst = std::min(worst, glm::degrees(std::acos(std::clamp(glm::dot(u, v) / (glm::length(u) * glm::length(v)), -1.0, 1.0))));
        }
        if (pts.size() != 4 || worst < 40.0)
            for (Index p : pts)
                active[p] = 1;
    }
    for (int ring = 0; ring < 2; ++ring)
    {
        std::vector<uint8_t> grown = active;
        for (Index p = 0; p < m.pointCapacity(); ++p)
            if (active[p] && m.pointValid(p))
                m.forEachPointEdge(p, [&](Index e) { grown[m.edgeOtherPoint(e, p)] = 1; });
        active = std::move(grown);
    }
    for (Index p = 0; p < handPoints && p < active.size(); ++p)
        active[p] = 0;
    geo::Mesh surface = reference;
    surface.compact();
    for (glm::dvec3& q : surface.positions())
        q = glm::dvec3(refToRetopo * glm::dvec4(q, 1.0));
    const geo::MeshBvh bvh(surface);
    LiveRelaxOptions o;
    o.targetLength = edge;
    o.evenSize = 0.3;
    settleMesh(m, &bvh, o, 30, active);
}

/** A new retopo mesh's drawOffset, cm: enough to clear the reference where it bulges between the new mesh's vertices. */
constexpr double kDefaultDrawOffset = 1.0;

/** The retopo mesh, created on demand. With reference=, that mesh's outMesh is connected as its Retopo Draw reference. */
Node& retopoDrawTarget(const Args& a, const char* cmd, bool create)
{
    std::string name = a.get<std::string>("mesh");
    if (name.empty())
        throw CommandError(std::string(cmd) + ": give mesh=");
    Graph& g = Graph::current();
    Node* ref = a.has("reference") ? &meshArg(a.get<std::string>("reference"), cmd) : nullptr;
    Node* n = g.find(name);
    bool created = false;
    if (!n && create)
    {
        n = g.createNode(*scene::types::find("mesh"), name, scene::kNoNode, false);
        g.setValue({n->id(), MeshNode::kInMesh, -1}, MeshPtr(std::make_shared<geo::Mesh>()));
        created = true;
    }
    if (!n || !n->type().isA("mesh"))
        throw CommandError(std::string(cmd) + ": " + name + " is not a mesh");
    if (ref)
    {
        if (ref->id() == n->id())
            throw CommandError(std::string(cmd) + ": the reference can't be the retopo mesh itself");
        const bool firstReference = retopoDrawReference(g, n->id()) == scene::kNoNode;
        PlugRef dst{n->id(), MeshNode::kRetopoDrawReference, -1};
        if (auto src = g.source(dst); !src || src->node != ref->id())
        {
            // Swapping a pair's roles: the old link runs the other way and would close a cycle.
            if (retopoDrawReference(g, ref->id()) == n->id())
            {
                g.disconnect({ref->id(), MeshNode::kRetopoDrawReference, -1});
                log::info("{}: {} is no longer drawn on {}", cmd, ref->path(), n->path());
            }
            try
            {
                g.connect({ref->id(), MeshNode::kOutMesh, -1}, dst, true);
            }
            catch (const std::invalid_argument& e)
            {
                throw CommandError(std::string(cmd) + ": can't draw " + n->path() + " on " + ref->path() + ": " + e.what());
            }
        }
        if (created)
            for (int attr : {int(MeshNode::kSymmetry), int(MeshNode::kRadialCount), int(MeshNode::kRadialAxis), int(MeshNode::kRadialDirection),
                             int(MeshNode::kRadialMirror), int(MeshNode::kRadialPhase)})
                g.setValue({n->id(), attr, -1}, ref->value(attr));
        if (created || (firstReference && scene::drawOffset(*n) == 0.0))
            g.setValue({n->id(), MeshNode::kDrawOffset, -1}, kDefaultDrawOffset);
    }
    return *n;
}

/** A duplicated retopo mesh stays on its reference, or on the reference's copy when both were duplicated. */
void connectCopiedReferences(Graph& g, const std::unordered_map<scene::NodeId, scene::NodeId>& copied)
{
    for (const auto& [from, to] : copied)
    {
        const scene::NodeId ref = retopoDrawReference(g, from);
        if (ref == scene::kNoNode || !g.node(to))
            continue;
        const auto copy = copied.find(ref);
        g.connect({copy != copied.end() ? copy->second : ref, MeshNode::kOutMesh, -1}, {to, MeshNode::kRetopoDrawReference, -1}, true);
    }
}
} // namespace

scene::Node& retopoTargetNode(const Args& a, const char* cmd, bool create) { return retopoDrawTarget(a, cmd, create); }

void registerCommands()
{
    static bool fixup = false;
    if (!fixup)
    {
        fixup = true;
        scene::duplicate::addFixup(connectCopiedReferences);
    }
    using T = ArgType;

    // The option box offers the presets as a menu that fills in their settings, so they show and can be edited.
    {
        namespace opt = ops::options;
        opt::Override o = opt::findOverride("quadRemesh") ? *opt::findOverride("quadRemesh") : opt::Override{};
        o.hidden.push_back("preset");
        o.docs = "quad-remesh";
        for (const RemeshPreset& p : remeshPresets())
            o.fills.push_back({p.label, p.tip, [values = p.values] { return values; }});
        opt::setOverride("quadRemesh", o);
    }

    ops::registerCommand(scene::perObject({
        .name = "quadRemesh",
        .doc = "Auto quad remesh. Makes a new all-quad mesh whose edge flow follows curvature, hard edges and guide curves, at about "
               "the target face count, optionally with UVs and normals transferred from the source. Open borders, sharp "
               "creases and their corners and cone tips are kept. Where the layout folds at a part too thin or tight for the "
               "requested size (a strip narrower than the edge length) it retries finer. The face count can then be higher. The kept source "
               "is hidden. Runs off the UI thread with a cancellable progress bar, and gives up after timeout= seconds with "
               "an error saying how far it got, changing nothing. Returns {name, metrics, layout, attempts: [{layout, faces, defects, irregular}] for every layout tried, notes: where the result departs from what was asked}. With poles= it also returns where each "
               "pole ended up, {point, position, valence, valenceMatched}, or null where none came out near it.",
        .positionalDoc = "sources",
        .flags = flagsWith(remeshFlags("auto", "auto"), {{"relaxIterations", "", T::Int, 6, "Tangential relax passes on the surface.", {}, {}, 0.0, 100.0},
                  {"transferUvs", "", T::Bool, false, "Copy UV sets from the source."},
                  {"transferNormals", "", T::Bool, false, "Copy the source's normals as custom normals."},
                  {"keepSource", "", T::Bool, true, "Keep the source mesh. False deletes it."},
                  {"hideSource", "", T::Bool, true, "Hide the kept source mesh."},
                  {"name", "", T::String, nullptr, "Name of the new mesh."}}),
        .run = [](const Args& a) -> json {
            auto objs = a.objects();
            if (objs.empty())
                throw CommandError("quadRemesh: give a source mesh");
            Graph& g = Graph::current();
            Node& src = meshArg(objs.front(), "quadRemesh");
            g.evaluate();
            MeshPtr srcMesh = src.as<MeshPtr>(MeshNode::kOutMesh);
            if (!srcMesh || srcMesh->numFaces() == 0)
                throw CommandError("quadRemesh: " + src.path() + " has no faces");

            QuadRemeshOptions o = remeshOptions(a, src, "quadRemesh");
            o.relaxIterations = std::clamp(a.get<int>("relaxIterations"), 0, 100);

            QuadRemeshResult r;
            {
                progress::Scope scope("Quad remesh " + src.name(), 1.0, progress::Cancellable);
                progress::runOnWorker([&] { r = quadRemesh(*srcMesh, o); });
            }
            if (!r.ok())
                throw CommandError("quadRemesh: " + r.error + (r.error.rfind("gave up", 0) == 0 ? "; raise timeout= or lower targetFaces" : ""));
            double total = 0.0;
            for (auto& [stage, sec] : r.timings)
            {
                total += sec;
                if (std::getenv("LILA_TIMINGS"))
                    log::info("quadRemesh {}: {:.2f} s", stage, sec);
            }
            log::info("quadRemesh {}: {} ({:.2f} s)", src.path(), r.metrics.summary(), total);
            if (r.defects > 0)
                log::warn("quadRemesh {}: {} folds or other flaws left. A higher targetFaces or adaptivity may clear them", src.path(), r.defects);
            for (const std::string& note : r.notes)
                log::warn("quadRemesh {}: {}", src.path(), note);

            // Where each requested pole landed, in world space, read before the mesh moves into the node.
            json poles = json::array();
            const glm::dmat4 world = worldOf(src);
            for (const PoleMatch& m : r.poleMatches)
            {
                if (m.point == geo::kInvalid)
                {
                    poles.push_back(nullptr);
                    continue;
                }
                const glm::dvec3 w = glm::dvec3(world * glm::dvec4(r.mesh.position(m.point), 1.0));
                poles.push_back({{"point", m.point}, {"position", {w.x, w.y, w.z}}, {"valence", m.valence}, {"valenceMatched", m.valenceMatched}});
            }

            std::string name = a.get<std::string>("name", src.name() + "_remesh");
            Node* out = g.createNode(*scene::types::find("mesh"), name, g.parent(src.id()), true);
            copyTransform(g, src, *out);
            if (r.symmetryAxis >= 0)
                g.setValue({out->id(), MeshNode::kSymmetry, -1}, int64_t(r.symmetryAxis + 1));
            g.setValue({out->id(), MeshNode::kInMesh, -1}, MeshPtr(std::make_shared<geo::Mesh>(std::move(r.mesh))));

            bool uvs = a.get<bool>("transferUvs") && srcMesh->cornerAttrs().has(geo::attr::uvName(0));
            bool normals = a.get<bool>("transferNormals");
            if (uvs || normals)
                ops::execute("transferAttributes",
                              {{"args", json::array({src.path(), out->path()})}, {"uvs", uvs}, {"normals", normals}, {"sampleSpace", "object"}});
            std::string outName = out->path();
            if (!a.get<bool>("keepSource"))
                g.deleteNode(src.id());
            else if (a.get<bool>("hideSource", true))
                g.setValue({src.id(), Transform::kVisibility, -1}, false);
            g.select({out->id()});
            json result = {{"name", outName}, {"metrics", metricsJson(r.metrics)}, {"layout", r.layout}};
            json attempts = json::array();
            for (const RemeshAttempt& at : r.attempts)
                attempts.push_back({{"layout", at.layout}, {"faces", at.faces}, {"defects", at.defects}, {"irregular", at.irregular}});
            result["attempts"] = std::move(attempts);
            result["notes"] = r.notes;
            if (o.poles)
                result["poles"] = std::move(poles);
            return result;
        },
        // 2: symmetry defaults to auto, where it was x. A saved call that left it out, and wasn't steered by a saved
        // preset, mirrored across x.
        // 3: method defaults to auto, where it was flow.
        .version = 3,
        .upgraders = {[](json call) {
            const std::string preset = call.is_object() ? call.value("preset", std::string("none")) : std::string("none");
            const auto& builtIn = remeshPresets();
            const bool ownPreset = preset != "none" && std::none_of(builtIn.begin(), builtIn.end(), [&](const RemeshPreset& p) { return preset == p.name; });
            if (call.is_object() && !call.contains("symmetry") && !ownPreset)
                call["symmetry"] = "x";
            return call;
        }, [](json call) {
            const std::string preset = call.is_object() ? call.value("preset", std::string("none")) : std::string("none");
            const auto& builtIn = remeshPresets();
            const bool ownPreset = preset != "none" && std::none_of(builtIn.begin(), builtIn.end(), [&](const RemeshPreset& p) { return preset == p.name; });
            if (call.is_object() && !call.contains("method") && !ownPreset)
                call["method"] = "flow";
            return call;
        }},
    }, scene::pickType("mesh"), scene::OneArg::First));

    {
        namespace opt = ops::options;
        opt::Override o = opt::findOverride("retopoFillRest") ? *opt::findOverride("retopoFillRest") : opt::Override{};
        o.hidden = {"preset", "mesh", "reference", "create", "method", "guides", "guidePoints", "featureGuides", "featureGuidePoints", "densityHandles", "poles"};
        o.docs = "topology";
        for (const RemeshPreset& p : remeshPresets())
            o.fills.push_back({p.label, p.tip, [values = p.values] { return values; }});
        opt::setOverride("retopoFillRest", o);
    }

    ops::registerCommand({
        .name = "retopoFillRest",
        .doc = "Topology: Quad Remesh the reference while keeping the retopo faces already built. The remesh lays an edge loop "
               "on every open border of the retopo mesh and matches its density there, then the faces over existing retopo go "
               "and the rest is welded along those borders. Target Faces counts the whole reference, as in Quad Remesh. "
               "symmetry=auto follows the retopo mesh's symmetry. Returns {mesh, faces, borders, metrics}.",
        .flags = flagsWith(
            [] {
                std::vector<FlagDef> f = remeshFlags("off");
                for (FlagDef& d : f)
                    if (d.name == "symmetry")
                    {
                        d.defaultValue = "auto";
                        d.choices = {"auto", "off", "x", "y", "z"};
                        d.doc = "auto follows the retopo mesh's symmetry; off, x, y or z remesh half and mirror.";
                    }
                return f;
            }(),
            {nodeFlag({"mesh", "", T::String, nullptr, "Retopo mesh."}, "mesh"),
             nodeFlag({"reference", "", T::String, nullptr, "Reference mesh, connected so the topology tools resume on this pair later."}, "mesh"),
             {"create", "", T::Bool, false, "Create the retopo mesh if it doesn't exist."},
             {"relaxIterations", "", T::Int, 6, "Tangential relax passes on the surface.", {}, {}, 0.0, 100.0},
             {"growBorders", "", T::Bool, true,
              "Grow rows out from each retopo border first, keeping its point count, until they reach the remesh's edge length or "
              "meet other faces. The hand-built loops carry on instead of stopping at a seam."},
             {"growRows", "", T::Int, 16, "Most rows grown from a border.", {}, {}, 1.0, 64.0}}),
        .run = [](const Args& given) -> json {
            Graph& g = Graph::current();
            Node& n = retopoDrawTarget(given, "retopoFillRest", given.get<bool>("create"));
            Node* ref = g.node(retopoDrawReference(g, n.id()));
            if (!ref)
                throw CommandError("retopoFillRest: " + n.path() + " has no reference. Give reference=");
            g.evaluate();
            MeshPtr refMesh = ref->as<MeshPtr>(MeshNode::kOutMesh);
            if (!refMesh || refMesh->numFaces() == 0)
                throw CommandError("retopoFillRest: " + ref->path() + " has no faces");

            Args a = given;
            if (a.get<std::string>("symmetry", "auto") == "auto")
            {
                const int64_t axis = n.as<int64_t>(MeshNode::kSymmetry);
                a.flags["symmetry"] = axis >= 1 && axis <= 3 ? std::string(1, char('x' + axis - 1)) : std::string("off");
            }
            // The Pencil guides steer the flow, mirrored when the result is.
            const std::string sym = a.get<std::string>("symmetry");
            json guidePoints = a.has("guidePoints") && a.flags["guidePoints"].is_array() ? a.flags["guidePoints"] : json::array();
            const glm::dmat4 refWorld = worldOf(*ref);
            // The remesh mirrors its guides itself, so each guide goes in once, on the side the remesh keeps.
            for (const Guide& guide : retopoGuides(n))
            {
                const int axis = sym == "off" ? -1 : sym[0] - 'x';
                double side = 0.0;
                if (axis >= 0)
                    for (const glm::dvec3& p : guide.points)
                        side += glm::dvec3(glm::inverse(refWorld) * glm::dvec4(p, 1.0))[axis];
                json pts = json::array();
                for (const glm::dvec3& p : guide.points)
                {
                    glm::dvec3 w = p;
                    if (side < 0.0)
                    {
                        glm::dvec3 l = glm::dvec3(glm::inverse(refWorld) * glm::dvec4(p, 1.0));
                        l[axis] = -l[axis];
                        w = glm::dvec3(refWorld * glm::dvec4(l, 1.0));
                    }
                    pts.push_back({w.x, w.y, w.z});
                }
                guidePoints.push_back(pts);
            }
            a.flags["guidePoints"] = guidePoints;
            QuadRemeshOptions o = remeshOptions(a, *ref, "retopoFillRest");
            o.relaxIterations = std::clamp(a.get<int>("relaxIterations"), 0, 100);

            // Everything runs in the reference's space, where the remesh is made.
            PlugRef base = scene::modifiers::editPlug(g, n.id());
            geo::Mesh m = baseMesh(base);
            const size_t startFaces = m.numFaces();
            const Index handPoints = m.pointCapacity();
            const Index handFaces = m.faceCapacity();
            const glm::dmat4 retopoToRef = glm::inverse(refWorld) * worldOf(n);
            const glm::dmat4 refToRetopo = glm::inverse(retopoToRef);
            geo::Mesh mRef = m;
            for (Index p = 0; p < mRef.pointCapacity(); ++p)
                if (mRef.pointValid(p))
                    mRef.setPosition(p, glm::dvec3(retopoToRef * glm::dvec4(m.position(p), 1.0)));

            double area = 0.0;
            for (Index f = 0; f < refMesh->faceCapacity(); ++f)
                if (refMesh->faceValid(f))
                    area += refMesh->faceArea(f);
            const double halves = o.symmetryAxis >= 0 ? 2.0 : 1.0;
            const double h0 = o.targetEdgeLength > 0.0 ? o.targetEdgeLength : std::sqrt(area / halves / std::max(8.0, double(o.targetFaces) / halves));
            // The openings are the inner borders of what was built by hand; growing and bridging leave them as they are.
            std::vector<uint8_t> openingPoint(mRef.pointCapacity(), 0);
            {
                const std::vector<geo::EdgePath> loops = geo::boundaryLoops(mRef);
                const std::vector<uint8_t> inner = openingLoops(mRef, loops);
                for (size_t l = 0; l < loops.size(); ++l)
                    if (inner[l])
                        for (Index p : loops[l].points)
                            openingPoint[p] = 1;
            }
            int grown = 0, bridges = 0;
            if (a.get<bool>("growBorders"))
            {
                // Rows grown out from the borders carry the hand-built loops on until they reach the remesh's size.
                const Index before = mRef.pointCapacity();
                std::optional<geo::SymmetryPlane> plane;
                if (o.symmetryAxis >= 0)
                    plane = geo::axisPlane(o.symmetryAxis);
                const geo::MeshBvh refBvh(*refMesh);
                grown = growBorders(mRef, refBvh, h0, plane, a.get<int>("growRows"));
                // Where grown rows stopped short of each other, the strip between them is bridged instead of remeshed.
                bridges = bridgeFacingBorders(mRef, h0, openingPoint);
                geo::Mesh grownLocal = mRef;
                for (Index p = 0; p < grownLocal.pointCapacity(); ++p)
                    if (grownLocal.pointValid(p))
                        grownLocal.setPosition(p, p < before ? m.position(p) : glm::dvec3(refToRetopo * glm::dvec4(mRef.position(p), 1.0)));
                m = std::move(grownLocal);
            }
            // The borders the remesh is cut along and welded to; openings (eye sockets, the mouth) stay open.
            const std::vector<geo::EdgePath> oldLoops = geo::boundaryLoops(mRef);
            std::vector<uint8_t> opening(oldLoops.size(), 0);
            for (size_t l = 0; l < oldLoops.size(); ++l)
                opening[l] = std::all_of(oldLoops[l].points.begin(), oldLoops[l].points.end(),
                                         [&](Index p) { return p < openingPoint.size() && openingPoint[p]; });

            QuadRemeshResult r;
            {
                progress::Scope scope("Fill Rest on " + ref->name(), 1.0, progress::Cancellable);
                progress::runOnWorker([&] { r = quadRemesh(*refMesh, o); });
            }
            if (!r.ok())
                throw CommandError("retopoFillRest: " + r.error + (r.error.rfind("gave up", 0) == 0 ? "; raise timeout= or lower targetFaces" : ""));
            for (const std::string& note : r.notes)
                log::warn("retopoFillRest {}: {}", ref->path(), note);

            // The remesh goes where the retopo mesh isn't, and its cut edge is welded onto the retopo borders.
            geo::Mesh q = std::move(r.mesh);
            double qEdge = 0.0;
            for (Index e = 0; e < q.edgeCapacity(); ++e)
                if (q.edgeValid(e))
                    qEdge += q.edgeLength(e);
            qEdge /= std::max<double>(1.0, double(q.numEdges()));
            // The remesh is cut along each retopo border first, so what is left of it ends exactly on that border.
            for (const geo::EdgePath& loop : oldLoops)
            {
                geo::MeshBvh qBvh(q);
                std::vector<geo::KnifePoint> cut;
                for (Index p : loop.points)
                    if (geo::BvhClosest c; qBvh.closestPoint(mRef.position(p), c, qEdge))
                        cut.push_back(geo::KnifePoint::face(c.face, c.point));
                if (cut.size() >= 2)
                    geo::knifeCut(q, cut, {.closed = loop.closed});
            }
            {
                std::vector<glm::dvec3> centres, normals;
                std::vector<Index> ids;
                for (Index f = 0; f < q.faceCapacity(); ++f)
                    if (q.faceValid(f))
                    {
                        centres.push_back(q.faceCentroid(f));
                        normals.push_back(q.faceNormal(f));
                        ids.push_back(f);
                    }
                const std::vector<uint8_t> over = overRetopo(centres, normals, mRef, qEdge);
                std::vector<Index> drop;
                for (size_t i = 0; i < ids.size(); ++i)
                    if (over[i])
                        drop.push_back(ids[i]);
                geo::deleteFaces(q, drop);
            }
            // What the remesh put inside an opening, such as an eye socket or the mouth, goes: openings stay open.
            {
                std::vector<RegionBorder> openings;
                for (size_t l = 0; l < oldLoops.size(); ++l)
                    if (opening[l])
                    {
                        RegionBorder b;
                        for (Index p : oldLoops[l].points)
                            b.points.push_back(mRef.position(p));
                        openings.push_back(std::move(b));
                    }
                dropInsideOpenings(q, openings);
            }
            dropSmallShells(q, 3);
            q.removeAllLoose();
            q.compact();
            if (q.numFaces() == 0)
            {
                if (grown > 0)
                {
                    m.compact();
                    g.setValue(base, MeshPtr(std::make_shared<geo::Mesh>(std::move(m))));
                }
                log::info("retopoFillRest {}: the retopo mesh already covers the reference", n.path());
                return {{"mesh", n.path()}, {"faces", 0}, {"borders", 0}, {"metrics", metricsJson(r.metrics)}};
            }

            std::vector<RegionBorder> borders;
            std::vector<std::vector<glm::dvec3>> bordersLocal;
            for (const geo::EdgePath& loop : oldLoops)
            {
                RegionBorder b;
                b.closed = loop.closed;
                std::vector<glm::dvec3> local;
                for (Index p : loop.points)
                {
                    b.points.push_back(mRef.position(p));
                    local.push_back(m.position(p));
                }
                borders.push_back(std::move(b));
                bordersLocal.push_back(std::move(local));
            }
            int joined = 0;
            for (size_t b = 0; b < borders.size(); ++b)
            {
                if (opening[b])
                    continue;
                if (stitchToBorder(q, borders, b, qEdge * 1.5))
                    ++joined;
                else
                    log::warn("retopoFillRest {}: a retopo border of {} points had no remesh close enough to join", n.path(), borders[b].points.size());
            }

            GenResult gen;
            std::vector<Index> map(q.pointCapacity(), geo::kInvalid);
            for (Index p = 0; p < q.pointCapacity(); ++p)
                if (q.pointValid(p))
                {
                    map[p] = Index(gen.positions.size());
                    gen.positions.push_back(glm::dvec3(refToRetopo * glm::dvec4(q.position(p), 1.0)));
                    gen.fixed.push_back(0);
                    // A point on a border welds onto that border's own point, exactly.
                    for (size_t b = 0; b < borders.size() && !gen.fixed.back(); ++b)
                        for (size_t i = 0; i < borders[b].points.size(); ++i)
                            if (borders[b].points[i] == q.position(p))
                            {
                                gen.positions.back() = bordersLocal[b][i];
                                gen.fixed.back() = 1;
                                break;
                            }
                }
            for (Index f = 0; f < q.faceCapacity(); ++f)
                if (q.faceValid(f))
                {
                    std::vector<Index> pts = q.facePoints(f);
                    for (Index& p : pts)
                        p = map[p];
                    gen.faces.push_back(std::move(pts));
                }
            stitchConstruct(m, gen, 0, 1e-6, std::nullopt);
            m.removeAllLoose();
            weldShortEdges(m, handPoints, qEdge * 0.15);
            relaxSeams(m, *refMesh, refToRetopo, handPoints, qEdge);

            // Small gaps the weld left along a seam get a face each; larger holes are openings and stay.
            std::vector<uint8_t> onOpening(m.pointCapacity(), 0);
            for (size_t l = 0; l < oldLoops.size(); ++l)
                if (opening[l])
                    for (Index p : oldLoops[l].points)
                        onOpening[p] = 1;
            int gaps = 0;
            auto closeGaps = [&] {
                for (const geo::EdgePath& hole : geo::boundaryLoops(m))
                    if (hole.closed && hole.points.size() >= 3 && hole.points.size() <= 12 &&
                        !std::all_of(hole.points.begin(), hole.points.end(), [&](Index p) { return p < onOpening.size() && onOpening[p]; }))
                        gaps += closeGap(m, hole.points);
            };
            closeGaps();
            mergeNewPentagons(m, handFaces);
            // The two sides weld their seams separately, so the kept side is mirrored to keep the mesh symmetric.
            if (const int64_t axis = n.as<int64_t>(MeshNode::kSymmetry); axis >= 1 && axis <= 3)
            {
                std::vector<glm::dvec3> openingAt;
                for (Index p = 0; p < m.pointCapacity() && p < onOpening.size(); ++p)
                    if (m.pointValid(p) && onOpening[p])
                        openingAt.push_back(m.position(p));
                geo::symmetrizeTopology(m, int(axis - 1), 1, qEdge * 0.01, scene::symmetryOffset(n, int(axis - 1)));
                // A gap across the middle was cut in half by the mirror; it closes again whole. Openings move with their points.
                onOpening.assign(m.pointCapacity(), 0);
                const geo::SymmetryPlane plane = geo::axisPlane(int(axis - 1), scene::symmetryOffset(n, int(axis - 1)));
                for (Index p = 0; p < m.pointCapacity(); ++p)
                    if (m.pointValid(p))
                        for (const glm::dvec3& at : openingAt)
                            if (glm::length(m.position(p) - at) < qEdge * 0.01 || glm::length(plane.reflect(m.position(p)) - at) < qEdge * 0.01)
                            {
                                onOpening[p] = 1;
                                break;
                            }
                closeGaps();
            }
            m.compact();
            const int open = int(geo::boundaryLoops(m).size());
            const size_t added = m.numFaces() - startFaces;
            g.setValue(base, MeshPtr(std::make_shared<geo::Mesh>(std::move(m))));
            scene::components::clear();
            log::info("retopoFillRest {}: {} faces added, {} rows grown from the borders, {} gap(s) bridged, {} border(s) joined", n.path(), added, grown,
                      bridges, joined);
            if (gaps > 0)
                log::info("retopoFillRest {}: closed {} small gap(s) along the seams", n.path(), gaps);
            if (open > 0)
                log::info("retopoFillRest {}: {} opening(s) left open, such as a mouth or eye socket", n.path(), open);
            return {{"mesh", n.path()}, {"faces", added}, {"rows", grown}, {"borders", joined}, {"gaps", gaps}, {"open", open}, {"metrics", metricsJson(r.metrics)}};
        },
    });

    ops::registerCommand({
        .name = "retopoPoles",
        .doc = "The poles quadRemesh's edge flow would turn at with these options, without remeshing: where each one is and "
               "its valence (3 or 5). Move, add or remove them and pass them back as quadRemesh(poles=...). Also returns, per "
               "closed shell, what (4 - valence) over its poles has to sum to.",
        .positionalDoc = "source",
        .flags = remeshFlags(),
        .undoable = false,
        .run = [](const Args& a) -> json {
            auto objs = a.objects();
            if (objs.empty())
                throw CommandError("retopoPoles: give a source mesh");
            Graph& g = Graph::current();
            Node& src = meshArg(objs.front(), "retopoPoles");
            g.evaluate();
            MeshPtr srcMesh = src.as<MeshPtr>(MeshNode::kOutMesh);
            if (!srcMesh || srcMesh->numFaces() == 0)
                throw CommandError("retopoPoles: " + src.path() + " has no faces");
            QuadRemeshOptions o = remeshOptions(a, src, "retopoPoles");
            PoleResult r;
            {
                progress::Scope scope("Finding poles on " + src.name(), 1.0, progress::Cancellable);
                progress::runOnWorker([&] { r = findPoles(*srcMesh, o); });
            }
            if (!r.ok())
                throw CommandError("retopoPoles: " + r.error);
            json totals = json::array();
            for (const std::optional<int>& t : r.shellTotals)
                totals.push_back(t ? json(*t) : json(nullptr));
            return {{"poles", polesJson(r.poles, src)}, {"shellTotals", totals}};
        },
    });

    ops::registerCommand({
        .name = "meshRepair",
        .doc = "Find or fix broken geometry. mode='select' selects what each enabled check finds and reports the counts. "
               "mode='repair' fixes it. It welds coincident points, collapses zero-length edges, drops lamina copies, merges "
               "zero-area slivers into a neighbour and splits non-manifold edges and vertices apart. It also fills holes, joins triangles into quads, cuts n-gons "
               "and concave faces into quads and triangles, conforms winding, removes loose points and edges.",
        .positionalDoc = "objects",
        .flags = repairFlags(),
        .run = [](const Args& a) -> json {
            Graph& g = Graph::current();
            const std::string mode = a.get<std::string>("mode", "repair");
            if (mode != "select" && mode != "repair")
                throw CommandError("meshRepair: mode must be select or repair");
            RepairOptions ro;
            for (size_t i = 0; i < kIssueCount; ++i)
                ro.checks[i] = a.get<bool>(issueName(MeshIssue(i)), ro.checks[i]);
            ro.tolerance = a.get<double>("tolerance", -1.0);
            ro.removeLoose = a.get<bool>("removeLoose", true);

            json out = json::object();
            UndoChunk chunk(mode == "select" ? "Select Mesh Issues" : "Mesh Repair");
            if (mode == "repair")
            {
                for (const std::string& name : scene::meshObjects(a, "meshRepair"))
                {
                    Node& n = meshArg(name, "meshRepair");
                    PlugRef base = scene::modifiers::editPlug(g, n.id());
                    geo::Mesh m = baseMesh(base);
                    std::string report = repairMesh(m, ro).summary();
                    g.setValue(base, MeshPtr(std::make_shared<geo::Mesh>(std::move(m))));
                    log::info("meshRepair {}: {}", name, report);
                    out[name] = report;
                }
                scene::components::clear();
                return out;
            }

            std::map<scene::NodeId, scene::components::Ids> sets[3];
            std::vector<scene::NodeId> meshes;
            for (const std::string& name : scene::meshObjects(a, "meshRepair"))
            {
                Node& n = meshArg(name, "meshRepair");
                g.evaluate();
                MeshPtr cage = scene::modifiers::cage(g, n.id());
                if (!cage)
                    continue;
                MeshIssues found = findIssues(*cage, ro);
                json counts = json::object();
                for (size_t i = 0; i < kIssueCount; ++i)
                    if (ro.checks[i])
                        counts[issueName(MeshIssue(i))] = found.count(MeshIssue(i));
                for (int k = 0; k < 3; ++k)
                    if (std::vector<Index> ids = found.elements(IssueElement(k)); !ids.empty())
                        sets[k][n.id()] = std::move(ids);
                meshes.push_back(n.id());
                log::info("meshRepair {}: {}", name, found.summary());
                out[name] = counts;
            }
            selectIssues(g, meshes, std::move(sets));
            return out;
        },
    });
    ops::setAdjustable("meshRepair");

    ops::registerCommand({
        .name = "checkMeshes",
        .doc = "Check every mesh in the scene for broken geometry, or only the objects given. Changes nothing. What it finds is "
               "listed in the Validation panel, where clicking an issue selects the bad components and Fix repairs them. "
               "Returns the counts per check for each mesh with issues.",
        .positionalDoc = "objects",
        .flags = sceneCheckFlags(),
        .undoable = false,
        .run = checkMeshes,
        .examples = {"checkMeshes()", "checkMeshes(ngons=False)"},
    });

    ops::registerCommand({
        .name = "voxelRemesh",
        .doc = "Rebuild meshes as one closed, manifold quad surface from a voxel grid, whatever state they are in: closes holes, "
               "fuses intersecting and inner shells. For dirty scans and kitbashed blockouts; UVs are not kept.",
        .positionalDoc = "objects",
        .flags = {{"resolution", "", T::Int, 128, "Voxels along the longest side of the bounds, 8 to 1024.", {}, {}, 8.0, 1024.0},
                  {"project", "", T::Bool, true, "Pull the result onto the input surface where it lies close."}},
        .run = [](const Args& a) -> json {
            Graph& g = Graph::current();
            json out = json::object();
            UndoChunk chunk("Voxel Remesh");
            for (const std::string& name : scene::meshObjects(a, "voxelRemesh"))
            {
                Node& n = meshArg(name, "voxelRemesh");
                PlugRef base = scene::modifiers::editPlug(g, n.id());
                VoxelOptions vo;
                vo.resolution = std::clamp(a.get<int>("resolution"), 8, 1024);
                vo.project = a.get<bool>("project");
                geo::Mesh m = voxelRemesh(baseMesh(base), vo);
                out[name] = m.numFaces();
                log::info("voxelRemesh {}: {} faces", name, m.numFaces());
                g.setValue(base, MeshPtr(std::make_shared<geo::Mesh>(std::move(m))));
            }
            scene::components::clear();
            return out;
        },
    });
    ops::setAdjustable("voxelRemesh");

    ops::registerCommand({
        .name = "relaxMesh",
        .doc = "Even out point spacing while keeping the form: points slide over the mesh's own starting surface (a retopo mesh's "
               "reference, or a target mesh), points on sharp creases and hard edges slide only along them, and crease corners and cone tips stay. "
               "No face is allowed to fold over. Moves only the selected components when there is a component selection. "
               "Honours the mesh's symmetry.",
        .positionalDoc = "objects",
        .flags = {{"iterations", "", T::Int, 10, "Smoothing passes, 1 to 1000.", {}, {}, 1.0, 1000.0},
                  {"strength", "", T::Float, 0.5, "Step toward the neighbour average per pass, 0 to 1.", {}, {}, 0.0, 1.0},
                  nodeFlag({"target", "", T::String, nullptr, "Mesh to stay on. The default is a retopo mesh's reference, else the mesh itself."}, "mesh"),
                  {"project", "", T::Bool, true, "Keep points on the surface. Off is plain smoothing, which shrinks and rounds the shape."},
                  {"pinBoundary", "", T::Bool, true, "Keep border points fixed. Off lets them slide along the border, keeping its outline."},
                  {"sharpAngle", "", T::Float, 12.0, "Edges whose faces meet sharper than this are creases that keep their line, degrees. Negative turns it off.", {}, {}, {}, 180.0},
                  {"keepHardEdges", "", T::Bool, true, "Hard edges keep their line like creases do."},
                  {"pinCreases", "", T::Bool, false, "Keep points on creased edges fixed."},
                  {"pinHard", "", T::Bool, false, "Keep points on hard edges fixed."},
                  {"pinSeams", "", T::Bool, false, "Keep points on UV seams fixed."}},
        .run = [](const Args& a) -> json {
            Graph& g = Graph::current();
            UndoChunk chunk("Relax");
            const Node* targetNode = a.has("target") ? &meshArg(a.get<std::string>("target"), "relaxMesh") : nullptr;
            for (const std::string& name : scene::meshObjects(a, "relaxMesh"))
            {
                Node& n = meshArg(name, "relaxMesh");
                if (&n == targetNode)
                    continue;
                PlugRef base = scene::modifiers::editPlug(g, n.id());
                geo::Mesh m = baseMesh(base);
                RelaxOptions ro;
                ro.iterations = std::clamp(a.get<int>("iterations"), 1, 1000);
                ro.strength = std::clamp(a.get<double>("strength"), 0.0, 1.0);
                ro.pinBoundary = a.get<bool>("pinBoundary");
                ro.project = a.get<bool>("project");
                ro.sharpAngle = a.get<double>("sharpAngle");
                ro.hardEdgesAreCreases = a.get<bool>("keepHardEdges");
                ro.active = selectedPointMask(n.id(), m);
                FeatureOptions fo;
                fo.boundary = false;
                fo.creases = a.get<bool>("pinCreases");
                fo.hardEdges = a.get<bool>("pinHard");
                fo.uvSeams = a.get<bool>("pinSeams");
                if (fo.creases || fo.hardEdges || fo.uvSeams)
                    ro.pinned = featurePoints(m, fo);
                std::optional<geo::SymmetryMap> map;
                std::vector<Index> activeIds;
                if (map = scene::symmetryMapFor(n, m); map)
                {
                    for (Index p = 0; p < ro.active.size(); ++p)
                        if (ro.active[p])
                            activeIds.push_back(p);
                    for (Index p : map->expandPoints(activeIds))
                        ro.active[p] = 1;
                }
                std::optional<geo::MeshBvh> target;
                const ReferenceSurface* reference = nullptr;
                if (a.has("target"))
                    target.emplace(meshInSpaceOf(*targetNode, n));
                else
                    reference = referenceSurface(n);
                relaxMesh(m, target ? &*target : reference ? &reference->bvh : nullptr, ro);
                if (map)
                    map->symmetrizeWedge(m, activeIds.empty() ? 0 : map->majorityWedge(activeIds));
                g.setValue(base, MeshPtr(std::make_shared<geo::Mesh>(std::move(m))));
            }
            return nullptr;
        },
    });
    ops::setAdjustable("relaxMesh");

    ops::registerCommand({
        .name = "shrinkwrap",
        .doc = "Reproject meshes onto a target surface to the closest point, along each point's normal, or along a fixed "
               "direction, optionally held off the surface by an offset, then relax them on it. Moves only the selected "
               "components when there is a component selection.",
        .positionalDoc = "objects",
        .flags = {nodeFlag({"target", "", T::String, nullptr, "Mesh to wrap onto."}, "mesh"),
                  {"iterations", "", T::Int, 3, "Relax passes after projecting.", {}, {}, 0.0, 1000.0},
                  {"method", "", T::String, "closest", "closest, normal or direction.", {"closest", "normal", "direction"}},
                  {"direction", "", T::Vec3, json::array({0.0, 0.0, -1.0}), "World direction for method='direction'."},
                  {"offset", "", T::Float, 0.0, "Distance kept off the target along its normal, cm. Negative goes inside."},
                  {"maxDistance", "", T::Float, -1.0, "Leave points farther than this, cm. Negative is unlimited."}},
        .run = [](const Args& a) -> json {
            if (!a.has("target"))
                throw CommandError("shrinkwrap: give target=");
            Graph& g = Graph::current();
            std::string targetName = a.get<std::string>("target");
            Node& targetNode = meshArg(targetName, "shrinkwrap");
            UndoChunk chunk("Shrinkwrap");
            for (const std::string& name : scene::meshObjects(a, "shrinkwrap"))
            {
                Node& n = meshArg(name, "shrinkwrap");
                if (&n == &targetNode)
                    continue;
                PlugRef base = scene::modifiers::editPlug(g, n.id());
                geo::Mesh m = baseMesh(base);
                geo::Mesh targetMesh = meshInSpaceOf(targetNode, n);
                geo::MeshBvh bvh(targetMesh);
                std::string method = a.get<std::string>("method", "closest");
                ProjectOptions po;
                po.method = method == "normal" ? ProjectMethod::Normal : method == "direction" ? ProjectMethod::Direction : ProjectMethod::Closest;
                if (method != "closest" && method != "normal" && method != "direction")
                    throw CommandError("shrinkwrap: method must be closest, normal or direction");
                if (a.has("direction"))
                {
                    json d = a.flags["direction"];
                    glm::dvec3 world(d[0].get<double>(), d[1].get<double>(), d[2].get<double>());
                    po.direction = glm::dvec3(glm::inverse(worldOf(n)) * glm::dvec4(world, 0.0));
                }
                po.maxDistance = a.get<double>("maxDistance");
                po.active = selectedPointMask(n.id(), m);
                projectMesh(m, targetMesh, bvh, po);
                if (int it = std::clamp(a.get<int>("iterations"), 0, 1000); it > 0)
                {
                    RelaxOptions ro;
                    ro.iterations = it;
                    ro.pinBoundary = false;
                    ro.active = po.active;
                    relaxMesh(m, &bvh, ro);
                }
                if (double offset = a.get<double>("offset"); offset != 0.0)
                {
                    ProjectOptions off;
                    off.offset = offset;
                    off.active = po.active;
                    projectMesh(m, targetMesh, bvh, off);
                }
                g.setValue(base, MeshPtr(std::make_shared<geo::Mesh>(std::move(m))));
            }
            return nullptr;
        },
    });

    ops::registerCommand({
        .name = "retopoDrawAddFace",
        .doc = "Retopo Draw: add a face through world points, reusing existing points within weld distance (and its mirror when "
               "the mesh has symmetry). faces= adds several in one step, skipping any that already exist or would make a "
               "non-manifold edge. Creates the mesh when create=True. Returns the mesh name.",
        .flags = {nodeFlag({"mesh", "", T::String, nullptr, "Retopo mesh."}, "mesh"),
                  {"points", "", T::List, nullptr, "3 or 4 world [x, y, z], in order around the face."},
                  {"faces", "", T::List, nullptr, "Several faces, each a list of 3 or 4 world [x, y, z]."},
                  {"weld", "", T::Float, 0.01, "Reuse points closer than this, cm.", {}, {}, 0.0},
                  nodeFlag({"reference", "", T::String, nullptr, "Reference mesh, connected so Retopo Draw resumes on this pair later."}, "mesh"),
                  {"create", "", T::Bool, false, "Create the mesh if it doesn't exist (taking the reference's symmetry)."}},
        .run = [](const Args& a) -> json {
            Graph& g = Graph::current();
            Node& n = retopoDrawTarget(a, "retopoDrawAddFace", a.get<bool>("create"));
            const bool many = a.flags.contains("faces") && !a.flags["faces"].is_null();
            std::vector<std::vector<glm::dvec3>> worldFaces;
            if (many)
                for (const json& face : a.flags["faces"])
                    worldFaces.push_back(vecList(face, "retopoDrawAddFace"));
            else
                worldFaces.push_back(vecList(a.flags.value("points", json::array()), "retopoDrawAddFace"));
            if (worldFaces.empty())
                throw CommandError("retopoDrawAddFace: give points= or faces=");
            for (const std::vector<glm::dvec3>& world : worldFaces)
                if (world.size() < 3 || world.size() > 4)
                    throw CommandError("retopoDrawAddFace: give 3 or 4 points per face");
            PlugRef base = scene::modifiers::editPlug(g, n.id());
            geo::Mesh m = baseMesh(base);
            glm::dmat4 toLocal = glm::inverse(worldOf(n));
            double weld = std::max(0.0, a.get<double>("weld"));
            const std::optional<geo::SymmetrySpec> sym = scene::symmetrySpec(n);
            double planeTol = std::max(weld, symmetryTolerance(m));
            auto build = [&](const std::vector<glm::dvec3>& ps) {
                std::vector<Index> ids;
                for (const glm::dvec3& p : ps)
                    ids.push_back(pointAt(m, p, weld));
                return addOrientedFace(m, ids);
            };
            int added = 0;
            for (const std::vector<glm::dvec3>& world : worldFaces)
            {
                std::vector<glm::dvec3> local;
                for (const glm::dvec3& p : world)
                    local.push_back(glm::dvec3(toLocal * glm::dvec4(p, 1.0)));
                if (sym)
                    for (glm::dvec3& p : local)
                        p = sym->snap(p, planeTol);
                Index f = build(local);
                // Every image of the face; a reflected one runs the other way round to keep facing out.
                for (int k = 1; sym && k < sym->order(); ++k)
                {
                    std::vector<glm::dvec3> image;
                    for (const glm::dvec3& p : local)
                        image.push_back(sym->apply(k, p));
                    if (sym->reflects(k))
                        std::reverse(image.begin(), image.end());
                    build(image);
                }
                added += f != geo::kInvalid;
            }
            if (added == 0)
                throw CommandError(many ? "retopoDrawAddFace: those faces already exist or would make non-manifold edges"
                                        : "retopoDrawAddFace: that face already exists or would make a non-manifold edge");
            m.removeAllLoose();
            m.compact();
            g.setValue(base, MeshPtr(std::make_shared<geo::Mesh>(std::move(m))));
            return n.path();
        },
    });

    ops::registerCommand({
        .name = "retopoDrawSetDots",
        .doc = "Retopo Draw: replace the retopo mesh's dots (the loose points a fill turns into a face) with world points. "
               "Creates the mesh when create=True. Returns the mesh name.",
        .flags = {nodeFlag({"mesh", "", T::String, nullptr, "Retopo mesh."}, "mesh"),
                  {"dots", "", T::List, json::array(), "World [x, y, z] per dot."},
                  nodeFlag({"reference", "", T::String, nullptr, "Reference mesh, connected so Retopo Draw resumes on this pair later."}, "mesh"),
                  {"create", "", T::Bool, false, "Create the mesh if it doesn't exist (taking the reference's symmetry)."}},
        .run = [](const Args& a) -> json {
            Graph& g = Graph::current();
            Node& n = retopoDrawTarget(a, "retopoDrawSetDots", a.get<bool>("create"));
            std::vector<glm::dvec3> world = vecList(a.flags["dots"], "retopoDrawSetDots");
            g.evaluate();
            glm::dmat4 toLocal = glm::inverse(worldOf(n));
            json local = json::array();
            for (const glm::dvec3& p : world)
            {
                glm::dvec3 l(toLocal * glm::dvec4(p, 1.0));
                local.push_back({l.x, l.y, l.z});
            }
            std::string text = local.empty() ? std::string() : local.dump();
            if (n.as<std::string>(MeshNode::kRetopoDrawDots) != text)
                g.setValue({n.id(), MeshNode::kRetopoDrawDots, -1}, text);
            return n.path();
        },
    });

    ops::registerCommand({
        .name = "retopoDrawSetReference",
        .doc = "Retopo Draw: connect a different reference mesh to the retopo mesh, so drawing continues on that surface and "
               "resumes on it later. Returns the mesh name.",
        .flags = {nodeFlag({"mesh", "", T::String, nullptr, "Retopo mesh."}, "mesh"),
                  nodeFlag({"reference", "", T::String, nullptr, "The new reference mesh."}, "mesh"),
                  {"create", "", T::Bool, false, "Create the mesh if it doesn't exist (taking the reference's symmetry)."}},
        .run = [](const Args& a) -> json {
            if (!a.has("reference"))
                throw CommandError("retopoDrawSetReference: give reference=");
            return retopoDrawTarget(a, "retopoDrawSetReference", a.get<bool>("create", false)).path();
        },
    });

    ops::registerCommand({
        .name = "retopoConform",
        .doc = "Retopo Draw: move every point of the retopo mesh, borders included, to the closest point of its reference. "
               "area= limits it to the border points or to the rest. "
               "Symmetry is kept. points= limits it to those base mesh point ids. fit=True then slides points along the reference so the "
               "faces lie closer to it, and border=True matches the border to the reference's.",
        .flags = {nodeFlag({"mesh", "", T::String, nullptr, "Retopo mesh."}, "mesh"),
                  {"points", "", T::List, nullptr, "Point ids to move. Moves all when not given."},
                  {"maxDistance", "", T::Float, -1.0, "Leave points farther than this, cm. Negative is unlimited."},
                  {"area", "", T::String, "all", "Points to move: all, interior or border.", {"all", "interior", "border"}},
                  {"fit", "", T::Bool, false, "Slide points inside the mesh along the reference so the faces lie closer to it."},
                  {"border", "", T::Bool, false, "Move border points onto the reference's open borders, creases and corners where they are near."},
                  {"reach", "", T::Float, 0.5, "With fit or border: how far a point may slide, as a fraction of its edges' length.", {}, {}, 0.0, 2.0},
                  {"creaseAngle", "", T::Float, 40.0, "With border: reference edges folded at least this far count, degrees.", {}, {}, 0.0, 180.0}},
        .run = [](const Args& a) -> json {
            Graph& g = Graph::current();
            Node& n = retopoDrawTarget(a, "retopoConform", false);
            const ReferenceSurface* surface = referenceSurface(n);
            if (!surface)
                throw CommandError("retopoConform: " + n.path() + " has no reference");
            PlugRef base = scene::modifiers::editPlug(g, n.id());
            geo::Mesh m = baseMesh(base);
            ProjectOptions po;
            po.maxDistance = a.get<double>("maxDistance");
            if (a.has("points"))
                po.active = geo::makeMask(m.pointCapacity(), a.flags["points"].get<std::vector<Index>>());
            const std::string area = a.get<std::string>("area");
            const geo::Mesh start = m;
            auto leftOut = [&](Index p) { return area != "all" && start.pointValid(p) && start.isBoundaryPoint(p) != (area == "border"); };
            if (area != "all" && po.active.empty())
                po.active.assign(m.pointCapacity(), 1);
            for (Index p = 0; p < po.active.size(); ++p)
                if (leftOut(p))
                    po.active[p] = 0;
            // Matched before projecting, while the two sides still line up.
            std::optional<geo::SymmetryMap> map = scene::symmetryMapFor(n, m);
            projectMesh(m, surface->mesh, surface->bvh, po);
            if (a.get<bool>("border"))
                logBorderMatch(n, matchBorder(m, surface->mesh, {a.get<double>("reach"), a.get<double>("creaseAngle"), po.active}));
            if (a.get<bool>("fit"))
            {
                SurfaceFitOptions fo;
                fo.reach = a.get<double>("reach");
                fo.active = po.active;
                const SurfaceFit r = fitToSurface(m, surface->mesh, surface->bvh, fo);
                log::info("retopoConform {}: fit moved {} points, average gap to the reference {:.4g} to {:.4g} cm", n.path(), r.moved, r.gapBefore,
                          r.gapAfter);
            }
            if (map)
                map->symmetrizeWedge(m, 0);
            // Symmetrizing evens out the whole mesh, left-out points too.
            for (Index p = 0; p < m.pointCapacity(); ++p)
                if (leftOut(p))
                    m.setPosition(p, start.position(p));
            g.setValue(base, MeshPtr(std::make_shared<geo::Mesh>(std::move(m))));
            return nullptr;
        },
    });

    ops::registerCommand({
        .name = "retopoDrawDelete",
        .doc = "Retopo Draw: delete faces and points (base mesh ids) of the retopo mesh, or dissolve edges, mirrored with symmetry.",
        .flags = {nodeFlag({"mesh", "", T::String, nullptr, "Retopo mesh."}, "mesh"),
                  {"faces", "", T::List, json::array(), "Face ids."},
                  {"points", "", T::List, json::array(), "Point ids."},
                  {"edges", "", T::List, json::array(), "Ids of edges to dissolve, joining the faces on either side. Border edges stay."},
                  {"loopEdge", "", T::Int, -1, "Dissolve the whole edge loop through this edge.", {}, {}, -1.0}},
        .run = [](const Args& a) -> json {
            Graph& g = Graph::current();
            Node& n = retopoDrawTarget(a, "retopoDrawDelete", false);
            PlugRef base = scene::modifiers::editPlug(g, n.id());
            geo::Mesh m = baseMesh(base);
            std::optional<geo::SymmetryMap> map;
            if (auto spec = scene::symmetrySpec(n))
                map = geo::SymmetryMap::buildFor(m, *spec, symmetryTolerance(m));
            std::vector<Index> faces = a.flags["faces"].get<std::vector<Index>>();
            std::vector<Index> points = a.flags["points"].get<std::vector<Index>>();
            std::vector<Index> dissolve = a.flags["edges"].get<std::vector<Index>>();
            if (const int loopEdge = a.get<int>("loopEdge"); loopEdge >= 0)
                std::ranges::copy(geo::edgeLoop(m, Index(loopEdge)), std::back_inserter(dissolve));
            std::erase_if(dissolve, [&](Index e) { return !m.edgeValid(e); });
            if (map)
                dissolve = map->expandEdges(m, dissolve);
            // Dissolving a border edge joins nothing but would still clean its points off the outline.
            std::erase_if(dissolve, [&](Index e) { return m.isBoundaryEdge(e); });
            if (!dissolve.empty() && geo::dissolveEdges(m, dissolve, true).empty())
                log::warn("retopoDrawDelete: couldn't dissolve those edges. An edge there has more than two faces, which Mesh > Repair "
                          "Mesh fixes");
            geo::deleteFaces(m, faces, map ? &*map : nullptr);
            geo::deletePoints(m, points, map ? &*map : nullptr);
            m.compact();
            g.setValue(base, MeshPtr(std::make_shared<geo::Mesh>(std::move(m))));
            scene::components::clear();
            return nullptr;
        },
    });

    ops::registerCommand({
        .name = "retopoDrawMove",
        .doc = "Retopo Draw: move points (base mesh ids) to world positions. Mirror partners follow with symmetry.",
        .flags = {nodeFlag({"mesh", "", T::String, nullptr, "Retopo mesh."}, "mesh"),
                  {"points", "", T::List, json::array(),
                   "Point ids. With symmetry, a point that is an earlier listed point's mirror image follows that point."},
                  {"positions", "", T::List, json::array(), "World [x, y, z] per point."},
                  {"weld", "", T::Float, 0.0, "Merge a moved point into another point closer than this, cm.", {}, {}, 0.0}},
        .run = [](const Args& a) -> json {
            Graph& g = Graph::current();
            Node& n = retopoDrawTarget(a, "retopoDrawMove", false);
            std::vector<Index> points = a.flags["points"].get<std::vector<Index>>();
            std::vector<glm::dvec3> world = vecList(a.flags["positions"], "retopoDrawMove");
            if (points.size() != world.size())
                throw CommandError("retopoDrawMove: points and positions differ in length");
            PlugRef base = scene::modifiers::editPlug(g, n.id());
            geo::Mesh m = baseMesh(base);
            std::optional<geo::SymmetryMap> map;
            if (auto spec = scene::symmetrySpec(n))
                map = geo::SymmetryMap::buildFor(m, *spec, symmetryTolerance(m));
            glm::dmat4 toLocal = glm::inverse(worldOf(n));
            std::vector<uint8_t> placed(m.pointCapacity(), 0);
            for (size_t i = 0; i < points.size(); ++i)
            {
                Index p = points[i];
                // Already placed as an earlier point's mirror image: the earlier point wins, so a loop crossing the plane stays symmetric.
                if (!m.pointValid(p) || placed[p])
                    continue;
                glm::dvec3 at(toLocal * glm::dvec4(world[i], 1.0));
                if (map)
                    at = map->constrain(p, at);
                // Within weld reach of its own mirror image, a point meets it on the plane.
                const double weldAt = a.get<double>("weld");
                for (int k = 1; map && weldAt > 0.0 && k < map->order(); ++k)
                    if (Index q = map->image(k, p); q != geo::kInvalid && q != p && glm::length(map->transform(k, at) - at) <= 2.0 * weldAt)
                        at = (at + map->transform(k, at)) * 0.5;
                m.setPosition(p, at);
                placed[p] = 1;
                for (int k = 1; map && k < map->order(); ++k)
                    if (Index q = map->image(k, p); q != geo::kInvalid && q != p)
                    {
                        m.setPosition(q, map->transform(k, at));
                        placed[q] = 1;
                    }
            }
            if (double weld = a.get<double>("weld"); weld > 0.0)
            {
                // Dropping a point onto another merges them, like Retopo Draw's auto-weld.
                std::vector<Index> target(m.pointCapacity(), geo::kInvalid);
                std::vector<uint8_t> taken(m.pointCapacity(), 0);
                bool any = false;
                // Every placed point, so the mirrored side welds too. One already merged into stays, or welds would chain.
                for (Index p = 0; p < m.pointCapacity(); ++p)
                {
                    if (!placed[p] || !m.pointValid(p) || taken[p])
                        continue;
                    for (Index q = 0; q < m.pointCapacity(); ++q)
                        if (q != p && m.pointValid(q) && target[q] == geo::kInvalid && glm::length(m.position(q) - m.position(p)) <= weld)
                        {
                            target[p] = q;
                            taken[q] = 1;
                            any = true;
                            break;
                        }
                }
                if (any)
                {
                    geo::weldPoints(m, target);
                    m.compact();
                }
            }
            g.setValue(base, MeshPtr(std::make_shared<geo::Mesh>(std::move(m))));
            return nullptr;
        },
    });

    ops::registerCommand({
        .name = "retopoDrawInsertLoop",
        .doc = "Retopo Draw: insert an edge loop across the ring through an edge (base mesh id), mirrored with symmetry. The new "
               "points are put on the reference surface.",
        .flags = {nodeFlag({"mesh", "", T::String, nullptr, "Retopo mesh."}, "mesh"),
                  {"edge", "", T::Int, nullptr, "An edge the loop crosses.", {}, {}, 0.0},
                  {"fraction", "", T::Float, 0.5, "Where along the ring edges, 0 to 1.", {}, {}, 0.01, 0.99}},
        .run = [](const Args& a) -> json {
            Graph& g = Graph::current();
            Node& n = retopoDrawTarget(a, "retopoDrawInsertLoop", false);
            if (!a.has("edge"))
                throw CommandError("retopoDrawInsertLoop: give edge=");
            PlugRef base = scene::modifiers::editPlug(g, n.id());
            geo::Mesh m = baseMesh(base);
            Index e = Index(a.get<int>("edge"));
            if (!m.edgeValid(e))
                throw CommandError("retopoDrawInsertLoop: no such edge");
            // Each image ring not already crossed, and where its fraction runs from: the image of the start point.
            std::vector<std::pair<Index, glm::dvec3>> images;
            std::vector<Index> covered = geo::edgeRing(m, e);
            if (auto spec = scene::symmetrySpec(n))
            {
                geo::SymmetryMap map = geo::SymmetryMap::buildFor(m, *spec, symmetryTolerance(m));
                for (int k = 1; k < map.order(); ++k)
                    if (Index me = map.imageEdge(m, k, e); me != geo::kInvalid && std::find(covered.begin(), covered.end(), me) == covered.end())
                    {
                        images.push_back({me, map.transform(k, m.position(m.edgePoint(e, 0)))});
                        std::ranges::copy(geo::edgeRing(m, me), std::back_inserter(covered));
                    }
            }
            double fraction = std::clamp(a.get<double>("fraction"), 0.01, 0.99);
            geo::EdgeLoopOptions lo;
            lo.fraction = fraction;
            std::vector<Index> loop = geo::insertEdgeLoop(m, e, lo);
            for (auto& [me, start] : images)
                if (m.edgeValid(me))
                {
                    bool same = glm::length(m.position(m.edgePoint(me, 0)) - start) < 1e-6 * (1.0 + glm::length(start));
                    lo.fraction = same ? fraction : 1.0 - fraction;
                    std::ranges::copy(geo::insertEdgeLoop(m, me, lo), std::back_inserter(loop));
                }
            // A point part way along a straight edge sits under a curved reference, where the tool hides it.
            if (const ReferenceSurface* surface = referenceSurface(n))
            {
                std::optional<geo::SymmetryMap> map;
                if (auto spec = scene::symmetrySpec(n))
                    map = geo::SymmetryMap::buildFor(m, *spec, symmetryTolerance(m));
                std::vector<uint8_t> placed(m.pointCapacity(), 0);
                for (Index p : geo::pointsOfEdges(m, loop))
                {
                    geo::BvhClosest c;
                    if (placed[p] || !surface->bvh.closestPoint(m.position(p), c))
                        continue;
                    // Mirror images follow the first of them snapped, so the loop stays symmetric on a lopsided reference.
                    const glm::dvec3 at = map ? map->constrain(p, c.point) : c.point;
                    m.setPosition(p, at);
                    for (int k = 1; map && k < map->order(); ++k)
                        if (Index q = map->image(k, p); q != geo::kInvalid && q != p)
                        {
                            m.setPosition(q, map->transform(k, at));
                            placed[q] = 1;
                        }
                }
            }
            m.compact();
            g.setValue(base, MeshPtr(std::make_shared<geo::Mesh>(std::move(m))));
            return nullptr;
        },
    });

    registerTopologyCommands();
}

scene::NodeId retopoDrawReference(const scene::Graph& g, scene::NodeId retopo)
{
    Node* n = g.node(retopo);
    if (!n || !n->type().isA("mesh"))
        return scene::kNoNode;
    auto src = g.source({retopo, MeshNode::kRetopoDrawReference, -1});
    Node* ref = src ? g.node(src->node) : nullptr;
    return ref && ref->type().isA("mesh") ? ref->id() : scene::kNoNode;
}

std::vector<glm::dvec3> retopoDrawDots(const scene::Node& retopo)
{
    std::vector<glm::dvec3> out;
    const std::string& text = retopo.as<std::string>(MeshNode::kRetopoDrawDots);
    if (text.empty())
        return out;
    json list = json::parse(text, nullptr, false);
    if (!list.is_array())
        return out;
    glm::dmat4 world = worldOf(retopo);
    for (const json& v : list)
        if (v.is_array() && v.size() == 3 && v[0].is_number() && v[1].is_number() && v[2].is_number())
            out.emplace_back(world * glm::dvec4(v[0].get<double>(), v[1].get<double>(), v[2].get<double>(), 1.0));
    return out;
}

std::optional<RetopoDrawTargets> resolveRetopoDraw(const scene::Graph& g, const std::vector<scene::NodeId>& selection)
{
    std::vector<Node*> meshes;
    for (scene::NodeId id : selection)
        if (Node* n = g.node(id); n && n->type().isA("mesh"))
            meshes.push_back(n);
    if (meshes.empty())
        return std::nullopt;
    for (Node* n : meshes)
        if (scene::NodeId ref = retopoDrawReference(g, n->id()); ref != scene::kNoNode)
            return RetopoDrawTargets{ref, n->path()};
    Node* ref = meshes[0];
    if (meshes.size() > 1)
        return RetopoDrawTargets{ref->id(), meshes[1]->path()};
    for (scene::NodeId id : g.nodes())
        if (retopoDrawReference(g, id) == ref->id())
            return RetopoDrawTargets{ref->id(), g.node(id)->path()};
    // A lone "<name>_retopo" whose source mesh exists was drawn before the pair was connected: resume on it.
    const std::string suffix = "_retopo";
    const std::string& name = ref->name();
    if (name.size() > suffix.size() && name.ends_with(suffix))
    {
        std::vector<scene::NodeId> found = g.findAll(name.substr(0, name.size() - suffix.size()));
        if (found.size() == 1 && g.node(found[0])->type().isA("mesh"))
            return RetopoDrawTargets{found[0], ref->path()};
    }
    return RetopoDrawTargets{ref->id(), name + suffix};
}
} // namespace lila::retopo
