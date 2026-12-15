#include "tex/GraphLayout.h"

#include "tex/Plan.h"
#include "tex/Ports.h"

#include <cmath>

namespace lila::tex::layout
{
bool hasPreview(const std::string& type) { return type != kMaterialOutputType && type != kGroupInputType && type != kGroupOutputType; }

double height(size_t rows, bool preview) { return gn::layout::height(rows, preview ? kPreview : 0.0); }

double height(const Graph& g, const GNode& n)
{
    const NodePorts p = portsOf(g, n);
    size_t rows = p.inputs.size() + p.outputs.size() + (n.type == kGroupType ? 1 : 0);
    // Choices and checks are the settings the canvas draws on the node.
    for (const ParamDecl& d : p.params)
        if (!d.hidden && (d.type == ParamType::Enum || d.type == ParamType::Bool))
            ++rows;
    return height(rows, hasPreview(n.type));
}

void arrange(Graph& g)
{
    gn::layout::arrange(g.nodes, g.links, [&](const GNode& n) { return height(g, n); });
}

Positions positionsOf(const Graph& g)
{
    Positions out;
    for (const GNode& n : g.nodes)
        out[n.name] = n.position;
    return out;
}

void keep(Graph& g, const Positions& kept, const std::string& anchor)
{
    gn::layout::keep(g.nodes, kept, [&](const GNode& n) { return height(g, n); }, anchor);
}

void insertBefore(Graph& g, const std::string& target, const std::string& node)
{
    const glm::dvec2 at = g.node(target)->position;
    bool room = true;
    for (const GLink& l : g.links)
        if (l.toNode == node)
            if (const GNode* source = g.node(l.fromNode))
                room = room && source->position.x <= at.x - 2.0 * kColumn;
    if (!room)
        for (GNode& n : g.nodes)
            if (n.name != node && n.position.x >= at.x)
                n.position.x += kColumn;
    Positions others = positionsOf(g);
    others.erase(node);
    g.node(node)->position = {g.node(target)->position.x - kColumn, at.y};
    keep(g, others);
}

uint64_t stamp(const Graph& g)
{
    std::string key;
    for (const auto& [name, at] : positionsOf(g))
        key += name + ":" + std::to_string(std::llround(at.x)) + "," + std::to_string(std::llround(at.y)) + ";";
    return hash64(key);
}
} // namespace lila::tex::layout
