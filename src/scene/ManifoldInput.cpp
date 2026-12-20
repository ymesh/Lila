#include "scene/ManifoldInput.h"

#include "core/MainQueue.h"
#include "core/Profile.h"
#include "geo/Manifold.h"
#include "scene/Diagnostics.h"
#include "scene/Graph.h"
#include "scene/MeshNodes.h"
#include "scene/Modifiers.h"

#include <nlohmann/json.hpp>

#include <format>
#include <map>
#include <set>
#include <vector>
#include <unordered_set>

namespace lila::scene::manifoldInput
{
namespace
{
/** Counts for one modifier's input, kept while its topology stays the same. */
struct Counted
{
    uint64_t topology = 0;
    size_t edges = 0, points = 0;
};

struct Watch
{
    std::set<std::string> types;
    std::map<NodeId, Counted> counts; // by modifier
    /** The messages each mesh has standing, so an unchanged result never touches the issue list. */
    std::map<NodeId, std::vector<std::string>> reported;
    std::unordered_set<NodeId> pending; // meshes
    bool all = false;
    bool queued = false;
    bool running = false; // checks evaluate meshes; their own notifications don't queue more
};

Watch& watch()
{
    static Watch w;
    return w;
}

bool watchedModifier(const Node& n)
{
    return modifiers::asModifier(&n) && watch().types.contains(n.type().registered().name);
}

const Counted* countInput(Graph& g, const ModifierNode& mod)
{
    const PlugValue v = g.value({mod.id(), mod.inAttr, -1});
    const MeshPtr* in = std::get_if<MeshPtr>(&v);
    if (!in || !*in)
        return nullptr;
    Counted& c = watch().counts[mod.id()];
    if (c.topology != (*in)->topologyId())
    {
        const geo::NonManifold bad = geo::findNonManifold(**in);
        c = {(*in)->topologyId(), bad.edges.size(), bad.touching};
    }
    return &c;
}

std::string plural(size_t n, const char* one, const char* many) { return std::format("{} {}", n, n == 1 ? one : many); }

void checkMesh(Graph& g, NodeId id)
{
    Watch& w = watch();
    const Node* n = g.node(id);
    std::vector<std::string> messages;
    if (n && dynamic_cast<const MeshNode*>(n))
        for (NodeId modId : modifiers::stack(g, id))
        {
            const ModifierNode* mod = modifiers::asModifier(g.node(modId));
            if (!mod || !watchedModifier(*mod) || !mod->as<bool>(mod->enabledAttr))
                continue;
            const Counted* c = countInput(g, *mod);
            if (!c || (!c->edges && !c->points))
                continue;
            std::string found;
            if (c->edges)
                found = plural(c->edges, "edge with three or more faces", "edges with three or more faces");
            if (c->points)
                found += (found.empty() ? "" : " and ") + plural(c->points, "point where parts touch", "points where parts touch");
            messages.push_back(std::format("{} gets {} in its input and skips them, so the result can look wrong there. A "
                                           "face left inside the mesh is the usual cause: select it and delete it.",
                                           mod->name(), found));
        }
    auto it = w.reported.find(id);
    if (it == w.reported.end() ? messages.empty() : it->second == messages)
        return;
    diagnostics::clear(kSource, id);
    if (messages.empty())
    {
        w.reported.erase(id);
        return;
    }
    const std::string path = nlohmann::json(n->path()).dump();
    for (const std::string& m : messages)
    {
        diagnostics::Issue issue;
        issue.source = kSource;
        issue.severity = diagnostics::Severity::Warning;
        issue.target = n->path();
        issue.message = m;
        issue.select = "from lila import ops\nops.meshRepair(" + path +
                       ", mode='select', coincident=False, zeroLengthEdges=False, lamina=False, zeroAreaFaces=False, "
                       "flippedNormals=False, nonManifoldEdges=True, nonManifoldVertices=True)";
        diagnostics::report(std::move(issue));
    }
    w.reported[id] = std::move(messages);
}

void runCheck()
{
    LILA_ZONE();
    Watch& w = watch();
    w.queued = false;
    w.running = true;
    struct Done
    {
        bool& flag;
        ~Done() { flag = false; }
    } done{w.running};
    Graph& g = Graph::current();
    std::unordered_set<NodeId> ids = std::move(w.pending);
    w.pending.clear();
    if (w.all)
    {
        w.all = false;
        for (const auto& [mesh, messages] : w.reported)
            ids.insert(mesh);
        for (NodeId id : g.nodes())
            if (const Node* n = g.node(id); n && dynamic_cast<const MeshNode*>(n))
                ids.insert(id);
    }
    for (NodeId id : ids)
        checkMesh(g, id);
}

void schedule()
{
    Watch& w = watch();
    if (w.queued)
        return;
    w.queued = true;
    mainq::post("non-manifold input check", runCheck);
}

/** A node with a mesh output that isn't a shape: a generator or a stored base mesh. */
bool feedsMesh(const Node& n)
{
    if (n.type().dag)
        return false;
    for (const AttrDef& a : n.type().attrs)
        if (a.type == PlugType::Mesh && (a.flags & AttrOutput))
            return true;
    return false;
}

/** The meshes a change to node id can reach the watched modifiers of. */
void markChanged(Graph& g, NodeId id)
{
    Watch& w = watch();
    const Node* n = g.node(id);
    if (!n)
        return;
    if (dynamic_cast<const MeshNode*>(n))
        w.pending.insert(id);
    else if (modifiers::asModifier(n))
    {
        if (const NodeId mesh = modifiers::meshOf(g, id); mesh != kNoNode)
            w.pending.insert(mesh);
    }
    else if (feedsMesh(*n))
        // A generator or a base mesh source feeds a stack this can't cheaply trace, so every watched stack is checked.
        for (NodeId m : g.nodes())
            if (const Node* mn = g.node(m); mn && dynamic_cast<const MeshNode*>(mn))
                for (NodeId mod : modifiers::stack(g, m))
                    if (const Node* modNode = g.node(mod); modNode && watchedModifier(*modNode))
                    {
                        w.pending.insert(m);
                        break;
                    }
}

void watchGraph()
{
    Graph::current().addListener([](Change c, NodeId id) {
        Watch& w = watch();
        if (w.running)
            return;
        switch (c)
        {
        case Change::Reset:
        case Change::Cleared:
            w.all = true;
            w.counts.clear();
            break;
        case Change::Deleted:
            // A watched modifier going changes its mesh's stack, and its mesh can't be found from it any more.
            if (w.counts.erase(id))
            {
                w.all = true;
                break;
            }
            if (w.reported.erase(id))
                diagnostics::clear(kSource, id);
            return;
        case Change::Created:
        case Change::Value:
        case Change::Connection:
            markChanged(Graph::current(), id);
            if (w.pending.empty())
                return;
            break;
        default:
            return;
        }
        schedule();
    });
}
} // namespace

void require(const std::string& modifierType)
{
    watch().types.insert(modifierType);
    watch().all = true;
    schedule();
}

bool needed(const std::string& modifierType) { return watch().types.contains(modifierType); }

void registerCommands()
{
    for (const char* t : {"autoBevelModifier", "bevelModifier", "subdivisionModifier", "debevelModifier", "decimateModifier"})
        watch().types.insert(t);
    watchGraph();
}
} // namespace lila::scene::manifoldInput
