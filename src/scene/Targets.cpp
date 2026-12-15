#include "scene/Targets.h"

#include "core/Events.h"
#include "core/Profile.h"
#include "ops/Command.h"
#include "scene/ContactCheck.h"
#include "scene/Graph.h"
#include "scene/NodeBounds.h"

#include <cmath>
#include <format>
#include <map>

namespace lila::scene::targets
{
namespace
{
/** By name, in the order they were set. Session state: cleared with the scene. */
std::vector<std::pair<std::string, json>>& stored()
{
    static std::vector<std::pair<std::string, json>> list;
    return list;
}

std::string fmt(double v) { return std::format("{:.4g}", v); }

/** World box of a node and everything under it. */
geo::Bounds subtreeBounds(Graph& g, NodeId id)
{
    geo::Bounds b = worldBounds(g, id);
    for (NodeId c : g.children(id))
        if (geo::Bounds cb = subtreeBounds(g, c); cb.valid())
            b.extend(cb);
    return b;
}

void meshesUnder(Graph& g, NodeId id, std::vector<std::string>& out)
{
    if (Node* n = g.node(id); n && n->type().isA("mesh"))
        out.push_back(n->path());
    for (NodeId c : g.children(id))
        meshesUnder(g, c, out);
}

/** One target against the scene: what is off, each with the measured value and the wanted one. Empty when met. */
std::vector<std::string> failures(const json& t)
{
    Graph& g = Graph::current();
    g.evaluate();
    const std::string object = t.value("object", std::string());
    Node* n = g.find(object);
    if (!n)
        return {"missing"};
    const double tol = t.value("tolerance", 1.0);
    std::vector<std::string> out;

    const geo::Bounds box = subtreeBounds(g, n->id());
    if (t.contains("size") && box.valid())
    {
        const glm::dvec3 size = box.size();
        for (int i = 0; i < 3; ++i)
            if (const json& want = t["size"][i]; want.is_number() && std::abs(size[i] - want.get<double>()) > tol)
                out.push_back(std::format("size {} {} (want {} ±{})", "xyz"[i], fmt(size[i]), fmt(want.get<double>()), fmt(tol)));
    }
    auto edge = [&](const char* key, const char* label, double value) {
        if (t.contains(key) && box.valid() && std::abs(value - t[key].get<double>()) > tol)
            out.push_back(std::format("{} {} (want {} ±{})", label, fmt(value), fmt(t[key].get<double>()), fmt(tol)));
    };
    edge("bottom", "bottom", box.min.y);
    edge("top", "top", box.max.y);

    std::vector<std::string> meshes;
    meshesUnder(g, n->id(), meshes);
    const bool needsMeshes = t.contains("shells") || t.contains("maxTriangles") || t.value("closed", false);
    if (needsMeshes && meshes.empty())
        out.push_back("no mesh");
    else if (needsMeshes)
    {
        int64_t shells = 0, triangles = 0, border = 0, nonManifold = 0;
        for (const std::string& m : meshes)
        {
            json c = ops::execute("meshCheck", {{"args", {m}}, {"expectShells", 0}});
            shells += c.value("shells", int64_t(0));
            triangles += c.value("triangles", int64_t(0));
            border += c.value("borderEdges", int64_t(0));
            nonManifold += c.value("nonManifoldEdges", int64_t(0));
        }
        if (t.contains("shells") && shells != t["shells"].get<int64_t>())
            out.push_back(std::format("{} shells (want {})", shells, t["shells"].get<int64_t>()));
        if (t.contains("maxTriangles") && triangles > t["maxTriangles"].get<int64_t>())
            out.push_back(std::format("{} triangles (want at most {})", triangles, t["maxTriangles"].get<int64_t>()));
        if (t.value("closed", false) && (border || nonManifold))
            out.push_back(std::format("not closed: {} open border edges, {} non-manifold", border, nonManifold));
    }

    auto pairKind = [&](const std::string& other) -> std::string {
        if (!g.find(other))
            return "missing";
        Args a;
        a.positional = json::array({object, other});
        a.flags = {{"only", true}, {"gap", tol}, {"tolerance", std::max(0.01, tol * 0.1)}};
        for (const contacts::Contact& c : contacts::check(a))
            return contacts::kindName(c.kind);
        return "apart";
    };
    if (t.contains("on"))
        for (const json& o : t["on"].is_array() ? t["on"] : json::array({t["on"]}))
            if (std::string k = pairKind(o.get<std::string>()); k != "contact")
                out.push_back(std::format("not resting on {}: {}", o.get<std::string>(), k));
    if (t.contains("apart"))
        for (const json& o : t["apart"].is_array() ? t["apart"] : json::array({t["apart"]}))
            if (std::string k = pairKind(o.get<std::string>()); k != "apart" && k != "missing")
                out.push_back(std::format("{} {} (want apart)", k, o.get<std::string>()));
    return out;
}
} // namespace

json all()
{
    json out = json::array();
    for (const auto& [name, t] : stored())
    {
        json one = t;
        one["name"] = name;
        out.push_back(std::move(one));
    }
    return out;
}

json check()
{
    LILA_ZONE();

    json out = json::array();
    for (const auto& [name, t] : stored())
    {
        std::vector<std::string> f = failures(t);
        out.push_back({{"name", name}, {"ok", f.empty()}, {"failures", f}});
    }
    return out;
}

std::string summary()
{
    if (stored().empty())
        return {};
    json results = check();
    size_t met = 0;
    std::string off;
    for (const json& r : results)
    {
        if (r["ok"].get<bool>())
        {
            ++met;
            continue;
        }
        off += "  " + r["name"].get<std::string>() + ": ";
        for (size_t i = 0; i < r["failures"].size(); ++i)
            off += (i ? ", " : "") + r["failures"][i].get<std::string>();
        off += "\n";
    }
    return std::format("targets: {} of {} met\n", met, results.size()) + off;
}

void registerCommands()
{
    using T = ArgType;
    ops::registerCommand({
        .name = "expect",
        .doc = "State a target for an object once, and every later agent call reports the targets that are off. Sizes and heights "
               "are world cm, within tolerance=. on= and apart= name other objects. Setting the same name again replaces it. "
               "Returns the target's current check.",
        .positionalDoc = "object",
        .flags = {{"name", "n", T::String, nullptr, "Target name (default the object's)."},
                  {"size", "", T::List, nullptr, "[x, y, z] world size in cm; None skips an axis."},
                  {"bottom", "", T::Float, nullptr, "World height of the lowest point, cm."},
                  {"top", "", T::Float, nullptr, "World height of the highest point, cm."},
                  {"tolerance", "t", T::Float, 1.0, "Allowed difference for sizes, heights and contacts, cm.", {}, {}, 0.0},
                  {"shells", "", T::Int, nullptr, "Connected parts, summed over the meshes under it."},
                  {"maxTriangles", "", T::Int, nullptr, "Triangle budget, summed over the meshes under it."},
                  {"closed", "", T::Bool, nullptr, "No open borders or non-manifold edges."},
                  {"on", "", T::List, nullptr, "Objects it must rest on (touching within tolerance)."},
                  {"apart", "", T::List, nullptr, "Objects it must not touch, cross or sit inside."}},
        .undoable = false,
        .run = [](const Args& a) -> json {
            auto objs = a.objects();
            if (objs.empty())
                throw CommandError("expect: name the object");
            json t = {{"object", objs.back()}};
            for (const char* k : {"size", "bottom", "top", "tolerance", "shells", "maxTriangles", "closed", "on", "apart"})
                if (a.has(k))
                    t[k] = a.flags[k];
            const std::string name = a.get<std::string>("name", objs.back());
            auto& list = stored();
            auto it = std::find_if(list.begin(), list.end(), [&](const auto& e) { return e.first == name; });
            if (it != list.end())
                it->second = t;
            else
                list.emplace_back(name, t);
            std::vector<std::string> f = failures(t);
            return {{"name", name}, {"ok", f.empty()}, {"failures", f}};
        },
        .examples = {"expect('Crate', size=[60, 60, 60], bottom=0, closed=True, shells=1, on=['Floor'])"},
    });
    ops::registerCommand({
        .name = "checkTargets",
        .doc = "Every target set with expect, each with ok and what is off.",
        .undoable = false,
        .run = [](const Args&) -> json { return check(); },
    });
    ops::registerCommand({
        .name = "clearTargets",
        .doc = "Remove the named targets, or all of them.",
        .positionalDoc = "[names...]",
        .undoable = false,
        .run = [](const Args& a) -> json {
            auto& list = stored();
            size_t before = list.size();
            if (a.positional.empty())
                list.clear();
            else
                for (const json& n : a.positional)
                    std::erase_if(list, [&](const auto& e) { return e.first == n.get<std::string>(); });
            return int64_t(before - list.size());
        },
    });
    events::subscribe(events::Event::SceneNew, [](const events::EventData&) { stored().clear(); });
    events::subscribe(events::Event::SceneOpened, [](const events::EventData&) { stored().clear(); });
}
} // namespace lila::scene::targets
