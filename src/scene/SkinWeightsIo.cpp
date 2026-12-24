#include "scene/SkinWeightsIo.h"

#include "core/Log.h"
#include "core/Profile.h"
#include "geo/Bvh.h"
#include "geo/Mesh.h"
#include "ops/Command.h"
#include "scene/Graph.h"
#include "scene/Rig.h"
#include "scene/Skin.h"
#include "scene/Transform.h"

#include <tbb/parallel_for.h>

#include <array>
#include <fstream>
#include <optional>
#include <unordered_map>

namespace lila::scene::skinio
{
namespace
{
using geo::Index;
constexpr const char* kKind = "lilaSkinWeights";

Match matchOf(const std::string& s, const char* cmd)
{
    if (s == "auto")
        return Match::Auto;
    if (s == "closestPoint")
        return Match::ClosestPoint;
    if (s == "pointIndex")
        return Match::PointIndex;
    if (s == "uv")
        return Match::Uv;
    throw CommandError(std::string(cmd) + ": match is auto, closestPoint, pointIndex or uv, not '" + s + "'");
}

Joints jointsOf(const std::string& s, const char* cmd)
{
    if (s == "name")
        return Joints::Name;
    if (s == "closestJoint")
        return Joints::Closest;
    throw CommandError(std::string(cmd) + ": joints is name or closestJoint, not '" + s + "'");
}

geo::Mesh meshOf(const std::vector<glm::dvec3>& points, const std::vector<uint32_t>& tris)
{
    std::vector<Index> sizes(tris.size() / 3, 3);
    std::vector<Index> idx(tris.begin(), tris.begin() + std::ptrdiff_t(sizes.size() * 3));
    return geo::Mesh::fromPolygons(points, sizes, idx);
}

/** Each point's first corner UV, for finding it in the source's UV layout. */
std::vector<std::optional<glm::vec2>> pointUvs(const geo::Mesh& m, const std::string& uvSet)
{
    std::vector<std::optional<glm::vec2>> out(m.pointCapacity());
    const auto uv = m.cornerAttrs().get<glm::vec2>(uvSet);
    if (uv.empty())
        return out;
    for (Index f = 0; f < m.faceCapacity(); ++f)
        if (m.faceValid(f))
            for (Index c : m.faceCorners(f))
                if (const Index p = m.cornerPoint(c); p < out.size() && !out[p] && c < uv.size())
                    out[p] = uv[c];
    return out;
}

json toJson(const Weights& w)
{
    json pos = json::array(), uv = json::array(), pts = json::array();
    for (const glm::dvec3& p : w.positions)
        pos.insert(pos.end(), {p.x, p.y, p.z});
    for (const glm::vec2& t : w.triangleUvs)
        uv.insert(uv.end(), {t.x, t.y});
    for (const auto& p : w.points)
    {
        json row = json::array();
        for (auto [j, v] : p)
            row.push_back({j, v});
        pts.push_back(std::move(row));
    }
    json jp = json::array();
    for (const glm::dvec3& p : w.jointPositions)
        jp.insert(jp.end(), {p.x, p.y, p.z});
    json out = {{"kind", kKind}, {"version", 1}, {"joints", w.joints}, {"jointPositions", jp}, {"positions", pos}, {"triangles", w.triangles}, {"triangleUvs", uv}, {"weights", pts}};
    if (!w.automatic.empty())
        out["automatic"] = w.automatic;
    return out;
}

Weights fromJson(const json& j, const char* cmd)
{
    if (!j.is_object() || j.value("kind", "") != kKind)
        throw CommandError(std::string(cmd) + ": not skin weights written by exportSkinWeights");
    Weights w;
    w.joints = j.value("joints", std::vector<std::string>{});
    const auto jp = j.value("jointPositions", std::vector<double>{});
    for (size_t i = 0; i + 2 < jp.size(); i += 3)
        w.jointPositions.push_back({jp[i], jp[i + 1], jp[i + 2]});
    const auto pos = j.value("positions", std::vector<double>{});
    for (size_t i = 0; i + 2 < pos.size(); i += 3)
        w.positions.push_back({pos[i], pos[i + 1], pos[i + 2]});
    w.triangles = j.value("triangles", std::vector<uint32_t>{});
    const auto uv = j.value("triangleUvs", std::vector<float>{});
    for (size_t i = 0; i + 1 < uv.size(); i += 2)
        w.triangleUvs.push_back({uv[i], uv[i + 1]});
    for (const json& row : j.value("weights", json::array()))
    {
        std::vector<std::pair<uint32_t, float>> p;
        for (const json& e : row)
            if (e.is_array() && e.size() == 2)
                p.push_back({e[0].get<uint32_t>(), e[1].get<float>()});
        w.points.push_back(std::move(p));
    }
    w.automatic = j.value("automatic", std::vector<std::vector<uint32_t>>{});
    if (w.points.size() != w.positions.size())
        throw CommandError(std::string(cmd) + ": the weights and positions disagree");
    return w;
}

std::string shortName(const std::string& name)
{
    const size_t cut = name.find_last_of(":|");
    return cut == std::string::npos ? name : name.substr(cut + 1);
}

NodeId skeletonRoot(Graph& g, NodeId joint)
{
    NodeId r = joint;
    for (NodeId p = g.parent(r); p != kNoNode && g.node(p) && rig::isJoint(*g.node(p)); p = g.parent(p))
        r = p;
    return r;
}

/**
 * The joints of the destination's skeleton: every joint in the hierarchies its influences belong to. A skin that also
 * holds the source's joints (from an earlier copy) keeps to its own skeleton, so weights never land back on the source's.
 */
std::vector<NodeId> skeletonOf(Graph& g, NodeId skin, const std::vector<NodeId>& sourceJoints)
{
    std::vector<NodeId> roots, sourceRoots;
    for (NodeId j : sourceJoints)
        if (j != kNoNode && g.node(j))
            if (const NodeId r = skeletonRoot(g, j); std::find(sourceRoots.begin(), sourceRoots.end(), r) == sourceRoots.end())
                sourceRoots.push_back(r);
    for (const skin::Influence& i : skin::influences(g, skin))
    {
        if (i.joint == kNoNode)
            continue;
        const NodeId r = skeletonRoot(g, i.joint);
        if (std::find(roots.begin(), roots.end(), r) == roots.end())
            roots.push_back(r);
    }
    if (std::any_of(roots.begin(), roots.end(), [&](NodeId r) { return std::find(sourceRoots.begin(), sourceRoots.end(), r) == sourceRoots.end(); }))
        std::erase_if(roots, [&](NodeId r) { return std::find(sourceRoots.begin(), sourceRoots.end(), r) != sourceRoots.end(); });
    std::vector<NodeId> out;
    for (NodeId r : roots)
    {
        out.push_back(r);
        for (NodeId d : g.descendants(r))
            if (g.node(d) && rig::isJoint(*g.node(d)))
                out.push_back(d);
    }
    return out;
}

/**
 * Each source joint's influence index on the destination skin, -1 for none: the same name, else the same name without
 * namespace or path within the destination's skeleton, else (or always, for Joints::Closest) the joint bound nearest it.
 */
std::vector<int64_t> matchJoints(Graph& g, const Weights& from, NodeId toSkin, Joints joints)
{
    const std::vector<NodeId> skeleton = skeletonOf(g, toSkin, from.jointIds);
    auto where = [&](NodeId j) {
        for (const skin::Influence& i : skin::influences(g, toSkin))
            if (i.joint == j)
                return glm::dvec3(glm::inverse(g.node(i.link)->as<glm::dmat4>(SkinInfluenceNode::kBindPreMatrix))[3]);
        return glm::dvec3(g.node(j)->as<glm::dmat4>(Transform::kWorldMatrix)[3]);
    };
    std::vector<int64_t> remap(from.joints.size(), -1);
    size_t byName = 0, byPosition = 0;
    std::vector<std::string> missing;
    for (size_t k = 0; k < from.joints.size(); ++k)
    {
        const std::string& name = from.joints[k];
        NodeId pick = kNoNode;
        if (joints == Joints::Name)
        {
            for (NodeId j : skeleton)
                if (g.node(j)->name() == name)
                    pick = j;
            if (pick == kNoNode)
                for (NodeId j : skeleton)
                    if (shortName(g.node(j)->name()) == shortName(name))
                        pick = j;
            byName += pick != kNoNode;
        }
        if (pick == kNoNode && k < from.jointPositions.size())
        {
            double best = 1e300;
            for (NodeId j : skeleton)
                if (const double d = glm::length(where(j) - from.jointPositions[k]); d < best)
                {
                    best = d;
                    pick = j;
                }
            byPosition += pick != kNoNode;
        }
        if (pick == kNoNode)
        {
            missing.push_back(name);
            continue;
        }
        const int64_t have = [&] {
            for (const skin::Influence& i : skin::influences(g, toSkin))
                if (i.joint == pick)
                    return int64_t(i.index);
            return int64_t(-1);
        }();
        remap[k] = have >= 0 ? have : int64_t(skin::addInfluence(g, toSkin, pick));
    }
    log::info("skin weights: {} joints matched by name, {} by position", byName, byPosition);
    if (!missing.empty())
        log::warn("skin weights: {} joints had no match and were left out, such as {}", missing.size(), missing.front());
    return remap;
}

NodeId skinArg(Graph& g, const Args& a, const char* cmd)
{
    auto objs = a.objects();
    if (objs.empty())
        throw CommandError(std::string(cmd) + ": select a skinned mesh");
    return skin::resolve(g, objs.front(), cmd);
}
} // namespace

const char* matchName(Match m)
{
    switch (m)
    {
    case Match::PointIndex: return "point id";
    case Match::Uv: return "UV";
    case Match::ClosestPoint: return "closest point";
    case Match::Auto: break;
    }
    return "auto";
}

Weights read(Graph& g, NodeId skin, const std::string& uvSet, Space space)
{
    MeshPtr m = skin::inputMesh(g, skin);
    if (!m)
        throw CommandError("skin weights: the mesh has no geometry");
    const glm::dmat4 geom = space == Space::World ? g.node(skin)->as<glm::dmat4>(SkinClusterNode::kGeomMatrix) : glm::dmat4(1.0);
    Weights w;
    std::unordered_map<uint32_t, uint32_t> slot;
    for (const skin::Influence& i : skin::influences(g, skin))
    {
        slot[i.index] = uint32_t(w.joints.size());
        w.joints.push_back(i.name);
        w.jointIds.push_back(i.joint);
        w.jointPositions.push_back(glm::dvec3(glm::inverse(g.node(i.link)->as<glm::dmat4>(SkinInfluenceNode::kBindPreMatrix))[3]));
    }
    for (Index p = 0; p < m->pointCapacity(); ++p)
        w.positions.push_back(m->pointValid(p) ? glm::dvec3(geom * glm::dvec4(m->position(p), 1.0)) : glm::dvec3(0.0));
    const auto uv = m->cornerAttrs().get<glm::vec2>(uvSet);
    for (Index f = 0; f < m->faceCapacity(); ++f)
    {
        if (!m->faceValid(f))
            continue;
        const std::vector<Index> cs = m->faceCorners(f);
        for (size_t k = 1; k + 1 < cs.size(); ++k)
            for (Index c : {cs[0], cs[k], cs[k + 1]})
            {
                w.triangles.push_back(uint32_t(m->cornerPoint(c)));
                if (!uv.empty())
                    w.triangleUvs.push_back(c < uv.size() ? uv[c] : glm::vec2(0.0f));
            }
    }
    const WeightTable t = skin::table(g, skin);
    w.points.resize(w.positions.size());
    for (size_t p = 0; p < std::min(t.points.size(), w.points.size()); ++p)
        for (auto [i, v] : t.points[p])
            if (auto it = slot.find(i); it != slot.end() && v > 0.0f)
            {
                w.points[p].push_back({it->second, v});
                if (t.isAutomatic(p, i))
                {
                    w.automatic.resize(w.points.size());
                    w.automatic[p].push_back(it->second);
                }
            }
    return w;
}

Applied apply(Graph& g, const Weights& from, NodeId toSkin, Match match, Joints joints, const std::string& uvSet, Space space,
              const std::vector<uint32_t>* only)
{
    LILA_ZONE();

    const std::vector<int64_t> remap = matchJoints(g, from, toSkin, joints);
    MeshPtr dstMesh = skin::inputMesh(g, toSkin);
    if (!dstMesh)
        throw CommandError("skin weights: the destination has no geometry");
    const glm::dmat4 geom = space == Space::World ? g.node(toSkin)->as<glm::dmat4>(SkinClusterNode::kGeomMatrix) : glm::dmat4(1.0);
    if (match == Match::Auto)
    {
        size_t tris = 0;
        for (Index f = 0; f < dstMesh->faceCapacity(); ++f)
            if (dstMesh->faceValid(f))
                tris += 3 * (dstMesh->faceSize(f) - 2);
        match = from.points.size() == dstMesh->pointCapacity() && from.triangles.size() == tris ? Match::PointIndex : Match::ClosestPoint;
    }
    std::vector<std::vector<std::pair<uint32_t, float>>> out(dstMesh->pointCapacity());
    std::vector<std::vector<uint32_t>> outAutomatic(out.size());
    std::vector<char> written(out.size(), 0);
    auto fromAutomatic = [&](size_t p, uint32_t joint) {
        return p < from.automatic.size() && std::find(from.automatic[p].begin(), from.automatic[p].end(), joint) != from.automatic[p].end();
    };
    auto blend = [&](size_t p, const std::array<uint32_t, 3>& src, const glm::dvec3& bary) {
        std::unordered_map<uint32_t, float> acc;
        for (int k = 0; k < 3; ++k)
            if (src[size_t(k)] < from.points.size())
                for (auto [j, v] : from.points[src[size_t(k)]])
                    if (j < remap.size() && remap[j] >= 0)
                    {
                        const uint32_t to = uint32_t(remap[j]);
                        const float share = v * float(bary[k]);
                        acc[to] += share;
                        // A point sitting on a source vertex still gets rounding-sized shares of the triangle's others.
                        if (share > 1e-4f && fromAutomatic(src[size_t(k)], j))
                            outAutomatic[p].push_back(to);
                    }
        out[p].assign(acc.begin(), acc.end());
        written[p] = 1;
    };

    if (match == Match::PointIndex)
    {
        for (size_t p = 0; p < std::min(out.size(), from.points.size()); ++p)
        {
            if (dstMesh->pointValid(Index(p)))
                blend(p, {uint32_t(p), uint32_t(p), uint32_t(p)}, {1.0, 0.0, 0.0});
        }
    }
    else if (match == Match::ClosestPoint)
    {
        const geo::Mesh src = meshOf(from.positions, from.triangles);
        const geo::MeshBvh bvh(src);
        const auto& tris = bvh.triangles();
        tbb::parallel_for(Index(0), dstMesh->pointCapacity(), [&](Index p) {
            geo::BvhClosest hit;
            if (!dstMesh->pointValid(p) || !bvh.closestPoint(glm::dvec3(geom * glm::dvec4(dstMesh->position(p), 1.0)), hit))
                return;
            std::array<uint32_t, 3> s{};
            for (int k = 0; k < 3; ++k)
                s[size_t(k)] = uint32_t(src.cornerPoint(tris.corners[size_t(hit.triangle) * 3 + k]));
            blend(p, s, hit.bary);
        });
    }
    else
    {
        if (from.triangleUvs.size() != from.triangles.size())
            throw CommandError("skin weights: the source has no UVs");
        const auto uvs = pointUvs(*dstMesh, uvSet);
        // The source's UV layout as a flat mesh, one point per triangle corner, so seams stay apart.
        std::vector<glm::dvec3> flat;
        std::vector<uint32_t> flatTris;
        for (size_t k = 0; k < from.triangleUvs.size(); ++k)
        {
            flat.push_back({from.triangleUvs[k].x, from.triangleUvs[k].y, 0.0});
            flatTris.push_back(uint32_t(k));
        }
        const geo::Mesh layout = meshOf(flat, flatTris);
        const geo::MeshBvh bvh(layout);
        const auto& tris = bvh.triangles();
        size_t none = 0;
        for (const auto& u : uvs)
            none += !u;
        if (none == uvs.size())
            throw CommandError("skin weights: the destination has no UVs in " + uvSet);
        tbb::parallel_for(Index(0), dstMesh->pointCapacity(), [&](Index p) {
            geo::BvhClosest hit;
            if (!dstMesh->pointValid(p) || !uvs[p] || !bvh.closestPoint(glm::dvec3(uvs[p]->x, uvs[p]->y, 0.0), hit))
                return;
            std::array<uint32_t, 3> s{};
            for (int k = 0; k < 3; ++k)
                s[size_t(k)] = from.triangles[size_t(layout.cornerPoint(tris.corners[size_t(hit.triangle) * 3 + k]))];
            blend(p, s, hit.bary);
        });
    }

    if (only)
    {
        std::vector<char> kept(written.size(), 0);
        for (uint32_t p : *only)
            if (p < kept.size())
                kept[p] = written[p];
        written = std::move(kept);
    }

    skin::WeightEdit edit(g, toSkin);
    WeightTable& t = edit.table();
    const int maxInf = edit.maxInfluences();
    std::vector<char> none;
    size_t count = 0;
    for (size_t p = 0; p < std::min(out.size(), t.points.size()); ++p)
    {
        if (!written[p])
            continue;
        t.points[p] = std::move(out[p]);
        t.markPointAuthored(p);
        for (uint32_t i : outAutomatic[p])
            t.markAutomatic(p, i);
        t.prune(p, maxInf, 1e-4f, none);
        t.normalize(p, none);
        ++count;
    }
    edit.commit();
    skin::reportAutomatic(g);
    return {count, match};
}

void registerCommands()
{
    using T = ArgType;
    const FlagDef uvSetFlag{"uvSet", "uvs", T::String, "uv0", "UV set for match=uv."};
    const FlagDef jointsFlag{"joints", "j", T::String, "name",
                             "How joints pair up: by name falling back to the nearest, or always the nearest.", {"name", "closestJoint"}};

    ops::registerCommand({
        .name = "exportSkinWeights",
        .doc = "Write a skinned mesh's weights as JSON, with its bind shape in world space and its UVs, so importSkinWeights "
               "can put them back by point id, closest point or UV. With file it writes the file and returns the points "
               "written. Without file it returns the JSON, which the Skin Toolkit puts on the clipboard.",
        .positionalDoc = "mesh",
        .flags = {{"file", "f", T::String, nullptr, "The .json file to write."}, uvSetFlag},
        .undoable = false,
        .run = [](const Args& a) -> json {
            Graph& g = Graph::current();
            const Weights w = read(g, skinArg(g, a, "exportSkinWeights"), a.get<std::string>("uvSet", "uv0"));
            json j = toJson(w);
            if (!a.has("file"))
                return j;
            std::ofstream f(a.get<std::string>("file"), std::ios::binary);
            if (!f)
                throw CommandError("exportSkinWeights: can't write " + a.get<std::string>("file"));
            f << j.dump();
            return w.points.size();
        },
    });

    ops::registerCommand({
        .name = "importSkinWeights",
        .doc = "Read weights written by exportSkinWeights onto a skinned mesh, from file or from data (the JSON text). "
               "Joints match by name, and a joint the skin lacks is added when the scene has it. match picks how points "
               "pair up: pointIndex, closestPoint (to the exported bind shape) or uv. Returns the points written.",
        .positionalDoc = "mesh",
        .flags = {{"file", "f", T::String, nullptr, "The .json file to read."},
                  {"data", "d", T::String, nullptr, "The JSON itself, as exportSkinWeights returned it."},
                  {"match", "m", T::String, "auto",
                   "How points pair up: auto (point id when the meshes match, else closest point), point id, closest point to "
                   "the exported shape, or UV.",
                   {"auto", "pointIndex", "closestPoint", "uv"}},
                  jointsFlag, uvSetFlag},
        .run = [](const Args& a) -> json {
            Graph& g = Graph::current();
            const NodeId skin = skinArg(g, a, "importSkinWeights");
            json j;
            if (a.has("file"))
            {
                std::ifstream f(a.get<std::string>("file"), std::ios::binary);
                if (!f)
                    throw CommandError("importSkinWeights: can't read " + a.get<std::string>("file"));
                j = json::parse(f, nullptr, false);
            }
            else if (a.has("data"))
                j = json::parse(a.get<std::string>("data"), nullptr, false);
            else
                throw CommandError("importSkinWeights: give file= or data=");
            const Weights w = fromJson(j, "importSkinWeights");
            const Applied r = apply(g, w, skin, matchOf(a.get<std::string>("match"), "importSkinWeights"),
                                    jointsOf(a.get<std::string>("joints"), "importSkinWeights"), a.get<std::string>("uvSet", "uv0"));
            log::info("importSkinWeights: {} points onto {} by {}", r.points, g.node(skin::meshOf(g, skin))->name(), matchName(r.match));
            return r.points;
        },
    });
}
} // namespace lila::scene::skinio
