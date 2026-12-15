#include "ops/Command.h"
#include "core/Log.h"
#include "core/Profile.h"
#include "core/Workspace.h"
#include "link/UnrealLink.h"
#include "scene/Anim.h"
#include "scene/Graph.h"
#include "scene/Rig.h"
#include "scene/Skin.h"
#include "scene/Take.h"
#include "scene/MeshCache.h"
#include "scene/MeshNodes.h"
#include "scene/Transform.h"
#include "nedo/Deformable.h"

#include <algorithm>
#include <cmath>

namespace lila::link
{
namespace
{
using scene::Graph;
using scene::NodeId;

fs::path resolveFolder(const std::string& s)
{
    fs::path p(s);
    if (p.is_relative())
        p = (Workspace::get().isOpen() ? Workspace::get().root() : fs::current_path()) / p;
    return p.lexically_normal();
}

/** Synchronous importAsset; returns the asset of the given class (a skeletal import also makes a skeleton and a physics
 *  asset, in no set order), or the first one when no class is given. */
std::string importInto(RpcClient& client, const fs::path& file, json mapping, json& log, const std::string& wantClass = {})
{
    RpcResult r = client.call("importAsset", importParams(file, mapping), importCallOptions());
    if (!r.ok)
        throw CommandError("exportMLDeformer: importing " + file.filename().string() + " failed: " + r.error);
    const json errors = r.result.value("errors", json::array());
    if (!errors.empty())
        throw CommandError("exportMLDeformer: importing " + file.filename().string() + ": " + errors.dump());
    for (const json& w : r.result.value("warnings", json::array()))
        log.push_back(w);
    const json assets = r.result.value("assets", json::array());
    if (assets.empty() || !assets[0].is_string())
        throw CommandError("exportMLDeformer: Unreal imported nothing from " + file.filename().string());
    if (!wantClass.empty())
        for (const json& asset : assets)
            if (asset.is_string())
                if (RpcResult info = client.call("assetInfo", {{"path", asset}}); info.ok && info.result.value("class", std::string()) == wantClass)
                    return asset.get<std::string>();
    return assets[0].get<std::string>();
}
/**
 * A NeDO soft-body solve of the mesh over frames [start, end]: the mesh rides a lattice of tets whose core (deeper than
 * depth inside the surface) follows the skinning, while the rest settles under Neo-Hookean elasticity, so flesh keeps
 * its volume and bulges where joints fold. Each frame settles from the last. Baked as a meshCache on top of the stack.
 */
NodeId bakeSoftBodyPoses(Graph& g, NodeId mesh, int64_t start, int64_t end, double fps, double stiffness, double depthCm, int settle)
{
    if (!nedo::shipped())
        throw CommandError("exportMLDeformer: simulate='softBody' needs the NeDO weights (resources/models/nedo.lilanet)");
    auto worldPoints = [&](double frame) {
        g.setTime(frame / fps);
        g.evaluate();
        const scene::Node* n = g.node(mesh);
        const scene::MeshPtr& m = n->as<scene::MeshPtr>(scene::MeshNode::kOutMesh);
        const glm::dmat4& w = n->as<glm::dmat4>(scene::Transform::kWorldMatrix);
        std::vector<glm::vec3> pts(m ? m->pointCapacity() : 0);
        for (size_t i = 0; i < pts.size(); ++i)
            pts[i] = glm::vec3(glm::dvec3(w * glm::dvec4(m->position(geo::Index(i)), 1.0)) / 100.0);
        return pts;
    };
    const double saved = g.time();
    const std::vector<glm::vec3> rest = worldPoints(double(start));
    const scene::MeshPtr& m0 = g.node(mesh)->as<scene::MeshPtr>(scene::MeshNode::kOutMesh);
    std::vector<std::array<int, 3>> tris;
    for (geo::Index f = 0; f < m0->faceCapacity(); ++f)
    {
        if (!m0->faceValid(f))
            continue;
        const std::vector<geo::Index> c = m0->faceCorners(f);
        for (size_t k = 1; k + 1 < c.size(); ++k)
            tris.push_back({int(m0->cornerPoint(c[0])), int(m0->cornerPoint(c[k])), int(m0->cornerPoint(c[k + 1]))});
    }
    glm::vec3 lo(1e30f), hi(-1e30f);
    for (const glm::vec3& p : rest)
    {
        lo = glm::min(lo, p);
        hi = glm::max(hi, p);
    }
    const float cell = std::clamp(glm::length(hi - lo) / 40.f, 0.01f, 0.1f);
    const nedo::TetLattice lattice = nedo::TetLattice::fill(rest, tris, cell);
    if (lattice.tets.empty())
        throw CommandError("exportMLDeformer: the mesh encloses no volume for a soft-body solve");
    const nedo::DistanceGrid sdf = nedo::DistanceGrid::fromTriangles(rest, tris, cell * 0.5f, cell * 2.f);
    // Each lattice node follows the skinning through the mesh points nearest it at rest.
    constexpr int kNear = 4;
    std::vector<std::array<int, kNear>> near(lattice.points.size());
    std::vector<std::array<float, kNear>> weight(lattice.points.size());
    std::vector<int> core;
    for (size_t i = 0; i < lattice.points.size(); ++i)
    {
        std::vector<std::pair<float, int>> d;
        d.reserve(rest.size());
        for (size_t p = 0; p < rest.size(); ++p)
            d.push_back({glm::length(rest[p] - lattice.points[i]), int(p)});
        std::partial_sort(d.begin(), d.begin() + std::min<size_t>(kNear, d.size()), d.end());
        float sum = 0.f;
        for (int k = 0; k < kNear && k < int(d.size()); ++k)
        {
            near[i][size_t(k)] = d[size_t(k)].second;
            weight[i][size_t(k)] = 1.f / std::max(d[size_t(k)].first, 1e-5f);
            sum += weight[i][size_t(k)];
        }
        for (float& w : weight[i])
            w /= sum;
        if (sdf.sample(lattice.points[i]) < -float(depthCm / 100.0))
            core.push_back(int(i));
    }
    nedo::Material mat;
    mat.youngs = float(stiffness);
    mat.poisson = 0.45f;
    mat.density = 1000.f;
    mat.damping = 5e-3f;
    nedo::Settings set;
    set.gravity = glm::vec3(0.f);
    set.dt = float(1.0 / fps);
    nedo::Deformable body;
    std::string err;
    if (!body.reset(lattice.points, {}, lattice.tets, mat, set, &err))
        throw CommandError("exportMLDeformer: " + err);
    auto samples = std::make_shared<scene::MeshCacheSamples>();
    for (int64_t f = start; f <= end; ++f)
    {
        const std::vector<glm::vec3> posed = worldPoints(double(f));
        std::vector<nedo::Pin> pins;
        for (int i : core)
        {
            glm::vec3 t = lattice.points[size_t(i)];
            for (int k = 0; k < kNear; ++k)
                t += weight[size_t(i)][size_t(k)] * (posed[size_t(near[size_t(i)][size_t(k)])] - rest[size_t(near[size_t(i)][size_t(k)])]);
            pins.push_back({i, t});
        }
        body.setPins(pins);
        for (int k = 0; k < std::max(1, settle); ++k)
            body.step();
        const std::vector<glm::vec3> surface = lattice.embed(body.positions());
        const glm::dmat4 inv = glm::inverse(g.node(mesh)->as<glm::dmat4>(scene::Transform::kWorldMatrix));
        std::vector<glm::dvec3> local(surface.size());
        for (size_t i = 0; i < surface.size(); ++i)
            local[i] = glm::dvec3(inv * glm::dvec4(glm::dvec3(surface[i]) * 100.0, 1.0));
        samples->add(double(f) / fps, local);
    }
    g.setTime(saved);
    g.evaluate();
    return scene::meshCache::create(g, mesh, samples, "SoftBodyPoses");
}
} // namespace

void registerMlDeformerCommands()
{
    using T = ArgType;
    ops::registerCommand({
        .name = "exportMLDeformer",
        .doc = "Training data for an Unreal ML Deformer. It uses a range-of-motion take (or the given take). The skinned mesh is a skeletal "
               "FBX (its non-linear skinning fitted to linear weights), with the take as an animation FBX and the full deformer stack over it "
               "as an Alembic geometry cache. When connected to Unreal it imports all three and creates the ML Deformer asset on them. "
               "You start the training in the ML Deformer editor. Returns {files, take, frames, assets}.",
        .positionalDoc = "mesh",
        .flags = {{"take", "", T::String, nullptr, "Take to train on. By default a new range-of-motion take is made."},
                  {"poses", "", T::Int, 400, "Random range-of-motion poses (with sweep poses first when sweep is on).", {}, {}, 0.0},
                  {"angle", "", T::Float, 45.0, "Degrees each joint turns either way in the range of motion.", {}, {}, 0.0, 180.0},
                  {"sweep", "", T::Bool, true, "Range of motion starts with one joint, one axis at a time."},
                  {"seed", "", T::Int, 1, "Seed of the random poses."},
                  {"folder", "fo", T::String, nullptr, "Where the files go. Relative paths are under the workspace. Default the Unreal cache folder."},
                  {"contentPath", "cp", T::String, nullptr, "Unreal folder for the assets, like /Game/Characters/Hero/MLDeformer."},
                  {"send", "", T::Bool, true, "Import into the connected Unreal editor and create the ML Deformer asset."},
                  {"save", "", T::Bool, true, "Save the Unreal assets afterwards."},
                  {"simulate", "sim", T::String, "none",
                   "none trains on the deformer stack as it is. softBody adds a NeDO soft-body solve over the skinning per pose, so the "
                   "cache carries the volume and the bulges at folded joints (baked as a meshCache on the mesh).",
                   {"none", "softBody"}},
                  {"stiffness", "", T::Float, 2e4, "With softBody: the flesh's stiffness, Pa.", {}, {}, 100.0},
                  {"depth", "", T::Float, 2.0, "With softBody: how far under the surface the flesh follows the skinning exactly, cm.", {}, {}, 0.0},
                  {"settle", "", T::Int, 3, "With softBody: solver frames per pose.", {}, {}, 1.0, 100.0}},
        .undoable = true,
        .run = [](const Args& a) -> json {
            LILA_ZONE();

            Graph& g = Graph::current();
            auto objs = a.objects();
            if (objs.empty())
                throw CommandError("exportMLDeformer: give a skinned mesh");
            const NodeId skin = scene::skin::resolve(g, objs.back(), "exportMLDeformer");
            const NodeId mesh = scene::skin::meshOf(g, skin);
            const std::string name = g.node(mesh)->name();
            NodeId root = scene::kNoNode;
            for (const scene::skin::Influence& i : scene::skin::influences(g, skin))
                if (i.joint != scene::kNoNode && root == scene::kNoNode)
                {
                    root = i.joint;
                    while (g.parent(root) != scene::kNoNode && scene::rig::isJoint(*g.node(g.parent(root))))
                        root = g.parent(root);
                }
            if (root == scene::kNoNode)
                throw CommandError("exportMLDeformer: " + name + "'s skin has no joints");

            std::string take;
            int64_t start = 0, end = 0;
            const double fps = std::max(scene::anim::playback().fps, 1e-6);
            if (a.has("take"))
            {
                take = a.get<std::string>("take");
                NodeId t = scene::kNoNode;
                for (NodeId id : scene::anim::takes(g))
                    if (g.node(id)->name() == take)
                        t = id;
                if (t == scene::kNoNode)
                    throw CommandError("exportMLDeformer: no take named " + take);
                scene::anim::setActiveTake(g, t);
                start = int64_t(std::llround(g.node(t)->as<double>(scene::anim::TakeNode::kStart) * fps));
                end = int64_t(std::llround(g.node(t)->as<double>(scene::anim::TakeNode::kEnd) * fps));
            }
            else
            {
                json rom = ops::execute("rangeOfMotion", {{"args", {g.node(mesh)->path()}},
                                                          {"randomPoses", a.get<int>("poses")},
                                                          {"angle", a.get<double>("angle")},
                                                          {"sweep", a.get<bool>("sweep")},
                                                          {"seed", a.get<int>("seed")},
                                                          {"name", name + "_ROM"}});
                take = rom["take"].get<std::string>();
                start = rom["start"].get<int64_t>();
                end = rom["end"].get<int64_t>();
            }

            json simulated;
            if (a.get<std::string>("simulate") == "softBody")
            {
                const NodeId cache = bakeSoftBodyPoses(g, mesh, start, end, fps, a.get<double>("stiffness"), a.get<double>("depth"),
                                                       a.get<int>("settle"));
                simulated = g.node(cache)->name();
            }

            const fs::path folder = a.has("folder") ? resolveFolder(a.get<std::string>("folder")) : cacheDir() / "mldeformer" / name;
            fs::create_directories(folder);
            const fs::path meshFile = folder / (name + ".fbx"), animFile = folder / (name + "_" + take + ".fbx"),
                           cacheFile = folder / (name + "_" + take + ".abc");
            const std::string meshPath = g.node(mesh)->path(), rootPath = g.node(root)->path();
            ops::execute("exportFbx", {{"args", {meshFile.generic_string(), meshPath, rootPath}}, {"kind", "skeletal"}, {"animation", false}});
            ops::execute("exportFbx", {{"args", {animFile.generic_string(), rootPath}},
                                       {"kind", "animation"},
                                       {"start", double(start)},
                                       {"end", double(end)},
                                       {"take", take}});
            ops::execute("exportAlembic", {{"args", {meshPath}}, {"path", cacheFile.generic_string()}, {"start", double(start)}, {"end", double(end)}});

            json out = {{"files", {meshFile.generic_string(), animFile.generic_string(), cacheFile.generic_string()}},
                        {"take", take},
                        {"frames", end - start + 1},
                        {"assets", json::object()}};
            if (!simulated.is_null())
                out["simulated"] = simulated;
            if (!a.get<bool>("send"))
                return out;
            if (!Link::get().connected())
            {
                log::warn("exportMLDeformer: not connected to Unreal, so it only wrote the training files to {}", folder.generic_string());
                out["sent"] = false;
                return out;
            }
            std::shared_ptr<RpcClient> client = Link::get().client();
            if (!client)
                throw CommandError("exportMLDeformer: not connected to Unreal");
            const std::string cp = a.has("contentPath") ? a.get<std::string>("contentPath") : "/Game/MLDeformer/" + name;
            const bool save = a.get<bool>("save");
            json warnings = json::array();
            const std::string skel = importInto(*client, meshFile, {{"contentPath", cp + "/SK_" + name}, {"kind", "skeletal"}, {"save", save}}, warnings,
                                            "SkeletalMesh");
            RpcResult info = client->call("assetInfo", {{"path", skel}});
            const std::string skeleton = info.ok ? info.result.value("skeleton", std::string()) : std::string();
            json animMapping = {{"contentPath", cp + "/A_" + name + "_" + take}, {"kind", "animation"}, {"save", save}};
            if (!skeleton.empty())
                animMapping["skeleton"] = skeleton;
            const std::string anim = importInto(*client, animFile, animMapping, warnings);
            const std::string cache = importInto(*client, cacheFile, {{"contentPath", cp + "/GC_" + name + "_" + take}, {"kind", "geometryCache"}, {"save", save}},
                                                 warnings);
            RpcResult made = client->call("createMLDeformer",
                                          {{"path", cp + "/MLD_" + name}, {"skeletalMesh", skel}, {"animSequence", anim}, {"geometryCache", cache}, {"save", save}},
                                          60000);
            if (!made.ok)
                throw CommandError("exportMLDeformer: creating the ML Deformer failed: " + made.error);
            out["assets"] = {{"skeletalMesh", skel}, {"animSequence", anim}, {"geometryCache", cache}, {"mlDeformer", made.result.value("asset", std::string())},
                             {"model", made.result.value("model", std::string())}};
            out["warnings"] = warnings;
            out["sent"] = true;
            return out;
        },
    });
}
} // namespace lila::link
