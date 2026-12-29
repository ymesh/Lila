#include "curve/Strands.h"

#include "core/Profile.h"
#include "curve/CurveNodes.h"
#include "curve/Tessellate.h"
#include "scene/Graph.h"
#include "scene/Node.h"

#include <tbb/parallel_for.h>

#include <algorithm>

namespace lila::curve::strands
{
bool fromGroom(const scene::Graph& g, const scene::Node& curve)
{
    const std::optional<scene::PlugRef> from = g.source({curve.id(), CurveShape::kCreate, -1});
    if (!from)
        return false;
    const scene::Node* src = g.node(from->node);
    return src && src->type().isA("groom") && from->attr == src->type().attrIndex("outStrands");
}

bool drawn(const scene::Graph& g, const scene::Node& curve)
{
    if (fromGroom(g, curve))
        return true;
    // Asked every frame, so the first curve speaks for the set.
    const Splines& s = splinesOf(curve.value(CurveShape::kLocal));
    return s.size() >= kMinImported && widths(s.front(), false) && symmetryAxis(curve) < 0 && !curve.as<bool>(CurveShape::kDisplayComb);
}

const std::vector<double>* widths(const Spline& s, bool groom)
{
    const auto it = s.pointAttrs.find(kWidth);
    if (it == s.pointAttrs.end() || it->second.empty() || it->second.size() != s.size())
        return nullptr;
    if (groom && std::all_of(it->second.begin(), it->second.end(), [](double w) { return w == 1.0; }))
        return nullptr;
    return &it->second;
}

bool hasPointColors(const Spline& s)
{
    return std::all_of(std::begin(kColor), std::end(kColor), [&](const char* name) {
        const auto it = s.pointAttrs.find(name);
        return it != s.pointAttrs.end() && !it->second.empty() && it->second.size() == s.size();
    });
}

std::optional<glm::dvec3> color(const Spline& s, size_t i)
{
    glm::dvec3 c;
    if (i < s.size() && hasPointColors(s))
    {
        for (int k = 0; k < 3; ++k)
            c[k] = s.pointAttrs.find(kColor[k])->second[i];
        return c;
    }
    for (int k = 0; k < 3; ++k)
    {
        const auto it = s.attrs.find(kColor[k]);
        if (it == s.attrs.end())
            return std::nullopt;
        c[k] = it->second;
    }
    return c;
}

Splines lines(const Splines& s)
{
    LILA_ZONE();
    size_t spans = 0;
    for (const Spline& c : s)
        spans += size_t(std::max(0, spanCount(c)));
    constexpr size_t kSegments = 2'000'000;
    TessOptions o;
    o.mode = TessMode::Fixed;
    o.perSpan = int(std::clamp<size_t>(kSegments / std::max<size_t>(1, spans), 1, 4));
    Splines out(s.size());
    tbb::parallel_for(size_t(0), s.size(), [&](size_t k) {
        const Spline& in = s[k];
        Spline& line = out[k];
        Polyline pl = tessellate(in, o);
        if (pl.size() < 2)
            return;
        if (pl.closed)
        {
            pl.points.push_back(pl.points.front());
            pl.params.push_back(double(spanCount(in)));
        }
        line.attrs = in.attrs;
        for (const char* name : {kWidth, kColor[0], kColor[1], kColor[2]})
            if (const auto it = in.pointAttrs.find(name); it != in.pointAttrs.end() && !it->second.empty() && it->second.size() == in.size())
            {
                std::vector<double>& v = line.pointAttrs[name];
                v.reserve(pl.params.size());
                for (double u : pl.params)
                    v.push_back(pointValueAt(in, it->second, 0.0, u));
            }
        line.points = std::move(pl.points);
    });
    return out;
}
} // namespace lila::curve::strands
