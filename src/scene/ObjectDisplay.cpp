#include "scene/ObjectDisplay.h"

#include "ops/Command.h"
#include "ops/Undo.h"
#include "scene/Graph.h"
#include "scene/RigUtil.h"
#include "scene/Transform.h"

#include <algorithm>
#include <array>

namespace lila::scene::objectDisplay
{
namespace
{
struct StateRow
{
    State state;
    const char* flag;
    int attr;
    bool byDefault; // the attribute's default, which leaves the state off
    const char* doc;
};

constexpr std::array<StateRow, 7> kStateRows = {{
    {State::Lock, "lock", Transform::kSelectLock, false, ""},
    {State::Template, "template", Transform::kTemplate, false, "Draw as a grey wireframe that can't be picked."},
    {State::BoundingBox, "boundingBox", Transform::kBoundingBox, false, "Draw as bounding boxes in the viewport."},
    {State::NoCast, "castsShadows", Transform::kCastsShadows, true, "Cast shadows."},
    {State::NoReceive, "receiveShadows", Transform::kReceiveShadows, true, "Have shadows fall on it."},
    {State::NoRender, "renderable", Transform::kRenderable, true, "Draw in renders."},
    {State::InTimelapse, "alwaysInTimelapse", Transform::kAlwaysInTimelapse, false, "Show in every frame of a timelapse, as it is now."},
}};

const StateRow& rowOf(State s) { return kStateRows[size_t(s)]; }

bool hasStates(const Node& n) { return n.type().dag && n.type().isA("transform"); }

PlugValue valueFor(const StateRow& r, bool on)
{
    if (r.state == State::Lock)
        return PlugValue(int64_t(on ? Lock::Hierarchy : Lock::Off));
    return PlugValue(bool(on != r.byDefault));
}

bool isOn(const Node& n, const StateRow& r)
{
    if (!hasStates(n))
        return false;
    if (r.state == State::Lock)
        return n.as<int64_t>(Transform::kSelectLock) != 0;
    return n.as<bool>(r.attr) != r.byDefault;
}

void assign(Graph& g, const std::vector<NodeId>& ids, int attr, const PlugValue& v)
{
    for (NodeId id : ids)
        if (g.node(id)->value(attr) != v)
            g.setValue({id, attr, -1}, v);
}

json pathsOf(const Graph& g, const std::vector<NodeId>& ids)
{
    json out = json::array();
    for (NodeId id : ids)
        out.push_back(g.node(id)->path());
    return out;
}

json runObjectDisplay(const Args& a)
{
    Graph& g = Graph::current();
    UndoChunk chunk("Object Display");
    std::vector<NodeId> ids;
    for (const std::string& name : a.objects())
        if (Node& n = rigutil::nodeNamed(name, "objectDisplay"); hasStates(n))
            ids.push_back(n.id());
    if (a.has("lock"))
    {
        const std::string v = a.get<std::string>("lock");
        if (v != "off" && v != "hierarchy" && v != "object")
            throw CommandError("objectDisplay: lock must be off, hierarchy or object");
        assign(g, ids, Transform::kSelectLock, PlugValue(int64_t(v == "off" ? Lock::Off : v == "object" ? Lock::Object : Lock::Hierarchy)));
    }
    for (const StateRow& r : kStateRows)
        if (r.state != State::Lock && a.has(r.flag))
            assign(g, ids, r.attr, PlugValue(a.get<bool>(r.flag)));
    if (a.has("toggle"))
    {
        const std::string which = a.get<std::string>("toggle");
        const auto it = std::ranges::find_if(kStateRows, [&](const StateRow& r) { return which == r.flag; });
        if (it == kStateRows.end())
            throw CommandError("objectDisplay: no state '" + which + "'");
        const bool all = std::ranges::all_of(ids, [&](NodeId id) { return isOn(*g.node(id), *it); });
        for (NodeId id : ids)
            // Locking the rest of a selection leaves an "object" lock as it is.
            if (isOn(*g.node(id), *it) == all)
                g.setValue({id, it->attr, -1}, valueFor(*it, !all));
    }
    return pathsOf(g, ids);
}

json runUnlockAll(const Args&)
{
    Graph& g = Graph::current();
    UndoChunk chunk("Unlock All");
    std::vector<NodeId> ids;
    for (NodeId id : g.nodes())
        if (self(g, id, State::Lock))
            ids.push_back(id);
    assign(g, ids, Transform::kSelectLock, PlugValue(int64_t(Lock::Off)));
    return pathsOf(g, ids);
}
} // namespace

const char* flagName(State s) { return rowOf(s).flag; }

bool self(const Graph& g, NodeId id, State s)
{
    const Node* n = g.node(id);
    return n && isOn(*n, rowOf(s));
}

NodeId source(const Graph& g, NodeId id, State s)
{
    const StateRow& r = rowOf(s);
    for (NodeId p = id; p != kNoNode; p = g.parent(p))
    {
        const Node* n = g.node(p);
        if (!n || !isOn(*n, r))
            continue;
        if (s != State::Lock || p == id || Lock(n->as<int64_t>(Transform::kSelectLock)) == Lock::Hierarchy)
            return p;
    }
    return kNoNode;
}

void registerCommands()
{
    using T = ArgType;
    ops::registerCommand({
        .name = "objectDisplay",
        .doc = "Set how objects draw and whether the viewport can pick them. Its children take each state too. "
               "Defaults to the selection. Returns the objects.",
        .positionalDoc = "objects",
        .flags = {{"lock", "l", T::String, nullptr, "off, hierarchy (it and its children) or object (only it).", {"off", "hierarchy", "object"}},
                  {"template", "tmp", T::Bool, nullptr, rowOf(State::Template).doc},
                  {"boundingBox", "bb", T::Bool, nullptr, rowOf(State::BoundingBox).doc},
                  {"castsShadows", "csh", T::Bool, nullptr, rowOf(State::NoCast).doc},
                  {"receiveShadows", "rcsh", T::Bool, nullptr, rowOf(State::NoReceive).doc},
                  {"renderable", "rnd", T::Bool, nullptr, rowOf(State::NoRender).doc},
                  {"alwaysInTimelapse", "ait", T::Bool, nullptr, rowOf(State::InTimelapse).doc},
                  {"toggle", "tg", T::String, nullptr,
                   "Flip this state. Every object ends up the same: changed from the default unless they all were already.",
                   {"lock", "template", "boundingBox", "castsShadows", "receiveShadows", "renderable", "alwaysInTimelapse"}}},
        .run = runObjectDisplay,
    });
    ops::registerCommand({
        .name = "unlockAll",
        .doc = "Make every locked object pickable in the viewport again. Templates and display layers stay as they are. Returns the objects.",
        .run = runUnlockAll,
    });
}
} // namespace lila::scene::objectDisplay
