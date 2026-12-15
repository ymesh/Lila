#include "link/SplatSend.h"

#include "core/Log.h"
#include "core/Paths.h"
#include "core/Profile.h"
#include "core/Progress.h"
#include "link/RpcClient.h"
#include "link/UnrealLink.h"
#include "math/Unreal.h"
#include "ops/Command.h"
#include "scene/Graph.h"
#include "splat/SplatCollision.h"
#include "splat/SplatNode.h"

#include <glm/gtc/matrix_transform.hpp>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <numeric>

namespace lila::link
{
namespace
{
namespace fs = std::filesystem;
using scene::Graph;
using scene::Node;

/** Lila's axes into Unreal's, as a matrix on column vectors. */
glm::dmat3 splatBasisToUnreal()
{
    glm::dmat3 b(0.0);
    for (int c = 0; c < 3; ++c)
    {
        glm::dvec3 e(0.0);
        e[c] = 1.0;
        const math::Vector u = math::toUnreal(math::Vector(e.x, e.y, e.z));
        b[c] = glm::dvec3(u.x, u.y, u.z);
    }
    return b;
}

glm::dvec3 splatToUnreal(const glm::dvec3& p)
{
    const math::Vector u = math::toUnreal(math::Vector(p.x, p.y, p.z));
    return {u.x, u.y, u.z};
}

struct Splat
{
    glm::dvec3 position;
    float cov[6];
    uint32_t rgba;
    float importance;
};

/** A LOD's splats: the most important share of them, grown to cover what the dropped ones did. */
std::vector<size_t> lodSubset(const std::vector<Splat>& all, const std::vector<size_t>& tile, double share)
{
    std::vector<size_t> sorted = tile;
    std::sort(sorted.begin(), sorted.end(), [&](size_t a, size_t b) { return all[a].importance > all[b].importance; });
    sorted.resize(std::max<size_t>(1, size_t(double(sorted.size()) * share)));
    return sorted;
}

void writeRecord(std::ofstream& out, const Splat& s, const glm::dvec3& origin, float grow)
{
    const glm::vec3 p(s.position - origin);
    float rec[9] = {p.x, p.y, p.z};
    for (int k = 0; k < 6; ++k)
        rec[3 + k] = s.cov[k] * grow * grow;
    out.write(reinterpret_cast<const char*>(rec), sizeof(rec));
    out.write(reinterpret_cast<const char*>(&s.rgba), 4);
}

/** 16 hex digits of what a send depends on: the file and filters, the transform, the clip boxes and the collision mesh. */
std::string sendHash(Graph& g, const Node& n, const nlohmann::json& options)
{
    g.evaluate();
    std::string text = options.dump();
    std::shared_ptr<const splat::Prepared> p = splat::splatsOf(n);
    text += std::to_string(p ? p->read : 0) + "|" + std::to_string(p && p->set ? p->set->size() : 0);
    std::error_code ec;
    const fs::path file = paths::resolvePath(n.as<std::string>(splat::GaussianSplat::kFile));
    text += "|" + paths::toUtf8(file) + "|" + std::to_string(fs::last_write_time(file, ec).time_since_epoch().count());
    for (int a : {int(splat::GaussianSplat::kUnitScale), int(splat::GaussianSplat::kMinOpacity), int(splat::GaussianSplat::kMaxSize),
                  int(splat::GaussianSplat::kFloaters)})
        text += "|" + std::to_string(n.as<double>(a));
    text += "|" + std::to_string(n.as<int64_t>(splat::GaussianSplat::kClipMode));
    auto addMatrix = [&](const glm::dmat4& m) {
        for (int c = 0; c < 4; ++c)
            for (int r = 0; r < 4; ++r)
                text += "|" + std::to_string(m[c][r]);
    };
    addMatrix(n.as<glm::dmat4>(scene::Transform::kWorldMatrix));
    for (const glm::dmat4& b : splat::clipBoxes(g, n))
        addMatrix(b);
    if (Node* c = splat::collisionNode(g, n))
        for (const splat::CollisionShape& s : splat::collisionShapes(g, *c))
            for (const glm::dvec3& q : s.hull)
                text += "|" + std::to_string(q.x) + "," + std::to_string(q.y) + "," + std::to_string(q.z);
    uint64_t h = 1469598103934665603ull;
    for (unsigned char ch : text)
        h = (h ^ ch) * 1099511628211ull;
    char buf[17];
    std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(h));
    return buf;
}

Node& splatNode(Graph& g, const std::vector<std::string>& names)
{
    for (const std::string& name : names)
        for (Node* n = g.find(name); n;)
        {
            if (n->type().isA("gaussianSplat"))
                return *n;
            const scene::NodeId up = g.parent(n->id());
            n = up == scene::kNoNode ? nullptr : g.node(up);
        }
    throw CommandError("unrealSendSplat: select a Gaussian splat");
}

json sendSplat(const Args& a)
{
    LILA_ZONE();
    Graph& g = Graph::current();
    Node& n = splatNode(g, a.objects());
    json mapping = mappingOf(n.fullPath());
    if (!mapping.is_object() || mapping.value("kind", std::string()) != "gaussianSplat")
        mapping = {{"node", n.fullPath()}, {"kind", "gaussianSplat"}};
    const std::string folder = a.has("folder") ? a.get<std::string>("folder") : mapping.value("folder", std::string("/Game/Lila/Splats"));
    std::string name = a.has("name") ? a.get<std::string>("name") : mapping.value("name", std::string());
    if (name.empty())
        for (char c : n.name())
            name += std::isalnum(static_cast<unsigned char>(c)) || c == '_' ? c : '_';
    const double tileSize = a.has("tileSize") ? a.get<double>("tileSize") : mapping.value("tileSize", 1000.0);
    const bool lods = a.has("lods") ? a.get<bool>("lods") : mapping.value("lods", true);
    const int64_t maxSplats = a.has("maxSplats") ? a.get<int64_t>("maxSplats") : mapping.value("maxSplats", int64_t(0));
    const bool collision = a.has("collision") ? a.get<bool>("collision") : mapping.value("collision", true);
    const bool force = a.get<bool>("force", true);
    const json options = {{"folder", folder}, {"name", name}, {"tileSize", tileSize}, {"lods", lods}, {"maxSplats", maxSplats}, {"collision", collision}};

    try
    {
        Link::get().ensureConnected();
    }
    catch (const std::runtime_error& e)
    {
        throw CommandError(std::string("unrealSendSplat: not connected to Unreal: ") + e.what());
    }
    std::shared_ptr<RpcClient> client = Link::get().client();
    if (!client)
        throw CommandError("unrealSendSplat: not connected to Unreal");
    const json features = Link::get().status().value("features", json::array());
    if (!features.is_array() || std::ranges::find(features, json("gaussianSplat")) == features.end())
        throw CommandError("unrealSendSplat: the LilaLink plugin in this editor predates Gaussian splats. Update it with File > Install LilaLink in Project...");

    // Collision is made the first time; after that the UCX_ mesh under the splat is what goes, edits included.
    if (collision && !splat::collisionNode(g, n))
        ops::execute("splatCollision", {{"args", {n.path()}}});
    const std::string hash = sendHash(g, n, options);
    if (!force && mapping.value("hash", std::string()) == hash)
        return {{"skipped", true}, {"reason", "unchanged since the last send"}};

    progress::Scope scope("Sending " + n.name() + " to Unreal", 3.0);
    const splat::WorldSplats w = splat::worldSplats(g, n);
    if (w.position.empty())
        throw CommandError("unrealSendSplat: no splats left after the clip boxes");
    const glm::dmat3 b = splatBasisToUnreal();
    std::vector<Splat> all(w.position.size());
    for (size_t i = 0; i < all.size(); ++i)
    {
        Splat& s = all[i];
        s.position = splatToUnreal(w.position[i]);
        const auto& c = w.covariance[i];
        const glm::dmat3 lc(c[0], c[1], c[2], c[1], c[3], c[4], c[2], c[4], c[5]);
        const glm::dmat3 uc = b * lc * glm::transpose(b);
        s.cov[0] = float(uc[0][0]), s.cov[1] = float(uc[0][1]), s.cov[2] = float(uc[0][2]);
        s.cov[3] = float(uc[1][1]), s.cov[4] = float(uc[1][2]), s.cov[5] = float(uc[2][2]);
        const glm::uvec3 rgb(glm::round(glm::clamp(w.color[i], 0.0f, 1.0f) * 255.0f));
        const uint32_t alpha = uint32_t(std::lround(std::clamp(w.opacity[i], 0.0f, 1.0f) * 255.0f));
        s.rgba = rgb.x | (rgb.y << 8) | (rgb.z << 16) | (alpha << 24);
        // What a splat adds to the picture: its opacity over the area it covers.
        s.importance = w.opacity[i] * std::sqrt(std::max(float(lc[0][0] + lc[1][1] + lc[2][2]), 1e-6f));
    }
    if (maxSplats > 0 && all.size() > size_t(maxSplats))
    {
        std::vector<size_t> idx(all.size());
        std::iota(idx.begin(), idx.end(), size_t(0));
        std::nth_element(idx.begin(), idx.begin() + maxSplats, idx.end(), [&](size_t x, size_t y) { return all[x].importance > all[y].importance; });
        idx.resize(size_t(maxSplats));
        std::sort(idx.begin(), idx.end());
        std::vector<Splat> kept;
        kept.reserve(idx.size());
        for (size_t i : idx)
            kept.push_back(all[i]);
        all.swap(kept);
    }
    scope.step();

    // Tiles on Unreal's ground plane, so each streams, culls and picks its LOD on its own.
    std::map<std::pair<int64_t, int64_t>, std::vector<size_t>> tiles;
    for (size_t i = 0; i < all.size(); ++i)
        tiles[{int64_t(std::floor(all[i].position.x / tileSize)), int64_t(std::floor(all[i].position.y / tileSize))}].push_back(i);
    const fs::path dir = cacheDir() / "splats";
    std::error_code ec;
    fs::create_directories(dir, ec);
    const fs::path file = dir / (name + ".lilasplat");
    {
        std::ofstream out(file, std::ios::binary);
        if (!out)
            throw CommandError("unrealSendSplat: can't write " + paths::toUtf8(file));
        const uint32_t header[3] = {0x4c50534cu, 1u, uint32_t(tiles.size())}; // "LSPL", version, tiles
        out.write(reinterpret_cast<const char*>(header), sizeof(header));
        const std::vector<std::pair<double, float>> levels = lods ? std::vector<std::pair<double, float>>{{1.0, 1.0f}, {0.3, 1.35f}, {0.1, 1.9f}}
                                                                  : std::vector<std::pair<double, float>>{{1.0, 1.0f}};
        for (const auto& [key, members] : tiles)
        {
            glm::dvec3 lo(1e300), hi(-1e300);
            for (size_t i : members)
            {
                lo = glm::min(lo, all[i].position);
                hi = glm::max(hi, all[i].position);
            }
            const glm::dvec3 origin = (lo + hi) * 0.5;
            const int32_t ids[2] = {int32_t(key.first), int32_t(key.second)};
            out.write(reinterpret_cast<const char*>(ids), sizeof(ids));
            out.write(reinterpret_cast<const char*>(&origin), sizeof(origin));
            const uint32_t lodCount = uint32_t(members.size() < 2000 ? 1 : levels.size());
            out.write(reinterpret_cast<const char*>(&lodCount), 4);
            for (uint32_t l = 0; l < lodCount; ++l)
            {
                const std::vector<size_t> subset = l == 0 ? members : lodSubset(all, members, levels[l].first);
                const uint32_t count = uint32_t(subset.size());
                out.write(reinterpret_cast<const char*>(&count), 4);
                for (size_t i : subset)
                    writeRecord(out, all[i], origin, levels[l].second);
            }
        }
        if (!out)
            throw CommandError("unrealSendSplat: can't write " + paths::toUtf8(file));
    }
    scope.step();

    // Collision shapes in Unreal's space around one origin.
    json shapes = json::array();
    glm::dvec3 collisionOrigin(0.0);
    if (collision)
        if (Node* c = splat::collisionNode(g, n))
        {
            const std::vector<splat::CollisionShape> list = splat::collisionShapes(g, *c);
            glm::dvec3 lo(1e300), hi(-1e300);
            for (const splat::CollisionShape& s : list)
                for (const glm::dvec3& p : s.hull)
                {
                    lo = glm::min(lo, splatToUnreal(p));
                    hi = glm::max(hi, splatToUnreal(p));
                }
            if (!list.empty())
                collisionOrigin = glm::round((lo + hi) * 0.5);
            auto vec = [](const glm::dvec3& v) { return json::array({v.x, v.y, v.z}); };
            for (const splat::CollisionShape& s : list)
            {
                if (s.isBox)
                {
                    glm::dvec3 ax[3];
                    for (int k = 0; k < 3; ++k)
                        ax[k] = b * s.box.axes[k];
                    // A right-handed frame in Unreal's left-handed space: one axis flips, which a box doesn't mind.
                    if (glm::dot(glm::cross(ax[0], ax[1]), ax[2]) < 0.0)
                        ax[2] = -ax[2];
                    shapes.push_back({{"box", true},
                                      {"center", vec(splatToUnreal(s.box.center) - collisionOrigin)},
                                      {"x", vec(ax[0])},
                                      {"y", vec(ax[1])},
                                      {"z", vec(ax[2])},
                                      {"size", vec(s.box.half * 2.0)}});
                }
                else
                {
                    json pts = json::array();
                    for (const glm::dvec3& p : s.hull)
                        pts.push_back(vec(splatToUnreal(p) - collisionOrigin));
                    shapes.push_back({{"box", false}, {"points", pts}});
                }
            }
        }

    mapping["folder"] = folder;
    mapping["name"] = name;
    mapping["contentPath"] = folder + "/SM_" + name;
    mapping["tileSize"] = tileSize;
    mapping["lods"] = lods;
    mapping["maxSplats"] = maxSplats;
    mapping["collision"] = collision;
    mapping["hash"] = hash;
    setMapping(mapping);

    const json params = {{"file", paths::toUtf8(file)},
                         {"folder", folder},
                         {"name", name},
                         {"label", n.name()},
                         {"collision", shapes},
                         {"collisionOrigin", {collisionOrigin.x, collisionOrigin.y, collisionOrigin.z}}};
    const size_t count = all.size();
    if (a.get<bool>("wait", false))
    {
        RpcResult r = client->call("importGaussianSplat", params, importCallOptions());
        if (!r.ok)
            throw CommandError("unrealSendSplat: " + r.error);
        json out = r.result;
        out["splats"] = count;
        out["tiles"] = tiles.size();
        return out;
    }
    const std::string what = n.name();
    client->callOnMain("importGaussianSplat", params, importCallOptions(), [what](RpcResult r) {
        if (!r.ok)
            return log::error("Unreal: sending {} failed: {}", what, r.error);
        for (const json& warn : r.result.value("warnings", json::array()))
            log::warn("Unreal: {}: {}", what, warn.get<std::string>());
        log::info("Unreal: {} -> {} tiles, {} collision shapes", what, r.result.value("tiles", 0), r.result.value("collisionShapes", 0));
    });
    return {{"queued", true}, {"file", paths::toUtf8(file)}, {"splats", count}, {"tiles", tiles.size()}, {"collisionShapes", shapes.size()}};
}
} // namespace

