#include "mayacompat/Commands.h"
#include "mayacompat/Nodes.h"
#include "mayacompat/Plugs.h"

#include "core/Log.h"
#include "curve/CurveNodes.h"
#include "geo/Mesh.h"
#include "ops/Undo.h"
#include "scene/Components.h"
#include "scene/MeshNodes.h"
#include "scene/ObjectSets.h"
#include "scene/Rig.h"
#include "scene/Transform.h"

#include <algorithm>
#include <charconv>
#include <format>
#include <random>
#include <set>

namespace lila::mayacompat
{
namespace
{
namespace nodes
{
using T = FlagType;
using scene::Transform;

json stringsOrNone(const std::vector<std::string>& v)
{
    return v.empty() ? json() : json(v);
}

bool globbed(std::string_view s)
{
    return s.find_first_of("*?") != std::string_view::npos;
}

// ------------------------------------------------------------------------------------------------ components

int64_t componentCount(const Obj& o, const std::string& kind)
{
    const Node* n = graph().node(o.id);
    if (n->type().isA("mesh"))
    {
        const scene::MeshPtr mesh = std::get<scene::MeshPtr>(graph().value({o.id, scene::MeshNode::kOutMesh}));
        if (!mesh)
            return 0;
        if (kind == "vtx" || kind == "pt" || kind == "cp" || kind == "controlPoints")
            return int64_t(mesh->numPoints());
        if (kind == "f")
            return int64_t(mesh->numFaces());
        if (kind == "e")
            return int64_t(mesh->numEdges());
        if (kind == "map" || kind == "uv")
            return ops::execute("meshInfo", {{"args", {n->path()}}}).value("uvs", int64_t(0));
    }
    if (n->type().isA("curve"))
    {
        int64_t count = 0;
        for (const curve::Spline& s : curve::shapeSplines(graph(), o.id))
            count += int64_t(kind == "ep" ? size_t(curve::spanCount(s) + (s.closed ? 0 : 1)) : s.points.size());
        return count;
    }
    return 0;
}

/** Whether an object has components of a kind the layer can name. Raises unsupported for kinds Lila numbers differently. */
bool componentKindHandled(const Obj& o, const std::string& kind)
{
    // Lila numbers uvs per face corner, not as Maya's shared uv points.
    if (kind == "map")
        throw Unsupported("uv components (map[])");
    if (kind == "vtxFace")
        throw Unsupported("vertex-face components (vtxFace[])");
    const Node* n = graph().node(o.id);
    if (n->type().isA("mesh"))
        return kind == "vtx" || kind == "pt" || kind == "cp" || kind == "controlPoints" || kind == "e" || kind == "f";
    if (n->type().isA("curve"))
    {
        if (kind == "u")
            throw Unsupported("curve points by parameter (u[])");
        return kind == "cv" || kind == "ep" || kind == "pt" || kind == "cp" || kind == "controlPoints";
    }
    return true;
}

/** "[0:3]" and "[*]" as a range of indices, clamped to what exists. */
std::pair<int64_t, int64_t> indexRange(const std::string& part, int64_t count)
{
    const size_t open = part.find('['), close = part.find(']', open);
    const std::string inner = part.substr(open + 1, close - open - 1);
    if (inner == "*" || inner.empty())
        return {0, count - 1};
    const size_t colon = inner.find(':');
    const int64_t a = std::atoll(inner.c_str());
    const int64_t b = colon == std::string::npos ? a : colon + 1 == inner.size() ? count - 1 : std::atoll(inner.c_str() + colon + 1);
    return {colon == 0 ? 0 : a, b};
}

/** A component string's real object: the node whose shape has the components. */
std::optional<Obj> componentOwner(const std::string& node)
{
    std::optional<Obj> o = tryObject(node);
    if (!o || o->builtin >= 0)
        return std::nullopt;
    if (!o->shape)
    {
        const std::vector<Obj> shapes = shapesOf(*o);
        if (shapes.empty())
            return std::nullopt;
        return shapes.front();
    }
    return o;
}

/** Component strings as Maya prints them: on the transform of a shape that is its only one. */
std::string componentNode(const Obj& shape, bool full)
{
    if (const std::optional<Obj> up = parentOf(shape); up && shapesOf(*up).size() == 1)
        return nameOf(*up, full);
    return nameOf(shape, full);
}

std::vector<std::string> expandComponent(const std::string& text, bool flatten, bool full)
{
    const auto [node, part] = splitPlug(text);
    const std::string kind = componentKind(part);
    const std::optional<Obj> o = componentOwner(node);
    if (!o || kind.empty())
        return {};
    if (!componentKindHandled(*o, kind))
        return {};
    const int64_t count = componentCount(*o, kind);
    const std::string head = componentNode(*o, full) + "." + (kind == "pt" || kind == "cp" || kind == "controlPoints" ? "vtx" : kind);
    if (const std::optional<std::vector<int64_t>> points = latticePoints(*o, part))
    {
        std::vector<std::string> out;
        for (int64_t i : *points)
            out.push_back(std::format("{}[{}]", head, i));
        return out;
    }
    auto [lo, hi] = indexRange(part, count);
    hi = std::min(hi, count - 1);
    if (lo > hi || lo < 0)
        return {};
    if (!flatten)
        return {lo == hi ? std::format("{}[{}]", head, lo) : std::format("{}[{}:{}]", head, lo, hi)};
    std::vector<std::string> out;
    for (int64_t i = lo; i <= hi; ++i)
        out.push_back(std::format("{}[{}]", head, i));
    return out;
}

// ------------------------------------------------------------------------------------------------ ls

std::string uuidOf(const Obj& o)
{
    if (o.builtin >= 0)
        return std::format("00000000-0000-4000-8000-{:012X}", o.builtin);
    const char* key = o.shape && !isShapeOnly(*graph().node(o.id)) ? "shapeUuid" : "uuid";
    if (const std::string have = meta(o.id).value(key, ""); !have.empty())
        return have;
    static std::mt19937_64 rng{std::random_device{}()};
    const uint64_t a = rng(), b = rng();
    const std::string made = std::format("{:08X}-{:04X}-4{:03X}-{:04X}-{:012X}", uint32_t(a >> 32), uint16_t(a >> 16), uint16_t(a) & 0xFFF,
                                         0x8000 | (uint16_t(b >> 48) & 0x3FFF), b & 0xFFFFFFFFFFFFull);
    setMeta(o.id, key, made);
    return made;
}

bool looksLikeUuid(const std::string& s)
{
    return s.size() == 36 && s[8] == '-' && s[13] == '-' && s[18] == '-' && s[23] == '-';
}

bool intermediate(const Obj& o)
{
    if (o.builtin >= 0)
        return false;
    const std::optional<AttrInfo> a = findAttr(o, "intermediateObject");
    return a && a->attr >= 0 && getValue({o, *a, -1}) == json(true);
}

bool visible(const Obj& o)
{
    for (std::optional<Obj> cur = o; cur; cur = parentOf(*cur))
        if (cur->builtin < 0 && graph().node(cur->id)->type().dag && !graph().node(cur->id)->as<bool>(Transform::kVisibility))
            return false;
    return true;
}

/** -type also matches the names Lila's own node types go by, so nodes made in Lila can be listed. */
bool matchesType(const Obj& o, const std::string& type)
{
    return isOfType(o, type);
}

json ls(Call& c)
{
    const std::vector<std::string> names = c.names();
    // An empty list of objects names nothing; leaving them out lists the scene.
    if (names.empty() && !c.objects.empty() && std::ranges::all_of(c.objects, [](const json& o) { return o.is_array() && o.empty(); }))
        return json::array();
    const bool longNames = c.on("long");
    const bool wholeScene = names.empty() && !c.on("selection") && !c.on("orderedSelection") && !c.on("hilite");
    std::vector<std::pair<Obj, std::string>> found; // the object, and the component or plug text when it names one
    const auto addObjects = [&](const std::vector<Obj>& objs) {
        for (const Obj& o : objs)
            found.emplace_back(o, "");
    };
    const auto addName = [&](const std::string& name) {
        if (looksLikeUuid(name))
        {
            for (const Obj& o : allObjects())
                if (meta(o.id).value(o.shape && !isShapeOnly(*graph().node(o.id)) ? "shapeUuid" : "uuid", "") == name)
                    found.emplace_back(o, "");
            return;
        }
        const auto [node, part] = splitPlug(name);
        if (part.empty())
            return addObjects(findObjects(name));
        if (!componentKind(part).empty())
        {
            for (const std::string& t : expandComponent(name, c.on("flatten"), longNames))
                found.emplace_back(*componentOwner(node), t);
            return;
        }
        for (const Obj& o : findObjects(node))
        {
            if (globbed(part))
            {
                for (const AttrInfo& a : attrsOf(o))
                    if (globMatch(part, a.name))
                        found.emplace_back(o, nameOf(o, longNames) + "." + a.name);
            }
            else if (const std::optional<Plug> p = tryPlug(nameOf(o, true) + "." + part))
                found.emplace_back(o, plugName(*p, longNames));
        }
    };

    if (c.on("selection") || c.on("orderedSelection"))
    {
        std::vector<std::string> comps = selectedComponents();
        std::set<std::string> owners;
        if (scene::components::mode() != scene::ComponentMode::Object)
            for (const std::string& t : comps)
                owners.insert(splitPlug(t).first);
        std::vector<std::pair<Obj, std::string>> all;
        for (const Obj& o : selectedObjects())
            if (!owners.contains(graph().path(o.id)))
                all.emplace_back(o, "");
        found.swap(all);
        if (!owners.empty())
            for (const std::string& t : comps)
                addName(t);
        if (!names.empty())
        {
            std::vector<Obj> want;
            for (const std::string& n : names)
                for (const Obj& o : findObjects(n))
                    want.push_back(o);
            std::erase_if(found, [&](const auto& f) { return std::ranges::find(want, f.first) == want.end(); });
        }
    }
    else if (names.empty())
    {
        // Maya's default cameras come first in its scenes; only a type filter lists them, as Lila's views stand behind them.
        if (c.on("cameras") || !c.strings("type").empty())
            for (const char* shape : {"perspShape", "topShape", "frontShape", "sideShape"})
                for (const Obj& o : findObjects(shape))
                    found.emplace_back(o, "");
        addObjects(allObjects());
    }
    else
        for (const std::string& n : names)
            addName(n);

    if (c.on("recursive") && !names.empty())
        for (const std::string& n : names)
        {
            // A plain name is looked for in every namespace too, as a pattern is.
            if (n.find(':') != std::string::npos)
                continue;
            const auto [node, part] = splitPlug(n);
            for (const Obj& o : allObjects())
            {
                const std::string s = shortName(o);
                const size_t colon = s.rfind(':');
                if (colon == std::string::npos || !globMatch(node, s.substr(colon + 1)))
                    continue;
                if (part.empty())
                    found.emplace_back(o, "");
                else
                    addName(s + "." + part);
            }
        }
    if (c.on("dagObjects"))
    {
        std::vector<std::pair<Obj, std::string>> all;
        std::set<Obj> seen;
        const auto visit = [&](const Obj& o) {
            if (seen.insert(o).second)
                all.emplace_back(o, "");
        };
        if (wholeScene)
            for (const Obj& o : rootObjects())
                walk(o, visit);
        else
            for (const auto& f : found)
                if (isDag(f.first))
                    f.first.shape ? visit(f.first) : walk(f.first, visit);
        found.swap(all);
    }

    const std::vector<std::string> types = c.strings("type"), excluded = c.strings("excludeType");
    const std::string exact = c.get<std::string>("exactType");
    struct Group
    {
        const char* flag;
        std::vector<std::string> types;
    };
    static const std::vector<Group> groups = {
        {"transforms", {"transform"}},
        {"shapes", {"shape"}},
        {"cameras", {"camera"}},
        {"lights", {"light"}},
        {"geometry", {"geometryShape"}},
        {"materials", {"shadingDependNode", "lambert", "surfaceShader"}},
        {"textures", {"file", "place2dTexture"}},
        {"sets", {"objectSet"}},
    };
    std::vector<std::string> out;
    std::vector<std::string> shownTypes;
    std::set<std::string> seenNames;
    for (const auto& [o, text] : found)
    {
        if (!types.empty() && std::ranges::none_of(types, [&](const std::string& t) { return matchesType(o, t); }))
            continue;
        if (!exact.empty() && typeOf(o) != exact)
            continue;
        if (std::ranges::any_of(excluded, [&](const std::string& t) { return matchesType(o, t); }))
            continue;
        bool filtered = false, passes = false;
        for (const Group& g : groups)
            if (c.on(g.flag))
            {
                filtered = true;
                passes = passes || std::ranges::any_of(g.types, [&](const std::string& t) { return isOfType(o, t); });
            }
        if (c.on("assemblies"))
        {
            filtered = true;
            passes = passes || (isDag(o) && !o.shape && !parentOf(o));
        }
        if (c.on("dependencyNodes") && !text.empty())
            continue;
        if (filtered && !passes)
            continue;
        if (c.on("noIntermediate") && intermediate(o))
            continue;
        if (c.on("intermediateObjects") && !intermediate(o))
            continue;
        if (c.on("visible") && !(isDag(o) && visible(o)))
            continue;
        if (c.on("invisible") && !(isDag(o) && !visible(o)))
            continue;
        if (c.on("referencedNodes") && (o.builtin >= 0 || graph().node(o.id)->referenceId() == 0))
            continue;
        if (c.on("leaf") && !(isDag(o) && childrenOf(o).empty()))
            continue;
        // objectsOnly gives a component's shape and a plug's node in place of them.
        const bool whole = text.empty() || c.on("objectsOnly");
        const std::string name = !whole ? text : c.on("uuid") ? uuidOf(o) : nameOf(o, longNames);
        if (!seenNames.insert(name).second)
            continue;
        out.push_back(name);
        shownTypes.push_back(!whole && componentKind(splitPlug(text).second).empty() ? "attribute" : typeOf(o));
    }
    if (c.has("head"))
        out.resize(std::min(out.size(), size_t(c.get<int>("head"))));
    if (c.has("tail") && out.size() > size_t(c.get<int>("tail")))
        out.erase(out.begin(), out.end() - c.get<int>("tail"));
    if (c.on("showType"))
    {
        json pairs = json::array();
        for (size_t i = 0; i < out.size(); ++i)
        {
            pairs.push_back(out[i]);
            pairs.push_back(shownTypes[i]);
        }
        return pairs;
    }
    return json(out);
}

// ------------------------------------------------------------------------------------------------ relatives

json listRelatives(Call& c)
{
    const bool full = c.on("fullPath") || c.on("path");
    const std::vector<std::string> types = c.strings("type");
    std::vector<Obj> found;
    for (const Obj& o : objects(c.names()))
    {
        if (c.on("allParents"))
        {
            for (std::optional<Obj> p = parentOf(o); p; p = parentOf(*p))
                found.push_back(*p);
        }
        else if (c.on("parent"))
        {
            if (const std::optional<Obj> p = parentOf(o))
                found.push_back(*p);
        }
        else if (c.on("allDescendents"))
        {
            // Deepest first, as Maya lists them.
            std::function<void(const Obj&)> post = [&](const Obj& at) {
                for (const Obj& k : childrenOf(at))
                {
                    post(k);
                    found.push_back(k);
                }
            };
            post(o);
        }
        else if (c.on("shapes"))
            for (const Obj& k : shapesOf(o))
                found.push_back(k);
        else
            for (const Obj& k : childrenOf(o))
                found.push_back(k);
    }
    if (c.on("shapes") && c.on("allDescendents"))
        std::erase_if(found, [](const Obj& o) { return !o.shape; });
    std::vector<std::string> out;
    std::set<Obj> seen;
    for (const Obj& o : found)
    {
        if (!types.empty() && std::ranges::none_of(types, [&](const std::string& t) { return isOfType(o, t); }))
            continue;
        if (c.on("noIntermediate") && intermediate(o))
            continue;
        if (seen.insert(o).second)
            out.push_back(c.on("fullPath") ? nameOf(o, true) : full ? nameOf(o) : shortName(o));
    }
    return stringsOrNone(out);
}

// ------------------------------------------------------------------------------------------------ create, delete

/** Attributes of the Maya types kept on mayaNode: {name, short, type, default}. "link" ones take connections only. */
struct InertAttr
{
    const char* name;
    const char* shortName;
    const char* type;
    bool multi = false;
};

const std::map<std::string, std::vector<InertAttr>>& inertTypes()
{
    static const std::map<std::string, std::vector<InertAttr>> types = {
        {"network", {}},
        {"facade", {}},
        // Made unconnected, as cmdx's tests do, it changes nothing in Maya either; connecting into it finds no input.
        {"polySplit", {}},
        {"controller", {{"controllerObject", "cto", "link"}, {"parent", "prt", "link"}, {"children", "chn", "link", true}, {"visibilityMode", "vm", "long"}}},
        {"container", {{"publishedNodeInfo", "pni", "link", true}, {"blackBox", "bbx", "bool"}, {"iconName", "icn", "string"}}},
        {"dagContainer", {}},
        {"file",
         {{"fileTextureName", "ftn", "string"}, {"colorSpace", "cs", "string"}, {"useFrameExtension", "ufe", "bool"}, {"uvTilingMode", "uvt", "long"},
          {"uvCoord", "uv", "link"}, {"outUvCoord", "ouv", "link"}}},
        {"place2dTexture", {{"repeatU", "reu", "double"}, {"repeatV", "rev", "double"}, {"rotateUV", "rf", "double"}, {"outUV", "o", "link"}}},
        {"bump2d", {{"bumpValue", "bv", "link"}, {"bumpDepth", "bd", "double"}, {"bumpInterp", "bi", "long"}}},
        {"reference", {}},
        {"script", {{"before", "b", "string"}, {"after", "a", "string"}, {"scriptType", "st", "long"}, {"sourceType", "stp", "long"}}},
        {"dagPose", {}},
        {"groupId", {}},
        {"groupParts", {}},
        {"materialInfo", {{"shadingGroup", "sg", "link"}, {"material", "m", "link"}}},
        {"partition", {{"sets", "st", "link", true}}},
        {"nodeGraphEditorInfo", {}},
        {"renderLayer", {}},
        {"unknown", {}},
        {"displayLayerManager", {}},
    };
    return types;
}

void addInert(const Obj& o, const InertAttr& a)
{
    json flags = {{"longName", a.name}, {"shortName", a.shortName}};
    const std::string type = a.type;
    if (type == "link")
        flags["attributeType"] = "message";
    else if (type == "string")
        flags["dataType"] = "string";
    else
        flags["attributeType"] = type;
    if (a.multi)
        flags["multi"] = true;
    execute("addAttr", json::array({nameOf(o, true)}), flags);
    json attrs = meta(o.id).value("attrs", json::object());
    attrs[a.name]["builtin"] = true;
    setMeta(o.id, "attrs", attrs);
}

void tagShadingEngine(NodeId id)
{
    setMeta(id, "type", "shadingEngine");
    const Obj o{id};
    for (const InertAttr& a : {InertAttr{"surfaceShader", "ss", "link"}, InertAttr{"displacementShader", "ds", "link"},
                               InertAttr{"volumeShader", "vs", "link"}, InertAttr{"dagSetMembers", "dsm", "link", true},
                               InertAttr{"partition", "pa", "link"}})
        addInert(o, a);
}

int64_t lightKind(const std::string& type)
{
    const std::vector<std::string>& names = scene::types::find("light")->attrs[size_t(scene::types::find("light")->attrIndex("lightType"))].enumNames;
    const std::string want = type == "ambientLight" ? "dome" : type.substr(0, type.size() - 5);
    const auto it = std::ranges::find(names, want);
    return it == names.end() ? 0 : it - names.begin();
}

/** A name no object has yet: "ctl#" and default names count up from 1 over the whole scene. */
std::string numbered(const std::string& stem)
{
    for (int n = 1;; ++n)
        if (std::string candidate = stem + std::to_string(n); findObjects(candidate).empty())
            return candidate;
}

/** A name as Maya would keep it: the last path segment, # numbered, what a name can't hold turned into _. */
std::string cleanName(std::string name)
{
    if (const size_t bar = name.rfind('|'); bar != std::string::npos)
        name = name.substr(bar + 1);
    if (name.ends_with('#'))
        name = numbered(name.substr(0, name.size() - 1));
    const bool rooted = name.starts_with(':');
    if (rooted)
        name = name.substr(1);
    for (char& ch : name)
        if (!(std::isalnum(uint8_t(ch)) || ch == '_' || ch == ':'))
            ch = '_';
    if (rooted)
        keepAtRoot(name);
    return name;
}

/**
 * A name for a node outside the hierarchy. Such a node goes by its name alone, so Maya numbers one that anything else has, wherever
 * that is in the hierarchy.
 */
std::string ownName(const std::string& name, NodeId self = kNoNode)
{
    const auto taken = [&](const std::string& n) { return std::ranges::any_of(findObjects(n), [&](const Obj& o) { return o.id != self || o.builtin >= 0; }); };
    if (name.empty() || !taken(name))
        return name;
    size_t digits = name.size();
    while (digits > 0 && std::isdigit(uint8_t(name[digits - 1])))
        --digits;
    for (int n = digits < name.size() ? std::atoi(name.c_str() + digits) + 1 : 1;; ++n)
        if (std::string candidate = name.substr(0, digits) + std::to_string(n); !taken(candidate))
            return candidate;
}

/** A name for an object at the top of the hierarchy, past the ones Maya's own cameras have there: "top" is "top1". */
std::string pastDefaults(const std::string& name, NodeId parent)
{
    const bool taken = parent == kNoNode && std::ranges::any_of(builtins(), [&](const Builtin& b) { return b.dag && name == b.name; });
    return taken ? ownName(name + "1") : name;
}

/** Maya shapes Lila has no equivalent of, made as shapes that draw nothing, with the attributes scripts use on them. */
const std::map<std::string, std::vector<InertAttr>>& inertShapes()
{
    static const std::map<std::string, std::vector<InertAttr>> types = {
        {"renderSphere", {{"radius", "rad", "double"}}},
        {"baseLattice", {}},
    };
    return types;
}

Obj createObject(const std::string& type, std::string name, NodeId parent)
{
    Graph& g = graph();
    name = cleanName(name);
    if (const auto it = inertShapes().find(type); it != inertShapes().end())
    {
        Obj o;
        if (parent != kNoNode)
        {
            o = {makeNode("mayaShape", name.empty() ? defaultShapeName(g.node(parent)->name()) : name, parent), true};
            setMeta(o.id, "shapeOnly", true);
        }
        else
        {
            const size_t at = name.find("Shape");
            o = {makeNode("mayaShape", at != std::string::npos && at > 0 ? name.substr(0, at) + name.substr(at + 5) : numbered(type)), true};
            if (!name.empty())
                setMeta(o.id, "shape", name);
        }
        setMeta(o.id, "type", type);
        for (const InertAttr& a : it->second)
            addInert(o, a);
        return o;
    }
    if (const auto it = inertTypes().find(type); it != inertTypes().end())
    {
        const Obj o{makeNode("mayaNode", name.empty() ? numbered(type) : ownName(name))};
        setMeta(o.id, "type", type);
        for (const InertAttr& a : it->second)
            addInert(o, a);
        return o;
    }
    const std::string lila = lilaTypeFor(type);
    const scene::NodeType* t = lila.empty() ? nullptr : scene::types::find(lila);
    if (!t || !t->create)
        throw Unsupported(std::format("node type '{}'", type));
    const bool shape = t->dag && (t->isA("mesh") || t->isA("curve") || t->isA("camera") || t->isA("light") || t->isA("locator") || t->isA("imagePlane"));
    if (!shape)
    {
        const Obj o{makeNode(lila, name.empty() ? numbered(type) : t->dag ? pastDefaults(name, parent) : ownName(name), t->dag ? parent : kNoNode)};
        if (type == "shadingEngine")
            tagShadingEngine(o.id);
        else if (lila == "material" && type != "lambert")
            setMeta(o.id, "type", type);
        return o;
    }
    Obj o;
    if (parent != kNoNode)
    {
        o = {makeNode(lila, name.empty() ? defaultShapeName(g.node(parent)->name()) : name, parent), true};
        setMeta(o.id, "shapeOnly", true);
    }
    else
    {
        const std::string transform = numbered(type == "nurbsCurve" ? "curve" : type == "mesh" ? "polySurface" : type);
        const size_t at = name.find("Shape");
        o = {makeNode(lila, at != std::string::npos && at > 0 ? name.substr(0, at) + name.substr(at + 5) : transform), true};
        if (!name.empty())
            setMeta(o.id, "shape", name);
    }
    if (lila == "light")
        g.setValue({o.id, t->attrIndex("lightType")}, lightKind(type));
    if (type == "follicle")
    {
        setMeta(o.id, "type", type);
        makeFolliclePin(o);
    }
    return o;
}

/** The node a -parent flag names, for a new node to go under. */
NodeId newParent(const std::string& name)
{
    if (name.empty())
        return kNoNode;
    const Obj p = object(name);
    if (p.builtin >= 0)
        throw Unsupported(std::format("a child of Maya's default node '{}'", name));
    return p.id;
}

json createNode(Call& c)
{
    const std::vector<std::string> names = c.names();
    if (names.size() != 1)
        throw CommandError("createNode: expected one node type");
    const NodeId parent = newParent(c.get<std::string>("parent"));
    const std::string name = c.get<std::string>("name");
    if (c.on("shared") && !name.empty())
        if (const std::optional<Obj> have = tryObject(name); have && typeOf(*have) == names[0])
            return nullptr;
    const std::vector<Obj> selection = selectedObjects();
    const Obj o = createObject(names[0], name, parent);
    if (c.on("skipSelect"))
        selectObjects(selection);
    else
        selectObjects({o});
    return nameOf(o);
}

json shadingNode(Call& c)
{
    const std::vector<std::string> names = c.names();
    if (names.size() != 1)
        throw CommandError("shadingNode: expected one node type");
    const Obj o = createObject(names[0], c.get<std::string>("name"), newParent(c.get<std::string>("parent")));
    if (!c.on("skipSelect"))
        selectObjects({o});
    return nameOf(o);
}

void deleteObject(const Obj& o)
{
    Graph& g = graph();
    if (o.builtin >= 0)
        throw CommandError(std::format("{} is a default node and can't be deleted", nameOf(o)));
    if (!g.node(o.id))
        return;
    if (o.shape && !isShapeOnly(*g.node(o.id)))
    {
        if (g.node(o.id)->referenceId() != 0)
            throw CommandError(std::format("Object '{}' is from a referenced file and can't be deleted.", nameOf(o)));
        splitShape(o.id);
        g.deleteNode(o.id);
        return;
    }
    // Helpers serve the nodes they stand for and go with them.
    std::vector<NodeId> doomed{o.id};
    for (NodeId d : g.descendants(o.id))
        doomed.push_back(d);
    for (NodeId d : doomed)
        if (g.node(d)->referenceId() != 0)
            throw CommandError(std::format("Object '{}' is from a referenced file and can't be deleted.", g.path(d)));
    if (beforeDelete())
        for (NodeId d : doomed)
            beforeDelete()(d);
    // Constraints live under what they drive.
    std::vector<NodeId> constraints;
    for (NodeId d : doomed)
        for (const Obj& k : childrenOf({d, isShapeOnly(*g.node(d))}))
            if (!g.node(k.id)->type().dag)
                constraints.push_back(k.id);
    std::vector<NodeId> curves;
    for (NodeId d : doomed)
        for (const auto& [dst, src] : g.incoming(d))
        {
            if (isHelper(src.node) && meta(src.node).contains("helper"))
                constraints.push_back(src.node);
            else if (isOfType({src.node, false}, "animCurve"))
                curves.push_back(src.node);
        }
    for (NodeId d : doomed)
        if (const NodeId pin = folliclePin(d); pin != kNoNode)
            constraints.push_back(pin);
    // A constraint going leaves what it held where it is, its blend with it.
    if (isOfType(o, "constraint") && !typeOf(o).starts_with("scale") && !typeOf(o).starts_with("poleVector") && g.node(o.id))
    {
        g.evaluate();
        ops::execute("removeConstraint", {{"args", {g.path(o.id)}}});
        if (!g.node(o.id))
            return;
    }
    const bool skin = g.node(o.id)->type().registered().name == "skinCluster";
    if (skin || g.node(o.id)->traits() & Node::kModifier)
        ops::execute("removeModifier", {{"args", {g.path(o.id)}}});
    if (g.node(o.id))
        g.deleteNode(o.id);
    for (NodeId k : constraints)
        if (g.node(k))
            g.deleteNode(k);
    // An animation curve left driving nothing goes with what it animated.
    for (NodeId k : curves)
        if (g.node(k) && g.outgoing(k).empty())
            g.deleteNode(k);
}

json deleteNodes(Call& c)
{
    const std::vector<std::string> names = c.names();
    if (c.on("constructionHistory") || c.on("all"))
    {
        if (c.on("all"))
            throw Unsupported("cmds.delete: flag 'all'");
        for (const Obj& o : objects(names))
            for (const Obj& s : o.shape ? std::vector<Obj>{o} : shapesOf(o))
                if (const Node* n = graph().node(s.id); n && n->type().isA("mesh"))
                    ops::execute("applyAllModifiers", {{"args", {graph().path(s.id)}}});
        return nullptr;
    }
    if (c.on("constraints"))
    {
        for (const Obj& o : objects(names))
            for (const Obj& k : childrenOf(o))
                if (isOfType(k, "constraint") && graph().node(k.id))
                    deleteObject(k);
        return nullptr;
    }
    std::vector<std::string> comps;
    std::vector<Obj> objs;
    for (const std::string& n : names)
    {
        if (const auto [node, part] = splitPlug(n); !part.empty() && !componentKind(part).empty())
            comps.push_back(n);
        else
        {
            const std::vector<Obj> found = findObjects(n);
            if (found.empty())
                throw CommandError(std::format("No object matches name: {}", n));
            if (found.size() > 1 && !globbed(n))
                throw CommandError(std::format("More than one object matches name: {}", n));
            objs.insert(objs.end(), found.begin(), found.end());
        }
    }
    if (names.empty())
        objs = selectedObjects();
    if (!comps.empty())
    {
        execute("select", json(comps), {{"replace", true}});
        ops::execute("deleteComponents", json::object());
    }
    for (const Obj& o : objs)
        if (o.builtin >= 0 || graph().node(o.id))
            deleteObject(o);
    return nullptr;
}

json rename(Call& c)
{
    std::vector<std::string> names = c.names();
    if (names.size() == 1)
    {
        const std::vector<Obj> sel = selectedObjects();
        if (sel.size() != 1)
            throw CommandError("rename: select one object or name it");
        names.insert(names.begin(), nameOf(sel[0], true));
    }
    if (names.size() != 2)
        throw CommandError("rename: expected an object and a name");
    const Obj o = object(names[0]);
    std::string to = names[1];
    if (o.builtin >= 0)
        throw CommandError(std::format("{} is a default node and can't be renamed", nameOf(o)));
    if (to.empty())
        throw CommandError("New name has no legal characters.");
    Graph& g = graph();
    if (!o.shape && g.node(o.id)->referenceId() != 0)
        throw CommandError("Cannot rename a read only node.");
    to = cleanName(to);
    if (o.shape && !isShapeOnly(*g.node(o.id)))
    {
        setMeta(o.id, "shape", to == defaultShapeName(g.node(o.id)->name()) ? json() : json(to));
        return nameOf(o);
    }
    to = g.node(o.id)->type().dag ? pastDefaults(to, g.parent(o.id)) : ownName(to, o.id);
    const bool keepShape = !o.shape && bearsShape(*g.node(o.id)) && (c.on("ignoreShape") || meta(o.id).contains("shape"));
    const std::string shape = keepShape ? shapeName(o.id) : std::string();
    const std::string old = g.node(o.id)->name();
    if (g.node(o.id)->type().registered().name == "material")
        ops::execute("renameMaterial", {{"args", {g.path(o.id), to}}});
    else
        g.rename(o.id, to);
    if (keepShape)
        setMeta(o.id, "shape", shape);
    else if (!o.shape)
        // Extra shapes named after their transform follow it.
        for (NodeId k : std::vector<NodeId>(g.children(o.id)))
            if (isShapeOnly(*g.node(k)) && g.node(k)->name() == defaultShapeName(old) && !c.on("ignoreShape"))
                g.rename(k, defaultShapeName(g.node(o.id)->name()));
    return nameOf(o);
}

// ------------------------------------------------------------------------------------------------ hierarchy

void reparent(const Obj& child, NodeId parent, bool keepWorld)
{
    Graph& g = graph();
    const scene::NodeType& t = g.node(child.id)->type();
    if (!t.dag)
        throw CommandError(std::format("{} is not in the hierarchy", nameOf(child)));
    const auto* joint = dynamic_cast<const scene::Joint*>(g.node(child.id));
    const bool free = joint && !g.source({child.id, Transform::kRotate}) && !g.source({child.id, Transform::kRotate, 0}) &&
                      !g.source({child.id, Transform::kRotate, 1}) && !g.source({child.id, Transform::kRotate, 2});
    const glm::dvec3 rotate = joint ? joint->as<glm::dvec3>(Transform::kRotate) : glm::dvec3(0.0);
    g.setParent(child.id, parent, keepWorld);
    // A joint keeps its rotate; what keeping its place takes goes into its joint orient, as in Maya.
    if (keepWorld && free)
    {
        const auto order = scene::RotateOrder(joint->as<int64_t>(Transform::kRotateOrder));
        const glm::dmat3 now = glm::dmat3(scene::eulerToMatrix(joint->as<glm::dvec3>(Transform::kRotate), order));
        const glm::dmat3 was = glm::dmat3(scene::eulerToMatrix(rotate, order));
        const glm::dmat3 orient = glm::dmat3(scene::eulerToMatrix(joint->as<glm::dvec3>(scene::Joint::kJointOrient), scene::RotateOrder::XYZ));
        g.setValue({child.id, scene::Joint::kJointOrient}, scene::matrixToEuler(orient * now * glm::transpose(was), scene::RotateOrder::XYZ));
        g.setValue({child.id, Transform::kRotate}, rotate);
    }
    refreshParentHelpers(child.id);
}

json parent(Call& c)
{
    std::vector<std::string> names = c.names();
    Graph& g = graph();
    std::vector<Obj> objs;
    if (names.empty())
        objs = selectedObjects();
    else
        for (const std::string& n : names)
            for (const Obj& o : objects({n}, false))
                objs.push_back(o);
    const bool world = c.on("world"), relative = c.on("relative"), shape = c.on("shape");
    if (c.on("removeObject") || c.on("addObject"))
        throw Unsupported(std::format("cmds.parent: flag '{}'", c.on("addObject") ? "addObject" : "removeObject"));
    Obj target;
    if (!world)
    {
        if (objs.size() < 2)
            throw CommandError("parent: Not enough objects specified or selected to perform parent.");
        target = objs.back();
        objs.pop_back();
        if (target.builtin >= 0)
            throw Unsupported(std::format("a child of Maya's default node '{}'", nameOf(target)));
        if (target.shape || !g.node(target.id)->type().dag)
            throw CommandError(std::format("parent: {} is not a transform", nameOf(target)));
    }
    std::vector<Obj> moved;
    for (const Obj& o : objs)
    {
        if (o.builtin >= 0)
            throw CommandError(std::format("{} is a default node and can't be parented", nameOf(o)));
        if (o.shape)
        {
            if (!shape)
                throw CommandError("parent: Use -shape to parent a shape.");
            if (world)
                throw Unsupported("cmds.parent: a shape to the world");
            if (!relative)
            {
                // Without -relative Maya moves the shape under a new transform that holds it where it was.
                const NodeId t = makeNode("transform", "transform1", target.id);
                const glm::dmat4 at = std::get<glm::dmat4>(g.value({o.id, Transform::kWorldMatrix}));
                const glm::dmat4 up = std::get<glm::dmat4>(g.value({target.id, Transform::kWorldMatrix}));
                Transform::setLocalMatrix(g, t, glm::inverse(up) * at);
                splitShape(o.id);
                g.setParent(o.id, t, false);
            }
            else
            {
                splitShape(o.id);
                g.setParent(o.id, target.id, false);
            }
            refreshParentHelpers(o.id);
            moved.push_back(o);
            continue;
        }
        const NodeId current = g.parent(o.id);
        if (world ? current == kNoNode : current == target.id)
        {
            printWarning(std::format("Object, '{}', skipped.  It is already a child of the parent, '{}'.", nameOf(o),
                                     world ? std::string("world") : nameOf(target)));
            continue;
        }
        reparent(o, world ? kNoNode : target.id, !relative);
        moved.push_back(o);
    }
    if (!objs.empty() && !c.on("noConnections"))
        selectObjects(objs);
    // Named once all have moved, by the shortest path that is still unique.
    std::vector<std::string> out;
    for (const Obj& o : moved)
        out.push_back(nameOf(o));
    return json(out);
}

json group(Call& c)
{
    Graph& g = graph();
    const std::string name = c.get<std::string>("name");
    const std::vector<std::string> names = c.names();
    std::vector<Obj> objs = c.on("empty") ? std::vector<Obj>() : objects(names);
    if (objs.empty() && !c.on("empty"))
        throw CommandError("group: Not enough objects specified or selected.");
    for (const Obj& o : objs)
        if (o.builtin >= 0)
            throw CommandError(std::format("{} is a default node and can't be grouped", nameOf(o)));
    NodeId parentId = kNoNode;
    if (c.has("parent"))
        parentId = object(c.get<std::string>("parent")).id;
    else if (!objs.empty() && !c.on("world"))
    {
        // The new group goes where the objects' common parent is.
        parentId = g.parent(objs[0].id);
        for (const Obj& o : objs)
            if (g.parent(o.id) != parentId)
                parentId = kNoNode;
    }
    const NodeId id = makeNode("transform", name.empty() ? numbered(c.on("empty") ? "null" : "group") : pastDefaults(cleanName(name), parentId), parentId);
    for (const Obj& o : objs)
        reparent({o.id, false}, id, !c.on("relative"));
    if (!objs.empty())
    {
        // Pivots at the centre of what was grouped, in world space.
        const Plug lo = plug(g.fullPath(id) + ".center");
        const json centre = getValue(lo)[0]["__tuple__"];
        const glm::dvec3 p(centre[0].get<double>(), centre[1].get<double>(), centre[2].get<double>());
        g.setValue({id, Transform::kRotatePivot}, p);
        g.setValue({id, Transform::kScalePivot}, p);
    }
    selectObjects({{id}});
    return nameOf({id});
}

json reorder(Call& c)
{
    Graph& g = graph();
    for (const Obj& o : objects(c.names()))
    {
        const NodeId up = g.parent(o.id);
        const std::vector<NodeId> siblings = up == kNoNode ? g.roots() : g.children(up);
        const int at = int(std::ranges::find(siblings, o.id) - siblings.begin());
        int to = at;
        if (c.on("front"))
            to = 0;
        else if (c.on("back"))
            to = int(siblings.size()) - 1;
        else if (c.has("relative"))
            to = std::clamp(at + c.get<int>("relative"), 0, int(siblings.size()) - 1);
        if (to != at)
            g.setParent(o.id, up, false, size_t(to));
    }
    return nullptr;
}

json duplicate(Call& c)
{
    Graph& g = graph();
    std::vector<std::string> out;
    std::vector<Obj> made;
    std::string name = c.get<std::string>("name");
    if (c.on("instanceLeaf"))
        throw Unsupported("cmds.duplicate: flag 'instanceLeaf'");
    for (const Obj& given : objects(c.names()))
    {
        const Obj o = given.shape ? *parentOf(given) : given;
        if (o.builtin >= 0)
            throw CommandError(std::format("{} is a default node and can't be duplicated", nameOf(o)));
        const json r = ops::execute("duplicate", {{"args", {g.path(o.id)}}});
        const std::string path = r.is_array() ? r[0].get<std::string>() : r.get<std::string>();
        const NodeId id = g.find(path)->id();
        std::vector<NodeId> all{id};
        for (NodeId d : g.descendants(id))
            all.push_back(d);
        for (NodeId d : all)
        {
            // Copies get identities and links of their own.
            if (meta(d).contains("uuid"))
                setMeta(d, "uuid", nullptr);
            if (meta(d).contains("shapeUuid"))
                setMeta(d, "shapeUuid", nullptr);
            for (const Obj side : {Obj{d, isShapeOnly(*g.node(d))}, Obj{d, true}})
                if (side.shape == isShapeOnly(*g.node(d)) || bearsShape(*g.node(d)))
                    for (const AttrInfo& a : attrsOf(side))
                        if (a.kind == AttrKind::Link && a.attr >= 0)
                        {
                            if (!a.multi)
                                g.setValue({d, a.attr}, scene::DataPtr());
                            else
                                for (const PlugRef& e : g.elements({d, a.attr}))
                                    g.removeElement(e);
                        }
        }
        if (c.on("parentOnly"))
            for (NodeId k : std::vector<NodeId>(g.children(id)))
                g.deleteNode(k);
        if (!name.empty())
        {
            setMeta(id, "shape", nullptr);
            g.rename(id, cleanName(name));
        }
        made.push_back({id});
        out.push_back(nameOf({id}, c.on("fullPath")));
        if (!c.on("returnRootsOnly"))
            for (const Obj& k : childrenOf({id}))
                walk(k, [&](const Obj& x) { out.push_back(c.on("fullPath") ? nameOf(x, true) : nameOf(x)); });
    }
    if (c.on("returnRootsOnly"))
    {
        out.clear();
        for (const Obj& o : made)
            out.push_back(c.on("fullPath") ? nameOf(o, true) : nameOf(o));
    }
    selectObjects(made);
    return json(out);
}

// ------------------------------------------------------------------------------------------------ select, queries

json select(Call& c)
{
    namespace comp = scene::components;
    Graph& g = graph();
    if (c.on("clear") || (c.on("deselect") && c.names().empty() && !c.on("all") && !c.on("allDagObjects")))
    {
        comp::clear();
        selectObjects({}, true);
        return nullptr;
    }
    std::vector<std::string> names = c.names();
    std::vector<Obj> objs;
    std::map<NodeId, std::map<std::string, comp::Ids>> comps;
    if (c.on("all"))
        objs = rootObjects();
    else if (c.on("allDagObjects"))
        objs = rootObjects();
    for (const std::string& n : names)
    {
        const auto [node, part] = splitPlug(n);
        const std::string kind = part.empty() ? std::string() : componentKind(part);
        if (!kind.empty())
        {
            const std::optional<Obj> o = componentOwner(node);
            if (!o)
                throw CommandError(std::format("No object matches name: {}", n));
            comp::Ids& ids = comps[o->id][kind];
            if (const std::optional<std::vector<int64_t>> points = latticePoints(*o, part))
            {
                for (int64_t i : *points)
                    ids.push_back(uint32_t(i));
                continue;
            }
            auto [lo, hi] = indexRange(part, componentCount(*o, kind));
            if (!componentKindHandled(*o, kind))
                throw CommandError(std::format("No object matches name: {}", n));
            if (lo < 0 || lo >= componentCount(*o, kind))
                throw CommandError(std::format("No object matches name: {}", n));
            for (int64_t i = lo; i <= std::min(hi, componentCount(*o, kind) - 1); ++i)
                ids.push_back(uint32_t(i));
            continue;
        }
        const std::vector<Obj> found = findObjects(node);
        if (found.empty())
            throw CommandError(std::format("No object matches name: {}", n));
        if (found.size() > 1 && !globbed(node))
            throw CommandError(std::format("More than one object matches name: {}", n));
        for (const Obj& o : found)
        {
            // Selecting a set selects what is in it.
            if (!c.on("noExpand") && o.builtin < 0 && scene::objectSets::isSet(*g.node(o.id)) && typeOf(o) == "objectSet")
            {
                for (NodeId m : scene::objectSets::nodesOf(g, o.id))
                    objs.push_back({m, isShapeOnly(*g.node(m))});
            }
            else
                objs.push_back(o);
        }
    }
    if (c.on("hierarchy"))
    {
        std::vector<Obj> all;
        for (const Obj& o : objs)
            walk(o, [&](const Obj& x) {
                if (!x.shape)
                    all.push_back(x);
            });
        objs = std::move(all);
    }
    if (c.on("visible"))
        std::erase_if(objs, [](const Obj& o) { return !visible(o); });

    const bool add = c.on("add") || c.on("addFirst"), remove = c.on("deselect"), toggle = c.on("toggle");
    if (!comps.empty())
    {
        if (!add && !remove && !toggle)
            comp::clear();
        std::vector<NodeId> live = add || remove || toggle ? g.selection() : std::vector<NodeId>();
        // Objects named beside components are selected with them.
        for (const Obj& o : objs)
        {
            if (remove)
                std::erase(live, o.id);
            else if (toggle && std::erase(live, o.id) > 0)
                continue;
            else if (std::ranges::find(live, o.id) == live.end())
                live.push_back(o.id);
        }
        scene::ComponentMode mode = scene::ComponentMode::Vertex;
        for (const auto& [id, kinds] : comps)
        {
            if (std::ranges::find(live, id) == live.end())
                live.push_back(id);
            for (const auto& [kind, ids] : kinds)
            {
                mode = kind == "e" ? scene::ComponentMode::Edge : kind == "f" ? scene::ComponentMode::Face : scene::ComponentMode::Vertex;
                if (kind == "map")
                    throw Unsupported("selecting uvs (map[])");
                comp::select(id, mode, ids, remove ? comp::Op::Remove : toggle ? comp::Op::Toggle : comp::Op::Add);
            }
        }
        g.select(live);
        comp::setModeUndoable(mode);
        return nullptr;
    }
    std::vector<Obj> now = selectedObjects();
    if (c.on("addFirst"))
    {
        for (const Obj& o : now)
            if (std::ranges::find(objs, o) == objs.end())
                objs.push_back(o);
        now = std::move(objs);
    }
    else if (add)
    {
        for (const Obj& o : objs)
            if (std::ranges::find(now, o) == now.end())
                now.push_back(o);
    }
    else if (remove)
        std::erase_if(now, [&](const Obj& o) { return std::ranges::find(objs, o) != objs.end(); });
    else if (toggle)
        for (const Obj& o : objs)
        {
            if (std::erase(now, o) == 0)
                now.push_back(o);
        }
    else
    {
        if (scene::components::mode() != scene::ComponentMode::Object)
            comp::setModeUndoable(scene::ComponentMode::Object);
        comp::clear();
        now.clear();
        for (const Obj& o : objs)
            if (std::ranges::find(now, o) == now.end())
                now.push_back(o);
    }
    selectObjects(now, true);
    return nullptr;
}

json objExists(Call& c)
{
    const std::vector<std::string> names = c.names();
    if (names.empty())
        return false;
    const auto [node, part] = splitPlug(names[0]);
    if (part.empty())
        return looksLikeUuid(names[0]) ? json(!ls(c).empty()) : json(!findObjects(names[0]).empty());
    if (!componentKind(part).empty())
        return !expandComponent(names[0], false, false).empty();
    if (globbed(node))
        return std::ranges::any_of(findObjects(node), [&](const Obj& o) { return tryPlug(nameOf(o, true) + "." + part).has_value(); });
    return tryPlug(names[0]).has_value();
}

json nodeType(Call& c)
{
    const std::vector<std::string> names = c.names();
    if (names.empty())
        throw CommandError("nodeType: expected an object");
    if (c.on("isTypeName"))
    {
        std::vector<std::string> chain = inheritedTypes(names[0]);
        if (c.on("inherited"))
            return json(chain);
        return names[0];
    }
    const std::string node = splitPlug(names[0]).first;
    const std::vector<Obj> found = findObjects(node);
    if (found.empty())
        throw CommandError(std::format("No object matches name: {}", names[0]));
    if (c.on("inherited"))
        return json(inheritedTypes(typeOf(found.front())));
    if (c.on("derived"))
        throw Unsupported("cmds.nodeType: flag 'derived'");
    return typeOf(found.front());
}

json objectType(Call& c)
{
    const std::vector<std::string> names = c.names();
    if (names.empty())
        throw CommandError("objectType: expected an object");
    const auto [node, part] = splitPlug(names[0]);
    const Obj o = object(node);
    if (c.has("isType"))
        return typeOf(o) == c.get<std::string>("isType");
    if (c.has("isAType"))
        return isOfType(o, c.get<std::string>("isAType"));
    if (!part.empty() && componentKind(part).empty() && part.find('[') == std::string::npos)
        return "attribute";
    return typeOf(o);
}

json filterExpand(Call& c)
{
    std::vector<std::string> names = c.names();
    if (names.empty())
    {
        names = selectedComponents();
        for (const Obj& o : selectedObjects())
            names.push_back(nameOf(o));
    }
    std::set<int> masks;
    for (const json& m : c.flags.value("selectionMask", json::array()))
        masks.insert(m.get<int>());
    const bool expand = !c.has("expand") || c.on("expand");
    std::vector<std::string> out;
    for (const std::string& n : names)
    {
        const auto [node, part] = splitPlug(n);
        const std::string kind = part.empty() ? std::string() : componentKind(part);
        if (!kind.empty())
        {
            static const std::map<std::string, int> maskOf = {{"vtx", 31}, {"e", 32}, {"f", 34}, {"map", 35}, {"cv", 28}, {"ep", 30}, {"vtxFace", 70}};
            const auto it = maskOf.find(kind);
            if (it != maskOf.end() && masks.contains(it->second))
                for (const std::string& t : expandComponent(n, expand, c.on("fullPath")))
                    out.push_back(t);
            continue;
        }
        for (const Obj& o : findObjects(n))
        {
            static const std::map<int, std::string> typeOfMask = {{9, "nurbsCurve"}, {10, "nurbsSurface"}, {12, "mesh"}, {22, "locator"}};
            for (const auto& [mask, type] : typeOfMask)
                if (masks.contains(mask))
                    for (const Obj& s : o.shape ? std::vector<Obj>{o} : shapesOf(o))
                        if (typeOf(s) == type)
                            out.push_back(nameOf(o, c.on("fullPath")));
        }
    }
    return stringsOrNone(out);
}

json hideShow(Call& c, bool show)
{
    // hide -all hides the top-level objects; showHidden -all shows every object.
    std::vector<Obj> targets = c.on("allObjects") ? (show ? allObjects() : rootObjects()) : objects(c.names());
    if (show && (c.on("above") || c.on("below")))
        for (const Obj& o : std::vector<Obj>(targets))
        {
            if (c.on("below"))
                for (const Obj& k : childrenOf(o))
                    walk(k, [&](const Obj& d) { targets.push_back(d); });
            if (c.on("above"))
                for (std::optional<Obj> up = parentOf(o); up; up = parentOf(*up))
                    targets.push_back(*up);
        }
    for (const Obj& o : targets)
        if (o.builtin < 0 && graph().node(o.id)->type().dag)
            graph().setValue({o.id, Transform::kVisibility}, show);
    if (!show && c.on("clearSelection"))
        selectObjects({});
    return nullptr;
}

json lockNode(Call& c)
{
    json out = json::array();
    for (const Obj& o : objects(c.names()))
    {
        if (c.mode == Query)
            out.push_back(meta(o.id).value("locked", false));
        else if (c.has("lock"))
            setMeta(o.id, "locked", c.on("lock") ? json(true) : json());
        else if (!c.has("lockUnpublished"))
            setMeta(o.id, "locked", true);
    }
    return c.mode == Query ? out : json();
}

json pickWalk(Call& c)
{
    const std::string dir = c.get<std::string>("direction", "up");
    std::vector<Obj> out;
    for (const Obj& o : objects(c.names()))
    {
        const std::vector<Obj> kids = childrenOf(o);
        const std::optional<Obj> up = parentOf(o);
        Obj to = o;
        if (dir == "up" && up)
            to = *up;
        else if (dir == "down" && !kids.empty())
            to = kids.front();
        else if (dir == "left" || dir == "right")
        {
            const std::vector<Obj> sib = up ? childrenOf(*up) : rootObjects();
            const auto it = std::ranges::find(sib, o);
            if (it != sib.end())
            {
                const size_t n = sib.size(), i = size_t(it - sib.begin());
                to = sib[dir == "left" ? (i + n - 1) % n : (i + 1) % n];
            }
        }
        out.push_back(to);
    }
    selectObjects(out);
    std::vector<std::string> names;
    for (const Obj& o : out)
        names.push_back(nameOf(o));
    return json(names);
}
} // namespace nodes
} // namespace

void registerNodeCommands()
{
    using namespace nodes;
    registerPlugKinds();
    registerNodeTypes();
    const auto flag = [](const char* name, const char* shortName, T type = T::Bool, uint8_t modes = Create, bool multi = false) {
        return Flag{name, shortName, type, modes, multi};
    };

    registerCommand({"ls",
                     {flag("selection", "sl"), flag("long", "l"), flag("shortNames", "sn"), flag("type", "typ", T::String, Create, true),
                      flag("excludeType", "ext", T::String, Create, true), flag("exactType", "et", T::String), flag("dagObjects", "dag"),
                      flag("dag", "do"), flag("shapes", "s"), flag("transforms", "tr"), flag("cameras", "ca"), flag("lights", "lt"),
                      flag("geometry", "g"), flag("materials", "mat"), flag("textures", "tex"), flag("sets", "set"), flag("assemblies", "as"),
                      flag("flatten", "fl"), flag("allPaths", "ap"), flag("uuid", "uid"), flag("orderedSelection", "os"), flag("hilite", "hl"),
                      flag("head", "hd", T::Int), flag("tail", "tl", T::Int), flag("showType", "st"), flag("noIntermediate", "ni"),
                      flag("intermediateObjects", "io"), flag("visible", "v"), flag("invisible", "iv"), flag("referencedNodes", "rn"),
                      flag("recursive", "r"), flag("leaf", "lf"), flag("dependencyNodes", "dep"), flag("absoluteName", "an"), flag("objectsOnly", "o")},
                     [](Call& c) {
                         if (c.on("dag"))
                             c.flags["dagObjects"] = true;
                         return ls(c);
                     },
                     false});
    registerCommand({"listRelatives",
                     {flag("children", "c"), flag("parent", "p"), flag("allParents", "ap"), flag("allDescendents", "ad"), flag("shapes", "s"),
                      flag("fullPath", "f"), flag("path", "pa"), flag("type", "typ", T::String, Create, true), flag("noIntermediate", "ni")},
                     listRelatives,
                     false});
    registerCommand({"createNode",
                     {flag("name", "n", T::String), flag("parent", "p", T::String), flag("skipSelect", "ss"), flag("shared", "s")},
                     createNode});
    registerCommand({"shadingNode",
                     {flag("name", "n", T::String), flag("parent", "p", T::String), flag("skipSelect", "ss"), flag("shared", "s"),
                      flag("asShader", "asShader"), flag("asTexture", "at"), flag("asUtility", "au"), flag("asLight", "al"),
                      flag("asRendering", "ar"), flag("asPostProcess", "app"), flag("isColorManaged", "icm")},
                     shadingNode});
    registerCommand({"delete",
                     {flag("constructionHistory", "ch"), flag("constraints", "cn"), flag("all", "all"), flag("channels", "c")},
                     [](Call& c) -> json {
                         if (c.on("channels"))
                             throw Unsupported("cmds.delete: flag 'channels'");
                         return deleteNodes(c);
                     }});
    registerCommand({"rename", {flag("ignoreShape", "is"), flag("uuid", "uid")}, rename});
    registerCommand({"parent",
                     {flag("world", "w"), flag("relative", "r"), flag("absolute", "a"), flag("shape", "s"), flag("addObject", "add"),
                      flag("removeObject", "rm"), flag("noConnections", "nc"), flag("noInvScale", "nis")},
                     parent});
    registerCommand({"group",
                     {flag("empty", "em"), flag("name", "n", T::String), flag("parent", "p", T::String), flag("world", "w"), flag("relative", "r"),
                      flag("absolute", "a"), flag("useAsGroup", "uag", T::String)},
                     [](Call& c) -> json {
                         if (c.has("useAsGroup"))
                             throw Unsupported("cmds.group: flag 'useAsGroup'");
                         return group(c);
                     }});
    registerCommand({"reorder", {flag("front", "f"), flag("back", "b"), flag("relative", "r", T::Int)}, reorder});
    registerCommand({"duplicate",
                     {flag("name", "n", T::String), flag("returnRootsOnly", "rr"), flag("renameChildren", "rc"), flag("parentOnly", "po"),
                      flag("inputConnections", "ic"), flag("upstreamNodes", "un"), flag("smartTransform", "st"), flag("fullPath", "f"),
                      flag("instanceLeaf", "ilf")},
                     [](Call& c) -> json {
                         for (const char* f : {"upstreamNodes", "smartTransform"})
                             if (c.on(f))
                                 throw Unsupported(std::format("cmds.duplicate: flag '{}'", f));
                         return duplicate(c);
                     }});
    registerCommand({"select",
                     {flag("replace", "r"), flag("add", "add"), flag("addFirst", "af"), flag("deselect", "d"), flag("toggle", "tgl"),
                      flag("clear", "cl"), flag("all", "all"), flag("allDagObjects", "ado"), flag("hierarchy", "hi"), flag("noExpand", "ne"),
                      flag("visible", "vis")},
                     select});
    registerCommand({"objExists", {}, objExists, false});
    registerCommand({"nodeType", {flag("inherited", "i"), flag("isTypeName", "itn"), flag("derived", "d"), flag("apiType", "api")},
                     [](Call& c) -> json {
                         if (c.on("apiType"))
                             throw Unsupported("cmds.nodeType: flag 'apiType'");
                         return nodeType(c);
                     },
                     false});
    registerCommand({"objectType", {flag("isType", "i", T::String), flag("isAType", "isa", T::String)}, objectType, false});
    registerCommand({"filterExpand",
                     {flag("selectionMask", "sm", T::Int, Create, true), flag("expand", "ex"), flag("fullPath", "fp")},
                     filterExpand,
                     false});
    registerCommand({"hide", {flag("allObjects", "all"), flag("clearSelection", "cs")}, [](Call& c) { return hideShow(c, false); }});
    registerCommand({"showHidden", {flag("allObjects", "all"), flag("above", "a"), flag("below", "b")}, [](Call& c) { return hideShow(c, true); }});
    registerCommand({"lockNode",
                     {flag("lock", "l", T::Bool, CreateQuery), flag("lockUnpublished", "lu", T::Bool, CreateQuery), flag("lockName", "ln"),
                      flag("ignoreComponents", "ic")},
                     lockNode});
    registerCommand({"pickWalk", {flag("direction", "d", T::String), flag("type", "typ", T::String), flag("recurse", "r")}, pickWalk});
    registerCommand({"allNodeTypes",
                     {flag("includeAbstract", "ia")},
                     [](Call&) -> json {
                         std::set<std::string> out;
                         for (const std::string& t : creatableTypes())
                             out.insert(t);
                         for (const auto& [t, attrs] : inertTypes())
                             out.insert(t);
                         return json(out);
                     },
                     false});
}
} // namespace lila::mayacompat
