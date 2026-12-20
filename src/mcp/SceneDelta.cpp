#include "mcp/SceneDelta.h"

#include "core/Profile.h"
#include "geo/Mesh.h"
#include "geo/Topology.h"
#include "scene/Graph.h"
#include "scene/MeshNodes.h"
#include "scene/Transform.h"

#include <format>
#include <memory>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

namespace lila::mcp
{
namespace
{
constexpr size_t kMaxLines = 12;

struct Health
{
    size_t faces = 0, triangles = 0, border = 0, nonManifold = 0, shells = 0;
};

Health health(const geo::Mesh& m)
{
    Health h;
    for (geo::Index f = 0; f < m.faceCapacity(); ++f)
        if (m.faceValid(f))
        {
            ++h.faces;
            h.triangles += m.faceSize(f) - 2;
        }
    for (geo::Index e = 0; e < m.edgeCapacity(); ++e)
        if (m.edgeValid(e))
        {
            geo::Index c = m.edgeFaceCount(e);
            h.border += c == 1;
            h.nonManifold += c > 2;
        }
    std::vector<geo::Index> shell;
    h.shells = h.faces ? geo::faceComponents(m, shell) : 0;
    return h;
}

/** Health of a mesh, remembered while it lives: this call's "after" is the next call's "before". */
Health healthOf(const scene::MeshPtr& mesh)
{
    static std::unordered_map<const geo::Mesh*, std::pair<std::weak_ptr<const geo::Mesh>, Health>> cache;
    std::erase_if(cache, [](const auto& e) { return e.second.first.expired(); });
    if (auto it = cache.find(mesh.get()); it != cache.end() && it->second.first.lock() == mesh)
        return it->second.second;
    Health h = health(*mesh);
    cache[mesh.get()] = {mesh, h};
    return h;
}

std::string box(const geo::Mesh& m, const glm::dmat4& w)
{
    glm::dvec3 lo = m.bounds().min, hi = m.bounds().max, a(1e300), b(-1e300);
    for (int i = 0; i < 8; ++i)
    {
        glm::dvec3 c = glm::dvec3(w * glm::dvec4(i & 1 ? hi.x : lo.x, i & 2 ? hi.y : lo.y, i & 4 ? hi.z : lo.z, 1.0));
        a = glm::min(a, c);
        b = glm::max(b, c);
    }
    return std::format("box [{:.4g}, {:.4g}, {:.4g}] to [{:.4g}, {:.4g}, {:.4g}]", a.x, a.y, a.z, b.x, b.y, b.z);
}

/** "1240 faces (was 1180), 2 shells (was 1), OPEN 12 border edges": counts, with the old value where it moved. */
std::string describeHealth(const Health& now, const Health* was)
{
    auto field = [&](size_t v, size_t old, const char* unit) {
        std::string s = std::format("{} {}", v, unit);
        if (was && v != old)
            s += std::format(" (was {})", old);
        return s;
    };
    std::string s = field(now.faces, was ? was->faces : 0, "faces") + ", " + field(now.triangles, was ? was->triangles : 0, "tris") + ", " +
                    field(now.shells, was ? was->shells : 0, now.shells == 1 ? "shell" : "shells");
    if (now.border)
        s += ", OPEN " + field(now.border, was ? was->border : 0, "border edges");
    else if (was && was->border)
        s += ", closed";
    if (now.nonManifold)
        s += ", " + field(now.nonManifold, was ? was->nonManifold : 0, "NON-MANIFOLD edges");
    return s;
}
} // namespace

SceneDelta::SceneDelta() : mBefore(take()) {}

std::map<scene::NodeId, SceneDelta::Entry> SceneDelta::take()
{
    LILA_ZONE();

    scene::Graph& g = scene::Graph::current();
    g.evaluate();
    std::map<scene::NodeId, Entry> out;
    std::vector<std::pair<scene::NodeId, scene::NodeId>> stack; // node, parent
    for (scene::NodeId r : g.roots())
        stack.emplace_back(r, scene::kNoNode);
    while (!stack.empty())
    {
        auto [id, parent] = stack.back();
        stack.pop_back();
        scene::Node* n = g.node(id);
        if (!n)
            continue;
        Entry& e = out[id];
        e.name = n->name();
        e.path = n->path();
        e.parent = parent;
        e.world = n->as<glm::dmat4>(scene::Transform::kWorldMatrix);
        if (n->type().isA("mesh"))
        {
            e.mesh = true;
            e.lattice = n->type().isA("lattice");
            e.out = n->as<scene::MeshPtr>(scene::MeshNode::kOutMesh);
        }
        for (scene::NodeId c : g.children(id))
            stack.emplace_back(c, id);
    }
    return out;
}

SceneDelta::Report SceneDelta::report() const
{
    LILA_ZONE();

    std::map<scene::NodeId, Entry> after = take();
    Report r;
    std::vector<std::string> lines;
    size_t more = 0;
    auto add = [&](std::string line) {
        if (lines.size() < kMaxLines)
            lines.push_back(std::move(line));
        else
            ++more;
    };
    auto touch = [&](const Entry* was, const Entry& now) {
        r.touched.push_back(now.path);
        if (was && was->path != now.path)
            r.touched.push_back(was->path);
    };
    for (const auto& [id, e] : after)
    {
        auto it = mBefore.find(id);
        const Entry* was = it == mBefore.end() ? nullptr : &it->second;
        const bool meshChanged = e.mesh && e.out && (!was || was->out != e.out);
        // Children of a moved node move with it; only the node that moved is news.
        auto movedAt = [&](scene::NodeId n) {
            auto a = after.find(n);
            auto b = mBefore.find(n);
            return a != after.end() && b != mBefore.end() && a->second.world != b->second.world;
        };
        const bool moved = was && was->world != e.world && !movedAt(e.parent);
        if (was && !meshChanged && !moved)
        {
            if (was->name != e.name)
            {
                add(std::format("renamed {} -> {}", was->name, e.name));
                r.changes.push_back({{"change", "renamed"}, {"name", e.name}, {"was", was->name}});
                touch(was, e);
            }
            continue;
        }
        touch(was, e);
        nlohmann::json change = {{"change", was ? (meshChanged ? "edited" : "moved") : "added"}, {"name", e.name}};
        if (was && was->name != e.name)
            change["was"] = was->name;
        std::string line = (was ? (meshChanged ? "edited " : "moved ") : "added ") + e.name;
        if (was && was->name != e.name)
            line += " (was " + was->name + ")";
        if (e.mesh && e.out)
        {
            if (meshChanged && !e.lattice)
            {
                Health now = healthOf(e.out);
                std::optional<Health> old;
                if (was && was->out)
                    old = healthOf(was->out);
                line += ": " + describeHealth(now, old ? &*old : nullptr);
                change["faces"] = now.faces;
                change["shells"] = now.shells;
                change["borderEdges"] = now.border;
                change["nonManifoldEdges"] = now.nonManifold;
            }
            line += " | " + box(*e.out, e.world);
        }
        r.changes.push_back(std::move(change));
        add(std::move(line));
    }
    for (const auto& [id, e] : mBefore)
        if (!after.contains(id))
        {
            add("removed " + e.name);
            r.changes.push_back({{"change", "removed"}, {"name", e.name}});
            r.touched.push_back(e.path);
        }
    if (lines.empty())
        return r;
    r.text = "scene changes:\n";
    for (const std::string& l : lines)
        r.text += "  " + l + "\n";
    if (more)
        r.text += std::format("  and {} more\n", more);
    return r;
}
} // namespace lila::mcp
