#include "curve/StrandDisplay.h"

#include "curve/CurveNodes.h"
#include "scene/Graph.h"

#include <algorithm>
#include <optional>

namespace lila::curve
{
bool showsGroom(const scene::Node& curve)
{
    const std::optional<scene::PlugRef> from = scene::Graph::current().source({curve.id(), CurveShape::kCreate, -1});
    if (!from)
        return false;
    const scene::Node* src = scene::Graph::current().node(from->node);
    return src && src->type().isA("groom") && from->attr == src->type().attrIndex("outStrands");
}

bool isLargeSet(const scene::Node& curve)
{
    size_t points = 0;
    for (const Spline& s : splinesOf(curve.value(CurveShape::kLocal)))
        if ((points += s.size()) >= kAutoStrandPoints)
            return true;
    return false;
}

bool showsStrands(const scene::Node& curve)
{
    switch (displayAs(curve))
    {
    case DisplayAs::Lines: return false;
    case DisplayAs::Strands: return true;
    default: return showsGroom(curve) || isLargeSet(curve);
    }
}

DisplayAs displayAs(const scene::Node& curve)
{
    return DisplayAs(std::clamp<int64_t>(curve.as<int64_t>(curve.type().attrIndex("displayAs")), 0, 2));
}

glm::dvec3 strandColor(const scene::Node& curve)
{
    return curve.as<glm::dvec3>(curve.type().attrIndex("strandColor"));
}

double strandWidth(const scene::Node& curve)
{
    return curve.as<double>(curve.type().attrIndex("strandWidth"));
}

const std::vector<double>* pointWidths(const Spline& s, bool groom)
{
    const auto it = s.pointAttrs.find(kWidthAttr);
    if (it == s.pointAttrs.end() || it->second.size() != s.size())
        return nullptr;
    // GroomLab's strands carry width 1 until a Width node gives them widths in scene units.
    if (groom && std::ranges::all_of(it->second, [](double w) { return w == 1.0; }))
        return nullptr;
    return &it->second;
}
} // namespace lila::curve
