#include "mayacompat/MayaCompat.h"
#include "mayacompat/Scene.h"

#include <unordered_set>

/** The current namespace, and the nodes the outermost command call makes going into it. */
namespace lila::mayacompat
{
namespace
{
struct NamespaceState
{
    std::string current;
    int depth = 0;
    bool tracking = false;
    std::unordered_set<NodeId> before;
    std::unordered_set<std::string> rooted;
};

NamespaceState& namespaceState()
{
    static NamespaceState s;
    return s;
}
} // namespace

void setCurrentNamespace(std::string ns) { namespaceState().current = std::move(ns); }

const std::string& currentNamespace() { return namespaceState().current; }

void keepAtRoot(const std::string& name)
{
    if (namespaceState().tracking)
        namespaceState().rooted.insert(name);
}

void beginCall()
{
    NamespaceState& s = namespaceState();
    if (s.depth++ != 0 || s.current.empty())
        return;
    s.tracking = true;
    s.before.clear();
    for (NodeId id : graph().nodes())
        s.before.insert(id);
}

std::vector<std::pair<std::string, std::string>> endCall()
{
    NamespaceState& s = namespaceState();
    std::vector<std::pair<std::string, std::string>> out;
    if (s.depth != 1 || !s.tracking)
    {
        s.depth = std::max(0, s.depth - 1);
        return out;
    }
    s.tracking = false;
    const std::unordered_set<std::string> rooted = std::exchange(s.rooted, {});
    // A call that opened or cleared the scene went back to the root namespace.
    if (s.current.empty())
    {
        s.before.clear();
        s.depth = 0;
        return out;
    }
    Graph& g = graph();
    std::vector<NodeId> made;
    for (NodeId id : g.nodes())
        if (!s.before.contains(id))
            made.push_back(id);
    s.before.clear();
    try
    {
        for (NodeId id : made)
        {
            const Node* n = g.node(id);
            if (!n || isHelper(id))
                continue;
            const bool both = bearsShape(*n) && !isShapeOnly(*n);
            std::vector<Obj> sides{{id, isShapeOnly(*n)}};
            if (both)
                sides.push_back({id, true});
            std::vector<std::string> old;
            for (const Obj& o : sides)
                old.push_back(shortName(o));
            // A shape named after its transform follows it; one with a name of its own is renamed too.
            for (size_t i = 0; i < sides.size(); ++i)
                if (old[i].find(':') == std::string::npos && !rooted.contains(old[i]) && (i == 0 || meta(id).contains("shape")))
                    execute("rename", json::array({nameOf(sides[i], true), s.current + ":" + old[i]}), json::object());
            for (size_t i = 0; i < sides.size(); ++i)
                if (const std::string now = shortName(sides[i]); now != old[i])
                    out.emplace_back(old[i], now);
        }
    }
    catch (...)
    {
        s.depth = 0;
        throw;
    }
    s.depth = 0;
    return out;
}
} // namespace lila::mayacompat
