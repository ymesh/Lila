#include "mayacompat/Commands.h"
#include "mayacompat/Plugs.h"

#include "core/Log.h"
#include "curve/CurveNodes.h"
#include "ops/Undo.h"
#include "scene/Skin.h"
#include "scene/Transform.h"

#include <algorithm>
#include <array>
#include <format>
#include <set>

namespace lila::mayacompat
{
namespace
{
namespace attrs
{
using scene::AttrDef;
using T = FlagType;

json untuple(json v)
{
    if (v.is_object() && v.contains("__tuple__"))
        return json(v["__tuple__"]);
    return v;
}

void flattenNumbers(const json& v, json& out)
{
    if (v.is_object() && v.contains("__tuple__"))
        flattenNumbers(v["__tuple__"], out);
    else if (v.is_array())
        for (const json& x : v)
            flattenNumbers(x, out);
    else
        out.push_back(v);
}

/** The plugs a command's first positional argument names: one, or the selection's when it starts with a dot. */
std::vector<Plug> plugsNamed(const std::string& text)
{
    if (text.starts_with('.'))
    {
        std::vector<Plug> out;
        for (const Obj& o : selectedObjects())
            if (std::optional<Plug> p = tryPlug(nameOf(o, true) + text))
                out.push_back(*p);
        return out;
    }
    const auto [node, part] = splitPlug(text);
    if (node.find_first_of("*?") == std::string::npos)
        return {plug(text)};
    std::vector<Plug> out;
    for (const Obj& o : findObjects(node))
        if (std::optional<Plug> p = tryPlug(nameOf(o, true) + "." + part))
            out.push_back(*p);
    if (out.empty())
        throw CommandError(std::format("No object matches name: {}", text));
    return out;
}

/** "weights[0:5]": a range over a multi. */
std::optional<std::vector<Plug>> rangePlugs(const std::string& text)
{
    const size_t open = text.rfind('['), colon = text.find(':', open == std::string::npos ? 0 : open), close = text.rfind(']');
    const size_t dot = text.find('.');
    if (open == std::string::npos || dot == std::string::npos || open < dot || close == std::string::npos)
        return std::nullopt;
    const std::string inner = text.substr(open + 1, close - open - 1);
    if (inner != "*" && (colon == std::string::npos || colon > close))
        return std::nullopt;
    const std::string head = text.substr(0, open), tail = text.substr(close + 1);
    const Plug whole = plug(head);
    if (whole.info.kind == AttrKind::Derived && inner == "*")
        return std::vector<Plug>{whole};
    std::vector<int> indices;
    if (inner == "*")
        for (const PlugRef& e : graph().elements({whole.obj.id, whole.info.attr}))
            indices.push_back(e.element);
    else
        for (int i = std::atoi(inner.c_str()), hi = std::atoi(inner.c_str() + inner.find(':') + 1); i <= hi; ++i)
            indices.push_back(i);
    std::vector<Plug> out;
    for (int i : indices)
        out.push_back(plug(std::format("{}[{}]{}", head, i, tail)));
    return out;
}

// ------------------------------------------------------------------------------------------------ components as attrs

/** pCube1.vtx[3], curve1.cv[0:2], and their .xValue parts: positions in object space. */
std::optional<json> componentValue(const std::string& text)
{
    const auto [node, part] = splitPlug(text);
    const std::string kind = componentKind(part);
    if (kind != "vtx" && kind != "cv" && kind != "cp" && kind != "pt" && kind != "controlPoints")
        return std::nullopt;
    const std::string axis = part.size() > part.find(']') + 2 ? part.substr(part.find(']') + 2) : std::string();
    const bool channel = axis.empty() || axis == "xValue" || axis == "xv" || axis == "x" || axis == "yValue" || axis == "yv" || axis == "y" || axis == "zValue" ||
                         axis == "zv" || axis == "z" || axis == "controlPointsX";
    if (!channel)
        throw CommandError(std::format("No object matches name: {}", text));
    if (kind != "cp" && (part.find(':') != std::string::npos || part.find("[*]") != std::string::npos))
    {
        const json flat = execute("xform", json::array({text.substr(0, text.find(']') + 1)}), {{"query", true}, {"translation", true}, {"objectSpace", true}});
        json out = json::array();
        for (size_t i = 0; i + 2 < flat.size(); i += 3)
            out.push_back(tuple(json::array({flat[i], flat[i + 1], flat[i + 2]})));
        return out;
    }
    const json all = execute("pointPosition", json::array({text.substr(0, text.find(']') + 1)}), {{"local", true}});
    if (axis == "xValue" || axis == "xv" || axis == "x" || axis == "controlPointsX")
        return std::optional<json>(all[0]);
    if (axis == "yValue" || axis == "yv" || axis == "y")
        return std::optional<json>(all[1]);
    if (axis == "zValue" || axis == "zv" || axis == "z")
        return std::optional<json>(all[2]);
    return json::array({tuple(all)});
}

// ------------------------------------------------------------------------------------------------ getAttr, setAttr

json getAttr(Call& c)
{
    const std::vector<std::string> names = c.names();
    if (names.empty())
        throw CommandError("getAttr: No valid attributes given.");
    std::vector<Plug> found;
    for (const std::string& n : names)
    {
        if (!c.on("type") && !c.on("lock") && names.size() == 1)
            if (std::optional<json> v = componentValue(n))
                return *v;
        if (const auto many = rangePlugs(n))
            found.insert(found.end(), many->begin(), many->end());
        else
            for (const Plug& p : plugsNamed(n))
                found.push_back(p);
    }
    const double now = graph().time();
    const bool elsewhere = c.has("time");
    const auto one = [&](const Plug& p) -> json {
        if (c.on("type"))
            return p.element < 0 && p.info.multi && p.info.kind != AttrKind::Compound ? json("TdataCompound") : json(p.info.type);
        if (c.on("lock"))
            return isLocked(p);
        if (c.on("keyable"))
            return p.info.keyable;
        if (c.on("channelBox") && !p.info.children.empty())
            return std::ranges::all_of(p.info.children, [&](const std::string& k) { return childPlug(p, k).info.channelBox; });
        if (c.on("channelBox"))
            return p.info.channelBox;
        if (c.on("settable"))
        {
            // Keyed animation still lets setAttr set it, until the time changes.
            const std::optional<Plug> src = sourceOf(p);
            return p.info.writable && !isLocked(p) && (!src || posable(src->obj));
        }
        if (c.on("caching"))
            return false;
        if (c.on("multiIndices") || c.on("size"))
            if (p.info.influenceAttr >= 0)
            {
                std::vector<uint32_t> out;
                for (const scene::skin::Influence& inf : scene::skin::influences(graph(), p.obj.id))
                    out.push_back(inf.index);
                std::ranges::sort(out);
                return c.on("size") ? json(out.size()) : out.empty() ? json() : json(out);
            }
        if ((c.on("multiIndices") || c.on("size")) && p.info.parent == "weightList" && isSkinWeights(p))
        {
            const std::vector<int> out = skinWeightIndices(p);
            return c.on("size") ? json(out.size()) : out.empty() ? json() : json(out);
        }
        if ((c.on("multiIndices") || c.on("size")) && p.info.name == "weightList" && p.element < 0 && isSkinCluster(p.obj))
        {
            Plug weights = childPlug(p, "weights");
            weights.info.outer = -1;
            const std::vector<int> out = skinWeightIndices(weights);
            return c.on("size") ? json(out.size()) : out.empty() ? json() : json(out);
        }
        if (c.on("multiIndices") && p.info.kind == AttrKind::Compound && p.info.name == "weight" && !p.info.children.empty())
            if (const std::optional<AttrInfo> first = findAttr(p.obj, p.info.children.front()); first && first->holder != kNoNode)
            {
                json out = json::array();
                for (size_t i = 0; i < p.info.children.size(); ++i)
                    out.push_back(i);
                return out;
            }
        if (c.on("multiIndices"))
        {
            json out = json::array();
            if (p.info.kind == AttrKind::Compound)
            {
                for (int i : graph().groupIndices(p.obj.id, p.info.name))
                    out.push_back(i);
            }
            else if (p.info.attr >= 0)
                for (const PlugRef& e : graph().elements({p.obj.id, p.info.attr}))
                    out.push_back(e.element);
            return out.empty() ? json() : out;
        }
        if (c.on("size"))
        {
            if (p.info.kind == AttrKind::Compound)
                return p.info.multi ? json(graph().groupIndices(p.obj.id, p.info.name).size()) : json(1);
            return p.info.multi && p.info.attr >= 0 ? json(graph().elements({p.obj.id, p.info.attr}).size()) : json(1);
        }
        const json v = getValue(p);
        if (c.on("asString"))
        {
            if (v.is_number_integer() && v.get<int64_t>() >= 0 && size_t(v.get<int64_t>()) < p.info.enumNames.size())
                return p.info.enumNames[size_t(v.get<int64_t>())];
            return v;
        }
        return v;
    };
    if (elsewhere)
    {
        const double fps = ops::execute("playbackOptions", {{"query", true}}).value("fps", 24.0);
        graph().setTime(c.get<double>("time") / fps, false);
    }
    json out = json::array();
    try
    {
        for (const Plug& p : found)
            out.push_back(one(p));
    }
    catch (...)
    {
        if (elsewhere)
            graph().setTime(now, false);
        throw;
    }
    if (elsewhere)
    {
        graph().setTime(now, false);
        graph().evaluate();
    }
    if (out.size() == 1)
        return out[0];
    json flat = json::array();
    for (const json& v : out)
        if (v.is_array())
            for (const json& x : v)
                flat.push_back(x);
        else
            flat.push_back(v);
    return flat;
}

/** setAttr -type nurbsCurve: degree, spans, form, rational, dimension, knot count, knots, cv count, cvs. */
PlugValue curveFrom(const json& given)
{
    // Python gives the knots as a list before their count, MEL the count before them.
    json args = given;
    if (args.size() > 6 && untuple(json(args[5])).is_array())
        std::swap(args[5], args[6]);
    json v = json::array();
    flattenNumbers(args, v);
    size_t i = 0;
    const auto next = [&]() -> double {
        if (i >= v.size())
            throw CommandError("setAttr: Error reading data element for nurbsCurve.");
        const json& x = v[i++];
        if (x.is_string())
        {
            const std::string s = x.get<std::string>();
            return s == "yes" || s == "true" || s == "on" ? 1.0 : s == "no" || s == "false" || s == "off" ? 0.0 : std::atof(s.c_str());
        }
        return x.is_boolean() ? double(x.get<bool>()) : x.get<double>();
    };
    curve::Spline s;
    s.kind = curve::Kind::Nurbs;
    s.degree = int(next());
    const int spans = int(next());
    s.closed = int(next()) == 2;
    const bool rational = next() != 0.0;
    const int dimension = int(next());
    std::vector<double> knots(size_t(next()), 0.0);
    for (double& k : knots)
        k = next();
    const size_t cvs = size_t(next());
    for (size_t p = 0; p < cvs; ++p)
    {
        const double x = next(), y = next(), z = dimension > 2 ? next() : 0.0;
        const double w = rational ? next() : 1.0;
        s.points.emplace_back(x, y, z);
        if (rational)
            s.weights.push_back(w);
    }
    if (s.closed)
    {
        // Maya repeats the first degree CVs and knots of a periodic curve; Lila keeps one period.
        s.points.resize(cvs - size_t(s.degree));
        if (rational)
            s.weights.resize(s.points.size());
        for (int k = 0; k <= spans; ++k)
            s.knots.push_back(knots[size_t(s.degree - 1 + k)]);
    }
    else if (!knots.empty())
    {
        s.knots.push_back(knots.front());
        s.knots.insert(s.knots.end(), knots.begin(), knots.end());
        s.knots.push_back(knots.back());
    }
    curve::validate(s);
    return curve::makeCurveData({s});
}

json setAttr(Call& c)
{
    json args = c.objects;
    if (args.empty() || !args[0].is_string())
        throw CommandError("setAttr: No valid attributes given.");
    const std::string name = args[0].get<std::string>();
    args.erase(args.begin());
    const std::string type = c.get<std::string>("type");

    if (const auto [node, part] = splitPlug(name); !componentKind(part).empty())
    {
        json v = json::array();
        flattenNumbers(args, v);
        if (v.size() == 3)
        {
            execute("xform", json::array({name}), {{"objectSpace", true}, {"translation", v}});
            return nullptr;
        }
        const json points = execute("ls", json::array({name}), {{"flatten", true}});
        if (!points.is_array() || points.empty() || v.size() != points.size() * 3)
            throw CommandError(std::format("setAttr: '{}' takes three values for each of its points", name));
        for (size_t i = 0; i < points.size(); ++i)
            execute("xform", json::array({points[i]}), {{"objectSpace", true}, {"translation", json::array({v[i * 3], v[i * 3 + 1], v[i * 3 + 2]})}});
        return nullptr;
    }
    std::vector<Plug> found;
    if (auto many = rangePlugs(name))
        found = std::move(*many);
    else
        found = plugsNamed(name);

    const bool flagsOnly = args.empty();
    // A deformer's weights over a range: one write of the whole map.
    if (!flagsOnly && found.size() > 1 && std::ranges::all_of(found, [&](const Plug& p) {
            return p.obj == found[0].obj && p.element >= 0 && p.info.kind == AttrKind::Derived && p.info.name == "weights" &&
                   p.info.parent == "weightList";
        }))
    {
        json v = json::array();
        flattenNumbers(args, v);
        if (v.size() != found.size())
            throw CommandError(std::format("setAttr: '{}' takes {} values", name, found.size()));
        const std::string path = graph().path(found[0].obj.id);
        json map = ops::execute("deformerWeights", {{"args", {path}}});
        for (size_t i = 0; i < found.size(); ++i)
        {
            const size_t at = size_t(found[i].element);
            if (at >= map.size())
                map.insert(map.end(), at + 1 - map.size(), 1.0);
            map[at] = v[i];
        }
        ops::execute("setDeformerWeights", {{"args", {path}}, {"weights", map}});
        return nullptr;
    }
    size_t used = 0;
    for (Plug& p : found)
    {
        if (c.has("lock") && !c.on("lock"))
            setLocked(p, false);
        if (c.has("keyable") || c.has("channelBox"))
        {
            setShown(p, c.has("keyable") ? std::optional(c.on("keyable")) : std::nullopt,
                     c.has("channelBox") ? std::optional(c.on("channelBox")) : std::nullopt);
            if (c.has("keyable") && !c.on("keyable") && p.info.kind != AttrKind::Message)
                warnOnce("Lila's Channel Box shows attributes Maya scripts made non-keyable");
        }
        if (!flagsOnly)
        {
            json value;
            if (type == "nurbsCurve")
            {
                const PlugRef r{p.obj.id, graph().node(p.obj.id)->type().attrIndex("create")};
                if (r.attr < 0)
                    throw Unsupported(std::format("setAttr -type nurbsCurve on '{}'", plugName(p)));
                graph().setValue(r, curveFrom(args));
                continue;
            }
            if (type == "string")
                value = args[0];
            else if (type == "stringArray" || type == "doubleArray" || type == "Int32Array" || type == "floatArray" || type == "vectorArray" ||
                     type == "pointArray" || type == "componentList")
            {
                json v = json::array();
                if (type == "vectorArray" || type == "pointArray" || type == "doubleArray" || type == "Int32Array" || type == "floatArray" ||
                    type == "stringArray")
                {
                    // Python gives the list, MEL the count followed by the values.
                    json first = untuple(json(args[0]));
                    if (first.is_array())
                        v = first;
                    else
                        for (size_t i = 1; i < args.size(); ++i)
                            v.push_back(args[i]);
                    if (type == "pointArray" || type == "vectorArray")
                        for (json& x : v)
                        {
                            x = untuple(x);
                            if (x.is_array() && x.size() == 4)
                                x.erase(x.size() - 1);
                        }
                }
                else
                    throw Unsupported(std::format("cmds.setAttr: type '{}'", type));
                value = std::move(v);
            }
            else
            {
                json flat = json::array();
                flattenNumbers(args, flat);
                static const std::set<std::string> known = {"",       "double3", "float3", "long3",  "short3", "double2", "float2",
                                                            "matrix", "double4", "long2",  "short2", "float",  "double",  "reflectanceRGB", "spectrumRGB"};
                if (!known.contains(type))
                    throw Unsupported(std::format("cmds.setAttr: type '{}'", type));
                const bool wide = p.info.children.size() > 1 || p.info.type == "matrix" || (p.info.multi && p.element < 0);
                if (wide)
                    value = flat;
                else if (found.size() > 1 && flat.size() == found.size())
                    value = flat[used++];
                else if (flat.size() != 1)
                    throw CommandError(std::format("setAttr: Error reading data element number 1: '{}' takes one value", plugName(p)));
                else
                    value = flat[0];
                if (wide && p.info.type != "matrix" && p.info.children.size() > 1 && flat.size() != p.info.children.size())
                    throw CommandError(std::format("setAttr: '{}' takes {} values", plugName(p), p.info.children.size()));
            }
            setValue(p, value);
        }
        if (c.has("lock") && c.on("lock"))
            setLocked(p, true);
    }
    return nullptr;
}

// ------------------------------------------------------------------------------------------------ addAttr

struct Kind
{
    PlugType type;
    bool array;
};

const std::map<std::string, Kind>& kinds()
{
    static const std::map<std::string, Kind> k = {
        {"bool", {PlugType::Bool, false}},          {"long", {PlugType::Int, false}},          {"short", {PlugType::Int, false}},
        {"byte", {PlugType::Int, false}},           {"char", {PlugType::Int, false}},          {"int", {PlugType::Int, false}},
        {"float", {PlugType::Float, false}},        {"double", {PlugType::Float, false}},      {"doubleLinear", {PlugType::Float, false}},
        {"doubleAngle", {PlugType::Float, false}},  {"floatLinear", {PlugType::Float, false}}, {"floatAngle", {PlugType::Float, false}},
        {"time", {PlugType::Float, false}},         {"enum", {PlugType::Enum, false}},         {"matrix", {PlugType::Matrix, false}},
        {"fltMatrix", {PlugType::Matrix, false}},   {"string", {PlugType::String, false}},     {"stringArray", {PlugType::String, true}},
        {"doubleArray", {PlugType::Float, true}},   {"floatArray", {PlugType::Float, true}},   {"Int32Array", {PlugType::Int, true}},
        {"vectorArray", {PlugType::Vec3, true}},    {"pointArray", {PlugType::Vec3, true}},    {"message", {PlugType::Data, false}},
    };
    return k;
}

int childCount(const std::string& at)
{
    if (at == "double3" || at == "float3" || at == "long3" || at == "short3" || at == "reflectance" || at == "spectrum")
        return 3;
    if (at == "double2" || at == "float2" || at == "long2" || at == "short2")
        return 2;
    return at == "double4" ? 4 : 0;
}

std::string stored(const Obj& o, const std::string& name)
{
    const Node& n = *graph().node(o.id);
    // A name Lila's own type already uses for something Maya doesn't have.
    const std::string own = n.type().registered().attrIndex(name) >= 0 ? "maya_" + name : name;
    return o.shape && !isShapeOnly(n) ? "shape_" + own : own;
}

json& entry(json& map, const std::string& name)
{
    if (!map.contains(name))
        map[name] = json::object();
    return map[name];
}

AttrDef defFrom(const Call& c, const std::string& name, const std::string& type)
{
    const auto it = kinds().find(type);
    if (it == kinds().end())
        throw Unsupported(std::format("cmds.addAttr: type '{}'", type));
    AttrDef d;
    d.name = name;
    d.type = it->second.type;
    d.flags = scene::AttrInput | scene::AttrStorable;
    d.defaultValue = scene::defaultFor(d.type);
    if (it->second.array || c.on("multi"))
        d.flags |= scene::AttrArray;
    if (d.type == PlugType::Enum)
    {
        const std::string names = c.get<std::string>("enumName", "Green:Blue");
        for (size_t s = 0; s <= names.size();)
        {
            const size_t e = std::min(names.find(':', s), names.size());
            if (e > s)
                d.enumNames.push_back(names.substr(s, e - s));
            s = e + 1;
        }
        if (d.enumNames.empty())
            d.enumNames.push_back("");
    }
    if (c.has("defaultValue") && d.type != PlugType::String && d.type != PlugType::Data && d.type != PlugType::Matrix)
    {
        double v = c.get<double>("defaultValue");
        // An angle's default is given in Maya's internal unit, radians; the attribute reads in degrees.
        if (type == "doubleAngle" || type == "floatAngle")
            v = glm::degrees(v);
        if (d.type == PlugType::Bool)
            d.defaultValue = v != 0.0;
        else if (d.type == PlugType::Float)
            d.defaultValue = v;
        else
            d.defaultValue = int64_t(v);
    }
    const auto limit = [&](const char* flag, std::optional<double>& slot) {
        if (c.has(flag))
            slot = c.get<double>(flag);
    };
    limit("minValue", d.minValue);
    limit("maxValue", d.maxValue);
    limit("softMinValue", d.softMin);
    limit("softMaxValue", d.softMax);
    if (c.on("keyable"))
        d.flags |= scene::AttrKeyable;
    if (c.on("hidden") || d.type == PlugType::Data)
        d.flags |= scene::AttrHidden;
    if (c.on("usedAsFilename"))
        d.flags |= scene::AttrFile;
    d.niceName = c.get<std::string>("niceName", "");
    return d;
}

/** The Vec3 a numeric compound becomes once its three children are all there. */
void finishVec(const Obj& o, const std::string& name, json& map)
{
    json& e = map[name];
    AttrDef d;
    d.name = name;
    d.type = PlugType::Vec3;
    d.flags = scene::AttrInput | scene::AttrStorable | scene::AttrKeyable;
    if (!e.value("keyable", false))
        d.flags &= ~uint32_t(scene::AttrKeyable);
    if (e.value("color", false))
        d.flags |= scene::AttrColor;
    if (e.value("multi", false))
        d.flags |= scene::AttrArray;
    glm::dvec3 def(0.0);
    json shorts = json::array();
    for (int i = 0; i < 3; ++i)
    {
        const json& k = e["pending"][size_t(i)];
        d.childNames[size_t(i)] = stored(o, k["ln"].get<std::string>());
        shorts.push_back(k["sn"]);
        def[i] = k.value("dv", 0.0);
        e["ct"] = k["at"];
    }
    d.defaultValue = def;
    e["cs"] = shorts;
    e.erase("pending");
    e.erase("compound");
    graph().addAttr(o.id, d);
}

void addOne(Call& c, const Obj& o)
{
    Graph& g = graph();
    const std::string ln = c.get<std::string>("longName", c.get<std::string>("shortName"));
    if (ln.empty())
        throw CommandError("addAttr: New attribute needs either a long (-ln) or short (-sn) attribute name.");
    const std::string sn = c.get<std::string>("shortName", ln);
    if (!Graph::validName(ln))
        throw CommandError(std::format("addAttr: Found no valid items to add the attribute to: invalid name '{}'", ln));
    if (findAttr(o, ln))
        throw CommandError(std::format("addAttr: Found an attribute with the name '{}' on '{}'", ln, nameOf(o)));
    const std::string at = c.has("dataType") ? c.strings("dataType").front() : c.get<std::string>("attributeType", "double");
    std::string parent = c.get<std::string>("parent");
    json map = meta(o.id).value("attrs", json::object());
    if (!parent.empty() && !map.contains(stored(o, parent)))
        if (const std::optional<AttrInfo> p = findAttr(o, parent))
            parent = p->name;
    const std::string key = stored(o, ln);

    // Data double3 (-dt) comes with its children; attribute double3 (-at) waits for them.
    const int wide = childCount(at);
    if (wide == 3 && c.has("dataType"))
    {
        json& e = entry(map, key);
        e = {{"at", at}, {"sn", sn}, {"keyable", c.on("keyable")}};
        e["pending"] = json::array();
        for (int i = 0; i < 3; ++i)
            e["pending"].push_back({{"ln", ln + "XYZ"[i]}, {"sn", sn + "xyz"[i]}, {"at", "double"}});
        finishVec(o, key, map);
        setMeta(o.id, "attrs", map);
        return;
    }
    if (wide || at == "compound")
    {
        json& e = entry(map, key);
        e = {{"at", at == "compound" ? "TdataCompound" : at}, {"sn", sn}, {"compound", true}, {"keyable", c.on("keyable")},
             {"multi", c.on("multi")}, {"color", c.on("usedAsColor")}, {"parent", parent}, {"children", json::array()}};
        e["count"] = wide ? wide : c.get<int>("numberOfChildren", 0);
        if (wide)
            e["pending"] = json::array();
        if (!parent.empty())
            map[stored(o, parent)]["children"].push_back(ln);
        setMeta(o.id, "attrs", map);
        return;
    }
    if (!parent.empty())
    {
        const std::string pkey = stored(o, parent);
        if (!map.contains(pkey) || !map[pkey].value("compound", false))
            throw CommandError(std::format("addAttr: '{}' is not a compound attribute", parent));
        if (map[pkey].contains("pending") && map[pkey]["count"] == 3)
        {
            json& e = map[pkey];
            json child = {{"ln", ln}, {"sn", sn}, {"at", at}};
            if (c.has("defaultValue"))
                child["dv"] = c.get<double>("defaultValue");
            if (c.on("keyable"))
                e["keyable"] = true;
            e["pending"].push_back(child);
            if (e["pending"].size() == 3)
                finishVec(o, pkey, map);
            setMeta(o.id, "attrs", map);
            return;
        }
    }
    AttrDef d = defFrom(c, key, at);
    json info = {{"at", at}, {"sn", sn}};
    if (at == "message")
        info["links"] = true;
    if (c.on("hidden"))
        info["hidden"] = true;
    if (c.has("readable") && !c.on("readable"))
        info["readable"] = false;
    if (!parent.empty())
    {
        info["parent"] = parent;
        json& p = map[stored(o, parent)];
        if (p.value("multi", false))
        {
            // Children of a multi compound hold one value per element.
            if (d.flags & scene::AttrArray)
                throw Unsupported("cmds.addAttr: a multi inside a multi compound");
            d.name = stored(o, parent) + "." + ln;
            d.flags |= scene::AttrArray;
            info["sn"] = sn;
            p["children"].push_back(parent + "." + ln);
            map[d.name] = info;
            g.addAttr(o.id, d);
            setMeta(o.id, "attrs", map);
            return;
        }
        p["children"].push_back(ln);
    }
    map[key] = info;
    g.addAttr(o.id, d);
    setMeta(o.id, "attrs", map);
}

json addAttr(Call& c)
{
    std::vector<std::string> names = c.names();
    if (c.mode != Create)
    {
        if (names.empty())
            throw CommandError("addAttr: expected an attribute");
        const Plug p = plug(names[0]);
        if (!p.info.user)
        {
            // A static attribute takes only a label and whether it is keyable.
            json nice = meta(p.obj.id).value("nice", json::object());
            if (c.mode == Query)
                return c.on("niceName") ? json(nice.value(p.info.name, p.info.name)) : c.on("keyable") ? json(p.info.keyable) : c.on("exists") ? json(true) : json();
            for (const auto& [f, v] : c.flags.items())
                if (f == "niceName")
                    nice[p.info.name] = v;
                else if (f == "keyable")
                    setShown(p, v.get<bool>(), std::nullopt);
                else
                    throw CommandError(std::format("addAttr: '{}' is not a dynamic attribute", plugName(p)));
            setMeta(p.obj.id, "nice", nice.empty() ? json() : nice);
            return nullptr;
        }
        if (p.info.attr < 0)
            throw CommandError(std::format("addAttr: '{}' is not a dynamic attribute", plugName(p)));
        const PlugRef whole{p.obj.id, p.info.attr};
        const AttrDef now = graph().node(p.obj.id)->type().attrs[size_t(p.info.attr)];
        if (c.mode == Query)
        {
            const auto number = [](const std::optional<double>& v) { return v ? json(*v) : json(); };
            for (const auto& [f, on] : c.flags.items())
            {
                // The layer makes no proxy attributes.
                if (f == "usedAsProxy")
                    return false;
                if (f == "enumName")
                {
                    std::string s;
                    for (const std::string& e : now.enumNames)
                        s += (s.empty() ? "" : ":") + e;
                    return now.enumNames.empty() ? json() : json(s);
                }
                if (f == "minValue")
                    return number(now.minValue);
                if (f == "maxValue")
                    return number(now.maxValue);
                if (f == "softMinValue")
                    return number(now.softMin);
                if (f == "softMaxValue")
                    return number(now.softMax);
                if (f == "hasMinValue")
                    return now.minValue.has_value();
                if (f == "hasMaxValue")
                    return now.maxValue.has_value();
                if (f == "hasSoftMinValue")
                    return now.softMin.has_value();
                if (f == "hasSoftMaxValue")
                    return now.softMax.has_value();
                if (f == "attributeType")
                    return p.info.type;
                if (f == "dataType")
                    return json::array({p.info.type});
                if (f == "defaultValue")
                {
                    if (const auto* v = std::get_if<glm::dvec3>(&now.defaultValue))
                        return p.info.comp < 0 ? json::array({v->x, v->y, v->z}) : json((*v)[p.info.comp]);
                    if (const auto* d = std::get_if<double>(&now.defaultValue))
                        return *d;
                    if (const auto* i = std::get_if<int64_t>(&now.defaultValue))
                        return double(*i);
                    if (const auto* b = std::get_if<bool>(&now.defaultValue))
                        return *b ? 1.0 : 0.0;
                    return nullptr;
                }
                if (f == "keyable")
                    return p.info.keyable;
                if (f == "hidden")
                    return p.info.hidden;
                if (f == "longName")
                    return p.info.name;
                if (f == "shortName")
                    return p.info.shortName;
                if (f == "niceName")
                    return now.niceName.empty() ? p.info.name : now.niceName;
                if (f == "parent")
                    return p.info.parent.empty() ? p.info.name : p.info.parent;
                if (f == "multi")
                    return p.info.multi;
                if (f == "exists")
                    return true;
            }
            return nullptr;
        }
        AttrDef d = now;
        for (const auto& [f, v] : c.flags.items())
        {
            if (f == "minValue")
                d.minValue = v.get<double>();
            else if (f == "maxValue")
                d.maxValue = v.get<double>();
            else if (f == "softMinValue")
                d.softMin = v.get<double>();
            else if (f == "softMaxValue")
                d.softMax = v.get<double>();
            else if (f == "hasMinValue")
                d.minValue = v.get<bool>() ? d.minValue : std::nullopt;
            else if (f == "hasMaxValue")
                d.maxValue = v.get<bool>() ? d.maxValue : std::nullopt;
            else if (f == "enumName")
                d.enumNames = defFrom(c, d.name, "enum").enumNames;
            else if (f == "niceName")
                d.niceName = v.get<std::string>();
            else if (f == "defaultValue")
            {
                if (std::holds_alternative<glm::dvec3>(d.defaultValue) && p.info.comp >= 0)
                    std::get<glm::dvec3>(d.defaultValue)[p.info.comp] = v.get<double>();
                else if (d.type == PlugType::Float)
                    d.defaultValue = v.get<double>();
                else if (d.type == PlugType::Bool)
                    d.defaultValue = v.get<double>() != 0.0;
                else if (d.type == PlugType::Int || d.type == PlugType::Enum)
                    d.defaultValue = int64_t(v.get<double>());
            }
            else if (f == "keyable")
                setShown(p, v.get<bool>(), std::nullopt);
            else
                throw Unsupported(std::format("cmds.addAttr: flag '{}' in edit mode", f));
        }
        graph().editAttr(whole, d);
        return nullptr;
    }
    const std::vector<Obj> objs = objects(names);
    if (objs.empty())
        throw CommandError("addAttr: Found no valid items to add the attribute to.");
    if (c.on("worldSpace") || c.on("internalSet") || (c.has("proxy")))
        throw Unsupported(std::format("cmds.addAttr: flag '{}'", c.on("worldSpace") ? "worldSpace" : c.has("proxy") ? "proxy" : "internalSet"));
    if (c.has("fromPlugin") || c.has("category"))
        c.flags.erase("category");
    for (const Obj& o : objs)
    {
        if (o.builtin >= 0)
            throw Unsupported(std::format("attributes on '{}'", nameOf(o)));
        addOne(c, o);
    }
    return nullptr;
}

void deletePlug(const Plug& p)
{
    if (!p.info.user)
        throw CommandError(std::format("deleteAttr: Cannot delete static attribute '{}'.", plugName(p)));
    Graph& g = graph();
    json map = meta(p.obj.id).value("attrs", json::object());
    const std::string key = stored(p.obj, p.info.name);
    if (!p.info.parent.empty() && p.info.comp >= 0)
        throw CommandError(std::format("deleteAttr: Cannot delete child attribute '{}' of a compound.", plugName(p)));
    if (p.info.kind == AttrKind::Compound)
        for (const std::string& child : p.info.children)
            if (const std::optional<AttrInfo> k = findAttr(p.obj, child))
                deletePlug({p.obj, *k, -1});
    map = meta(p.obj.id).value("attrs", json::object());
    map.erase(key);
    const int attr = g.node(p.obj.id)->type().attrIndex(key);
    if (attr >= 0)
    {
        for (const auto& [dst, src] : g.outgoing(p.obj.id))
            if (src.attr == attr)
                g.disconnect(dst);
        g.deleteAttr({p.obj.id, attr});
    }
    setMeta(p.obj.id, "attrs", map);
}

json deleteAttr(Call& c)
{
    std::vector<std::string> paths;
    const std::string attr = c.get<std::string>("attribute", c.get<std::string>("name"));
    for (const std::string& n : c.names())
        paths.push_back(attr.empty() ? n : n + "." + attr);
    if (c.names().empty())
        for (const Obj& o : selectedObjects())
            paths.push_back(nameOf(o, true) + "." + attr);
    for (const std::string& path : paths)
        deletePlug(plug(path));
    return nullptr;
}

json renameAttr(Call& c)
{
    const std::vector<std::string> names = c.names();
    if (names.size() != 2)
        throw CommandError("renameAttr: expected an attribute and a name");
    const Plug p = plug(names[0]);
    if (!p.info.user || p.info.attr < 0)
        throw CommandError(std::format("renameAttr: Cannot rename static attribute '{}'.", plugName(p)));
    json map = meta(p.obj.id).value("attrs", json::object());
    AttrDef d = graph().node(p.obj.id)->type().attrs[size_t(p.info.attr)];
    json info = map.value(d.name, json::object());
    map.erase(d.name);
    if (p.info.comp >= 0)
        d.childNames[size_t(p.info.comp)] = stored(p.obj, names[1]);
    else
        d.name = stored(p.obj, names[1]);
    map[d.name] = info;
    graph().editAttr({p.obj.id, p.info.attr}, d);
    setMeta(p.obj.id, "attrs", map);
    return names[1];
}

// ------------------------------------------------------------------------------------------------ connections

json connectAttr(Call& c)
{
    const std::vector<std::string> names = c.names();
    if (names.size() != 2)
        throw CommandError("connectAttr: expected a source and a destination");
    const Plug src = plug(names[0]);
    Plug dst = plug(names[1]);
    if (c.has("lock"))
        throw Unsupported("cmds.connectAttr: flag 'lock'");
    if (c.on("nextAvailable") && dst.info.multi && dst.element < 0 && dst.info.kind != AttrKind::Link)
    {
        const std::vector<PlugRef> used = graph().elements({dst.obj.id, dst.info.attr});
        dst.element = used.empty() ? 0 : used.back().element + 1;
    }
    const std::string made = connectPlugs(src, dst, c.on("force"));
    return std::format("Connected {} to {}.", plugName(src), made);
}

json disconnectAttr(Call& c)
{
    const std::vector<std::string> names = c.names();
    if (names.empty())
        throw CommandError("disconnectAttr: expected a source and a destination");
    if (names.size() == 1)
    {
        const Plug p = plug(names[0]);
        if (const std::optional<Plug> s = sourceOf(p))
            disconnectPlugs(*s, p);
        for (const Plug& d : destinationsOf(p))
            disconnectPlugs(p, d);
        return nullptr;
    }
    const Plug src = plug(names[0]), dst = plug(names[1]);
    bool done = false;
    if (dst.info.multi && dst.element < 0)
    {
        for (const Connection& k : incomingOf(dst.obj))
            if (k.dst.info.name == dst.info.name && k.src.obj == src.obj && k.src.info.name == src.info.name)
            {
                done = disconnectPlugs(k.src, k.dst) || done;
                if (c.on("nextAvailable"))
                    break;
            }
    }
    else
        done = disconnectPlugs(src, dst);
    if (!done)
        throw CommandError(std::format("disconnectAttr: There is no connection from '{}' to '{}' to disconnect", plugName(src), plugName(dst)));
    return std::format("Disconnect {} from {}.", plugName(src), plugName(dst));
}

json isConnected(Call& c)
{
    const std::vector<std::string> names = c.names();
    if (names.size() != 2)
        throw CommandError("isConnected: expected a source and a destination");
    const Plug src = plug(names[0]), dst = plug(names[1]);
    const std::optional<Plug> s = sourceOf(dst);
    return s && s->obj == src.obj && s->info.name == src.info.name && (src.element < 0 || s->element < 0 || s->element == src.element);
}

json listConnections(Call& c)
{
    const bool wantPlugs = c.on("plugs"), pairs = c.on("connections");
    const bool source = !c.has("source") || c.on("source"), dest = !c.has("destination") || c.on("destination");
    const std::string type = c.get<std::string>("type");
    std::vector<std::string> out;
    std::set<std::string> seen;
    const auto report = [&](const Plug& here, const Plug& there) {
        Obj o = there.obj;
        // Nodes are named by their transform unless -shapes asks for the shape itself.
        if (o.shape && !c.on("shapes") && !wantPlugs)
            if (const std::optional<Obj> up = parentOf(o))
                o = *up;
        if (!type.empty() && !(c.on("exactType") ? typeOf(there.obj) == type : isOfType(there.obj, type) || isOfType(o, type)))
            return;
        if (pairs)
            out.push_back(plugName(here, c.on("fullNodeName")));
        out.push_back(wantPlugs ? plugName(there, c.on("fullNodeName")) : nameOf(o, c.on("fullNodeName")));
    };
    std::vector<std::string> names = c.names();
    if (names.empty())
        for (const Obj& o : selectedObjects())
            names.push_back(nameOf(o, true));
    for (const std::string& name : names)
    {
        const auto [node, part] = splitPlug(name);
        std::vector<std::pair<Obj, std::optional<Plug>>> targets;
        if (part.empty())
            for (const Obj& o : objects({node}, false))
                targets.emplace_back(o, std::nullopt);
        else
            for (const Plug& p : plugsNamed(name))
                targets.emplace_back(p.obj, p);
        for (const auto& [o, p] : targets)
        {
            // A plug's own connections only: a compound's children answer for themselves, as mGear's tools rely on.
            const auto matches = [&](const Plug& at) {
                if (!p)
                    return true;
                if (at.info.name != p->info.name)
                    return false;
                return p->element < 0 || at.element < 0 || at.element == p->element;
            };
            if (source)
                for (const Connection& k : incomingOf(o))
                    if (matches(k.dst))
                        report(k.dst, k.src);
            if (dest)
                for (const Connection& k : outgoingOf(o))
                    if (matches(k.src))
                        report(k.src, k.dst);
            // A constraint reads its object's parent matrix and pivots, which Maya shows as connections between the two.
            if (!p && !wantPlugs && !pairs)
            {
                if (dest)
                    for (const Obj& k : childrenOf(o))
                        if (!graph().node(k.id)->type().dag && isOfType(k, "constraint"))
                            report(Plug{o}, Plug{k});
                if (source && isOfType(o, "constraint"))
                    if (const std::optional<Obj> up = parentOf(o))
                        report(Plug{o}, Plug{*up});
            }
        }
    }
    return out.empty() ? json() : json(out);
}

json connectionInfo(Call& c)
{
    const Plug p = plug(c.names().at(0));
    if (c.on("isDestination"))
        return sourceOf(p).has_value();
    if (c.on("isSource"))
        return !destinationsOf(p).empty();
    if (c.on("sourceFromDestination"))
    {
        const std::optional<Plug> s = sourceOf(p);
        return s ? plugName(*s) : std::string();
    }
    if (c.on("destinationFromSource"))
    {
        std::vector<std::string> out;
        for (const Plug& d : destinationsOf(p))
            out.push_back(plugName(d));
        return json(out);
    }
    if (c.on("getExactDestination") || c.on("getExactSource"))
        return plugName(p);
    if (c.on("isExactDestination"))
        return sourceOf(p).has_value();
    if (c.on("isExactSource"))
        return !destinationsOf(p).empty();
    if (c.on("isLocked"))
        return isLocked(p);
    throw CommandError("connectionInfo: expected a flag");
}

// ------------------------------------------------------------------------------------------------ queries

bool ancestorMulti(const Obj& o, const AttrInfo& a)
{
    for (std::string up = a.parent; !up.empty();)
    {
        const std::optional<AttrInfo> p = findAttr(o, up);
        if (!p)
            return false;
        if (p->multi)
            return true;
        up = p->parent;
    }
    return false;
}

json listAttr(Call& c)
{
    std::vector<std::string> names = c.names();
    if (names.empty())
        for (const Obj& o : selectedObjects())
            names.push_back(nameOf(o, true));
    const std::vector<std::string> patterns = c.strings("string");
    std::vector<std::string> out;
    for (const std::string& name : names)
    {
        const auto [node, part] = splitPlug(name);
        for (const Obj& o : objects({node}, false))
        {
            std::set<std::string> under;
            std::optional<Plug> root;
            if (!part.empty())
            {
                root = plug(name);
                std::function<void(const std::string&)> cover = [&](const std::string& n) {
                    under.insert(n);
                    if (const std::optional<AttrInfo> a = findAttr(root->obj, n))
                        for (const std::string& k : a->children)
                            cover(k);
                };
                cover(root->info.name);
            }
            for (const AttrInfo& a : attrsOf(root ? root->obj : o))
            {
                if (root && !under.contains(a.name))
                    continue;
                const Plug p{root ? root->obj : o, a, -1};
                const bool user = a.user && !(meta(o.id).value("attrs", json::object()).value(a.name, json::object()).value("builtin", false));
                if (!user && a.hidden && !root && (a.kind == AttrKind::Lila) && a.attr >= 0)
                    if (const std::string& ln = graph().node(o.id)->type().attrs[size_t(a.attr)].name;
                        ln == "pivotOrient" || ln == "rotationInterpolation" || ln == "space" || ln == "spaceFrames" || ln == "linkId" ||
                        ln == "displayLayer" || ln == "drawOffset")
                        continue;
                if (c.on("userDefined") && !user)
                    continue;
                if (c.on("keyable") && !a.keyable)
                    continue;
                if (c.on("channelBox") && !(a.channelBox && !a.keyable))
                    continue;
                if (c.on("locked") && !isLocked(p))
                    continue;
                if (c.on("unlocked") && isLocked(p))
                    continue;
                // A blendShape's weight elements go by their targets' names, as Maya's aliases them.
                const bool weightElement = a.holder != kNoNode && a.parent == "weight";
                if (c.on("multi") && a.name == "weight" && a.kind == AttrKind::Compound && !a.children.empty() &&
                    findAttr(p.obj, a.children.front()) && findAttr(p.obj, a.children.front())->holder != kNoNode)
                    continue;
                if (c.on("multi") && !a.multi && !weightElement)
                    continue;
                if (c.on("scalar") && (!a.children.empty() || a.type == "matrix" || a.type == "string" || a.type == "message" || a.multi))
                    continue;
                if (c.on("visible") && a.hidden)
                    continue;
                if (c.on("read") && !a.readable)
                    continue;
                if (c.on("write") && !a.writable)
                    continue;
                if (c.on("settable") && (!a.writable || isLocked(p) || sourceOf(p)))
                    continue;
                if (c.on("connectable") && !(a.readable || a.writable))
                    continue;
                if (c.on("output") && a.writable)
                    continue;
                if (c.on("hasData") && a.kind == AttrKind::Message)
                    continue;
                if (c.on("inUse") && a.kind == AttrKind::Extra && a.attr < 0)
                    continue;
                if (c.on("leaf") && !a.children.empty())
                    continue;
                if (c.on("caching"))
                    continue;
                if (!patterns.empty() && std::ranges::none_of(patterns, [&](const std::string& s) {
                        return globMatch(s, a.name) || globMatch(s, a.shortName);
                    }))
                    continue;
                std::string text = c.on("shortNames") ? a.shortName : a.name;
                // Children of multis are addressed through them.
                if (!weightElement && !a.parent.empty() && ancestorMulti(p.obj, a) && a.name.find('.') == std::string::npos)
                    text = a.parent + "." + text;
                if (c.on("multi") && a.attr >= 0 && !weightElement)
                {
                    for (const PlugRef& e : graph().elements({p.obj.id, a.attr}))
                        out.push_back(std::format("{}[{}]", text, e.element));
                    continue;
                }
                if (root && root->element >= 0 && a.name == root->info.name)
                    text += std::format("[{}]", root->element);
                if (std::ranges::find(out, text) == out.end() || names.size() > 1)
                    out.push_back(text);
            }
        }
    }
    return out.empty() ? json() : json(out);
}

json attributeQuery(Call& c)
{
    const std::vector<std::string> names = c.names();
    if (names.empty())
        throw CommandError("attributeQuery: expected an attribute");
    Obj o;
    if (c.has("node"))
    {
        const std::string n = c.get<std::string>("node");
        const std::vector<Obj> found = findObjects(splitPlug(n).first);
        if (found.empty())
            throw CommandError(std::format("attributeQuery: No object matches name: {}", n));
        o = found.front();
    }
    else if (c.has("type"))
        throw Unsupported("cmds.attributeQuery: flag 'type'");
    else
        throw CommandError("attributeQuery: expected -node or -type");
    std::string attr = names[0];
    if (const size_t open = attr.find('['); open != std::string::npos && attr.find('.') == std::string::npos)
        attr.resize(open);
    std::optional<Plug> p = tryPlug(nameOf(o, true) + "." + attr);
    if (!p)
        if (const std::optional<AttrInfo> a = findAttr(o, attr))
            p = Plug{o, *a, -1};
    if (c.on("exists"))
        return p.has_value();
    if (!p)
        throw CommandError(std::format("attributeQuery: Attribute '{}' was not found on {}", names[0], nameOf(o)));
    const AttrInfo& a = p->info;
    const AttrDef* d = a.attr >= 0 ? &graph().node(p->obj.id)->type().attrs[size_t(a.attr)] : nullptr;
    const auto limits = [&](const std::optional<double>& v) { return v ? json::array({*v}) : json::array({0.0}); };
    if (c.on("longName"))
        return a.name.substr(a.name.find('.') == std::string::npos ? 0 : a.name.find('.') + 1);
    if (c.on("shortName"))
        return a.shortName;
    if (c.on("niceName"))
    {
        if (d && !d->niceName.empty() && a.comp < 0)
            return d->niceName;
        if (const json nice = p->obj.builtin < 0 ? meta(p->obj.id).value("nice", json::object()) : json::object(); nice.contains(a.name))
            return nice[a.name];
        std::string nice;
        for (size_t i = 0; i < a.name.size(); ++i)
        {
            if (i == 0)
                nice += char(std::toupper(uint8_t(a.name[i])));
            else if (std::isupper(uint8_t(a.name[i])) && !std::isupper(uint8_t(a.name[i - 1])))
                (nice += ' ') += a.name[i];
            else
                nice += a.name[i] == '_' ? ' ' : a.name[i];
        }
        return nice;
    }
    if (c.on("attributeType"))
        return a.type == "string" || a.type.ends_with("Array") ? json("typed") : a.type == "TdataCompound" ? json("compound") : json(a.type);
    if (c.on("listChildren"))
        return a.children.empty() ? json() : json(a.children);
    if (c.on("listParent"))
        return a.parent.empty() ? json() : json::array({a.parent});
    if (c.on("numberOfChildren"))
        return json::array({a.children.size()});
    if (c.on("listEnum"))
    {
        std::string s;
        for (const std::string& e : a.enumNames)
            s += (s.empty() ? "" : ":") + e;
        return a.enumNames.empty() ? json() : json::array({s});
    }
    if (c.on("listDefault"))
    {
        if (a.kind == AttrKind::Extra)
            return a.def.is_array() ? a.def : json::array({a.def.is_boolean() ? json(a.def.get<bool>() ? 1.0 : 0.0) : json(a.def.get<double>())});
        if (!d)
            return nullptr;
        if (const auto* v = std::get_if<glm::dvec3>(&d->defaultValue))
            return a.comp < 0 ? json::array({v->x, v->y, v->z}) : json::array({(*v)[a.comp]});
        if (const auto* v = std::get_if<double>(&d->defaultValue))
            return json::array({*v});
        if (const auto* v = std::get_if<int64_t>(&d->defaultValue))
            return json::array({double(*v)});
        if (const auto* v = std::get_if<bool>(&d->defaultValue))
            return json::array({*v ? 1.0 : 0.0});
        return nullptr;
    }
    if (c.on("minExists"))
        return d && d->minValue.has_value();
    if (c.on("maxExists"))
        return d && d->maxValue.has_value();
    if (c.on("softMinExists"))
        return d && d->softMin.has_value();
    if (c.on("softMaxExists"))
        return d && d->softMax.has_value();
    if (c.on("rangeExists"))
        return d && d->minValue && d->maxValue;
    if (c.on("softRangeExists"))
        return d && d->softMin && d->softMax;
    if (c.on("minimum"))
        return limits(d ? d->minValue : std::nullopt);
    if (c.on("maximum"))
        return limits(d ? d->maxValue : std::nullopt);
    if (c.on("softMin"))
        return limits(d ? d->softMin : std::nullopt);
    if (c.on("softMax"))
        return limits(d ? d->softMax : std::nullopt);
    if (c.on("range"))
        return d && d->minValue && d->maxValue ? json::array({*d->minValue, *d->maxValue}) : json();
    if (c.on("softRange"))
        return d && d->softMin && d->softMax ? json::array({*d->softMin, *d->softMax}) : json();
    if (c.on("keyable"))
        return a.keyable;
    if (c.on("channelBox"))
        return a.channelBox;
    if (c.on("hidden"))
        return a.hidden;
    if (c.on("multi"))
        return a.multi;
    if (c.on("message"))
        return a.type == "message";
    if (c.on("enum"))
        return a.type == "enum";
    if (c.on("readable"))
        return a.readable;
    if (c.on("writable"))
        return a.writable;
    if (c.on("storable"))
        return d && (d->flags & scene::AttrStorable) != 0;
    if (c.on("connectable"))
        return true;
    if (c.on("usedAsColor"))
        return d && (d->flags & scene::AttrColor) != 0;
    if (c.on("usedAsFilename"))
        return d && (d->flags & scene::AttrFile) != 0;
    if (c.on("listSiblings"))
    {
        if (a.parent.empty())
            return nullptr;
        const std::optional<AttrInfo> up = findAttr(p->obj, a.parent);
        return up ? json(up->children) : json();
    }
    throw CommandError("attributeQuery: expected a flag");
}

json removeMultiInstance(Call& c)
{
    for (const std::string& n : c.names())
    {
        const Plug p = plug(n);
        if (p.element < 0)
            throw CommandError(std::format("removeMultiInstance: '{}' is not an array element", n));
        std::vector<int> cols;
        if (p.info.kind == AttrKind::Compound)
            cols = graph().node(p.obj.id)->type().groupChildren(p.info.name);
        else if (p.info.name.find('.') != std::string::npos)
            cols = graph().node(p.obj.id)->type().groupChildren(p.info.name.substr(0, p.info.name.find('.')));
        else
            cols = {p.info.attr};
        for (int attr : cols)
        {
            const PlugRef e{p.obj.id, attr, -1, p.element};
            if (!graph().source(e) && !graph().node(e.node)->element(attr, p.element))
                continue;
            if (graph().source(e) && !c.on("b"))
                throw CommandError(std::format("removeMultiInstance: '{}' is connected: use -b to break its connections", n));
            graph().removeElement(e);
        }
    }
    return nullptr;
}

json aliasAttr(Call& c)
{
    const std::vector<std::string> names = c.names();
    if (c.mode == Query)
    {
        const std::vector<Obj> objs = objects({splitPlug(names.at(0)).first}, false);
        const json& m = meta(objs.at(0).id).value("alias", json::object());
        const std::string part = splitPlug(names[0]).second;
        // A blendShape's weight elements are aliased by their targets' names.
        std::vector<std::string> targets;
        if (const std::optional<AttrInfo> w = findAttr(objs.at(0), "weight"); w && w->kind == AttrKind::Compound)
            for (const std::string& k : w->children)
                if (const std::optional<AttrInfo> t = findAttr(objs.at(0), k); t && t->holder != kNoNode)
                    targets.push_back(k);
        if (!part.empty())
        {
            const Plug p = plug(names[0]);
            if (p.info.holder != kNoNode && p.info.parent == "weight")
                return p.info.name;
            const std::string path = attrPath(p);
            return m.contains(path) ? m[path] : json("");
        }
        json out = json::array();
        for (size_t i = 0; i < targets.size(); ++i)
        {
            out.push_back(targets[i]);
            out.push_back(std::format("weight[{}]", i));
        }
        for (const auto& [path, alias] : m.items())
        {
            out.push_back(alias);
            out.push_back(path);
        }
        return out.empty() ? json() : out;
    }
    for (size_t i = 0; i + 1 < names.size() || (c.on("remove") && i < names.size()); i += c.on("remove") ? 1 : 2)
    {
        const std::string& target = c.on("remove") ? names[i] : names[i + 1];
        const Plug p = plug(target);
        json m = meta(p.obj.id).value("alias", json::object());
        if (c.on("remove"))
            m.erase(attrPath(p));
        else
            m[attrPath(p)] = names[i];
        setMeta(p.obj.id, "alias", m.empty() ? json() : m);
    }
    return c.on("remove") ? json() : json(names.size() / 2);
}

} // namespace attrs
} // namespace

void registerAttrCommands()
{
    using namespace attrs;
    const auto flag = [](const char* name, const char* shortName, T type = T::Bool, uint8_t modes = Create, bool multi = false) {
        return Flag{name, shortName, type, modes, multi};
    };
    const auto asked = [&](std::initializer_list<std::pair<const char*, const char*>> list, uint8_t modes = Create) {
        std::vector<Flag> out;
        for (const auto& [name, shortName] : list)
            out.push_back(flag(name, shortName, T::Bool, modes));
        return out;
    };

    std::vector<Flag> get = asked({{"lock", "l"}, {"keyable", "k"}, {"channelBox", "cb"}, {"type", "typ"}, {"multiIndices", "mi"}, {"size", "s"},
                                   {"settable", "se"}, {"asString", "as"}, {"silent", "sl"}, {"caching", "ca"}});
    get.push_back(flag("time", "t", T::Float));
    registerCommand({"getAttr", get, getAttr, false});

    registerCommand({"setAttr",
                     {flag("type", "typ", T::String), flag("lock", "l"), flag("keyable", "k"), flag("channelBox", "cb"), flag("clamp", "c"),
                      flag("size", "s", T::Int), flag("alteredValue", "av"), flag("caching", "ca"), flag("capacityHint", "ch", T::Int)},
                     setAttr});

    std::vector<Flag> add = {flag("longName", "ln", T::String, CreateQuery),
                             flag("shortName", "sn", T::String, CreateQuery),
                             flag("niceName", "nn", T::String, AllModes),
                             flag("attributeType", "at", T::String, CreateQuery),
                             flag("dataType", "dt", T::String, CreateQuery, true),
                             flag("parent", "p", T::String, CreateQuery),
                             flag("numberOfChildren", "nc", T::Int, CreateQuery),
                             flag("defaultValue", "dv", T::Float, AllModes),
                             flag("minValue", "min", T::Float, AllModes),
                             flag("maxValue", "max", T::Float, AllModes),
                             flag("hasMinValue", "hnv", T::Bool, AllModes),
                             flag("hasMaxValue", "hxv", T::Bool, AllModes),
                             flag("hasSoftMinValue", "hsn", T::Bool, AllModes),
                             flag("hasSoftMaxValue", "hsx", T::Bool, AllModes),
                             flag("softMinValue", "smn", T::Float, AllModes),
                             flag("softMaxValue", "smx", T::Float, AllModes),
                             flag("enumName", "en", T::String, AllModes),
                             flag("keyable", "k", T::Bool, AllModes),
                             flag("multi", "m", T::Bool, CreateQuery),
                             flag("hidden", "h", T::Bool, CreateQuery),
                             flag("readable", "r", T::Bool, CreateQuery),
                             flag("writable", "w", T::Bool, CreateQuery),
                             flag("storable", "s", T::Bool, CreateQuery),
                             flag("usedAsColor", "uac", T::Bool, CreateQuery),
                             flag("usedAsFilename", "uaf", T::Bool, CreateQuery),
                             flag("cachedInternally", "ci", T::Bool, CreateQuery),
                             flag("indexMatters", "im", T::Bool, CreateQuery),
                             flag("disconnectBehaviour", "dcb", T::Int, CreateQuery),
                             flag("category", "ct", T::String, CreateQuery, true),
                             flag("exists", "ex", T::Bool, Query),
                             flag("worldSpace", "ws"),
                             flag("internalSet", "is"),
                             flag("proxy", "pxy", T::String, CreateEdit),
                             flag("usedAsProxy", "uap", T::Bool, Query)};
    registerCommand({"addAttr", add, addAttr});
    registerCommand({"deleteAttr", {flag("attribute", "at", T::String, CreateEdit), flag("name", "n", T::String, CreateEdit)}, deleteAttr});
    registerCommand({"renameAttr", {}, renameAttr});
    registerCommand({"connectAttr",
                     {flag("force", "f"), flag("nextAvailable", "na"), flag("lock", "l"), flag("referenceDest", "rd", T::String)},
                     connectAttr});
    registerCommand({"disconnectAttr", {flag("nextAvailable", "na")}, disconnectAttr});
    registerCommand({"isConnected", {flag("ignoreUnitConversion", "iuc")}, isConnected, false});
    registerCommand({"listConnections",
                     {flag("source", "s"), flag("destination", "d"), flag("plugs", "p"), flag("connections", "c"), flag("type", "t", T::String),
                      flag("exactType", "et"), flag("shapes", "sh"), flag("skipConversionNodes", "scn"), flag("fullNodeName", "fnn")},
                     listConnections,
                     false});
    registerCommand({"connectionInfo",
                     asked({{"sourceFromDestination", "sfd"}, {"destinationFromSource", "dfs"}, {"isDestination", "id"}, {"isSource", "is"},
                            {"isExactDestination", "ied"}, {"isExactSource", "ies"}, {"getExactDestination", "ged"}, {"getExactSource", "ges"},
                            {"isLocked", "il"}}),
                     connectionInfo,
                     false});
    std::vector<Flag> list = asked({{"keyable", "k"}, {"userDefined", "ud"}, {"locked", "l"}, {"unlocked", "u"}, {"channelBox", "cb"},
                                    {"multi", "m"}, {"scalar", "s"}, {"visible", "v"}, {"read", "r"}, {"write", "w"}, {"settable", "se"},
                                    {"connectable", "c"}, {"output", "o"}, {"hasData", "hd"}, {"inUse", "iu"}, {"leaf", "lf"},
                                    {"shortNames", "sn"}, {"caching", "ca"}});
    list.push_back(flag("string", "st", T::String, Create, true));
    registerCommand({"listAttr", list, listAttr, false});
    std::vector<Flag> query = asked(
        {{"exists", "ex"}, {"longName", "ln"}, {"shortName", "sn"}, {"niceName", "nn"}, {"attributeType", "at"}, {"listChildren", "lc"},
         {"listParent", "lp"}, {"listSiblings", "ls"}, {"numberOfChildren", "nc"}, {"listEnum", "le"}, {"listDefault", "ld"}, {"minExists", "mne"},
         {"maxExists", "mxe"}, {"softMinExists", "sme"}, {"softMaxExists", "sxe"}, {"rangeExists", "re"}, {"softRangeExists", "se"},
         {"minimum", "min"}, {"maximum", "max"}, {"softMin", "smn"}, {"softMax", "smx"}, {"range", "r"}, {"softRange", "s"}, {"keyable", "k"},
         {"channelBox", "ch"}, {"hidden", "h"}, {"multi", "m"}, {"message", "msg"}, {"enum", "e"}, {"readable", "rd"}, {"writable", "w"},
         {"storable", "st"}, {"connectable", "c"}, {"usedAsColor", "uac"}, {"usedAsFilename", "uaf"}},
        CreateQuery);
    Flag node = flag("node", "n", T::String, CreateQuery), type = flag("type", "typ", T::String, CreateQuery);
    node.queryValue = type.queryValue = true;
    query.push_back(node);
    query.push_back(type);
    registerCommand({"attributeQuery", query, attributeQuery, false});
    registerCommand({"removeMultiInstance", {flag("b", "b"), flag("allChildren", "all")}, removeMultiInstance});
    registerCommand({"aliasAttr", {flag("remove", "rm")}, aliasAttr});
}
} // namespace lila::mayacompat
