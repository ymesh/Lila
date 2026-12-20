#include "scene/WeightProxy.h"

#include "core/Log.h"
#include "core/Profile.h"
#include "geo/Bvh.h"
#include "geo/Mesh.h"
#include "geo/Ops.h"
#include "ops/Command.h"
#include "ops/Undo.h"
#include "retopo/Retopo.h"
#include "scene/Graph.h"
#include "scene/MeshNodes.h"
#include "scene/Rig.h"
#include "scene/RigUtil.h"
#include "scene/Skin.h"
#include "scene/Transform.h"
#include "scene/WeightProxyCage.h"

#include <tbb/parallel_for.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <map>
#include <unordered_map>
#include <unordered_set>

namespace lila::scene::weightproxy
{
namespace
{
using rigutil::worldOf;

constexpr const char* kTargetsAttr = "weightProxyFor";
constexpr const char* kTargetsKind = "weightProxyTargets";

/** The render meshes a proxy stands in for: live ids, or names read from a file until they resolve. */
struct Targets final : Data
{
    mutable std::vector<NodeId> ids;
    std::vector<std::string> names;

    const char* kind() const override { return kTargetsKind; }
    size_t bytes() const override { return 32 + names.size() * 32; }
    json toJson() const override
    {
        json arr = json::array();
        for (size_t k = 0; k < std::max(ids.size(), names.size()); ++k)
        {
            const Node* n = k < ids.size() ? Graph::current().node(ids[k]) : nullptr;
            arr.push_back(n ? n->path() : k < names.size() ? names[k] : std::string());
        }
        return {{"kind", kTargetsKind}, {"meshes", arr}};
    }
    static DataPtr fromJson(const json& j)
    {
        auto t = std::make_shared<Targets>();
        if (j.contains("meshes"))
            for (const json& m : j["meshes"])
                t->names.push_back(m.get<std::string>());
        return t;
    }
    std::vector<NodeId> resolve(Graph& g) const
    {
        std::vector<NodeId> out;
        ids.resize(std::max(ids.size(), names.size()), kNoNode);
        for (size_t k = 0; k < ids.size(); ++k)
        {
            if (ids[k] == kNoNode && k < names.size())
                if (const Node* n = g.find(names[k]))
                    ids[k] = n->id();
            if (g.node(ids[k]))
                out.push_back(ids[k]);
        }
        return out;
    }
};

const Targets* targetsData(Graph& g, NodeId proxy)
{
    const Node* n = g.node(proxy);
    if (!n)
        return nullptr;
    // User attrs live on the node's own copy of its type.
    const int attr = n->type().attrIndex(kTargetsAttr);
    if (attr < 0)
        return nullptr;
    return dynamic_cast<const Targets*>(n->as<DataPtr>(attr).get());
}

/** A skin's undeformed points placed where they were bound. */
geo::Mesh bindWorld(Graph& g, NodeId skin)
{
    MeshPtr m = skin::inputMesh(g, skin);
    if (!m)
        throw CommandError("weight proxy: a skinned mesh has no geometry");
    geo::Mesh w = *m;
    const glm::dmat4 geom = g.node(skin)->as<glm::dmat4>(SkinClusterNode::kGeomMatrix);
    for (geo::Index p = 0; p < w.pointCapacity(); ++p)
        if (w.pointValid(p))
            w.setPosition(p, glm::dvec3(geom * glm::dvec4(m->position(p), 1.0)));
    return w;
}

/** The mesh as weights see it: its bind shape when skinned, else as shown, in world space. */
geo::Mesh worldShape(Graph& g, NodeId mesh)
{
    if (NodeId sk = skin::find(g, mesh); sk != kNoNode)
        return bindWorld(g, sk);
    g.evaluate();
    MeshPtr m = g.node(mesh)->as<MeshPtr>(MeshNode::kOutMesh);
    if (!m)
        throw CommandError("weight proxy: " + g.node(mesh)->path() + " has no geometry");
    geo::Mesh w = *m;
    const glm::dmat4 world = worldOf(*g.node(mesh));
    for (geo::Index p = 0; p < w.pointCapacity(); ++p)
        if (w.pointValid(p))
            w.setPosition(p, glm::dvec3(world * glm::dvec4(m->position(p), 1.0)));
    return w;
}

/** Adds m's faces, its points at the same place as one: an Unreal export splits them at UV seams, which would leave cuts open. */
void append(geo::Mesh& into, const geo::Mesh& m)
{
    std::vector<geo::Index> map(m.pointCapacity(), geo::kInvalid);
    std::map<std::array<int64_t, 3>, geo::Index> at;
    const double grid = std::max(1e-9, glm::length(m.bounds().size()) * 1e-6);
    for (geo::Index p = 0; p < m.pointCapacity(); ++p)
        if (m.pointValid(p))
        {
            const glm::dvec3 q = m.position(p) / grid;
            auto [it, added] = at.try_emplace({std::llround(q.x), std::llround(q.y), std::llround(q.z)}, geo::kInvalid);
            if (added)
                it->second = into.addPoint(m.position(p));
            map[p] = it->second;
        }
    for (geo::Index f = 0; f < m.faceCapacity(); ++f)
    {
        if (!m.faceValid(f))
            continue;
        std::vector<geo::Index> pts;
        for (geo::Index p : m.facePoints(f))
            if (pts.empty() || (pts.back() != map[p] && pts.front() != map[p]))
                pts.push_back(map[p]);
        if (pts.size() >= 3)
            into.addFace(pts);
    }
}

/** A joint the proxy binds to, where it was bound, and its parent among them. */
struct Bone
{
    NodeId joint = kNoNode;
    glm::dvec3 pos{0.0};
    int parent = -1;
};

std::vector<Bone> bonesOf(Graph& g, const std::vector<NodeId>& joints, const std::unordered_map<NodeId, glm::dmat4>& bindPre)
{
    std::vector<Bone> bones;
    std::unordered_map<NodeId, int> index;
    for (NodeId j : joints)
    {
        Bone b;
        b.joint = j;
        auto it = bindPre.find(j);
        b.pos = it != bindPre.end() ? glm::dvec3(glm::inverse(it->second)[3]) : glm::dvec3(worldOf(*g.node(j))[3]);
        index[j] = int(bones.size());
        bones.push_back(b);
    }
    for (Bone& b : bones)
        for (NodeId p = g.parent(b.joint); p != kNoNode; p = g.parent(p))
            if (auto it = index.find(p); it != index.end())
            {
                b.parent = it->second;
                break;
            }
    return bones;
}

Node& meshArg(Graph& g, const std::string& name, const char* cmd)
{
    Node* n = g.find(name);
    if (!n || !n->type().isA("mesh"))
        throw CommandError(std::string(cmd) + ": " + name + " is not a mesh");
    return *n;
}

NodeId proxyArg(Graph& g, const Args& a, const char* cmd)
{
    auto objs = a.objects();
    if (objs.empty())
        throw CommandError(std::string(cmd) + ": give a weight proxy or one of its render meshes");
    Node& n = meshArg(g, objs.back(), cmd);
    if (targetsData(g, n.id()))
        return n.id();
    if (NodeId p = proxyOf(g, n.id()); p != kNoNode)
        return p;
    throw CommandError(std::string(cmd) + ": " + n.path() + " is not a weight proxy and has none");
}

/** The mesh's skin, binding it to the proxy's joints (with the proxy's bind) when it has none. */
NodeId ensureSkin(Graph& g, NodeId mesh, NodeId like)
{
    if (NodeId sk = skin::find(g, mesh); sk != kNoNode)
        return sk;
    json args = json::array();
    for (const skin::Influence& i : skin::influences(g, like))
        if (i.joint != kNoNode)
            args.push_back(g.node(i.joint)->path());
    args.push_back(g.node(mesh)->path());
    ops::execute("skinCluster", {{"args", args}, {"bindTo", "selected"},
                                 {"maxInfluences", g.node(like)->as<int64_t>(SkinClusterNode::kMaxInfluences)}});
    return skin::find(g, mesh);
}
} // namespace

std::vector<NodeId> targetsOf(Graph& g, NodeId proxy)
{
    const Targets* t = targetsData(g, proxy);
    return t ? t->resolve(g) : std::vector<NodeId>{};
}

NodeId proxyOf(Graph& g, NodeId mesh)
{
    for (NodeId id : g.nodes())
        if (const Targets* t = targetsData(g, id))
        {
            const auto ids = t->resolve(g);
            if (std::find(ids.begin(), ids.end(), mesh) != ids.end())
                return id;
        }
    return kNoNode;
}

size_t transfer(Graph& g, const std::vector<NodeId>& fromSkins, NodeId toSkin)
{
    LILA_ZONE();

    // Joints first: adding an influence changes the destination's influence list.
    struct Source
    {
        geo::Mesh world;
        std::unique_ptr<geo::MeshBvh> bvh;
        WeightTable table;
        std::unordered_map<uint32_t, uint32_t> remap;
    };
    std::vector<Source> sources;
    for (NodeId from : fromSkins)
    {
        Source s;
        for (const skin::Influence& i : skin::influences(g, from))
        {
            if (i.joint == kNoNode)
                continue;
            const bool had = skin::indexOf(skin::influences(g, toSkin), i.name) >= 0;
            const uint32_t to = skin::addInfluence(g, toSkin, i.joint);
            if (!had)
                for (const skin::Influence& d : skin::influences(g, toSkin))
                    if (d.index == to)
                        g.setValue({d.link, SkinInfluenceNode::kBindPreMatrix}, g.node(i.link)->as<glm::dmat4>(SkinInfluenceNode::kBindPreMatrix));
            s.remap[i.index] = to;
        }
        s.world = bindWorld(g, from);
        s.bvh = std::make_unique<geo::MeshBvh>(s.world);
        s.table = skin::table(g, from);
        sources.push_back(std::move(s));
    }
    g.evaluate();
    const geo::Mesh dst = bindWorld(g, toSkin);
    skin::WeightEdit edit(g, toSkin);
    WeightTable& t = edit.table();
    const auto& locked = edit.locked();
    auto isLocked = [&](uint32_t i) { return i < locked.size() && locked[i]; };
    std::vector<std::vector<WeightTable::Entry>> result(t.points.size());
    std::vector<std::vector<uint32_t>> autos(t.points.size());
    std::vector<char> written(t.points.size(), 0);
    tbb::parallel_for(geo::Index(0), std::min<geo::Index>(dst.pointCapacity(), geo::Index(t.points.size())), [&](geo::Index p) {
        if (!dst.pointValid(p))
            return;
        const Source* best = nullptr;
        geo::BvhClosest bestHit;
        double bestD = 1e300;
        for (const Source& s : sources)
        {
            geo::BvhClosest hit;
            if (!s.bvh->closestPoint(dst.position(p), hit))
                continue;
            if (const double d = glm::length(hit.point - dst.position(p)); d < bestD)
            {
                bestD = d;
                best = &s;
                bestHit = hit;
            }
        }
        if (!best)
            return;
        std::unordered_map<uint32_t, float> acc;
        std::unordered_set<uint32_t> automatic;
        const auto& tris = best->bvh->triangles();
        for (int k = 0; k < 3; ++k)
        {
            const geo::Index sp = best->world.cornerPoint(tris.corners[size_t(bestHit.triangle) * 3 + k]);
            if (sp >= best->table.points.size())
                continue;
            for (auto& [i, w] : best->table.points[sp])
                if (auto it = best->remap.find(i); it != best->remap.end() && !isLocked(it->second))
                {
                    acc[it->second] += w * float(bestHit.bary[k]);
                    if (bestHit.bary[k] > 1e-6 && best->table.isAutomatic(sp, i))
                        automatic.insert(it->second);
                }
        }
        float lockedSum = 0.0f, free = 0.0f;
        auto& out = result[p];
        for (auto& [i, w] : t.points[p])
            if (isLocked(i))
            {
                out.push_back({i, w});
                lockedSum += w;
            }
        for (auto& [i, w] : acc)
            free += w;
        if (free <= 0.0f)
        {
            out = t.points[p];
            return;
        }
        const float s = std::max(0.0f, 1.0f - lockedSum) / free;
        for (auto& [i, w] : acc)
            if (w * s > 0.0f)
                out.push_back({i, w * s});
        std::sort(out.begin(), out.end());
        autos[p].assign(automatic.begin(), automatic.end());
        written[p] = 1;
    });
    size_t count = 0;
    for (size_t p = 0; p < t.points.size(); ++p)
    {
        if (!written[p])
            continue;
        t.points[p] = std::move(result[p]);
        t.markPointAuthored(p);
        for (uint32_t i : autos[p])
            t.markAutomatic(p, i);
        t.prune(p, edit.maxInfluences(), 1e-4f, locked);
        ++count;
    }
    edit.commit();
    return count;
}

NodeId create(Graph& g, const std::vector<NodeId>& meshes, const Options& o)
{
    LILA_ZONE();

    if (meshes.empty())
        throw CommandError("createWeightProxy: give the render meshes");
    // Joints and where they were bound: from the render meshes' skins, else the joints given.
    std::vector<NodeId> joints;
    std::unordered_map<NodeId, glm::dmat4> bindPre;
    std::vector<NodeId> skins;
    for (NodeId m : meshes)
        if (NodeId sk = skin::find(g, m); sk != kNoNode)
        {
            skins.push_back(sk);
            // Only joints that move the meshes: IK joints and other unweighted ones would cut across the body.
            const WeightTable t = skin::table(g, sk);
            std::unordered_set<uint32_t> weighted;
            for (const auto& point : t.points)
                for (const auto& [i, w] : point)
                    if (w > 0.0f)
                        weighted.insert(i);
            // A joint holding no weight itself still counts when one below it does (an upper arm whose twist joints take its weight).
            std::unordered_set<NodeId> structural;
            for (const skin::Influence& i : skin::influences(g, sk))
                if (i.joint != kNoNode && weighted.contains(i.index))
                    for (NodeId j = i.joint; j != kNoNode && structural.insert(j).second; j = g.parent(j))
                        ;
            for (const skin::Influence& i : skin::influences(g, sk))
                if (i.joint != kNoNode && structural.contains(i.joint) && !bindPre.contains(i.joint))
                {
                    joints.push_back(i.joint);
                    bindPre[i.joint] = g.node(i.link)->as<glm::dmat4>(SkinInfluenceNode::kBindPreMatrix);
                }
        }
    for (NodeId j : o.joints)
        if (std::find(joints.begin(), joints.end(), j) == joints.end())
            joints.push_back(j);
    if (joints.empty())
        throw CommandError("createWeightProxy: the meshes aren't skinned. Give joints= to bind the proxy to");

    geo::Mesh fused;
    for (NodeId m : meshes)
        append(fused, worldShape(g, m));
    const std::vector<Bone> bones = bonesOf(g, joints, bindPre);

    // One closed solid: fills buttons, cuffs, the gap between a coat and its lining, and the holes where meshes meet.
    retopo::VoxelOptions vo;
    vo.resolution = std::clamp(o.resolution, 32, 256);
    vo.project = false;
    const geo::Mesh solid = retopo::voxelRemesh(fused, vo);
    if (solid.numFaces() == 0)
        throw CommandError("createWeightProxy: the meshes have no faces");
    std::vector<cage::Joint> cj;
    for (const Bone& b : bones)
        cj.push_back({b.pos, b.parent, g.node(b.joint)->name()});
    const glm::dvec3 size = fused.bounds().size();
    const double voxel = std::max({size.x, size.y, size.z}) / double(vo.resolution);
    cage::Result r = cage::build(solid, fused, 2.5 * voxel, cj, {.loopsPerBone = o.loopsPerBone, .edgesAround = o.edgesAround, .maxAspect = o.maxAspect});
    for (const std::string& note : r.notes)
        log::warn("createWeightProxy: {}", note);
    if (!r.ok())
        throw CommandError("createWeightProxy: " + r.error);

    // At the top of the outliner, outside the character's hierarchy, so it never goes to a game engine with it.
    const NodeId first = meshes.front();
    const std::string name = o.name.empty() ? g.node(first)->name() + "_weightProxy" : o.name;
    Node* proxy = g.createNode(*types::find("mesh"), name, kNoNode, true);
    const NodeId id = proxy->id();
    g.setValue({id, MeshNode::kInMesh, -1}, MeshPtr(std::make_shared<geo::Mesh>(std::move(r.mesh))));
    auto targets = std::make_shared<Targets>();
    for (NodeId m : meshes)
    {
        targets->ids.push_back(m);
        targets->names.push_back(g.node(m)->path());
    }
    const int attr = g.addAttr(id, {.name = kTargetsAttr, .type = PlugType::Data, .defaultValue = DataPtr(), .flags = AttrHidden,
                                    .doc = "The render meshes this weight proxy stands in for."});
    g.setValue({id, attr, -1}, DataPtr(targets));

    json args = json::array();
    for (NodeId j : joints)
        args.push_back(g.node(j)->path());
    args.push_back(g.node(id)->path());
    const int64_t maxInf = skins.empty() ? 4 : g.node(skins.front())->as<int64_t>(SkinClusterNode::kMaxInfluences);
    ops::execute("skinCluster", {{"args", args}, {"bindTo", "selected"}, {"maxInfluences", maxInf}, {"name", name + "Skin"}});
    const NodeId proxySkin = skin::find(g, id);
    g.setValue({proxySkin, SkinClusterNode::kGeomMatrix}, worldOf(*g.node(id)));
    for (const skin::Influence& i : skin::influences(g, proxySkin))
        if (auto it = bindPre.find(i.joint); it != bindPre.end())
            g.setValue({i.link, SkinInfluenceNode::kBindPreMatrix}, it->second);
    if (!skins.empty())
        transfer(g, skins, proxySkin);
    skin::reportAutomatic(g);
    log::info("createWeightProxy {}: {} faces, {} rings, {} patches, edge {:.2f} cm{}", name, g.node(id)->as<MeshPtr>(MeshNode::kInMesh)->numFaces(),
              r.rings, r.patches, r.edgeLength, r.symmetricAxis < 0 ? "" : r.symmetricAxis == 0 ? ", mirrored across X" : ", mirrored across Z");
    return id;
}

void registerCommands()
{
    data::registerKind(kTargetsKind, &Targets::fromJson);
    using T = ArgType;

    ops::registerCommand({
        .name = "createWeightProxy",
        .doc = "Make a light mesh to paint weights on in place of the render meshes (a coat with its lining, buttons and "
               "cuffs). It has a ring of quads round each limb at every joint, loopsPerBone rings between, and more where a "
               "span would leave long faces. It is bound to the same joints, takes their weights, and goes at the top of "
               "the outliner, apart from the character. Push its weights back with pushProxyWeights. Returns the proxy.",
        .positionalDoc = "meshes...",
        .flags = {
            {"loopsPerBone", "lpb", T::Int, 1, "Rings between each joint's ring and the next.", {}, {}, 0.0, 8.0},
            {"edgesAround", "ea", T::Int, 8, "Edges round the median limb. Thicker limbs get more, at the same edge length.", {}, {}, 4.0, 32.0},
            {"maxAspect", "ma", T::Float, 3.0, "Longest a face may run along a limb, in widths. Longer spans get more rings.", {}, {}, 0.5, 4.0},
            {"resolution", "res", T::Int, 128, "Voxels along the longest side when fusing the meshes. Lower fills more detail. Fingers follow the meshes themselves, whatever this is.", {}, {}, 32.0, 256.0},
            {"joints", "j", T::List, nullptr, "Joints to bind to when the meshes aren't skinned."},
            {"name", "n", T::String, nullptr, "Name of the proxy."},
        },
        .run = [](const Args& a) -> json {
            Graph& g = Graph::current();
            std::vector<NodeId> meshes;
            Options o;
            for (const std::string& name : a.objects())
            {
                Node* n = g.find(name);
                if (n && rig::isJoint(*n))
                    o.joints.push_back(n->id());
                else
                    for (const std::string& m : withGroupMeshes({name}))
                        meshes.push_back(meshArg(g, m, "createWeightProxy").id());
            }
            if (a.has("joints"))
                for (const json& j : a.flags["joints"])
                {
                    Node* n = g.find(j.get<std::string>());
                    if (!n || !rig::isJoint(*n))
                        throw CommandError("createWeightProxy: " + j.get<std::string>() + " is not a joint");
                    o.joints.push_back(n->id());
                }
            o.loopsPerBone = a.get<int>("loopsPerBone", 1);
            o.edgesAround = a.get<int>("edgesAround", 8);
            o.maxAspect = a.get<double>("maxAspect", 3.0);
            o.resolution = a.get<int>("resolution", 128);
            o.name = a.get<std::string>("name", "");
            const std::string path = g.node(create(g, meshes, o))->path();
            // Selected, so weight painting moves straight onto it.
            ops::execute("select", {{"args", json::array({path})}});
            return path;
        },
    });

    ops::registerCommand({
        .name = "pushProxyWeights",
        .doc = "Copy a weight proxy's weights onto its render meshes: each point takes the weights of the closest point on the "
               "proxy, so a coat's outside and lining get the same. Locked joints on the render meshes keep theirs. Give the "
               "proxy or one of its meshes. Returns the points written per mesh.",
        .positionalDoc = "proxy",
        .run = [](const Args& a) -> json {
            Graph& g = Graph::current();
            const NodeId proxy = proxyArg(g, a, "pushProxyWeights");
            const NodeId proxySkin = skin::find(g, proxy);
            if (proxySkin == kNoNode)
                throw CommandError("pushProxyWeights: the proxy isn't skinned");
            json out = json::object();
            for (NodeId m : targetsOf(g, proxy))
                out[g.node(m)->path()] = transfer(g, {proxySkin}, ensureSkin(g, m, proxySkin));
            skin::reportAutomatic(g);
            return out;
        },
    });

    ops::registerCommand({
        .name = "pullProxyWeights",
        .doc = "Copy the render meshes' weights onto their weight proxy, each proxy point from the closest render surface. "
               "Locked joints on the proxy keep theirs. Returns the points written.",
        .positionalDoc = "proxy",
        .run = [](const Args& a) -> json {
            Graph& g = Graph::current();
            const NodeId proxy = proxyArg(g, a, "pullProxyWeights");
            std::vector<NodeId> skins;
            for (NodeId m : targetsOf(g, proxy))
                if (NodeId sk = skin::find(g, m); sk != kNoNode)
                    skins.push_back(sk);
            if (skins.empty())
                throw CommandError("pullProxyWeights: none of the render meshes is skinned");
            const NodeId proxySkin = skin::find(g, proxy);
            if (proxySkin == kNoNode)
                throw CommandError("pullProxyWeights: the proxy isn't skinned");
            const size_t n = transfer(g, skins, proxySkin);
            skin::reportAutomatic(g);
            return n;
        },
    });

    ops::registerCommand({
        .name = "weightProxyInfo",
        .doc = "A weight proxy's render meshes, or a render mesh's proxy: {proxy, meshes}; null when neither.",
        .positionalDoc = "mesh",
        .undoable = false,
        .run = [](const Args& a) -> json {
            Graph& g = Graph::current();
            auto objs = a.objects();
            if (objs.empty())
                throw CommandError("weightProxyInfo: give a mesh");
            Node& n = meshArg(g, objs.back(), "weightProxyInfo");
            NodeId proxy = targetsData(g, n.id()) ? n.id() : proxyOf(g, n.id());
            if (proxy == kNoNode)
                return nullptr;
            json meshes = json::array();
            for (NodeId m : targetsOf(g, proxy))
                meshes.push_back(g.node(m)->path());
            return {{"proxy", g.node(proxy)->path()}, {"meshes", meshes}};
        },
    });
}
} // namespace lila::scene::weightproxy
