#include "seq/AlembicImport.h"
#include "seq/Alembic.h"
#include "seq/MeshSequence.h"

#include "core/Log.h"
#include "core/Profile.h"
#include "core/Progress.h"
#include "fbx/FbxAxes.h"
#include "fbx/ImportCommon.h"
#include "core/Paths.h"
#include "gn/Geometry.h"
#include "io/FileTranslators.h"
#include "ops/Command.h"
#include "scene/Anim.h"
#include "scene/Graph.h"
#include "scene/MeshCache.h"
#include "scene/MeshNodes.h"
#include "scene/Transform.h"

#include <algorithm>
#include <array>
#include <format>
#include <set>
#include <stdexcept>

namespace lila::seq
{
namespace
{
struct Imported
{
    std::vector<scene::NodeId> nodes;
    std::vector<scene::NodeId> caches;
    std::vector<std::string> warnings;
    double start = 1e300, end = -1e300;
};

/** A cache's points through toScene. */
std::shared_ptr<scene::MeshCacheSamples> samplesOf(const abc::MeshCache& c, const glm::dmat4& toScene)
{
    auto samples = std::make_shared<scene::MeshCacheSamples>();
    std::vector<glm::dvec3> pts;
    for (size_t k = 0; k < c.points.size(); ++k)
    {
        pts = c.points[k];
        for (glm::dvec3& p : pts)
            p = glm::dvec3(toScene * glm::dvec4(p, 1.0));
        samples->add(c.times[k], pts);
    }
    return samples;
}

/** A mesh per PolyMesh at its first sample, and a meshCache playing the rest when its topology holds. */
Imported build(scene::Graph& g, std::vector<abc::MeshCache>& caches, const glm::dmat4& toScene, scene::NodeId parent)
{
    LILA_ZONE();

    Imported r;
    const scene::NodeType* meshType = scene::types::find("mesh");
    for (abc::MeshCache& c : caches)
    {
        if (c.rest.numFaces() == 0)
        {
            r.warnings.push_back(std::format("{}: no faces; skipped", c.path));
            continue;
        }
        gn::transformMesh(c.rest, toScene);
        scene::Node* n = g.createNode(*meshType, c.name.empty() ? std::string("mesh") : c.name, parent, true);
        g.setValue({n->id(), scene::MeshNode::kInMesh, -1}, scene::MeshPtr(std::make_shared<geo::Mesh>(std::move(c.rest))));
        r.nodes.push_back(n->id());
        if (c.topologyChanges)
            r.warnings.push_back(std::format("{}: the topology changes over time, so it was imported at its first sample", c.path));
        if (c.points.size() < 2)
            continue;
        auto samples = samplesOf(c, toScene);
        r.start = std::min(r.start, samples->times.front());
        r.end = std::max(r.end, samples->times.back());
        r.caches.push_back(scene::meshCache::create(g, n->id(), std::move(samples)));
    }
    return r;
}

json names(scene::Graph& g, const std::vector<scene::NodeId>& ids)
{
    json out = json::array();
    for (scene::NodeId id : ids)
        out.push_back(g.node(id)->name());
    return out;
}

/** Puts an Xform's channels, pivots and animation on a node. */
void setTransform(scene::Graph& g, scene::NodeId id, const abc::SceneObject& o, const glm::dmat3& basis, double scale,
                  std::vector<std::string>& warnings)
{
    using scene::Transform;
    namespace anim = scene::anim;
    const fbx::AxisMap axes = fbx::axisMap(basis);
    const glm::dmat4 toScene(basis * scale), toFile = glm::inverse(toScene);
    const auto order = axes.order(scene::RotateOrder(o.rotateOrder));
    auto place = [&](const glm::dvec3& v) { return axes.translate(v) * scale; };
    const glm::dvec3 rp = place(o.rotatePivot), rpt = place(o.rotatePivotTranslate), sp = place(o.scalePivot), spt = place(o.scalePivotTranslate);

    std::array<anim::Curve, 3> t, r, s;
    anim::RotationCurve rc;
    rc.interp = anim::RotInterp::Slerp;
    rc.order = order;
    glm::dvec3 ref(0.0);
    bool sheared = false;
    for (size_t k = 0; k < o.matrices.size(); ++k)
    {
        const glm::dmat4 local = toScene * o.matrices[k] * toFile;
        if (!o.angles.empty())
            ref = axes.rotate(o.angles[k]);
        fbx::Trs trs = fbx::decomposeWith(local, glm::dmat3(1.0), order, ref);
        sheared |= trs.sheared;
        ref = trs.r;
        // The translate that puts the matrix's origin where it is once the pivots have had their say.
        const glm::dmat3 R(scene::eulerToMatrix(trs.r, order));
        const glm::dvec3 offset = rpt + rp + R * (-rp + spt + sp - trs.s * sp);
        const glm::dvec3 translate = glm::dvec3(local[3]) - offset;
        for (int a = 0; a < 3; ++a)
        {
            anim::Key key;
            key.time = o.times[k];
            key.in = key.out = anim::Tangent::Linear;
            key.value = translate[a];
            t[size_t(a)].keys.push_back(key);
            key.value = trs.r[a];
            r[size_t(a)].keys.push_back(key);
            key.value = trs.s[a];
            s[size_t(a)].keys.push_back(key);
        }
        anim::RotKey key = rc.makeKey(o.times[k], trs.r);
        key.in = key.out = anim::Tangent::Linear;
        rc.keys.push_back(key);
    }
    if (sheared)
        warnings.push_back(std::format("{}: the transform is sheared, which was left out", o.path));

    auto first = [](const std::array<anim::Curve, 3>& c) { return glm::dvec3(c[0].keys[0].value, c[1].keys[0].value, c[2].keys[0].value); };
    g.setValue({id, Transform::kRotateOrder, -1}, int64_t(order));
    g.setValue({id, Transform::kRotatePivot, -1}, rp);
    g.setValue({id, Transform::kRotatePivotTranslate, -1}, rpt);
    g.setValue({id, Transform::kScalePivot, -1}, sp);
    g.setValue({id, Transform::kScalePivotTranslate, -1}, spt);
    g.setValue({id, Transform::kTranslate, -1}, first(t));
    g.setValue({id, Transform::kRotate, -1}, first(r));
    g.setValue({id, Transform::kScale, -1}, first(s));

    static constexpr const char* kAxis[3] = {"X", "Y", "Z"};
    auto moves = [](const anim::Curve& c) {
        return std::ranges::any_of(c.keys, [&](const anim::Key& k) { return std::abs(k.value - c.keys[0].value) > 1e-6; });
    };
    const std::string base = g.node(id)->name();
    for (int a = 0; a < 3; ++a)
    {
        if (moves(t[size_t(a)]))
            fbx::connectCurve(g, {id, Transform::kTranslate, a}, "animCurveTL", t[size_t(a)], base + "_translate" + kAxis[a]);
        if (moves(s[size_t(a)]))
            fbx::connectCurve(g, {id, Transform::kScale, a}, "animCurveTU", s[size_t(a)], base + "_scale" + kAxis[a]);
    }
    if (std::ranges::none_of(r, moves))
        return;
    if (anim::keysAsRotation(g, {id, Transform::kRotate, -1}))
        fbx::connectRotationCurve(g, id, rc);
    else
        for (int a = 0; a < 3; ++a)
            fbx::connectCurve(g, {id, Transform::kRotate, a}, "animCurveTA", r[size_t(a)], base + "_rotate" + kAxis[a]);
}

/** A PolyMesh's shape on a mesh node, with a meshCache when its points move. */
void setMesh(scene::Graph& g, scene::NodeId id, abc::MeshCache& c, const glm::dmat4& toScene, std::vector<std::string>& warnings)
{
    if (c.topologyChanges)
        warnings.push_back(std::format("{}: the topology changes over time, so it was read at its first sample", c.path));
    const bool moves = std::ranges::any_of(c.points, [&](const auto& pts) { return pts != c.points.front(); });
    gn::transformMesh(c.rest, toScene);
    g.setValue({id, scene::MeshNode::kInMesh, -1}, scene::MeshPtr(std::make_shared<geo::Mesh>(std::move(c.rest))));
    if (moves)
        scene::meshCache::create(g, id, samplesOf(c, toScene));
}
} // namespace

AlembicScene importAlembicScene(scene::Graph& g, const std::filesystem::path& path, const std::optional<glm::dmat3>& fileToScene)
{
    LILA_ZONE();

    abc::Scene file;
    std::string err;
    progress::runOnWorker([&] { file = abc::readScene(path, &err); });
    if (!err.empty())
        throw std::runtime_error(err);
    if (std::ranges::none_of(file.objects, [](const abc::SceneObject& o) { return o.mesh.has_value(); }))
        throw std::runtime_error("the file has no PolyMeshes");

    const glm::dmat3 basis = fileToScene ? *fileToScene : glm::transpose(fileBasis(file.profile.empty() ? "ue6" : file.profile));
    const double scale = 1.0 / file.scale;
    const glm::dmat4 toScene(basis * scale);

    AlembicScene r;
    for (const auto& [schema, count] : file.skipped)
        r.warnings.push_back(std::format("{} {} object(s) not read", count, schema));

    const std::vector<scene::NodeId> had = g.nodes();
    const std::set<scene::NodeId> before(had.begin(), had.end());

    // The one PolyMesh of an Xform shares its node.
    std::vector<int> meshes(file.objects.size(), 0);
    for (const abc::SceneObject& o : file.objects)
        if (o.mesh && o.parent >= 0)
            ++meshes[size_t(o.parent)];
    std::vector<scene::NodeId> nodes(file.objects.size(), scene::kNoNode);
    for (size_t i = 0; i < file.objects.size(); ++i)
    {
        abc::SceneObject& o = file.objects[i];
        const scene::NodeId parent = o.parent >= 0 ? nodes[size_t(o.parent)] : scene::kNoNode;
        if (o.mesh && o.parent >= 0 && meshes[size_t(o.parent)] == 1)
            nodes[i] = parent;
        else
        {
            const bool isMesh = o.mesh.has_value() || meshes[i] == 1;
            nodes[i] = g.createNode(*scene::types::find(isMesh ? "mesh" : "transform"), fbx::safeName(o.name, "node"), parent, false)->id();
        }
        if (!o.matrices.empty())
            setTransform(g, nodes[i], o, basis, scale, r.warnings);
        if (o.mesh)
            setMesh(g, nodes[i], *o.mesh, toScene, r.warnings);
        if (o.hidden)
            g.setValue({nodes[i], scene::Transform::kVisibility, -1}, false);
        std::string dag = o.path;
        std::ranges::replace(dag, '/', '|');
        r.paths.emplace_back(std::move(dag), nodes[i]);
    }
    for (scene::NodeId id : g.nodes())
        if (!before.contains(id))
            r.nodes.push_back(id);
    return r;
}

void registerAlembicImport()
{
    using T = ArgType;
    ops::registerCommand({
        .name = "importAlembic",
        .doc = "Import an Alembic (.abc) file's PolyMeshes as meshes, each placed through its transforms at its first sample. A "
               "mesh whose points move over time gets a meshCache deformer playing every sample (interpolated between them). One "
               "whose topology changes keeps its first sample. Returns the new mesh names, or with report=True a dict of nodes, "
               "meshCaches, start, end and warnings.",
        .positionalDoc = "path",
        .flags = {{"profile", "ax", T::String, "ue5",
                   "Axis profile the file was written in, as exportAlembic's: ue5, ue6 or generic (the scene's axes).", {"ue5", "ue6", "generic"}},
                  {"scale", "sc", T::Float, 1.0, "Multiplies every length (10 undoes an export at 0.1)."},
                  nodeFlag({"parent", "p", T::String, nullptr, "Parent the new meshes under this node."}, "transform"),
                  {"setPlayback", "", T::Bool, true, "Set the playback range to the caches' samples."},
                  {"report", "", T::Bool, false, "Return the import report instead of just the names."},
                  {"select", "", T::Bool, true, "Select the new meshes."}},
        .run = [](const Args& a) -> json {
            if (a.positional.empty() || !a.positional[0].is_string())
                throw CommandError("importAlembic: path required");
            const std::string path = a.positional[0].get<std::string>();
            const std::string profile = a.get<std::string>("profile", "ue5");
            if (profile != "ue5" && profile != "ue6" && profile != "generic")
                throw CommandError("importAlembic: profile must be ue5, ue6 or generic");
            const double scale = a.get<double>("scale", 1.0);
            if (!(scale > 0.0))
                throw CommandError("importAlembic: scale must be positive");
            scene::Graph& g = scene::Graph::current();
            scene::NodeId parent = scene::kNoNode;
            if (a.has("parent"))
            {
                scene::Node* p = g.find(a.get<std::string>("parent"));
                if (!p)
                    throw CommandError("importAlembic: no node named " + a.get<std::string>("parent"));
                parent = p->id();
            }

            std::vector<abc::MeshCache> caches;
            std::string err;
            {
                progress::Scope scope("Importing " + path + "...");
                progress::runOnWorker([&] { caches = abc::readCaches(paths::fromUtf8(path), &err); });
            }
            if (!err.empty())
                throw CommandError("importAlembic: " + path + ": " + err);
            if (caches.empty())
                throw CommandError("importAlembic: " + path + " has no PolyMeshes");

            const glm::dmat4 toScene = glm::dmat4(glm::dmat3(scale) * glm::transpose(fileBasis(profile)));
            Imported r = build(g, caches, toScene, parent);
            for (const std::string& w : r.warnings)
                log::warn("importAlembic: {}", w);
            if (a.get<bool>("setPlayback", true) && r.end > r.start)
                fbx::setPlayback(scene::anim::playback().fps, r.start, r.end);
            if (a.get<bool>("select", true))
                g.select(r.nodes);
            if (!a.get<bool>("report", false))
                return names(g, r.nodes);
            return {{"nodes", names(g, r.nodes)},
                    {"meshCaches", names(g, r.caches)},
                    {"start", r.end >= r.start ? json(r.start) : json(nullptr)},
                    {"end", r.end >= r.start ? json(r.end) : json(nullptr)},
                    {"warnings", r.warnings}};
        },
    });

    if (!io::translators::find("abc"))
        io::translators::add({.id = "abc",
                              .label = "Alembic",
                              .doc = "Alembic caches: PolyMeshes come in as meshes, animated points as a meshCache deformer.",
                              .extensions = {".abc"},
                              .import = {.command = "importAlembic"},
                              .readInto = [](scene::Graph& g, const std::filesystem::path& path, std::vector<std::string>& warnings) {
                                  AlembicScene r = importAlembicScene(g, path);
                                  warnings.insert(warnings.end(), r.warnings.begin(), r.warnings.end());
                              }});
}
} // namespace lila::seq
