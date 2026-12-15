#include "gn/NodeLayout.h"

#include "gn/Gn.h"
#include "gn/NodeLib.h"
#include "gn/Routing.h"

#include <algorithm>
#include <climits>
#include <cmath>

namespace lila::gn::layout
{
double height(size_t rows, double preview) { return kHeader + (preview > 0.0 ? preview + 8.0 : 0.0) + kRow * double(rows) + 6.0; }

double height(const Group& g, const GNode& n)
{
    const NodeDecl* d = findDecl(n.type);
    if (!d)
        return height(0);
    const Sockets s = d->socketsFor(g, n);
    // Portals draw no settings.
    const bool portal = n.type == kSendType || n.type == kReceiveType;
    return height(s.inputs.size() + s.outputs.size() + (portal ? 0 : d->props.size()));
}

void arrange(std::vector<GNode>& nodes, const std::vector<GLink>& links, const HeightOf& heightOf)
{
    std::map<std::string, std::vector<std::string>> sources, readers;
    for (const GLink& l : withPortalLinks(nodes, links))
        if (l.fromNode != l.toNode)
        {
            sources[l.toNode].push_back(l.fromNode);
            readers[l.fromNode].push_back(l.toNode);
        }
    std::map<std::string, int> rank;
    std::function<int(const std::string&, int)> rankOf = [&](const std::string& n, int guard) -> int {
        if (auto it = rank.find(n); it != rank.end())
            return it->second;
        int r = 0;
        if (guard < 256)
            for (const std::string& s : sources[n])
                r = std::max(r, rankOf(s, guard + 1) + 1);
        return rank[n] = r;
    };
    int last = 0;
    for (const GNode& n : nodes)
        last = std::max(last, rankOf(n.name, 0));
    for (const GNode& n : nodes)
    {
        if (n.type == "GroupOutput" || n.type == "materialOutput")
            rank[n.name] = last;
        else if (n.type != "GroupInput" && sources[n.name].empty() && !readers[n.name].empty())
        {
            // A source sits beside its first reader.
            int first = INT_MAX;
            for (const std::string& r : readers[n.name])
                first = std::min(first, rank[r]);
            rank[n.name] = std::max(0, first - 1);
        }
    }
    std::map<int, double> bottom;
    for (GNode& n : nodes)
    {
        const int column = rank[n.name];
        n.position = {kColumn * double(column), bottom[column]};
        bottom[column] += heightOf(n) + kRowGap;
    }
}

void arrange(Group& g)
{
    arrange(g.nodes, g.links, [&](const GNode& n) { return height(g, n); });
}

void keep(std::vector<GNode>& nodes, const Positions& kept, const HeightOf& heightOf, const std::string& anchor)
{
    struct Box
    {
        glm::dvec2 at;
        double height;
    };
    glm::dvec2 shift(0.0);
    if (const auto a = std::ranges::find(nodes, anchor, &GNode::name); a != nodes.end() && kept.contains(anchor))
        shift = kept.at(anchor) - a->position;
    std::vector<Box> taken;
    for (GNode& n : nodes)
        if (auto it = kept.find(n.name); it != kept.end())
        {
            n.position = it->second;
            taken.push_back({n.position, heightOf(n)});
        }
    for (GNode& n : nodes)
    {
        if (kept.contains(n.name))
            continue;
        Box box{n.position + shift, heightOf(n)};
        auto covers = [&](const Box& b) {
            return std::abs(b.at.x - box.at.x) < kNodeWidth && b.at.y < box.at.y + box.height && box.at.y < b.at.y + b.height;
        };
        for (auto hit = std::ranges::find_if(taken, covers); hit != taken.end(); hit = std::ranges::find_if(taken, covers))
            box.at.y = hit->at.y + hit->height + kRowGap;
        n.position = box.at;
        taken.push_back(box);
    }
}

void keep(Group& g, const Positions& kept)
{
    keep(g.nodes, kept, [&](const GNode& n) { return height(g, n); });
}
} // namespace lila::gn::layout
