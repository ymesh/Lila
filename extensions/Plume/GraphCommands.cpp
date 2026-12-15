// Commands that give a domain a graph.

#include "Plume.h"
#include "Program.h"

#include <lila/Command.h>
#include <lila/GeometryNodes.h>
#include <lila/Graph.h>

using namespace lila;
using namespace lila::scene;

namespace plume
{
void registerGraphCommands(ext::Context& ctx)
{
    using T = ArgType;
    ctx.registerCommand({
        .name = "plumeCreateGraph",
        .doc = "Give a Plume domain a node graph, edited in the Node Editor: a starter one, or an existing group's. Returns the group.",
        .positionalDoc = "domain (default the selection)",
        .flags = {{"group", "g", T::String, nullptr, "An existing geometry-nodes group holding Plume nodes."}},
        .run = [](const Args& a) -> json {
            Graph& g = Graph::current();
            const Node* d = nullptr;
            for (const std::string& name : a.objects())
                if (Node* n = g.find(name); n && isDomain(*n))
                    d = n;
            if (!d)
                throw CommandError("plumeCreateGraph: select or name a Plume domain");
            const NodeId id = d->id();
            std::string name = a.get<std::string>("group", "");
            if (!name.empty() && !gn::findGroupNode(g, name))
                throw CommandError("plumeCreateGraph: no group named '" + name + "'");
            if (name.empty())
            {
                std::string base = d->name() + "Graph";
                for (char& c : base)
                    if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_')
                        c = '_';
                if (!gn::validIdentifier(base))
                    base = "PlumeGraph";
                name = base;
                for (int i = 2; gn::findGroupNode(g, name); ++i)
                    name = base + std::to_string(i);
                ops::execute("gnCreateGroup", {{"args", {name}}});
                Node* groupNode = gn::findGroupNode(g, name);
                gn::Group starter = starterGraph(name);
                g.setValue({groupNode->id(), 0}, starter.toJson().dump());
            }
            g.setValue({id, attrIndex(*g.node(id), "graph")}, name);
            return name;
        },
    });
}
} // namespace plume
