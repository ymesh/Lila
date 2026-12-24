#include "scene/PerObject.h"

#include "scene/Node.h"

#include <algorithm>

namespace lila::scene
{
std::vector<NodeId> targetsOf(const Args& a, const char* cmd, const PickTarget& pick)
{
    const Graph& g = Graph::current();
    std::vector<NodeId> out;
    auto add = [&](NodeId id) {
        if (std::ranges::find(out, id) == out.end())
            out.push_back(id);
    };
    const bool named = !a.positional.empty();
    for (const std::string& name : a.objects())
    {
        const Node* n = g.find(name);
        if (!n)
            throw CommandError(std::string(cmd) + ": no node named '" + name + "'");
        const NodeId id = pick ? pick(g, *n, a) : n->id();
        if (id != kNoNode)
            add(id);
        else if (named)
            add(n->id());
    }
    return out;
}

PickTarget pickType(std::string type)
{
    return [type = std::move(type)](const Graph&, const Node& n, const Args&) { return n.type().isA(type) ? n.id() : kNoNode; };
}

std::function<json(json)> keepOneArg(OneArg which)
{
    return [which](json call) {
        const std::vector<std::string> objs = Args{.positional = call.value("args", json::array())}.objects();
        if (call.contains("args") && !call["args"].empty() && objs.size() > 1)
            call["args"] = json::array({which == OneArg::First ? objs.front() : objs.back()});
        return call;
    };
}

CommandDef perObject(CommandDef def, PickTarget pick, OneArg was)
{
    def.version = 2;
    def.upgraders = {keepOneArg(was)};
    def.run = [name = def.name, run = std::move(def.run), pick = std::move(pick)](const Args& a) -> json {
        Graph& g = Graph::current();
        const std::vector<NodeId> targets = targetsOf(a, name.c_str(), pick);
        // With nothing usable the command itself says what it needs.
        if (targets.empty())
            return run(a);

        json results = json::array();
        std::vector<NodeId> made, selected = g.selection();
        for (NodeId id : targets)
        {
            if (!g.node(id))
                continue;
            Args one = a;
            one.positional = json::array({g.path(id)});
            results.push_back(run(one));
            if (g.selection() != selected)
            {
                selected = g.selection();
                made.insert(made.end(), selected.begin(), selected.end());
            }
        }
        if (targets.size() == 1)
            return results[0];
        std::erase_if(made, [&](NodeId id) { return !g.node(id); });
        if (!made.empty())
            g.select(made);
        return results;
    };
    return def;
}
} // namespace lila::scene
