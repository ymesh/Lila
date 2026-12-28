#include "scene/StandIns.h"

#include "core/Log.h"
#include "ops/Command.h"
#include "scene/Node.h"
#include "scene/Relocate.h"

#include <algorithm>
#include <memory>
#include <unordered_set>

namespace lila::scene::standIns
{
namespace
{
std::vector<std::shared_ptr<Provider>>& providers()
{
    static std::vector<std::shared_ptr<Provider>> all;
    return all;
}
} // namespace

void registerType()
{
    if (types::find(kType))
        return;
    const NodeType* transform = types::find("transform");
    const uint32_t flags = AttrInput | AttrStorable | AttrHidden;
    NodeType t{.name = kType, .base = transform, .dag = true, .icon = "box", .create = transform->create};
    t.doc = "Stands for an object that isn't loaded in full: its proxy or its bounding box. It is for display only.";
    t.standIn = true;
    t.ownAttrs = {
        {.name = kMesh, .type = PlugType::Mesh, .defaultValue = MeshPtr(), .flags = flags, .doc = "The proxy it shows."},
        {.name = kMin, .type = PlugType::Vec3, .defaultValue = glm::dvec3(0.0), .flags = flags, .doc = "The object's bounds."},
        {.name = kMax, .type = PlugType::Vec3, .defaultValue = glm::dvec3(0.0), .flags = flags, .doc = "The object's bounds."},
    };
    relocate::registerNeutral(t.name);
    types::registerType(std::move(t));
}

void add(Provider provider) { providers().push_back(std::make_shared<Provider>(std::move(provider))); }

void add(ext::Context& ctx, Provider provider)
{
    auto p = std::make_shared<Provider>(std::move(provider));
    providers().push_back(p);
    ctx.track("standIns:" + p->nodeType, [p] { std::erase(providers(), p); });
}

bool showsMesh(const Node& standIn)
{
    const int mesh = standIn.type().attrIndex(kMesh);
    return mesh >= 0 && standIn.as<MeshPtr>(mesh) != nullptr;
}

std::vector<NodeId> under(const Graph& g, const std::vector<NodeId>& nodes)
{
    const std::unordered_set<NodeId> tops(nodes.begin(), nodes.end());
    std::vector<NodeId> out;
    for (NodeId id : g.nodes())
    {
        const Node* n = g.node(id);
        if (!n || !n->type().standIn)
            continue;
        bool inside = tops.empty();
        for (NodeId p = id; !inside && p != kNoNode; p = g.parent(p))
            inside = tops.contains(p);
        if (inside)
            out.push_back(id);
    }
    return out;
}

size_t loadFull(Graph& g, const std::vector<NodeId>& nodes, std::string_view command)
{
    const std::vector<NodeId> found = under(g, nodes);
    if (found.empty())
        return 0;
    log::info("{}: loading {} object(s) in full that were shown as proxies or boxes", command, found.size());
    for (const std::shared_ptr<Provider>& p : std::vector<std::shared_ptr<Provider>>(providers()))
    {
        std::vector<std::string> paths;
        for (NodeId id : found)
            if (const Node* n = g.node(id); n && n->type().isA(p->nodeType))
                paths.push_back(g.path(id));
        if (!paths.empty())
            p->load(paths);
    }
    if (const size_t left = std::ranges::count_if(found, [&](NodeId id) { return g.node(id) != nullptr; }))
        throw CommandError(std::string(command) + ": " + std::to_string(left) + " object(s) shown as proxies or boxes could not be loaded in full");
    return found.size();
}

NodeId nearest(const Graph& g, std::string path)
{
    for (;;)
    {
        if (const Node* n = path.empty() ? nullptr : g.find(path))
            return n->id();
        const size_t bar = path.find_last_of('|');
        if (bar == std::string::npos)
            return kNoNode;
        path.resize(bar);
    }
}

size_t loadFor(const Args& a, std::string_view command, size_t first)
{
    Graph& g = Graph::current();
    std::vector<NodeId> nodes;
    for (size_t i = first; i < a.positional.size(); ++i)
        if (a.positional[i].is_string())
            if (const NodeId id = nearest(g, a.positional[i].get<std::string>()); id != kNoNode)
                nodes.push_back(id);
    if (nodes.empty())
    {
        const bool everything = a.has("selectionOnly") && !a.get<bool>("selectionOnly", true);
        if (!everything && (a.positional.size() > first || g.selection().empty()))
            return 0;
        if (!everything)
            nodes = g.selection();
    }
    return loadFull(g, nodes, command);
}
} // namespace lila::scene::standIns
