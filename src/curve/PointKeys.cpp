#include "curve/PointKeys.h"

#include "core/Profile.h"
#include "curve/CurveControls.h"
#include "curve/CurveNodes.h"
#include "scene/Anim.h"
#include "scene/AnimCurve.h"
#include "scene/Graph.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <map>
#include <optional>
#include <set>

namespace lila::curve::pointkeys
{
using namespace scene;
using D3 = glm::dvec3;

namespace
{
constexpr const char* kGroup = "pointKeys";
constexpr std::array<const char*, 3> kAxisAttrs{"pointKeys.x", "pointKeys.y", "pointKeys.z"};

std::array<int, 3> axisAttrs(const NodeType& t)
{
    return {t.attrIndex(kAxisAttrs[0]), t.attrIndex(kAxisAttrs[1]), t.attrIndex(kAxisAttrs[2])};
}

int elementOf(int number, PointRole role) { return number * 4 + int(role); }

/** The point's number, signed as stored; 0 when it has none. */
int numberAt(const Spline& s, size_t i)
{
    const auto it = s.pointAttrs.find(kPointId);
    return it == s.pointAttrs.end() || it->second.size() != s.size() ? 0 : int(std::lround(it->second[i]));
}

void setNumber(Spline& s, size_t i, int number)
{
    std::vector<double>& v = s.pointAttrs[kPointId];
    if (v.size() != s.size())
        v.assign(s.size(), 0.0);
    v[i] = number;
}

PointRole flipped(PointRole r)
{
    return r == PointRole::HandleL ? PointRole::HandleR : r == PointRole::HandleR ? PointRole::HandleL : r;
}

/** The components each number stands for, by element index. An opened loop has the same number at both ends. */
std::map<int, std::vector<uint32_t>> componentsByElement(const Splines& ss)
{
    std::map<int, std::vector<uint32_t>> out;
    for (size_t si = 0; si < ss.size(); ++si)
        for (size_t i = 0; i < ss[si].size(); ++i)
            if (const int n = numberAt(ss[si], i))
                for (PointRole r : {PointRole::Point, PointRole::HandleL, PointRole::HandleR})
                    out[elementOf(std::abs(n), n < 0 ? flipped(r) : r)].push_back(componentId(si, i, r));
    return out;
}

std::optional<D3> positionOf(const Splines& ss, uint32_t id)
{
    size_t si, i;
    PointRole r;
    decodeComponent(id, &si, &i, &r);
    if (si >= ss.size() || i >= ss[si].size())
        return std::nullopt;
    const Spline& s = ss[si];
    if (r == PointRole::Point)
        return s.points[i];
    const std::vector<D3>& h = r == PointRole::HandleL ? s.handleL : s.handleR;
    return s.kind == Kind::Bezier && i < h.size() ? std::optional(h[i]) : std::nullopt;
}

/** Numbers points of an edit that rebuilt its spline: each lost number goes to the point left where its own was. */
void renumber(const Splines& before, Splines& after)
{
    std::set<int> kept;
    for (const Spline& s : after)
        for (size_t i = 0; i < s.size(); ++i)
            kept.insert(std::abs(numberAt(s, i)));
    for (const Spline& old : before)
        for (size_t i = 0; i < old.size(); ++i)
        {
            const int n = numberAt(old, i);
            if (n == 0 || kept.contains(std::abs(n)))
                continue;
            const double tolerance = 1e-6 * std::max(1.0, glm::length(old.points[i]));
            for (Spline& s : after)
            {
                const auto at = std::ranges::find_if(s.points, [&](const D3& p) { return glm::distance(p, old.points[i]) <= tolerance; });
                if (at == s.points.end())
                    continue;
                const size_t k = size_t(at - s.points.begin());
                if (numberAt(s, k) != 0)
                    continue;
                const bool handles = i < old.handleL.size() && i < old.handleR.size() && k < s.handleL.size() && k < s.handleR.size();
                const bool turned = handles && glm::distance(s.handleL[k], old.handleR[i]) + glm::distance(s.handleR[k], old.handleL[i]) + tolerance <
                                                   glm::distance(s.handleL[k], old.handleL[i]) + glm::distance(s.handleR[k], old.handleR[i]);
                setNumber(s, k, turned ? -n : n);
                kept.insert(std::abs(n));
                break;
            }
        }
}

void dropElement(Graph& g, NodeId curve, const std::array<int, 3>& at, int element)
{
    for (int a : at)
    {
        const PlugRef plug{curve, a, -1, element};
        const NodeId keys = anim::curveFor(g, plug);
        g.removeElement(plug);
        if (keys && g.destinations({keys, anim::CurveNode::kOutput, -1}).empty())
            g.deleteNode(keys);
    }
}

/** Adds d to the plug's every key, or to its value when it has none. */
void shift(Graph& g, const PlugRef& plug, double d)
{
    const NodeId keys = anim::curveFor(g, plug);
    if (!keys)
    {
        g.setValue(plug, std::get<double>(g.value(plug)) + d);
        return;
    }
    anim::Curve c = anim::curveOf(*g.node(keys));
    for (anim::Key& k : c.keys)
        k.value += d;
    anim::setCurve(g, keys, c);
}

size_t pointCount(const Splines& ss)
{
    size_t n = 0;
    for (const Spline& s : ss)
        n += s.size();
    return n;
}

PlugRef frozenCreate(Graph& g, const Node& curve)
{
    const PlugRef create{curve.id(), CurveShape::kCreate, -1};
    if (g.source(create))
        g.disconnect(create);
    return create;
}
} // namespace

void addAttrs(NodeType& t)
{
    for (const char* name : kAxisAttrs)
        t.ownAttrs.push_back({.name = name, .type = PlugType::Float, .defaultValue = 0.0,
                              .flags = AttrInput | AttrStorable | AttrHidden | AttrArray,
                              .doc = "Object-space position of a keyed point or handle, cm. Set by keying curve points in vertex mode."});
}

bool any(const Node& curve)
{
    const int a = curve.type().attrIndex(kAxisAttrs[0]);
    return a >= 0 && !curve.elements(a).empty();
}

Splines keyed(const Node& curve, Splines s)
{
    LILA_ZONE();

    if (!any(curve) || s.empty())
        return s;
    const std::array<int, 3> at = axisAttrs(curve.type());
    const std::map<int, std::vector<uint32_t>> where = componentsByElement(s);
    std::map<size_t, std::vector<std::pair<uint32_t, D3>>> bySpline;
    for (const auto& [e, x] : curve.elements(at[0]))
        if (const auto it = where.find(e); it != where.end())
        {
            const D3 p(curve.elementOr<double>(at[0], e), curve.elementOr<double>(at[1], e), curve.elementOr<double>(at[2], e));
            for (uint32_t id : it->second)
                bySpline[size_t(id) >> 22].push_back({id, p});
        }
    for (auto& [si, moves] : bySpline)
        applyDriven(s[si], moves);
    return s;
}

std::vector<PlugRef> plugs(Graph& g, NodeId curve, const components::Ids& ids, bool create)
{
    std::vector<PlugRef> out;
    Node* n = g.node(curve);
    if (!n)
        return out;
    g.evaluate();
    const Splines shape = splinesOf(n->value(CurveShape::kLocal));
    const std::array<int, 3> at = axisAttrs(n->type());

    std::set<uint32_t> wanted;
    for (uint32_t id : ids)
    {
        size_t si, i;
        PointRole r;
        decodeComponent(id, &si, &i, &r);
        // Moving an edit point refits every control point, so they are all keyed.
        if (r == PointRole::Edit && si < shape.size())
            for (size_t k = 0; k < shape[si].size(); ++k)
                wanted.insert(componentId(si, k, PointRole::Point));
        else if (positionOf(shape, id))
            wanted.insert(id);
    }

    Splines stored = splinesOf(g.value({curve, CurveShape::kCreate, -1}));
    std::set<int> elements;
    for (const auto& [e, v] : n->elements(at[0]))
        elements.insert(e);
    int last = elements.empty() ? 0 : *elements.rbegin() / 4;
    for (const Spline& s : stored)
        for (size_t i = 0; i < s.size(); ++i)
            last = std::max(last, std::abs(numberAt(s, i)));

    bool numbered = false;
    std::vector<std::pair<int, D3>> fresh;
    std::set<int> used;
    for (uint32_t id : wanted)
    {
        if (const NodeId control = controlDriving(g, *n, id))
        {
            for (int c = 0; c < 3; ++c)
                out.push_back({control, Transform::kTranslate, c});
            continue;
        }
        size_t si, i;
        PointRole r;
        decodeComponent(id, &si, &i, &r);
        if (si >= stored.size() || i >= stored[si].size())
            continue;
        int number = numberAt(stored[si], i);
        if (number == 0)
        {
            if (!create)
                continue;
            number = ++last;
            setNumber(stored[si], i, number);
            numbered = true;
        }
        const int e = elementOf(std::abs(number), number < 0 ? flipped(r) : r);
        if (!elements.contains(e))
        {
            if (!create)
                continue;
            fresh.push_back({e, *positionOf(shape, id)});
            elements.insert(e);
        }
        if (used.insert(e).second)
            for (int a : at)
                out.push_back({curve, a, -1, e});
    }
    if (numbered)
        g.setValue(frozenCreate(g, *n), makeCurveData(std::move(stored)));
    for (const auto& [e, p] : fresh)
        for (int c = 0; c < 3; ++c)
            g.setValue({curve, at[size_t(c)], -1, e}, p[c]);
    return out;
}

std::string label(Graph& g, const PlugRef& plug)
{
    const Node* n = g.node(plug.node);
    if (!n || plug.element < 0)
        return {};
    const std::array<int, 3> at = axisAttrs(n->type());
    const auto axis = std::ranges::find(at, plug.attr);
    if (plug.attr < 0 || axis == at.end())
        return {};
    const Splines& stored = splinesOf(g.storedValue({plug.node, CurveShape::kCreate, -1}));
    const std::map<int, std::vector<uint32_t>> where = componentsByElement(stored);
    const auto it = where.find(plug.element);
    if (it == where.end())
        return {};
    size_t si, i;
    PointRole r;
    decodeComponent(it->second.front(), &si, &i, &r);
    std::string out = stored.size() > 1 ? "Spline " + std::to_string(si) + " Point " : "Point ";
    out += std::to_string(i);
    out += r == PointRole::HandleL ? " In" : r == PointRole::HandleR ? " Out" : "";
    return out + " " + "XYZ"[axis - at.begin()];
}

void store(Graph& g, Node& curve, Splines s)
{
    LILA_ZONE();

    if (!any(curve))
    {
        g.setValue(frozenCreate(g, curve), makeCurveData(std::move(s)));
        return;
    }
    g.evaluate();
    const Splines before = keyed(curve, splinesOf(g.value({curve.id(), CurveShape::kCreate, -1})));
    renumber(before, s);
    const std::array<int, 3> at = axisAttrs(curve.type());
    const std::map<int, std::vector<uint32_t>> was = componentsByElement(before), now = componentsByElement(s);
    const std::vector<int> elements = g.groupIndices(curve.id(), kGroup);
    // Adding or removing points can move their neighbours to keep the shape. That holds at every time, so all their keys move.
    const bool reshaped = pointCount(before) != pointCount(s);

    g.setValue(frozenCreate(g, curve), makeCurveData(s));
    for (int e : elements)
    {
        const auto to = now.find(e);
        const std::optional<D3> next = to == now.end() ? std::nullopt : positionOf(s, to->second.front());
        if (!next)
        {
            dropElement(g, curve.id(), at, e);
            continue;
        }
        const auto from = was.find(e);
        const std::optional<D3> old = from == was.end() ? std::nullopt : positionOf(before, from->second.front());
        for (int c = 0; c < 3; ++c)
        {
            const PlugRef plug{curve.id(), at[size_t(c)], -1, e};
            const double d = old ? (*next)[c] - (*old)[c] : 0.0;
            if (std::abs(d) <= 1e-9)
                continue;
            if (reshaped)
                shift(g, plug, d);
            else
                g.setValue(plug, (*next)[c]);
        }
    }
}

void transformKeys(Graph& g, Node& curve, const glm::dmat4& m)
{
    const std::array<int, 3> at = axisAttrs(curve.type());
    const bool moveOnly = glm::dmat3(m) == glm::dmat3(1.0);
    for (int e : g.groupIndices(curve.id(), kGroup))
    {
        std::array<NodeId, 3> nodes;
        std::array<std::optional<anim::Curve>, 3> old;
        D3 rest;
        std::set<double> times;
        for (int c = 0; c < 3; ++c)
        {
            const PlugRef plug{curve.id(), at[size_t(c)], -1, e};
            nodes[size_t(c)] = anim::curveFor(g, plug);
            rest[c] = curve.elementOr<double>(plug.attr, e);
            if (!nodes[size_t(c)])
                continue;
            old[size_t(c)] = anim::curveOf(*g.node(nodes[size_t(c)]));
            for (const anim::Key& k : old[size_t(c)]->keys)
                times.insert(k.time);
        }
        const auto moved = [&](double t) {
            D3 p = rest;
            for (int c = 0; c < 3; ++c)
                if (old[size_t(c)])
                    p[c] = old[size_t(c)]->evaluate(t);
            return D3(m * glm::dvec4(p, 1.0));
        };
        const D3 still = moved(g.time());
        for (int c = 0; c < 3; ++c)
        {
            const PlugRef plug{curve.id(), at[size_t(c)], -1, e};
            if (times.empty())
            {
                g.setValue(plug, still[c]);
                continue;
            }
            if (!nodes[size_t(c)])
            {
                for (double t : times)
                    anim::setKey(g, plug, t, moved(t)[c]);
                continue;
            }
            anim::Curve next = *old[size_t(c)];
            for (double t : times)
            {
                int k = next.find(t);
                if (k < 0)
                    // Turning mixes the axes, so each needs a key wherever another has one.
                    k = moveOnly ? -1 : int(next.insert({.time = t}));
                if (k < 0)
                    continue;
                anim::Key& key = next.keys[size_t(k)];
                key.value = moved(t)[c];
                if (!moveOnly && key.in == anim::Tangent::Fixed)
                    key.in = anim::Tangent::Auto;
                if (!moveOnly && key.out == anim::Tangent::Fixed)
                    key.out = anim::Tangent::Auto;
            }
            anim::setCurve(g, nodes[size_t(c)], next);
        }
    }
}
} // namespace lila::curve::pointkeys