void resendSplatIfChanged(const json& mapping, bool force)
{
    const std::string node = mapping.value("node", std::string());
    try
    {
        const json r = ops::execute("unrealSendSplat", {{"args", {node}}, {"force", force}});
        if (r.value("skipped", false))
            log::info("Unreal sync: {} unchanged", node);
    }
    catch (const CommandError& e)
    {
        log::error("Unreal sync: {}: {}", node, e.what());
    }
}

void registerSplatSendCommands()
{
    using T = ArgType;
    ops::registerCommand({
        .name = "unrealSendSplat",
        .doc = "Send a Gaussian splat to the open Unreal level. Its splats go in tiles, one static mesh each with three LODs, and "
               "M_LilaGaussianSplat draws them. That material is built on MF_LilaGaussianSplat, which you can use in your own materials. The "
               "collision under the splat (splatCollision, made now when there is none) goes on a hidden actor that blocks "
               "everything. The splat stays mapped, so saving the scene sends it again when it changed. Returns what was sent, or "
               "Unreal's reply with wait=True.",
        .positionalDoc = "gaussianSplat (default: the selected one)",
        .flags = {{"folder", "f", T::String, nullptr, "Content folder (default /Game/Lila/Splats, or the mapped one)."},
                  {"name", "n", T::String, nullptr, "Asset name base: SM_<name>_<tile> (default the splat's, or the mapped one)."},
                  {"tileSize", "", T::Float, nullptr, "Tile size, cm (default 1000, or the mapped one).", {}, "", 100.0},
                  {"lods", "", T::Bool, nullptr, "Make LODs with fewer, larger splats for distance (default on)."},
                  {"maxSplats", "", T::Int, nullptr, "Keep at most this many splats, the most visible ones; 0 keeps all (default)."},
                  {"collision", "", T::Bool, nullptr, "Send the collision (default on)."},
                  {"force", "", T::Bool, true, "Send even when nothing changed since the last send."},
                  {"wait", "wt", T::Bool, false, "Block until Unreal answers and return its reply."}},
        .undoable = false,
        .run = sendSplat,
    });
}
} // namespace lila::link
