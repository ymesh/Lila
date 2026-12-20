#include "mayacompat/Plugs.h"

#include "curve/CurveNodes.h"
#include "geo/Attribute.h"
#include "geo/Mesh.h"
#include "ops/Undo.h"
#include "scene/MeshNodes.h"
#include "scene/Deformers.h"
#include "scene/Lattice.h"
#include "scene/Morphs.h"
#include "scene/Skin.h"
#include "scene/Transform.h"

#include <algorithm>
#include <format>
#include <limits>
#include <map>
#include <set>
#include <utility>

namespace lila::mayacompat
{
using scene::AttrDef;
using scene::Transform;

struct LinkData final : scene::Data
{
    mutable NodeId id = kNoNode;
    mutable std::string name;
    std::string attr;
    bool shape = false;

    const char* kind() const override { return "mayaLink"; }
    nlohmann::json toJson() const override
    {
        const Node* n = id != kNoNode ? graph().node(id) : nullptr;
        return {{"kind", kind()}, {"node", n ? n->path() : id == kNoNode ? name : std::string()}, {"attr", attr}, {"shape", shape}};
    }
    static scene::DataPtr fromJson(const json& j)
    {
        auto out = std::make_shared<LinkData>();
        out->name = j.value("node", "");
        out->attr = j.value("attr", "message");
        out->shape = j.value("shape", false);
        return out;
    }
    /** The target, bound by name the first time after a load. */
    NodeId resolve(const Node& owner) const
    {
        if (id != kNoNode)
            return graph().node(id) ? id : kNoNode;
        if (name.empty())
            return kNoNode;
        for (const std::string& candidate : {owner.nameSpace().empty() ? name : owner.nameSpace() + ":" + name, name})
            if (const std::vector<NodeId> found = graph().findAll(candidate); found.size() == 1)
                return id = found.front();
        return kNoNode;
    }
};

namespace
{
namespace plugs
{
constexpr const char* kMetaName = "mayaData";
constexpr const char* kOwnerName = "mayaOwner";
constexpr const char* kShapePrefix = "shape_";

enum Side
{
    OnDag = 1,
    OnTransform = 2,
    OnShape = 4,
    OnAny = 8,
    OnCurve = 16,
    OnSet = 32,
    OnMaterial = 64,
    OnAnimCurve = 128,
    OnSkin = 256,
};

struct ExtraRow
{
    const char* name;
    const char* shortName;
    const char* type;
    int side;
    json def;
    bool drawn = false; // changes how Maya draws the node, which Lila doesn't follow
    const char* enums = "";
};

const std::vector<ExtraRow>& extras()
{
    static const std::vector<ExtraRow> rows = {
        {"overrideEnabled", "ove", "bool", OnDag, false},
        {"overrideDisplayType", "ovdt", "enum", OnDag, 0, false, "Normal:Template:Reference"},
        {"overrideLevelOfDetail", "ovlod", "enum", OnDag, 0, false, "Full:Bounding Box"},
        {"overrideShading", "ovs", "bool", OnDag, true, true},
        {"overrideTexturing", "ovt", "bool", OnDag, true, true},
        {"overridePlayback", "ovp", "bool", OnDag, true, true},
        {"overrideVisibility", "ovv", "bool", OnDag, true, true},
        {"overrideRGBColors", "ovrgbf", "bool", OnDag, false, true},
        {"overrideColor", "ovc", "byte", OnDag, 0, true},
        {"overrideColorRGB", "ovrgb", "float3", OnDag, json::array({0.0, 0.0, 0.0}), true},
        {"overrideColorA", "ovca", "float", OnDag, 1.0, true},
        {"hideOnPlayback", "hpb", "bool", OnDag, false, true},
        {"lodVisibility", "lodv", "bool", OnDag, true, true},
        {"intermediateObject", "io", "bool", OnDag, false},
        {"template", "tmp", "bool", OnShape, false},
        {"ghosting", "gh", "bool", OnDag, false, true},
        {"useObjectColor", "uoc", "enum", OnDag, 0, true, "Off:Index Color:RGB Color"},
        {"objectColor", "oc", "short", OnDag, 0, true},
        {"objectColorRGB", "obcc", "float3", OnDag, json::array({0.0, 0.0, 0.0}), true},
        {"wireColorRGB", "wfcc", "float3", OnDag, json::array({0.0, 0.0, 0.0}), true},
        {"useOutlinerColor", "uocol", "bool", OnDag, false, true},
        {"outlinerColor", "oclr", "float3", OnDag, json::array({0.0, 0.0, 0.0}), true},
        {"hiddenInOutliner", "hio", "bool", OnDag, false, true},
        {"inheritsTransform", "it", "bool", OnTransform, true},
        {"displayHandle", "dh", "bool", OnTransform, false, true},
        {"displayLocalAxis", "dla", "bool", OnTransform, false, true},
        {"displayScalePivot", "dsp", "bool", OnTransform, false, true},
        {"displayRotatePivot", "drp", "bool", OnTransform, false, true},
        {"selectHandle", "hdl", "double3", OnTransform, json::array({0.0, 0.0, 0.0}), true},
        {"dynamics", "dy", "bool", OnTransform, false},
        {"showManipDefault", "smd", "enum", OnTransform, 0, true, "None:Translate:Rotate:Scale:Transform:Global Default:Smart:Specified"},
        {"rotateQuaternion", "rq", "bool", OnTransform, false},
        {"geometry", "g", "bool", OnTransform, false},
        {"minTransLimitEnable", "mtle", "bool3", OnTransform, json::array({0.0, 0.0, 0.0})},
        {"maxTransLimitEnable", "xtle", "bool3", OnTransform, json::array({0.0, 0.0, 0.0})},
        {"minTransLimit", "mtl", "double3", OnTransform, json::array({-1.0, -1.0, -1.0})},
        {"maxTransLimit", "xtl", "double3", OnTransform, json::array({1.0, 1.0, 1.0})},
        {"minRotLimitEnable", "mrle", "bool3", OnTransform, json::array({0.0, 0.0, 0.0})},
        {"maxRotLimitEnable", "xrle", "bool3", OnTransform, json::array({0.0, 0.0, 0.0})},
        {"minRotLimit", "mrl", "double3", OnTransform, json::array({-45.0, -45.0, -45.0})},
        {"maxRotLimit", "xrl", "double3", OnTransform, json::array({45.0, 45.0, 45.0})},
        {"minScaleLimitEnable", "msle", "bool3", OnTransform, json::array({0.0, 0.0, 0.0})},
        {"maxScaleLimitEnable", "xsle", "bool3", OnTransform, json::array({0.0, 0.0, 0.0})},
        {"minScaleLimit", "msl", "double3", OnTransform, json::array({-1.0, -1.0, -1.0})},
        {"maxScaleLimit", "xsl", "double3", OnTransform, json::array({1.0, 1.0, 1.0})},
        {"lineWidth", "lw", "float", OnCurve, -1.0, true},
        {"alwaysDrawOnTop", "adot", "bool", OnCurve, false, true},
        {"castsShadows", "csh", "bool", OnShape, true},
        {"receiveShadows", "rcsh", "bool", OnShape, true},
        {"motionBlur", "mb", "bool", OnShape, true, true},
        {"primaryVisibility", "vis", "bool", OnShape, true},
        {"smoothShading", "smo", "bool", OnShape, true, true},
        {"visibleInReflections", "vir", "bool", OnShape, true, true},
        {"visibleInRefractions", "vif", "bool", OnShape, true, true},
        {"doubleSided", "ds", "bool", OnShape, true, true},
        {"opposite", "op", "bool", OnShape, false, true},
        {"displaySmoothMesh", "dsm", "enum", OnShape, 0, true, "Off:Cage + Subdiv Mesh:Subdiv Mesh"},
        {"smoothLevel", "lev", "long", OnShape, 2, true},
        {"displayColors", "dcol", "bool", OnShape, false, true},
        {"displayBorders", "db", "bool", OnShape, false, true},
        {"isHistoricallyInteresting", "ihi", "byte", OnAny, 2},
        {"caching", "cch", "bool", OnAny, false},
        {"nodeState", "nds", "enum", OnAny, 0, false, "Normal:HasNoEffect:Blocking:Waiting-Normal:Waiting-HasNoEffect:Waiting-Blocking"},
        {"frozen", "fzn", "bool", OnAny, false},
        {"dropoffRate", "dr", "double", OnSkin, 4.0},
        {"maintainMaxInfluences", "mmi", "bool", OnSkin, false},
        {"bindMethod", "bm", "enum", OnSkin, 1, false, "Closest Distance:Closest In Hierarchy:Heat Map:Geodesic Voxel"},
        {"useComponents", "uc", "bool", OnSkin, false},
        {"deformUserNormals", "dun", "bool", OnSkin, true},
        {"weightDistribution", "wd", "enum", OnSkin, 0, false, "Distance:Neighbors"},
        {"heatmapFalloff", "hmf", "double", OnSkin, 0.68},
        {"useCurveColor", "ucc", "bool", OnAnimCurve, false, true},
        {"curveColor", "cc", "float3", OnAnimCurve, json::array({0.0, 0.0, 0.0}), true},
        {"diffuse", "dc", "float", OnMaterial, 0.8, true},
        {"transparency", "it", "float3", OnMaterial, json::array({0.0, 0.0, 0.0}), true},
        {"ambientColor", "ambc", "float3", OnMaterial, json::array({0.0, 0.0, 0.0}), true},
        {"specularColor", "sc", "float3", OnMaterial, json::array({0.5, 0.5, 0.5}), true},
        {"eccentricity", "ec", "float", OnMaterial, 0.3, true},
        {"specularRollOff", "sro", "float", OnMaterial, 0.7, true},
        {"reflectivity", "rfl", "float", OnMaterial, 0.5, true},
    };
    return rows;
}

/** Maya names of Lila attrs whose names differ, per Lila type ("" for every DAG shape). */
struct RenameRow
{
    const char* lilaType;
    const char* lila;
    const char* maya;
    const char* shortName;
    bool multi;
    /** The Maya compound it is a child of, if any. */
    const char* parent = "";
};

const std::vector<RenameRow>& renames()
{
    static const std::vector<RenameRow> rows = {
        {"transform", "parentMatrix", "parentMatrix", "pm", true},
        {"transform", "worldMatrix", "worldMatrix", "wm", true},
        {"mesh", "inMesh", "inMesh", "i", false},
        {"mesh", "outMesh", "outMesh", "o", false},
        {"curve", "create", "create", "cr", false},
        {"curve", "local", "local", "l", false},
        {"curve", "worldSpace", "worldSpace", "ws", true},
        {"material", "baseColor", "color", "c", false},
        {"material", "emissiveColor", "incandescence", "ic", false},
        {"morph", "inMesh", "input.inputGeometry", "ig", false},
        {"morph", "outMesh", "outputGeometry", "og", true},
        {"skinCluster", "outMesh", "outputGeometry", "og", true},
        {"locator", "localScale", "localScale", "los", false},
        // Lila's own weight store, out of the way of Maya's weightList[v].weights.
        {"skinCluster", "weights", "lila_weights", "lila_weights", false},
        {"angleBetween", "a", "vector1", "v1", false},
        {"angleBetween", "b", "vector2", "v2", false},
        {"angleBetween", "result", "angle", "angle", false, "axisAngle"},
        // Maya's primitive nodes, named as Lila's Maya importer reads them.
        {"polyCube", "width", "width", "w", false},
        {"polyCube", "height", "height", "h", false},
        {"polyCube", "depth", "depth", "d", false},
        {"polyCube", "subdivisionsX", "subdivisionsWidth", "sw", false},
        {"polyCube", "subdivisionsY", "subdivisionsHeight", "sh", false},
        {"polyCube", "subdivisionsZ", "subdivisionsDepth", "sd", false},
        {"polyPlane", "width", "width", "w", false},
        {"polyPlane", "depth", "height", "h", false},
        {"polyPlane", "subdivisionsX", "subdivisionsWidth", "sw", false},
        {"polyPlane", "subdivisionsZ", "subdivisionsHeight", "sh", false},
        {"polySphere", "radius", "radius", "r", false},
        {"polySphere", "subdivisionsAxis", "subdivisionsAxis", "sa", false},
        {"polySphere", "subdivisionsHeight", "subdivisionsHeight", "sh", false},
        {"polyCylinder", "radius", "radius", "r", false},
        {"polyCylinder", "subdivisionsAxis", "subdivisionsAxis", "sa", false},
        {"polyCylinder", "subdivisionsHeight", "subdivisionsHeight", "sh", false},
        {"polyCone", "radius", "radius", "r", false},
        {"polyCone", "subdivisionsAxis", "subdivisionsAxis", "sa", false},
        {"polyCone", "subdivisionsHeight", "subdivisionsHeight", "sh", false},
        {"polyTorus", "radius", "radius", "r", false},
        {"polyTorus", "subdivisionsAxis", "subdivisionsAxis", "sa", false},
        {"polyTorus", "subdivisionsHeight", "subdivisionsHeight", "sh", false},
        {"polyPipe", "radius", "radius", "r", false},
        {"polyPipe", "subdivisionsAxis", "subdivisionsAxis", "sa", false},
        {"polyPipe", "subdivisionsHeight", "subdivisionsHeight", "sh", false},
        {"polyCylinder", "height", "height", "h", false},
        {"polyCone", "height", "height", "h", false},
        {"polyPipe", "height", "height", "h", false},
        {"polyCylinder", "subdivisionsCaps", "subdivisionsCaps", "sc", false},
        {"polyCone", "subdivisionsCap", "subdivisionsCap", "sc", false},
        {"polyTorus", "sectionRadius", "sectionRadius", "sr", false},
        {"polyPipe", "thickness", "thickness", "t", false},
    };
    return rows;
}

const std::vector<std::string>& lilaOnly()
{
    static const std::vector<std::string> names = {"pivotOrient", "displayLayer", "rotationInterpolation", "space", "spaceFrames", "linkId",
                                                   kMetaName, kOwnerName, "drawOffset"};
    return names;
}

std::string mayaType(const AttrDef& d, const std::string& name)
{
    switch (d.type)
    {
    case PlugType::Bool: return "bool";
    case PlugType::Int: return "long";
    case PlugType::Float: return "double";
    case PlugType::Vec3: return d.flags & scene::AttrColor ? "float3" : "double3";
    case PlugType::Matrix: return "matrix";
    case PlugType::String: return "string";
    case PlugType::Enum: return "enum";
    case PlugType::Mesh: return "mesh";
    case PlugType::Data: return name == "create" || name == "local" || name == "worldSpace" ? "nurbsCurve" : "TdataCompound";
    }
    return "double";
}

std::string componentType(const AttrDef& d)
{
    static const std::vector<std::string> linear = {"translate", "rotatePivot", "scalePivot", "rotatePivotTranslate", "scalePivotTranslate"};
    static const std::vector<std::string> angle = {"rotate", "rotateAxis", "jointOrient", "preferredAngle", "inRotate1", "inRotate2", "outRotate",
                                                   "inputRotate", "outputRotate", "constraintRotate"};
    if (std::ranges::find(linear, d.name) != linear.end())
        return "doubleLinear";
    if (std::ranges::find(angle, d.name) != angle.end())
        return "doubleAngle";
    return d.flags & scene::AttrColor ? "float" : "double";
}

const RenameRow* renameOf(const Node& n, const AttrDef& d)
{
    for (const RenameRow& r : renames())
        if (d.name == r.lila && n.type().isA(r.lilaType))
            return &r;
    return nullptr;
}

/** A Lila enum that Maya numbers differently or has fewer values of: Maya's number for each of Lila's values (the rest Maya lacks),
    and Maya's names by its numbers, or how many values Maya has when the names aren't given. */
struct RenumberRow
{
    const char* lilaType;
    const char* lila;
    const char* shortName;
    std::vector<int> maya;
    std::vector<std::string> names;
    int mayaValues = 0;
};

const std::vector<RenumberRow>& renumbered()
{
    static const std::vector<std::string> infinity = {"constant", "linear", "", "cycle", "cycleRelative", "oscillate"};
    static const std::vector<RenumberRow> rows = {
        {"animCurve", "preInfinity", "pre", {0, 1, 3, 4, 5}, infinity},
        {"animCurve", "postInfinity", "pst", {0, 1, 3, 4, 5}, infinity},
        {"skinCluster", "skinningMethod", "", {0, 1}, {}, 3},
    };
    return rows;
}

const RenumberRow* renumberedOf(const Node& n, std::string_view lilaName)
{
    for (const RenumberRow& r : renumbered())
        if (lilaName == r.lila && n.type().isA(r.lilaType))
            return &r;
    return nullptr;
}

void shown(AttrInfo& a, NodeId id, const std::string& key)
{
    const json& m = meta(id);
    auto it = m.find("shown");
    if (it == m.end())
        return;
    auto f = it->find(key);
    if (f == it->end())
        return;
    // Two flags, as Maya keeps them: 2 keyable, 1 shown in the Channel Box. A keyable one is shown either way.
    const int state = f->get<int>();
    a.keyable = state & 2;
    a.channelBox = state & 1;
}

std::array<std::string, 3> suffixes(const std::string& name, const std::string& type)
{
    const bool rgb = type == "float3" || name.ends_with("Color") || name.ends_with("RGB");
    if (name.ends_with("RGB"))
    {
        const std::string stem = name.substr(0, name.size() - 3);
        return {stem + "R", stem + "G", stem + "B"};
    }
    if (rgb)
        return {name + "R", name + "G", name + "B"};
    return {name + "X", name + "Y", name + "Z"};
}

/** A Lila attr and its components as Maya attributes. */
void addLila(std::vector<AttrInfo>& out, const Obj& o, const Node& n, int index)
{
    const AttrDef& d = n.type().attrs[size_t(index)];
    const bool user = d.flags & scene::AttrUser;
    std::string name = d.name;
    if (user && name.starts_with(kShapePrefix))
        name = name.substr(std::string_view(kShapePrefix).size());
    if (user && name.starts_with("maya_"))
        name = name.substr(5);
    const json& attrs = meta(o.id).value("attrs", json::object());
    const json info = user && attrs.contains(d.name) ? attrs[d.name] : json::object();

    AttrInfo a;
    a.name = name;
    a.shortName = info.value("sn", d.shortName.empty() ? name : d.shortName);
    a.attr = index;
    a.user = user;
    a.multi = d.flags & scene::AttrArray;
    a.type = info.value("at", mayaType(d, name));
    a.parent = info.value("parent", "");
    if (const RenameRow* r = renameOf(n, d))
    {
        a.name = r->maya;
        a.shortName = r->shortName;
        a.multi = a.multi || r->multi;
        if (*r->parent)
            a.parent = r->parent;
    }
    if (info.contains("links"))
        a.kind = AttrKind::Link;
    a.keyable = d.flags & scene::AttrKeyable;
    a.channelBox = d.flags & scene::AttrChannelBox;
    a.hidden = (d.flags & scene::AttrHidden) && !user;
    a.hidden = a.hidden || info.value("hidden", false);
    a.writable = d.flags & scene::AttrInput;
    a.readable = info.value("readable", true);
    a.enumNames = d.enumNames;
    if (const RenumberRow* r = renumberedOf(n, d.name))
    {
        if (*r->shortName)
            a.shortName = r->shortName;
        if (!r->names.empty())
            a.enumNames = r->names;
    }
    if (!user && std::ranges::find(lilaOnly(), d.name) != lilaOnly().end())
    {
        a.hidden = true;
        a.name = a.shortName = "lila_" + d.name;
    }
    // Bookkeeping flags of Lila's own attrs aren't compounds scripts can walk.
    const size_t dot = a.name.find('.');
    if (dot != std::string::npos)
        a.parent = a.name.substr(0, dot);
    const AttrInfo whole = a;
    if (d.type == PlugType::Vec3 && !a.multi)
        a.channelBox = false;
    shown(a, o.id, a.name);
    if (d.type == PlugType::Vec3)
    {
        a.keyable = false;
        const std::array<std::string, 3> fallback = suffixes(a.name, a.type);
        for (int c = 0; c < 3; ++c)
            a.children.push_back(d.childNames[size_t(c)].empty() || whole.name != name ? fallback[size_t(c)] : d.childNames[size_t(c)]);
        if (user && name != d.name)
            for (std::string& c : a.children)
                if (c.starts_with(kShapePrefix))
                    c = c.substr(std::string_view(kShapePrefix).size());
    }
    out.push_back(a);
    if (d.type != PlugType::Vec3)
        return;
    for (int c = 0; c < 3; ++c)
    {
        AttrInfo k = whole;
        k.name = a.children[size_t(c)];
        k.parent = a.name;
        k.comp = c;
        k.type = a.type == "bool3" ? "bool" : info.value("ct", componentType(d));
        const std::string childShort = d.childShort[size_t(c)];
        k.shortName = !childShort.empty() && whole.name == name ? childShort : a.shortName + (a.type == "float3" ? "rgb" : "xyz")[c];
        if (info.contains("cs"))
            k.shortName = info["cs"][size_t(c)].get<std::string>();
        shown(k, o.id, k.name);
        out.push_back(std::move(k));
    }
}

int sideOf(const Obj& o, const Node& n)
{
    int side = OnAny;
    if (n.type().dag)
        side |= OnDag | (o.shape ? OnShape : OnTransform);
    if (o.shape && n.type().isA("curve"))
        side |= OnCurve;
    if (n.type().name == "material" || n.type().registered().name == "material")
        side |= OnMaterial;
    if (n.type().isA("animCurve"))
        side |= OnAnimCurve;
    if (n.type().registered().name == "skinCluster")
        side |= OnSkin;
    return side;
}

std::string extraAttrName(const Obj& o, const Node& n, const std::string& name)
{
    return o.shape && !isShapeOnly(n) ? kShapePrefix + name : name;
}

/** A follicle shape's plugs, held by its surfacePin. */
void addFollicle(std::vector<AttrInfo>& out, const Obj& o)
{
    if (!o.shape || meta(o.id).value("type", "") != "follicle")
        return;
    const NodeId pin = folliclePin(o.id);
    if (pin == kNoNode)
        return;
    const scene::NodeType& t = graph().node(pin)->type();
    const auto make = [&](std::string name, std::string shortName, std::string type, const char* lilaName, bool writable) {
        AttrInfo a;
        a.name = std::move(name);
        a.shortName = std::move(shortName);
        a.type = std::move(type);
        a.attr = t.attrIndex(lilaName);
        a.holder = pin;
        a.writable = writable;
        return a;
    };
    out.push_back(make("inputMesh", "inm", "mesh", "inMesh", true));
    out.push_back(make("inputWorldMatrix", "iwm", "matrix", "meshMatrix", true));
    for (const auto& [name, shortName, lilaName] : {std::tuple{"parameterU", "pu", "u"}, std::tuple{"parameterV", "pv", "v"}})
    {
        out.push_back(make(name, shortName, "double", lilaName, true));
        out.back().keyable = true;
    }
    for (const auto& [name, shortName, part] : {std::tuple{"outTranslate", "ot", "doubleLinear"}, std::tuple{"outRotate", "or", "doubleAngle"}})
    {
        AttrInfo whole = make(name, shortName, "double3", name, false);
        for (int c = 0; c < 3; ++c)
            whole.children.push_back(std::string(name) + "XYZ"[c]);
        for (int c = 0; c < 3; ++c)
        {
            AttrInfo k = make(whole.children[size_t(c)], std::string(shortName) + "xyz"[c], part, name, false);
            k.parent = name;
            k.comp = c;
            out.push_back(std::move(k));
        }
        out.push_back(std::move(whole));
    }
}

void addDerived(std::vector<AttrInfo>& out, const Obj& o, const Node& n)
{
    const auto add = [&](const char* name, const char* shortName, const char* type, bool multi = false) {
        AttrInfo a;
        a.name = name;
        a.shortName = shortName;
        a.type = type;
        a.kind = AttrKind::Derived;
        a.multi = multi;
        a.writable = false;
        out.push_back(std::move(a));
    };
    const auto vec = [&](const char* name, const char* shortName, std::array<const char*, 3> kids, std::array<const char*, 3> shorts,
                         const char* parent = "") {
        AttrInfo a;
        a.name = name;
        a.shortName = shortName;
        a.type = "double3";
        a.kind = AttrKind::Derived;
        a.writable = false;
        a.parent = parent;
        a.children = {kids[0], kids[1], kids[2]};
        out.push_back(a);
        for (int c = 0; c < 3; ++c)
        {
            AttrInfo k = a;
            k.children.clear();
            k.name = kids[size_t(c)];
            k.shortName = shorts[size_t(c)];
            k.type = "double";
            k.parent = name;
            k.comp = c;
            out.push_back(std::move(k));
        }
    };
    if (n.type().dag)
    {
        if (o.shape)
        {
            add("worldMatrix", "wm", "matrix", true);
            add("matrix", "m", "matrix");
            add("parentMatrix", "pm", "matrix", true);
            AttrInfo v;
            v.name = "visibility";
            v.shortName = "v";
            v.type = "bool";
            v.kind = AttrKind::Derived;
            v.keyable = true;
            out.push_back(v);
            if (n.type().isA("locator") && !n.type().isA("camera") && !n.type().isA("light"))
                vec("worldPosition", "wp", {"worldPositionX", "worldPositionY", "worldPositionZ"}, {"wpx", "wpy", "wpz"});
            if (n.type().isA("mesh"))
                add("worldMesh", "w", "mesh", true);
            if (n.type().isA("mesh"))
                add("instObjGroups", "iog", "TdataCompound", true);
            if (n.type().isA("lattice"))
                for (const char* axis : {"s", "t", "u"})
                {
                    add(std::format("{}Divisions", axis).c_str(), std::format("{}d", axis).c_str(), "short");
                    out.back().writable = true;
                }
            if (n.type().isA("curve"))
            {
                add("cached", "cc", "nurbsCurve");
                add("degree", "d", "long");
                add("spans", "s", "long");
                add("form", "f", "enum");
                add("minValue", "min", "double");
                add("maxValue", "max", "double");
            }
        }
        add("worldInverseMatrix", "wim", "matrix", true);
        add("inverseMatrix", "im", "matrix");
        add("parentInverseMatrix", "pim", "matrix", true);
        AttrInfo bb;
        bb.name = "boundingBox";
        bb.shortName = "bb";
        bb.type = "TdataCompound";
        bb.kind = AttrKind::Compound;
        bb.writable = false;
        bb.children = {"boundingBoxMin", "boundingBoxMax", "boundingBoxSize"};
        out.push_back(bb);
        vec("boundingBoxMin", "bbmn", {"boundingBoxMinX", "boundingBoxMinY", "boundingBoxMinZ"}, {"bbnx", "bbny", "bbnz"}, "boundingBox");
        vec("boundingBoxMax", "bbmx", {"boundingBoxMaxX", "boundingBoxMaxY", "boundingBoxMaxZ"}, {"bbxx", "bbxy", "bbxz"}, "boundingBox");
        vec("boundingBoxSize", "bbsi", {"boundingBoxSizeX", "boundingBoxSizeY", "boundingBoxSizeZ"}, {"bbsx", "bbsy", "bbsz"}, "boundingBox");
        vec("center", "c", {"boundingBoxCenterX", "boundingBoxCenterY", "boundingBoxCenterZ"}, {"bcx", "bcy", "bcz"});
        if (!o.shape)
        {
            vec("shear", "sh", {"shearXY", "shearXZ", "shearYZ"}, {"shxy", "shxz", "shyz"});
            // Maya's shear is writable. Lila's transforms have none, so only zero can be set.
            for (auto it = out.end() - 4; it != out.end(); ++it)
                it->writable = true;
        }
    }
    // Maya's angleBetween gives the axis with the angle, as one compound.
    if (n.type().registered().name == "angleBetween")
    {
        AttrInfo aa;
        aa.name = aa.shortName = "axisAngle";
        aa.type = "TdataCompound";
        aa.kind = AttrKind::Compound;
        aa.writable = false;
        aa.children = {"axis", "angle"};
        out.push_back(aa);
        vec("axis", "axis", {"axisX", "axisY", "axisZ"}, {"axisX", "axisY", "axisZ"}, "axisAngle");
    }
    // A deformer's weight map, as Maya's weightList[geometry].weights[point]; Lila's deformers each have one geometry. A
    // skinCluster's is weightList[vertex].weights[influence].
    if (scene::deformers::isDeformer(n) || n.type().registered().name == "skinCluster")
    {
        AttrInfo list;
        list.name = "weightList";
        list.shortName = "wl";
        list.type = "TdataCompound";
        list.kind = AttrKind::Compound;
        list.multi = true;
        list.children = {"weights"};
        out.push_back(list);
        AttrInfo w;
        w.name = "weights";
        w.shortName = "w";
        w.type = "float";
        w.kind = AttrKind::Derived;
        w.multi = true;
        w.parent = "weightList";
        out.push_back(w);
    }
    // Lila's cluster deforms by the handle's world matrix, which is Maya's relative off; only that can be set.
    if (n.type().registered().name == "softMod" && typeOf(o) == "cluster")
    {
        add("relative", "rel", "bool");
        out.back().writable = true;
    }
    if (n.type().registered().name == "curveInfo")
    {
        add("knots", "kn", "double", true);
        add("controlPoints", "cp", "double3", true);
    }
    if (n.type().registered().name == "material" || typeOf(o) == "file")
        vec("outColor", "oc", {"outColorR", "outColorG", "outColorB"}, {"ocr", "ocg", "ocb"});
    if (typeOf(o) == "file")
        add("outAlpha", "oa", "float");
}

/** Everything about a node's attributes that doesn't change with values, kept until its attrs or meta do. */
struct TableKey
{
    const scene::NodeType* type = nullptr;
    size_t attrs = 0;
    std::string metaText;
    std::string mayaType;
    bool operator==(const TableKey&) const = default;
};

struct Table
{
    TableKey key;
    std::vector<AttrInfo> attrs;
    std::map<std::string, size_t, std::less<>> byName;
};

Table& cachedTable(const Obj& o)
{
    static std::map<Obj, Table> tables;
    if (tables.size() > 200000)
        tables.clear();
    return tables[o];
}

const Table& tableOf(const Obj& o)
{
    Table& t = cachedTable(o);
    TableKey key;
    const Node* n = o.builtin >= 0 ? nullptr : graph().node(o.id);
    if (n)
    {
        key.type = &n->type();
        key.attrs = n->type().attrs.size();
        if (n->type().userOf)
            key.metaText = meta(o.id).dump();
    }
    key.mayaType = n ? typeOf(o) : "builtin";
    const bool morph = n && n->type().registered().name == "morph";
    if (morph)
        for (NodeId target : scene::morphs::targetNodes(graph(), o.id))
        {
            const Node* tn = graph().node(target);
            key.metaText += std::format("|{}:{}", target, tn->as<std::string>(tn->type().attrIndex("morphName")));
        }
    if (t.key == key && !t.attrs.empty())
        return t;
    t = {};
    t.key = std::move(key);
    std::vector<AttrInfo>& out = t.attrs;

    AttrInfo message;
    message.name = "message";
    message.shortName = "msg";
    message.type = "message";
    message.kind = AttrKind::Message;
    message.writable = false;
    out.push_back(message);
    if (n)
    {
        const bool split = n->type().dag && (o.shape || bearsShape(*n));
        for (int i = 0; i < int(n->type().attrs.size()); ++i)
        {
            const AttrDef& d = n->type().attrs[size_t(i)];
            if (d.name == kMetaName || d.name == kOwnerName)
                continue;
            bool mine = true;
            if (split && !(d.flags & scene::AttrUser))
                mine = (i >= Transform::kCount) == o.shape;
            else if (split && !isShapeOnly(*n))
                mine = d.name.starts_with(kShapePrefix) == o.shape;
            // A shape-only node's visibility is its own plug; the rest of its transform is not the shape's.
            if (isShapeOnly(*n) && i == Transform::kVisibility)
                mine = true;
            if (mine)
                addLila(out, o, *n, i);
        }
        const int side = sideOf(o, *n);
        for (const ExtraRow& r : extras())
        {
            if (!(r.side & side))
                continue;
            AttrInfo a;
            a.name = r.name;
            a.shortName = r.shortName;
            a.type = r.type;
            a.kind = AttrKind::Extra;
            a.def = r.def;
            const std::string enums = r.enums;
            for (size_t s = 0; !enums.empty() && s <= enums.size();)
            {
                const size_t e = std::min(enums.find(':', s), enums.size());
                a.enumNames.push_back(enums.substr(s, e - s));
                s = e + 1;
            }
            const int made = n->type().attrIndex(extraAttrName(o, *n, a.name));
            std::erase_if(out, [&](const AttrInfo& x) { return x.attr >= 0 && x.attr == made; });
            a.attr = made;
            const std::string base = a.name;
            if (a.def.is_array())
                for (const std::string& c : suffixes(base, a.type))
                    a.children.push_back(c);
            shown(a, o.id, a.name);
            out.push_back(a);
            for (size_t c = 0; c < a.children.size(); ++c)
            {
                AttrInfo k = a;
                k.children.clear();
                k.name = a.children[c];
                k.parent = base;
                k.comp = int(c);
                k.type = a.type == "bool3" ? "bool" : a.type == "float3" ? "float" : "double";
                k.shortName = a.shortName + (a.type == "float3" ? "rgb" : "xyz")[c];
                k.def = a.def[c];
                out.push_back(std::move(k));
            }
        }
        if (morph)
        {
            AttrInfo weights;
            weights.name = "weight";
            weights.shortName = "w";
            weights.type = "TdataCompound";
            weights.kind = AttrKind::Compound;
            weights.multi = true;
            for (NodeId target : scene::morphs::targetNodes(graph(), o.id))
            {
                const Node* tn = graph().node(target);
                AttrInfo a;
                a.name = a.shortName = tn->as<std::string>(tn->type().attrIndex("morphName"));
                a.type = "float";
                a.parent = "weight";
                a.attr = tn->type().attrIndex("weight");
                a.holder = target;
                a.keyable = true;
                weights.children.push_back(a.name);
                out.push_back(std::move(a));
            }
            out.push_back(std::move(weights));
        }
        if (n->type().registered().name == "skinCluster")
            for (const auto& [name, shortName, type, attr] :
                 {std::tuple{"matrix", "ma", "matrix", int(scene::SkinInfluenceNode::kMatrix)},
                  std::tuple{"bindPreMatrix", "pm", "matrix", int(scene::SkinInfluenceNode::kBindPreMatrix)},
                  std::tuple{"lockWeights", "lw", "bool", int(scene::SkinInfluenceNode::kLockWeights)}})
            {
                AttrInfo a;
                a.name = name;
                a.shortName = shortName;
                a.type = type;
                a.kind = AttrKind::Derived;
                a.multi = true;
                a.influenceAttr = attr;
                out.push_back(std::move(a));
            }
        addDerived(out, o, *n);
        addFollicle(out, o);
        // Added compounds exist only by name; their children are attributes of their own.
        const json& attrs = meta(o.id).value("attrs", json::object());
        for (const auto& [name, info] : attrs.items())
        {
            if (!info.value("compound", false))
                continue;
            AttrInfo a;
            a.name = name.starts_with(kShapePrefix) ? name.substr(std::string_view(kShapePrefix).size()) : name;
            a.shortName = info.value("sn", a.name);
            a.type = info.value("at", "TdataCompound");
            a.parent = info.value("parent", "");
            a.kind = AttrKind::Compound;
            a.multi = info.value("multi", false);
            a.user = true;
            for (const json& c : info.value("children", json::array()))
                a.children.push_back(c.get<std::string>());
            out.push_back(std::move(a));
        }
        // Lila's grouped arrays (targets[n].matrix) are Maya multi compounds.
        for (int i = 0; i < int(n->type().attrs.size()); ++i)
        {
            const std::string& full = n->type().attrs[size_t(i)].name;
            const size_t dot = full.find('.');
            if (dot == std::string::npos)
                continue;
            const std::string group = full.substr(0, dot);
            if (std::ranges::any_of(out, [&](const AttrInfo& a) { return a.name == group; }))
                continue;
            AttrInfo a;
            a.name = a.shortName = group;
            a.type = "TdataCompound";
            a.kind = AttrKind::Compound;
            a.multi = true;
            a.user = n->type().attrs[size_t(i)].flags & scene::AttrUser;
            for (int c : n->type().groupChildren(group))
                a.children.push_back(n->type().attrs[size_t(c)].name);
            out.push_back(std::move(a));
        }
    }
    else
    {
        const auto add = [&](const char* name, const char* shortName, const char* type) {
            AttrInfo a;
            a.name = name;
            a.shortName = shortName;
            a.type = type;
            a.kind = AttrKind::Derived;
            out.push_back(std::move(a));
        };
        const std::string b = builtins()[size_t(o.builtin)].name;
        if (b == "time1")
        {
            add("outTime", "o", "time");
            add("unwarpedTime", "uwt", "time");
        }
        else if (b == "defaultResolution")
        {
            add("width", "w", "long");
            add("height", "h", "long");
            add("deviceAspectRatio", "dar", "float");
            add("pixelAspect", "pa", "float");
        }
        else if (b == "defaultRenderGlobals")
        {
            add("startFrame", "fs", "time");
            add("endFrame", "ef", "time");
            add("currentRenderer", "ren", "string");
        }
        else if (defaultCamera(b))
        {
            const size_t first = out.size();
            if (b.ends_with("Shape"))
            {
                add("focalLength", "fl", "double");
                add("centerOfInterest", "coi", "doubleLinear");
                add("orthographic", "o", "bool");
            }
            else
                for (const auto& [name, shortName, part] : {std::tuple{"translate", "t", "doubleLinear"}, std::tuple{"rotate", "r", "doubleAngle"},
                                                            std::tuple{"scale", "s", "double"}})
                {
                    AttrInfo whole;
                    whole.name = name;
                    whole.shortName = shortName;
                    whole.type = "double3";
                    whole.kind = AttrKind::Derived;
                    whole.writable = std::string_view(name) != "scale";
                    for (int c = 0; c < 3; ++c)
                    {
                        AttrInfo k = whole;
                        k.children.clear();
                        k.name = std::string(name) + "XYZ"[c];
                        k.shortName = std::string(shortName) + "xyz"[c];
                        k.type = part;
                        k.parent = name;
                        k.comp = c;
                        whole.children.push_back(k.name);
                        out.push_back(std::move(k));
                    }
                    out.push_back(std::move(whole));
                }
            add("worldMatrix", "wm", "matrix");
            out.back().multi = true;
            add("matrix", "m", "matrix");
            // The view's position, aim and distance; the rest of a camera is Lila's view's own.
            for (size_t i = first; i < out.size(); ++i)
                out[i].writable = out[i].name == "centerOfInterest" || out[i].name.starts_with("translate") || out[i].name.starts_with("rotate");
        }
    }
    // Four scalars <base>X, Y, Z and W (a quaternion, a matrix row) are one compound, as Maya has them.
    for (size_t i = 0, count = out.size(); i < count; ++i)
    {
        const std::string& name = out[i].name;
        if (name.size() < 2 || !name.ends_with('W') || out[i].kind != AttrKind::Lila || out[i].comp >= 0 || !out[i].parent.empty() || out[i].multi)
            continue;
        const std::string base = name.substr(0, name.size() - 1);
        std::vector<size_t> parts;
        for (const char* c : {"X", "Y", "Z", "W"})
            for (size_t k = 0; k < count; ++k)
                if (out[k].name == base + c && out[k].kind == AttrKind::Lila && out[k].comp < 0 && out[k].parent.empty() && !out[k].multi)
                    parts.push_back(k);
        if (parts.size() != 4 || std::ranges::any_of(out, [&](const AttrInfo& a) { return a.name == base; }))
            continue;
        AttrInfo c;
        c.name = base;
        c.shortName = out[parts[0]].shortName.substr(0, out[parts[0]].shortName.size() - 1);
        c.type = "TdataCompound";
        c.kind = AttrKind::Compound;
        c.writable = out[parts[0]].writable;
        for (size_t k : parts)
        {
            c.children.push_back(out[k].name);
            out[k].parent = base;
        }
        out.push_back(std::move(c));
    }
    // A multi compound's children answer to their own names too.
    for (size_t i = out.size(); i-- > 0;)
        if (const size_t dot = out[i].name.find('.'); dot != std::string::npos)
            t.byName[out[i].name.substr(dot + 1)] = i;
    for (size_t i = out.size(); i-- > 0;)
        t.byName[out[i].shortName] = i;
    for (size_t i = out.size(); i-- > 0;)
        t.byName[out[i].name] = i;
    return t;
}

const AttrInfo* infoOf(const Obj& o, std::string_view name)
{
    const Table& t = tableOf(o);
    auto it = t.byName.find(name);
    if (it == t.byName.end() && name.starts_with("lila_"))
        return nullptr;
    return it == t.byName.end() ? nullptr : &t.attrs[it->second];
}

glm::dmat4 worldOf(NodeId id)
{
    return id == kNoNode ? glm::dmat4(1.0) : std::get<glm::dmat4>(graph().value({id, Transform::kWorldMatrix}));
}

json matrixJson(const glm::dmat4& m)
{
    json out = json::array();
    for (int c = 0; c < 4; ++c)
        for (int r = 0; r < 4; ++r)
            out.push_back(m[c][r]);
    return out;
}

json vecJson(const glm::dvec3& v)
{
    return json::array({v.x, v.y, v.z});
}

/** World (or local) bounds of a node's geometry and, for a transform, everything under it. */
void growBounds(NodeId id, const glm::dmat4& into, bool children, glm::dvec3& lo, glm::dvec3& hi)
{
    const Node* n = graph().node(id);
    if (!n->type().dag)
        return;
    const glm::dmat4 m = into * worldOf(id);
    const auto grow = [&](const glm::dvec3& p) {
        const glm::dvec3 w = glm::dvec3(m * glm::dvec4(p, 1.0));
        lo = glm::min(lo, w);
        hi = glm::max(hi, w);
    };
    if (n->type().isA("mesh"))
    {
        if (const scene::MeshPtr& mesh = std::get<scene::MeshPtr>(graph().value({id, scene::MeshNode::kOutMesh})))
            for (geo::Index i = 0; i < mesh->pointCapacity(); ++i)
                if (mesh->pointValid(i))
                    grow(mesh->position(i));
    }
    else if (n->type().isA("curve"))
    {
        for (const curve::Spline& s : curve::shapeSplines(graph(), id))
            for (const glm::dvec3& p : s.points)
                grow(p);
    }
    else if (n->type().isA("locator"))
        for (int i = 0; i < 3; ++i)
            for (double s : {-1.0, 1.0})
            {
                glm::dvec3 p(0.0);
                p[i] = s;
                grow(p);
            }
    if (children)
        for (NodeId c : graph().children(id))
            growBounds(c, into, true, lo, hi);
}

glm::dvec3 bounds(const Plug& p, int which)
{
    graph().evaluate();
    glm::dvec3 lo(std::numeric_limits<double>::max()), hi(-std::numeric_limits<double>::max());
    // A transform's box is in its parent's space, a shape's in its own.
    const NodeId parent = graph().parent(p.obj.id);
    const glm::dmat4 into = glm::inverse(worldOf(p.obj.shape ? p.obj.id : parent));
    growBounds(p.obj.id, into, !p.obj.shape, lo, hi);
    if (lo.x > hi.x)
        lo = hi = glm::dvec3(0.0);
    return which == 0 ? lo : which == 1 ? hi : which == 2 ? hi - lo : (lo + hi) * 0.5;
}

json curveInfo(const Plug& p)
{
    const curve::Splines& splines = curve::shapeSplines(graph(), p.obj.id);
    const curve::Spline s = splines.empty() ? curve::Spline() : splines.front();
    const int degree = s.kind == curve::Kind::Nurbs ? s.degree : s.kind == curve::Kind::Bezier ? 3 : 1;
    const int spans = curve::spanCount(s);
    if (p.info.name == "degree")
        return degree;
    if (p.info.name == "spans")
        return spans;
    if (p.info.name == "form")
        return s.closed ? 2 : 0;
    const std::vector<double>& k = s.knots;
    if (k.empty())
        return p.info.name == "minValue" ? 0.0 : double(spans);
    const size_t d = s.closed ? 0 : size_t(degree);
    return p.info.name == "minValue" ? k[d] : k[k.size() - 1 - d];
}

/** A curveInfo's knots or cvs, in Maya's layout, read off the curve feeding it. */
json curveArrays(const Plug& p)
{
    json out = json::array();
    const std::optional<PlugRef> src = graph().source({p.obj.id, graph().node(p.obj.id)->type().attrIndex("inputCurve")});
    if (!src)
        return out;
    const curve::Splines& all = curve::splinesOf(graph().value(*src));
    if (all.empty())
        return out;
    const curve::Spline& s = all.front();
    const int degree = s.kind == curve::Kind::Nurbs ? s.degree : 1;
    const size_t total = s.points.size() + (s.closed ? size_t(degree) : 0);
    if (p.info.name == "controlPoints")
        for (size_t i = 0; i < total; ++i)
            out.push_back(tuple(vecJson(s.points[i % s.points.size()])));
    else
        for (const double k : mayaKnots(s))
            out.push_back(k);
    return p.element >= 0 ? (size_t(p.element) < out.size() ? json(out[size_t(p.element)]) : json(0.0)) : out;
}

/** The nodes with a type of their own (helpers, Maya-made nodes, nodes with added attrs), found again after each edit. */
std::vector<NodeId> userTypedNodes()
{
    static uint64_t structure = 0, version = 0;
    static const Graph* of = nullptr;
    static std::vector<NodeId> cached;
    Graph& g = graph();
    if (&g != of || g.structure() != structure || g.editVersion() != version)
    {
        cached.clear();
        for (NodeId id : g.nodes())
            if (const Node* n = g.node(id); n && n->type().userOf)
                cached.push_back(id);
        of = &g;
        structure = g.structure();
        version = g.editVersion();
    }
    return cached;
}

bool skinObject(const Obj& o)
{
    return o.builtin < 0 && graph().node(o.id) && graph().node(o.id)->type().registered().name == "skinCluster";
}

bool isDeformerWeights(const Plug& p)
{
    return p.info.kind == AttrKind::Derived && p.info.name == "weights" && p.info.parent == "weightList" && !skinObject(p.obj);
}

bool skinWeightsPlug(const Plug& p)
{
    return p.info.kind == AttrKind::Derived && p.info.name == "weights" && p.info.parent == "weightList" && skinObject(p.obj);
}

/** How many points a skinCluster weights: its input mesh's. */
size_t skinPoints(NodeId id)
{
    const scene::MeshPtr in = scene::skin::inputMesh(graph(), id);
    return in ? in->pointCapacity() : 0;
}

/** One point's weights by influence index, read alone: loops over vertices stay cheap on large meshes. */
std::map<int, double> skinRow(const Plug& p)
{
    if (size_t(p.info.outer) >= skinPoints(p.obj.id))
        throw CommandError(std::format("No object matches name: {}", plugName(p)));
    const uint32_t point = uint32_t(p.info.outer);
    const scene::WeightTable t = scene::skin::rows(graph(), p.obj.id, std::span(&point, 1));
    std::map<int, double> row;
    for (const auto& [inf, w] : t.points[0])
        if (w != 0.0f)
            row[int(inf)] = double(w);
    return row;
}

std::vector<int> skinIndices(const Plug& p)
{
    std::vector<int> out;
    if (p.info.outer < 0)
    {
        for (size_t v = 0; v < skinPoints(p.obj.id); ++v)
            out.push_back(int(v));
        return out;
    }
    if (size_t(p.info.outer) < skinPoints(p.obj.id))
        for (const auto& [inf, w] : skinRow(p))
            out.push_back(inf);
    return out;
}

json skinWeights(const Plug& p)
{
    if (p.info.outer < 0)
        throw Unsupported(std::format("'{}' as a whole: name weightList[vertex].weights", plugName(p)));
    const std::map<int, double> row = skinRow(p);
    if (p.element >= 0)
        return row.contains(p.element) ? row.at(p.element) : 0.0;
    json values = json::array();
    for (const auto& [inf, w] : row)
        values.push_back(w);
    return json::array({tuple(std::move(values))});
}

void setSkinWeight(const Plug& p, const json& value)
{
    json v = value;
    while (v.is_array() && v.size() == 1)
        v = json(v[0]);
    if (p.info.outer < 0 || p.element < 0 || !v.is_number())
        throw Unsupported(std::format("setting '{}' other than one weight at a time", plugName(p)));
    const std::vector<scene::skin::Influence> infs = scene::skin::influences(graph(), p.obj.id);
    if (std::ranges::none_of(infs, [&](const scene::skin::Influence& i) { return int(i.index) == p.element; }))
        throw CommandError(std::format("setAttr: {} has no influence {}", nameOf(p.obj), p.element));
    if (size_t(p.info.outer) >= skinPoints(p.obj.id))
        throw CommandError(std::format("No object matches name: {}", plugName(p)));
    const uint32_t point = uint32_t(p.info.outer);
    scene::WeightTable t = scene::skin::rows(graph(), p.obj.id, std::span(&point, 1));
    t.set(0, uint32_t(p.element), float(v.get<double>()));
    scene::skin::setRows(graph(), p.obj.id, std::span(&point, 1), t);
}

/** A deformer's weight map at the current edit, read once for the many single-point plugs a range reads. */
const std::vector<float>& deformerWeights(NodeId id)
{
    static NodeId cachedId = kNoNode;
    static uint64_t cachedVersion = 0;
    static std::vector<float> cached;
    Graph& g = graph();
    g.evaluate();
    if (id != cachedId || g.editVersion() != cachedVersion)
    {
        const scene::MeshPtr in = std::get<scene::MeshPtr>(g.value({id, scene::DeformerNode::kInMesh, -1}));
        cached = scene::deformers::pointWeights(g, id, in ? in->pointCapacity() : 0);
        cachedId = id;
        cachedVersion = g.editVersion();
    }
    return cached;
}

json derived(const Plug& p)
{
    if (p.info.influenceAttr >= 0)
        throw Unsupported(std::format("attribute '{}' as a whole: name an element", plugName(p)));
    const std::string& name = p.info.parent.empty() || p.info.comp < 0 ? p.info.name : p.info.parent;
    const auto vec = [&](const glm::dvec3& v) -> json { return p.info.comp < 0 ? json::array({tuple(vecJson(v))}) : json(v[p.info.comp]); };
    if (p.obj.builtin >= 0)
    {
        const std::string b = builtins()[size_t(p.obj.builtin)].name;
        if (b == "time1")
            return graph().time() * ops::execute("playbackOptions", {{"query", true}}).value("fps", 24.0);
        if (b == "defaultResolution")
            return name == "width" ? json(1920) : name == "height" ? json(1080) : name == "pixelAspect" ? json(1.0) : json(1920.0 / 1080.0);
        if (const std::optional<DefaultCamera> cam = defaultCamera(b))
        {
            const bool shape = b.ends_with("Shape");
            if (name == "translate")
                return vec(cam->translate);
            if (name == "rotate")
                return vec(cam->rotate);
            if (name == "scale")
                return vec(glm::dvec3(1.0));
            if (name == "worldMatrix")
                return matrixJson(cam->matrix());
            if (name == "matrix")
                return matrixJson(shape ? glm::dmat4(1.0) : cam->matrix());
            if (name == "focalLength")
                return cam->focalLength;
            if (name == "centerOfInterest")
                return cam->centerOfInterest;
            if (name == "orthographic")
                return cam->orthographic;
        }
        throw Unsupported(std::format("attribute '{}.{}'", b, name));
    }
    const NodeId id = p.obj.id;
    if (name == "relative")
        return false;
    if (skinWeightsPlug(p))
        return skinWeights(p);
    if (isDeformerWeights(p))
    {
        const std::vector<float>& w = deformerWeights(id);
        if (p.element < 0)
            return json(w);
        return size_t(p.element) < w.size() ? json(double(w[size_t(p.element)])) : json(1.0);
    }
    if (name == "sDivisions" || name == "tDivisions" || name == "uDivisions")
    {
        if (const std::optional<std::array<int, 3>> n = latticeDivisions(p.obj))
            return (*n)[name[0] == 's' ? 0 : name[0] == 't' ? 1 : 2];
    }
    if (name == "knots" || name == "controlPoints")
        return curveArrays(p);
    if (name == "worldMatrix")
        return matrixJson(worldOf(id));
    if (name == "matrix")
        return matrixJson(p.obj.shape ? glm::dmat4(1.0) : std::get<glm::dmat4>(graph().value({id, Transform::kMatrix})));
    if (name == "parentMatrix")
        return matrixJson(worldOf(p.obj.shape ? id : graph().parent(id)));
    if (name == "worldInverseMatrix")
        return matrixJson(glm::inverse(worldOf(id)));
    if (name == "parentInverseMatrix")
        return matrixJson(glm::inverse(worldOf(p.obj.shape ? id : graph().parent(id))));
    if (name == "inverseMatrix")
        return matrixJson(p.obj.shape ? glm::dmat4(1.0) : glm::inverse(std::get<glm::dmat4>(graph().value({id, Transform::kMatrix}))));
    if (name == "worldPosition")
        return vec(glm::dvec3(worldOf(id)[3]));
    if (name == "boundingBoxMin")
        return vec(bounds(p, 0));
    if (name == "boundingBoxMax")
        return vec(bounds(p, 1));
    if (name == "boundingBoxSize")
        return vec(bounds(p, 2));
    if (name == "center")
        return vec(bounds(p, 3));
    if (name == "shear")
        return vec(glm::dvec3(0.0));
    if (name == "axis")
    {
        const Node& n = *graph().node(id);
        graph().evaluate();
        const glm::dvec3 a = std::get<glm::dvec3>(n.value(n.type().attrIndex("a")));
        const glm::dvec3 b = std::get<glm::dvec3>(n.value(n.type().attrIndex("b")));
        const glm::dvec3 c = glm::cross(a, b);
        return vec(glm::length(c) > 1e-12 ? glm::normalize(c) : glm::dvec3(0.0));
    }
    if (name == "visibility")
        return true;
    if (name == "outColor")
        return vec(glm::dvec3(0.0));
    if (name == "degree" || name == "spans" || name == "form" || name == "minValue" || name == "maxValue")
        return curveInfo(p);
    throw Unsupported(std::format("attribute '{}'", plugName(p)));
}

NodeId ownerOf(NodeId helper)
{
    const Node* n = graph().node(helper);
    const int attr = n->type().attrIndex(kOwnerName);
    if (attr < 0)
        return kNoNode;
    const auto* link = dynamic_cast<const LinkData*>(n->as<scene::DataPtr>(attr).get());
    return link ? link->resolve(*n) : kNoNode;
}

void setOwner(NodeId helper, NodeId owner)
{
    AttrDef def{.name = kOwnerName,
                .type = PlugType::Data,
                .defaultValue = scene::DataPtr(),
                .flags = scene::AttrInput | scene::AttrStorable | scene::AttrHidden};
    const int attr = graph().addAttr(helper, std::move(def));
    auto link = std::make_shared<LinkData>();
    link->id = owner;
    link->name = graph().node(owner)->path();
    graph().setValue({helper, attr}, scene::DataPtr(link));
}

/** The helper node computing a derived matrix of an object, made when first connected. */
PlugRef derivedSource(const Plug& p)
{
    Graph& g = graph();
    const std::string& name = p.info.name;
    const NodeId id = p.obj.id;
    if (name == "worldMatrix")
        return {id, Transform::kWorldMatrix};
    if (name == "worldPosition" || p.info.parent == "worldPosition")
    {
        for (const auto& [dst, src] : g.outgoing(id))
            if (meta(dst.node).value("helper", "") == "worldPosition")
                return {dst.node, g.node(dst.node)->type().attrIndex("outputTranslate"), p.info.comp};
        const NodeId h = makeHelper("decomposeMatrix", g.node(id)->name() + "_worldPosition", "worldPosition", kNoNode);
        setOwner(h, id);
        g.connect({id, Transform::kWorldMatrix}, {h, g.node(h)->type().attrIndex("inputMatrix")});
        return {h, g.node(h)->type().attrIndex("outputTranslate"), p.info.comp};
    }
    const bool parentSide = name == "parentInverseMatrix" || name == "parentMatrix";
    const NodeId frame = parentSide && !p.obj.shape ? g.parent(id) : id;
    if (name == "parentMatrix" && frame != kNoNode)
        return {frame, Transform::kWorldMatrix};
    if (name != "worldInverseMatrix" && name != "inverseMatrix" && !parentSide)
        throw Unsupported(std::format("connecting from '{}'", plugName(p)));
    const std::string role = p.obj.shape && parentSide ? "worldInverseMatrix" : name;
    for (NodeId h : userTypedNodes())
        if (g.node(h)->type().userOf && meta(h).value("helper", "") == role && ownerOf(h) == id)
            return {h, g.node(h)->type().attrIndex("outputMatrix")};
    const NodeId h = makeHelper("inverseMatrix", g.node(id)->name() + "_" + role, role, kNoNode);
    setOwner(h, id);
    const int in = g.node(h)->type().attrIndex("inputMatrix");
    if (name == "inverseMatrix")
        g.connect({id, Transform::kMatrix}, {h, in});
    else if (frame != kNoNode)
        g.connect({frame, Transform::kWorldMatrix}, {h, in});
    return {h, g.node(h)->type().attrIndex("outputMatrix")};
}

/** A Vec3 array element's components can't be connected one by one in Lila: they go through a node packing them. */
NodeId packOf(const PlugRef& element)
{
    if (const std::optional<PlugRef> src = graph().source(element))
        if (meta(src->node).value("helper", "") == "pack")
            return src->node;
    return kNoNode;
}

NodeId makePack(const PlugRef& element, bool force)
{
    Graph& g = graph();
    if (const NodeId h = packOf(element); h != kNoNode)
        return h;
    glm::dvec3 now(0.0);
    if (const PlugValue* v = g.node(element.node)->element(element.attr, element.element))
        now = std::get<glm::dvec3>(*v);
    const NodeId h = makeHelper("multiplyDivide", g.node(element.node)->name() + "_pack", "pack", kNoNode);
    const scene::NodeType& t = g.node(h)->type();
    g.setValue({h, t.attrIndex("input1")}, now);
    g.connect({h, t.attrIndex("output")}, element, force);
    return h;
}

PlugValue toLila(const AttrDef& d, int comp, const json& given)
{
    json v = given;
    if (v.is_object() && v.contains("__tuple__"))
        v = json(v["__tuple__"]);
    if (v.is_array() && v.size() == 1 && d.type != PlugType::Matrix)
        v = json(v[0]);
    if (v.is_object() && v.contains("__tuple__"))
        v = json(v["__tuple__"]);
    const auto num = [&](const json& x) -> double {
        if (x.is_boolean())
            return x.get<bool>() ? 1.0 : 0.0;
        if (x.is_number())
            return x.get<double>();
        if (x.is_string())
        {
            const std::string s = x.get<std::string>();
            if (s == "on" || s == "true" || s == "yes")
                return 1.0;
            if (s == "off" || s == "false" || s == "no")
                return 0.0;
            char* end = nullptr;
            const double n = std::strtod(s.c_str(), &end);
            if (!s.empty() && end == s.c_str() + s.size())
                return n;
        }
        throw std::invalid_argument(std::format("The value {} is the wrong type for attribute '{}'", x.dump(), d.name));
    };
    if (comp >= 0)
        return num(v);
    switch (d.type)
    {
    case PlugType::Bool: return num(v) != 0.0;
    case PlugType::Int:
    case PlugType::Enum: return int64_t(num(v));
    case PlugType::Float: return num(v);
    case PlugType::Vec3:
        if (!v.is_array() || v.size() != 3)
            throw std::invalid_argument(std::format("'{}' takes three values", d.name));
        return glm::dvec3(num(v[0]), num(v[1]), num(v[2]));
    case PlugType::Matrix:
    {
        json flat = json::array();
        std::function<void(const json&)> walkJson = [&](const json& x) {
            if (x.is_object() && x.contains("__tuple__"))
                walkJson(x["__tuple__"]);
            else if (x.is_array())
                for (const json& i : x)
                    walkJson(i);
            else
                flat.push_back(x);
        };
        walkJson(v);
        if (flat.size() != 16)
            throw std::invalid_argument(std::format("'{}' takes 16 values", d.name));
        glm::dmat4 m;
        for (int c = 0; c < 4; ++c)
            for (int r = 0; r < 4; ++r)
                m[c][r] = num(flat[size_t(c * 4 + r)]);
        return m;
    }
    case PlugType::String:
        if (v.is_null())
            return std::string();
        if (!v.is_string())
            throw std::invalid_argument(std::format("'{}' is a string: use type='string'", d.name));
        return v.get<std::string>();
    default: throw std::invalid_argument(std::format("'{}' holds data that can't be set to a value", d.name));
    }
}

json fromLila(const PlugValue& v, const std::string& type)
{
    if (const auto* b = std::get_if<bool>(&v))
        return *b;
    if (const auto* i = std::get_if<int64_t>(&v))
        return *i;
    if (const auto* d = std::get_if<double>(&v))
        return type == "bool" ? json(*d != 0.0) : json(*d);
    if (const auto* p = std::get_if<glm::dvec3>(&v))
        return json::array({tuple(vecJson(*p))});
    if (const auto* m = std::get_if<glm::dmat4>(&v))
        return matrixJson(*m);
    if (const auto* s = std::get_if<std::string>(&v))
        return *s;
    return nullptr;
}

/** A Link attribute's references by element (-1 for a single). */
std::vector<std::pair<int, const LinkData*>> linksOf(const Plug& p)
{
    std::vector<std::pair<int, const LinkData*>> out;
    const Node* n = graph().node(p.obj.id);
    const PlugRef r{p.obj.id, p.info.attr};
    const auto add = [&](int element, const PlugValue& v) {
        if (const auto* d = std::get_if<scene::DataPtr>(&v))
            if (const auto* link = dynamic_cast<const LinkData*>(d->get()); link && link->resolve(*n) != kNoNode)
                out.emplace_back(element, link);
    };
    if (!p.info.multi)
        add(-1, n->value(r.attr));
    else
        for (const auto& [index, v] : n->elements(r.attr))
            if (p.element < 0 || p.element == index)
                add(index, v);
    return out;
}

std::optional<Plug> linkTarget(const Node& owner, const LinkData& link)
{
    const NodeId id = link.resolve(owner);
    if (id == kNoNode)
        return std::nullopt;
    const Obj o{id, link.shape || isShapeOnly(*graph().node(id)), -1};
    const auto [head, index] = [&]() -> std::pair<std::string, int> {
        const size_t open = link.attr.find('[');
        if (open == std::string::npos)
            return {link.attr, -1};
        return {link.attr.substr(0, open), std::atoi(link.attr.c_str() + open + 1)};
    }();
    const AttrInfo* info = infoOf(o, head);
    if (!info)
        info = infoOf(o, "message");
    return Plug{o, *info, index};
}

/** The skinCluster element plug an influence node's attr stands for. */
std::optional<Plug> influencePlug(NodeId link, int attr)
{
    Graph& g = graph();
    NodeId skin = link;
    for (int guard = 0; guard < 100000 && skin != kNoNode && g.node(skin)->type().registered().name == "skinInfluence"; ++guard)
    {
        const std::vector<PlugRef> next = g.destinations({skin, scene::SkinInfluenceNode::kLink});
        skin = next.empty() ? kNoNode : next.front().node;
    }
    if (skin == kNoNode || g.node(skin)->type().registered().name != "skinCluster")
        return std::nullopt;
    for (const AttrInfo& a : tableOf({skin}).attrs)
        if (a.influenceAttr == attr)
        {
            Plug p{{skin}, a, int(g.node(link)->as<int64_t>(scene::SkinInfluenceNode::kIndex))};
            p.info.kind = AttrKind::Lila;
            p.info.attr = attr;
            p.info.holder = link;
            return p;
        }
    return std::nullopt;
}

/** The Maya plug a Lila plug is, or nothing for plugs scripts never see. */
std::optional<Plug> fromRef(const PlugRef& r)
{
    const Node* n = graph().node(r.node);
    if (!n)
        return std::nullopt;
    if (n->type().registered().name == "skinInfluence")
        return influencePlug(r.node, r.attr);
    if (scene::morphs::isTarget(*n))
    {
        const NodeId morph = scene::morphs::morphOf(graph(), r.node);
        if (morph != kNoNode)
            for (const AttrInfo& a : tableOf({morph}).attrs)
                if (a.holder == r.node && a.attr == r.attr)
                    return Plug{{morph}, a, -1};
        return std::nullopt;
    }
    for (const Obj o : {Obj{r.node, isShapeOnly(*n), -1}, Obj{r.node, true, -1}})
    {
        if (o.shape && !isShapeOnly(*n) && !bearsShape(*n))
            continue;
        for (const AttrInfo& a : tableOf(o).attrs)
            if (a.attr == r.attr && a.comp == r.component && a.holder == kNoNode)
            {
                // worldMatrix and the like are multis in Maya and single plugs in Lila.
                const bool lone = a.multi && !(n->type().attrs[size_t(r.attr)].flags & scene::AttrArray);
                return Plug{o, a, lone ? 0 : r.element};
            }
    }
    // A shape-only node's own matrices are its shape's, which Maya computes from its transform's.
    if (isShapeOnly(*n) && r.attr >= 0 && n->type().isA("transform"))
    {
        const std::string& name = n->type().attrs[size_t(r.attr)].name;
        if (name == "worldMatrix" || name == "matrix" || name == "parentMatrix")
            if (const AttrInfo* a = infoOf({r.node, true}, name))
                return Plug{{r.node, true}, *a, a->multi ? 0 : -1};
    }
    return std::nullopt;
}

/** The Maya plug a connection really comes from, past helper nodes. */
/** The follicle plug a plug of its surfacePin stands for. */
std::optional<Plug> follicleSide(const PlugRef& r)
{
    const NodeId owner = ownerOf(r.node);
    if (owner == kNoNode || !graph().node(owner))
        return std::nullopt;
    const Obj o{owner, true, -1};
    for (const AttrInfo& a : tableOf(o).attrs)
        if (a.holder == r.node && a.attr == r.attr && a.comp == r.component)
            return Plug{o, a, -1};
    return std::nullopt;
}

std::optional<Plug> seeThroughSource(const PlugRef& src)
{
    if (!isHelper(src.node))
        return fromRef(src);
    const std::string role = meta(src.node).value("helper", "");
    if (role == "follicle")
        return follicleSide(src);
    const NodeId owner = ownerOf(src.node);
    if (owner == kNoNode)
        return std::nullopt;
    const Node* n = graph().node(owner);
    for (const Obj o : {Obj{owner, isShapeOnly(*n), -1}, Obj{owner, true, -1}})
        if (const AttrInfo* a = infoOf(o, role))
        {
            if (src.component >= 0 && size_t(src.component) < a->children.size())
                a = infoOf(o, a->children[size_t(src.component)]);
            return Plug{o, *a, a->multi ? 0 : -1};
        }
    return std::nullopt;
}

/** Where a helper's output really goes: a pack's output is a component of an array element. */
std::vector<Plug> seeThroughDestinations(const PlugRef& dst)
{
    std::vector<Plug> out;
    if (!isHelper(dst.node) || scene::morphs::isTarget(*graph().node(dst.node)) || graph().node(dst.node)->type().registered().name == "skinInfluence")
    {
        if (std::optional<Plug> p = fromRef(dst))
            out.push_back(*p);
        return out;
    }
    const std::string role = meta(dst.node).value("helper", "");
    if (role == "follicle")
    {
        if (std::optional<Plug> p = follicleSide(dst))
            out.push_back(*p);
        return out;
    }
    for (const auto& [far, near] : graph().outgoing(dst.node))
    {
        if (role == "pack")
        {
            if (std::optional<Plug> whole = fromRef(far); whole && dst.component >= 0 && size_t(dst.component) < whole->info.children.size())
                out.push_back(childPlug(*whole, whole->info.children[size_t(dst.component)]));
        }
        else if (std::optional<Plug> p = fromRef(far))
            out.push_back(*p);
    }
    return out;
}

bool ownsDerived(const Plug& p, NodeId helper)
{
    const std::string role = meta(helper).value("helper", "");
    return role != "pack" && ownerOf(helper) == p.obj.id &&
           (role == p.info.name || role == p.info.parent || (p.obj.shape && role == "worldInverseMatrix" && p.info.name == "parentInverseMatrix"));
}

/** The shading groups of a mesh's materials, as the members plugs Maya connects shapes to. */
std::vector<Plug> shadingGroupsOf(const Obj& shape)
{
    Graph& g = graph();
    std::vector<Plug> out;
    const scene::MeshPtr mesh = std::get<scene::MeshPtr>(g.value({shape.id, scene::MeshNode::kOutMesh}));
    if (!mesh)
        return out;
    const auto member = [&](const Obj& sg) {
        AttrInfo a;
        a.name = a.shortName = "dagSetMembers";
        a.type = "message";
        a.kind = AttrKind::Derived;
        a.multi = true;
        out.push_back({sg, a, int(out.size())});
    };
    std::vector<std::string> names = mesh->materialNames();
    std::span<const int32_t> ids = mesh->faceAttrs().get<int32_t>(geo::attr::kMaterial);
    std::vector<bool> used(std::max<size_t>(names.size(), 1), false);
    if (ids.empty())
        used[0] = true;
    for (geo::Index f = 0; f < mesh->faceCapacity() && !ids.empty(); ++f)
        if (mesh->faceValid(f))
            used[std::min(size_t(std::max(0, ids[f])), used.size() - 1)] = true;
    bool initial = false;
    for (size_t i = 0; i < used.size(); ++i)
    {
        if (!used[i])
            continue;
        const std::vector<NodeId> found = i < names.size() && !names[i].empty() ? g.findAll(names[i]) : std::vector<NodeId>();
        bool listed = false;
        for (NodeId m : found)
            for (NodeId n : userTypedNodes())
                if (g.node(n)->type().userOf && meta(n).value("type", "") == "shadingEngine")
                    if (const AttrInfo* ss = infoOf({n}, "surfaceShader"))
                        if (const std::optional<Plug> s = sourceOf({{n}, *ss, -1}); s && s->obj.id == m)
                        {
                            member({n});
                            listed = true;
                        }
        initial = initial || !listed;
    }
    if (initial)
        if (const std::optional<Obj> sg = tryObject("initialShadingGroup"))
            member(*sg);
    return out;
}

std::string quoteError(const Plug& p)
{
    return std::format("'{}'", plugName(p));
}
} // namespace plugs
} // namespace

using namespace plugs;

bool isSkinCluster(const Obj& o)
{
    return skinObject(o);
}

bool isSkinWeights(const Plug& p)
{
    return skinWeightsPlug(p);
}

std::vector<int> skinWeightIndices(const Plug& p)
{
    return skinIndices(p);
}

PlugRef Plug::ref() const
{
    if (info.attr < 0 || obj.builtin >= 0)
        return {};
    if (info.holder != kNoNode)
        return {info.holder, info.attr, info.comp};
    PlugRef r{obj.id, info.attr, info.comp, element};
    const AttrDef& d = graph().node(obj.id)->type().attrs[size_t(info.attr)];
    // worldMatrix[0] and the like are single plugs in Lila.
    if (!(d.flags & scene::AttrArray))
        r.element = -1;
    return r;
}

std::vector<AttrInfo> attrsOf(const Obj& o)
{
    return tableOf(o).attrs;
}

std::optional<AttrInfo> findAttr(const Obj& o, std::string_view name)
{
    const AttrInfo* a = infoOf(o, name);
    return a ? std::optional(*a) : std::nullopt;
}

namespace
{
namespace plugs
{
std::optional<Plug> parsePlug(const Obj& o, std::string_view part)
{
    // weightList[g].weights[i]: Lila's deformers deform one geometry, index 0.
    if (part.starts_with("weightList[") || part.starts_with("wl["))
        if (const AttrInfo* w = [&]() -> const AttrInfo* {
                for (const AttrInfo& a : tableOf(o).attrs)
                    if (a.kind == AttrKind::Derived && a.name == "weights" && a.parent == "weightList")
                        return &a;
                return nullptr;
            }())
        {
            const size_t open = part.find('['), close = part.find(']');
            const std::string_view geometry = part.substr(open + 1, close - open - 1);
            const bool skin = skinObject(o);
            if (geometry.empty() || geometry.find_first_not_of("0123456789") != std::string_view::npos || (!skin && geometry != "0"))
                return std::nullopt;
            std::string_view rest = part.substr(close + 1);
            if (rest.empty())
            {
                if (!skin)
                    return std::nullopt;
                for (const AttrInfo& a : tableOf(o).attrs)
                    if (a.name == "weightList")
                        return Plug{o, a, std::atoi(std::string(geometry).c_str())};
                return std::nullopt;
            }
            if (!rest.starts_with(".weights") && !rest.starts_with(".w"))
                return std::nullopt;
            rest.remove_prefix(rest.starts_with(".weights") ? 8 : 2);
            int index = -1;
            if (!rest.empty())
            {
                if (rest.front() != '[' || rest.back() != ']')
                    return std::nullopt;
                const std::string inner(rest.substr(1, rest.size() - 2));
                if (inner.empty() || inner.find_first_not_of("0123456789") != std::string::npos)
                    return std::nullopt;
                index = std::atoi(inner.c_str());
            }
            Plug found{o, *w, index};
            if (skin)
                found.info.outer = std::atoi(std::string(geometry).c_str());
            return found;
        }
    // An alias stands for the plug aliasAttr gave it to.
    if (o.builtin < 0 && graph().node(o.id))
    {
        const size_t cut = part.find_first_of(".[");
        const std::string_view head = part.substr(0, cut);
        const json aliases = meta(o.id).value("alias", json::object());
        for (const auto& [path, alias] : aliases.items())
            if (alias.is_string() && alias.get<std::string>() == head && (cut == std::string_view::npos || part[cut] == '.'))
                return parsePlug(o, path + std::string(cut == std::string_view::npos ? std::string_view() : part.substr(cut)));
    }
    Plug p{o, {}, -1};
    bool any = false;
    std::string group;
    size_t start = 0;
    while (start <= part.size())
    {
        size_t end = std::min(part.find('.', start), part.size());
        std::string seg(part.substr(start, end - start));
        start = end + 1;
        int index = -1;
        if (const size_t open = seg.find('['); open != std::string::npos)
        {
            const std::string inner = seg.substr(open + 1, seg.find(']', open) - open - 1);
            // [-1] is the last element in MEL's usage and [*] every one; only a plain index names a plug.
            if (inner.empty() || inner.find_first_not_of("0123456789") != std::string::npos)
                return std::nullopt;
            index = std::atoi(inner.c_str());
            seg.resize(open);
        }
        if (!any && index >= 0)
            if (const AttrInfo* m = infoOf(o, seg); m && m->influenceAttr >= 0)
            {
                for (const scene::skin::Influence& inf : scene::skin::influences(graph(), o.id))
                    if (int(inf.index) == index)
                        if (std::optional<Plug> q = influencePlug(inf.link, m->influenceAttr))
                        {
                            p = *q;
                            any = true;
                        }
                if (!any)
                    return std::nullopt;
                continue;
            }
        if (!any && index >= 0 && (seg == "w" || seg == "weight"))
            if (const AttrInfo* w = infoOf(o, "weight"); w && w->kind == AttrKind::Compound && w->multi && size_t(index) < w->children.size())
            {
                p.info = *infoOf(o, w->children[size_t(index)]);
                any = true;
                continue;
            }
        const AttrInfo* a = group.empty() ? nullptr : infoOf(o, group + "." + seg);
        if (!a)
            a = infoOf(o, seg);
        // A multi compound's children may be addressed by short name.
        if (!a && !group.empty())
            for (const AttrInfo& c : tableOf(o).attrs)
                if (c.parent == group && (c.shortName == seg || c.shortName == group + "." + seg))
                    a = &c;
        if (!a)
            return std::nullopt;
        if (index >= 0 && !a->multi)
            return std::nullopt;
        // The next segment must be a child of this one.
        if (any && a->parent != p.info.name)
            return std::nullopt;
        if (index >= 0)
            p.element = index;
        if (a->kind == AttrKind::Compound && a->multi)
            group = a->name;
        p.info = *a;
        any = true;
    }
    return any ? std::optional(p) : std::nullopt;
}
} // namespace plugs
} // namespace

std::optional<Plug> tryPlug(std::string_view path)
{
    const auto [node, part] = splitPlug(path);
    if (part.empty())
        return std::nullopt;
    const std::vector<Obj> found = findObjects(node);
    if (found.size() != 1)
        return std::nullopt;
    std::optional<Plug> p = parsePlug(found.front(), part);
    // A transform answers for its shape's attributes.
    if (!p && !found.front().shape && found.front().builtin < 0)
        for (const Obj& s : shapesOf(found.front()))
            if ((p = parsePlug(s, part)))
                break;
    return p;
}

Plug plug(std::string_view path)
{
    const auto [node, part] = splitPlug(path);
    if (part.empty())
        throw CommandError(std::format("No object matches name: {}", path));
    const std::vector<Obj> found = findObjects(node);
    if (found.size() > 1)
        throw CommandError(std::format("More than one object matches name: {}", node));
    if (std::optional<Plug> p = tryPlug(path))
        return *p;
    // Lila's follicles follow a mesh at a uv; the hair system and NURBS plugs of Maya's have nothing behind them.
    if (found.size() == 1 && found[0].builtin < 0)
        for (const Obj& f : found[0].shape ? std::vector<Obj>{found[0]} : shapesOf(found[0]))
            if (meta(f.id).value("type", "") == "follicle")
                throw Unsupported(std::format("'{}' of a follicle: Lila's follicles follow a mesh, outside hair systems", part.substr(0, part.find_first_of(".["))));
    // Maya's default cameras and shaders have no Lila node behind them to hold their attributes.
    if (found.size() == 1 && found[0].builtin >= 0)
        throw Unsupported(std::format("'{}' of Maya's default node '{}'", part.substr(0, part.find_first_of(".[")), node));
    // A cluster on a curve is the curve's own controls: it has no envelope or weights to read or set.
    if (found.size() == 1 && found[0].builtin < 0 && meta(found[0].id).value("type", "") == "cluster" &&
        graph().node(found[0].id)->type().registered().name != "softMod")
    {
        const std::string attr = std::string(part.substr(0, part.find_first_of(".[")));
        if (attr == "envelope" || attr == "en" || attr == "weightList" || attr == "wl" || attr == "weights" || attr == "w")
            throw Unsupported(std::format("{} on a cluster of a curve", attr));
    }
    throw CommandError(std::format("No object matches name: {}", path));
}

Plug childPlug(const Plug& p, const std::string& child)
{
    const AttrInfo* a = infoOf(p.obj, child);
    if (!a)
        throw CommandError(std::format("No object matches name: {}.{}", nameOf(p.obj), child));
    return {p.obj, *a, p.element};
}

std::string attrPath(const Plug& p)
{
    const std::string index = p.element >= 0 ? std::format("[{}]", p.element) : std::string();
    const size_t dot = p.info.name.find('.');
    if (dot != std::string::npos)
        return p.info.name.substr(0, dot) + index + p.info.name.substr(dot);
    if (p.info.comp >= 0 && p.element >= 0)
        return p.info.parent + index + "." + p.info.name;
    if (p.info.parent == "weightList")
        return std::format("weightList[{}].weights", std::max(p.info.outer, 0)) + index;
    return p.info.name + index;
}

std::string plugName(const Plug& p, bool full)
{
    return nameOf(p.obj, full) + "." + attrPath(p);
}

json getValue(const Plug& p)
{
    Graph& g = graph();
    const auto compound = [&]() -> json {
        json values = json::array();
        for (const std::string& c : p.info.children)
        {
            const json v = getValue(childPlug(p, c));
            if (v.is_array() && v.size() == 1 && v[0].is_object())
                for (const json& x : v[0]["__tuple__"])
                    values.push_back(x);
            else
                values.push_back(v);
        }
        return json::array({tuple(std::move(values))});
    };
    switch (p.info.kind)
    {
    case AttrKind::Message:
    case AttrKind::Link: throw CommandError("Message attributes have no data values.");
    case AttrKind::Compound:
        // A skinCluster's weightList[v] is its weights there.
        if (p.info.name == "weightList" && skinObject(p.obj))
        {
            Plug weights = childPlug(p, "weights");
            weights.info.outer = p.element;
            weights.element = -1;
            return skinWeights(weights);
        }
        return compound();
    case AttrKind::Derived: return derived(p);
    case AttrKind::Extra:
        if (p.info.attr < 0)
        {
            if (p.info.def.is_array())
                return json::array({tuple(p.info.def)});
            return p.info.type == "bool" ? json(p.info.def.is_boolean() ? p.info.def.get<bool>() : p.info.def.get<double>() != 0.0) : p.info.def;
        }
        break;
    case AttrKind::Lila: break;
    }
    const PlugRef r = p.ref();
    const AttrDef& d = g.node(r.node)->type().attrs[size_t(r.attr)];
    // Maya's parent matrix leaves the node's own offset parent matrix out.
    if (r.attr == Transform::kParentMatrix && g.node(r.node)->type().dag)
        return matrixJson(worldOf(g.parent(r.node)));
    if (d.flags & scene::AttrArray)
    {
        if (r.element < 0)
        {
            json out = json::array();
            for (const PlugRef& e : g.elements({r.node, r.attr}))
            {
                json v = fromLila(g.value(e), p.info.type);
                if (v.is_array() && v.size() == 1)
                    v = json(v[0]);
                out.push_back(std::move(v));
            }
            return out;
        }
        g.evaluate();
        const PlugValue* v = g.node(r.node)->element(r.attr, r.element);
        const PlugValue value = v ? *v : d.defaultValue;
        if (r.component >= 0)
            return std::get<glm::dvec3>(value)[r.component];
        return fromLila(value, p.info.type);
    }
    const PlugValue value = g.value(r);
    if (const RenumberRow* row = renumberedOf(*g.node(r.node), d.name))
        if (const int64_t* v = std::get_if<int64_t>(&value); v && *v >= 0)
        {
            if (size_t(*v) >= row->maya.size())
                throw Unsupported(std::format("'{}' set to a value Maya doesn't have", plugName(p)));
            return row->maya[size_t(*v)];
        }
    return fromLila(value, p.info.type);
}

PlugRef ensureRef(const Plug& p)
{
    Graph& g = graph();
    if (p.info.kind != AttrKind::Extra || p.info.attr >= 0)
        return p.ref();
    const std::string base = p.info.comp >= 0 ? p.info.parent : p.info.name;
    const AttrInfo& whole = *infoOf(p.obj, base);
    AttrDef def;
    def.name = extraAttrName(p.obj, *g.node(p.obj.id), base);
    def.flags = scene::AttrInput | scene::AttrStorable | scene::AttrHidden;
    if (whole.def.is_array())
    {
        def.type = PlugType::Vec3;
        def.defaultValue = glm::dvec3(whole.def[0].get<double>(), whole.def[1].get<double>(), whole.def[2].get<double>());
        for (size_t c = 0; c < 3; ++c)
            def.childNames[c] = extraAttrName(p.obj, *g.node(p.obj.id), whole.children[c]);
    }
    else if (whole.type == "bool")
    {
        def.type = PlugType::Bool;
        def.defaultValue = whole.def.get<bool>();
    }
    else if (whole.type == "float" || whole.type == "double")
    {
        def.type = PlugType::Float;
        def.defaultValue = whole.def.get<double>();
    }
    else
    {
        def.type = PlugType::Int;
        def.defaultValue = int64_t(whole.def.get<int>());
    }
    const int attr = g.addAttr(p.obj.id, std::move(def));
    return {p.obj.id, attr, p.info.comp};
}

namespace
{
/** Extras that set how Lila draws the node when they are set to a value. */
bool drawsWhenSet(std::string_view name)
{
    static constexpr std::string_view kNames[] = {"overrideEnabled", "overrideDisplayType", "overrideLevelOfDetail", "template",
                                                  "castsShadows", "receiveShadows", "primaryVisibility"};
    return std::ranges::find(kNames, name) != std::end(kNames);
}

/** The Lila attributes a drawn extra stands for, set as value makes it. */
void drawByExtra(const Plug& p, const json& value)
{
    if (!drawsWhenSet(p.info.name))
        return;
    Graph& g = graph();
    const json v = value.is_array() && value.size() == 1 ? json(value[0]) : value;
    auto number = [](const json& j) { return j.is_boolean() ? double(j.get<bool>()) : j.is_number() ? j.get<double>() : 0.0; };
    auto set = [&](int attr, PlugValue to) {
        if (g.node(p.obj.id)->value(attr) != to)
            g.setValue({p.obj.id, attr, -1}, std::move(to));
    };
    auto extra = [&](const char* name) {
        if (p.info.name == name)
            return number(v);
        const auto info = findAttr(p.obj, name);
        return info ? number(getValue(Plug{p.obj, *info, -1})) : 0.0;
    };
    const bool on = number(v) != 0.0;
    if (p.info.name == "template")
        set(Transform::kTemplate, on);
    else if (p.info.name == "castsShadows")
        set(Transform::kCastsShadows, on);
    else if (p.info.name == "receiveShadows")
        set(Transform::kReceiveShadows, on);
    else if (p.info.name == "primaryVisibility")
        set(Transform::kRenderable, on);
    else
    {
        const bool enabled = extra("overrideEnabled") != 0.0;
        const int type = enabled ? int(extra("overrideDisplayType")) : 0;
        set(Transform::kTemplate, type == 1);
        set(Transform::kSelectLock, int64_t(type == 2 ? 1 : 0));
        set(Transform::kBoundingBox, enabled && extra("overrideLevelOfDetail") != 0.0);
    }
}
} // namespace

void setValue(const Plug& p, const json& value)
{
    Graph& g = graph();
    switch (p.info.kind)
    {
    case AttrKind::Message:
    case AttrKind::Link: throw CommandError("Message attributes have no data values.");
    case AttrKind::Compound:
    {
        json v = value.is_array() && value.size() == 1 ? json(value[0]) : value;
        if (v.is_object() && v.contains("__tuple__"))
            v = json(v["__tuple__"]);
        if (!v.is_array() || v.size() != p.info.children.size())
            throw CommandError(std::format("setAttr: {} takes {} values", quoteError(p), p.info.children.size()));
        for (size_t i = 0; i < v.size(); ++i)
            setValue(childPlug(p, p.info.children[i]), v[i]);
        return;
    }
    case AttrKind::Derived:
        if (p.obj.builtin >= 0)
        {
            const std::string b = builtins()[size_t(p.obj.builtin)].name;
            std::optional<DefaultCamera> cam = defaultCamera(b);
            if (!cam)
                throw CommandError(std::format("setAttr: The attribute {} cannot be modified", quoteError(p)));
            if (!p.info.writable)
                throw Unsupported(std::format("setting '{}' of Maya's default camera '{}'", p.info.name, b));
            if (!b.starts_with("persp"))
                throw Unsupported(std::format("moving Maya's default camera '{}': Lila's orthographic views stand still", b));
            json v = value;
            while (v.is_array() && v.size() == 1)
                v = json(v[0]);
            if (v.is_object() && v.contains("__tuple__"))
                v = json(v["__tuple__"]);
            const std::string& name = p.info.comp < 0 ? p.info.name : p.info.parent;
            glm::dvec3& vector = name == "translate" ? cam->translate : cam->rotate;
            if (name == "centerOfInterest" && v.is_number())
                cam->centerOfInterest = v.get<double>();
            else if (p.info.comp >= 0 && v.is_number())
                vector[p.info.comp] = v.get<double>();
            else if (p.info.comp < 0 && v.is_array() && v.size() == 3 && std::ranges::all_of(v, [](const json& x) { return x.is_number(); }))
                vector = glm::dvec3(v[0].get<double>(), v[1].get<double>(), v[2].get<double>());
            else
                throw CommandError(std::format("setAttr: wrong value for {}", quoteError(p)));
            placePersp(cam->translate, cam->rotate, cam->centerOfInterest);
            return;
        }
        if (p.info.name == "visibility")
        {
            // Hiding only the shape needs it apart from its transform.
            const json v = value.is_array() && value.size() == 1 ? json(value[0]) : value;
            if (std::get<bool>(toLila(AttrDef{.name = "visibility", .type = PlugType::Bool}, -1, v)))
                return;
            splitShape(p.obj.id);
            g.setValue({p.obj.id, Transform::kVisibility}, false);
            return;
        }
        if (!p.info.writable)
            throw CommandError(std::format("setAttr: The attribute {} cannot be modified", quoteError(p)));
        if (p.info.name.starts_with("shear"))
        {
            json v = value;
            while (v.is_array() && v.size() == 1)
                v = json(v[0]);
            if (v.is_object() && v.contains("__tuple__"))
                v = json(v["__tuple__"]);
            const auto zero = [](const json& x) { return x.is_number() && x.get<double>() == 0.0; };
            if (zero(v) || (v.is_array() && std::ranges::all_of(v, zero)))
                return;
            throw Unsupported("shear on a transform");
        }
        if (skinWeightsPlug(p))
        {
            setSkinWeight(p, value);
            return;
        }
        if (isDeformerWeights(p))
        {
            json v = value;
            while (v.is_array() && v.size() == 1)
                v = json(v[0]);
            if (p.element < 0 || !v.is_number())
                throw Unsupported(std::format("setting '{}' other than one point at a time", plugName(p)));
            ops::execute("setDeformerWeights", {{"args", {graph().path(p.obj.id)}}, {"points", {p.element}}, {"value", v.get<double>()}});
            return;
        }
        if (p.obj.id != kNoNode && latticeDivisions(p.obj) && p.info.name.ends_with("Divisions"))
        {
            json v = value;
            while (v.is_array() && v.size() == 1)
                v = json(v[0]);
            if (!v.is_number())
                throw CommandError(std::format("setAttr: wrong value for {}", quoteError(p)));
            const int axis = p.info.name[0] - 's';
            g.setValue({p.obj.id, scene::LatticeNode::kDivisionsX + axis}, int64_t(std::clamp(v.get<int>() - 1, 1, scene::LatticeNode::kMaxDivisions)));
            return;
        }
        if (p.info.name == "relative")
        {
            json v = value;
            while (v.is_array() && v.size() == 1)
                v = json(v[0]);
            if ((v.is_boolean() && !v.get<bool>()) || (v.is_number() && v.get<double>() == 0.0))
                return;
            throw Unsupported("a relative cluster");
        }
        throw Unsupported(std::format("setting '{}'", plugName(p)));
    default: break;
    }
    if (isLocked(p))
        throw CommandError(std::format("setAttr: The attribute {} is locked or connected and cannot be modified.", quoteError(p)));
    // An animated channel takes the value until the time changes (or a key, with Auto Key on).
    if (const std::optional<Plug> src = sourceOf(p); src && !posable(src->obj))
        throw CommandError(std::format("setAttr: The attribute {} is locked or connected and cannot be modified.", quoteError(p)));
    if (p.info.kind == AttrKind::Extra)
    {
        if (p.info.name == "intermediateObject" && p.obj.shape)
        {
            const bool on = std::get<bool>(toLila(AttrDef{.name = p.info.name, .type = PlugType::Bool}, -1, value));
            if (on)
                splitShape(p.obj.id);
            if (on || isShapeOnly(*g.node(p.obj.id)))
                g.setValue({p.obj.id, Transform::kVisibility}, !on);
        }
        else if (p.info.name == "inheritsTransform")
        {
            const bool on = std::get<bool>(toLila(AttrDef{.name = p.info.name, .type = PlugType::Bool}, -1, value));
            const PlugRef opm{p.obj.id, Transform::kOffsetParentMatrix};
            const std::optional<PlugRef> driven = g.source(opm);
            const bool ours = driven && meta(driven->node).value("helper", "") == "inheritsTransform";
            if (!on && !ours)
            {
                if (driven)
                    throw Unsupported("inheritsTransform on a node whose offsetParentMatrix is connected");
                const NodeId h = makeHelper("inverseMatrix", g.node(p.obj.id)->name() + "_noInherit", "inheritsTransform", kNoNode);
                setOwner(h, p.obj.id);
                if (const NodeId up = g.parent(p.obj.id); up != kNoNode)
                    g.connect({up, Transform::kWorldMatrix}, {h, g.node(h)->type().attrIndex("inputMatrix")});
                g.connect({h, g.node(h)->type().attrIndex("outputMatrix")}, opm);
            }
            else if (on && ours)
            {
                g.deleteNode(driven->node);
                g.setValue(opm, glm::dmat4(1.0));
            }
        }
        for (const ExtraRow& r : extras())
            if (r.drawn && (p.info.name == r.name || p.info.parent == r.name))
                warnOnce(std::format("Lila keeps '{}' but does not draw by it", r.name));
    }
    if (p.info.kind == AttrKind::Extra)
        drawByExtra(p, value);
    PlugRef r = ensureRef(p);
    const AttrDef def = g.node(r.node)->type().attrs[size_t(r.attr)];
    if ((def.flags & scene::AttrArray) && r.element < 0)
    {
        if (!value.is_array())
            throw CommandError(std::format("setAttr: {} is an array: give a list of its values", quoteError(p)));
        std::vector<PlugValue> values;
        for (const json& v : value)
            values.push_back(toLila(def, -1, v));
        g.setElements(r, values);
        return;
    }
    if (r.element >= 0 && r.component >= 0)
    {
        const PlugRef whole{r.node, r.attr, -1, r.element};
        const double v = std::get<double>(toLila(def, r.component, value));
        if (const NodeId h = packOf(whole); h != kNoNode)
        {
            g.setValue({h, g.node(h)->type().attrIndex("input1"), r.component}, v);
            return;
        }
        const PlugValue* now = g.node(r.node)->element(r.attr, r.element);
        glm::dvec3 vec = std::get<glm::dvec3>(now ? *now : def.defaultValue);
        vec[r.component] = v;
        g.setValue(whole, vec);
        return;
    }
    if (const RenumberRow* row = renumberedOf(*g.node(r.node), def.name))
    {
        const int64_t maya = std::get<int64_t>(toLila(def, -1, value));
        const auto at = std::ranges::find(row->maya, int(maya));
        if (at == row->maya.end())
        {
            const bool mayas = maya >= 0 && (row->names.empty() ? maya < row->mayaValues : size_t(maya) < row->names.size() && !row->names[size_t(maya)].empty());
            if (mayas)
                throw Unsupported(std::format("'{}' value {}", plugName(p), maya));
            throw CommandError(std::format("setAttr: {} has no value {}", quoteError(p), maya));
        }
        g.setValue(r, int64_t(at - row->maya.begin()));
        return;
    }
    g.setValue(r, toLila(def, r.component, value));
}

bool isLocked(const Plug& p)
{
    const PlugRef r = p.ref();
    return r.valid() && graph().isLocked({r.node, r.attr, r.component});
}

void setLocked(const Plug& p, bool locked)
{
    if (p.info.kind == AttrKind::Compound)
    {
        for (const std::string& c : p.info.children)
            setLocked(childPlug(p, c), locked);
        return;
    }
    if (p.info.kind == AttrKind::Derived || p.info.kind == AttrKind::Message)
        return;
    if (p.info.kind == AttrKind::Extra && p.info.attr < 0 && !locked)
        return;
    const PlugRef r = ensureRef(p);
    graph().setLocked({r.node, r.attr, r.component}, locked);
}

void setShown(const Plug& p, std::optional<bool> keyable, std::optional<bool> channelBox)
{
    if (!p.info.children.empty())
    {
        for (const std::string& c : p.info.children)
            setShown(childPlug(p, c), keyable, channelBox);
        return;
    }
    if (p.obj.builtin >= 0)
        return;
    const AttrInfo now = *infoOf(p.obj, p.info.name);
    const bool k = keyable.value_or(now.keyable);
    const bool c = channelBox.value_or(now.channelBox);
    json shownMap = meta(p.obj.id).value("shown", json::object());
    shownMap[p.info.name] = (k ? 2 : 0) | (c ? 1 : 0);
    setMeta(p.obj.id, "shown", shownMap);
}

// ------------------------------------------------------------------------------------------------ connections

bool posable(const Obj& src)
{
    return isOfType(src, "animCurve") && !(typeOf(src).starts_with("animCurveU") && typeOf(src) != "animCurveTU");
}

std::optional<Plug> sourceOf(const Plug& p)
{
    Graph& g = graph();
    if (p.info.kind == AttrKind::Link)
    {
        for (const auto& [index, link] : linksOf(p))
            if (p.element == index || p.element < 0)
                return linkTarget(*g.node(p.obj.id), *link);
        return std::nullopt;
    }
    if (p.info.kind == AttrKind::Compound || p.info.kind == AttrKind::Derived || p.info.kind == AttrKind::Message)
        return std::nullopt;
    PlugRef r = p.ref();
    if (!r.valid())
        return std::nullopt;
    if (r.element >= 0 && r.component >= 0)
    {
        const NodeId h = packOf({r.node, r.attr, -1, r.element});
        if (h == kNoNode)
            return std::nullopt;
        r = {h, g.node(h)->type().attrIndex("input1"), r.component};
    }
    const std::optional<PlugRef> src = g.source(r);
    if (!src)
        return std::nullopt;
    const std::string role = meta(src->node).value("helper", "");
    if (role == "pack" || role == "inheritsTransform")
        return std::nullopt;
    return seeThroughSource(*src);
}

std::vector<Plug> destinationsOf(const Plug& p)
{
    std::vector<Plug> out;
    if (p.obj.builtin >= 0)
        return out;
    for (const Connection& c : outgoingOf(p.obj))
        if (c.src.info.name == p.info.name && (p.element < 0 || c.src.element < 0 || c.src.element == p.element))
            out.push_back(c.dst);
    return out;
}

std::vector<Connection> incomingOf(const Obj& o)
{
    Graph& g = graph();
    std::vector<Connection> out;
    if (o.builtin >= 0)
        return out;
    for (const auto& [dst, src] : g.incoming(o.id))
    {
        const std::string role = isHelper(src.node) ? meta(src.node).value("helper", "") : std::string();
        if (role == "inheritsTransform")
            continue;
        std::optional<Plug> d = fromRef(dst);
        if (!d || d->obj != o)
            continue;
        if (role == "pack")
        {
            for (const auto& [pd, ps] : g.incoming(src.node))
                if (std::optional<Plug> s = seeThroughSource(ps); s && pd.component >= 0)
                    out.push_back({*s, childPlug(*d, d->info.children[size_t(pd.component)])});
            continue;
        }
        if (std::optional<Plug> s = seeThroughSource(src))
            out.push_back({*s, *d});
    }
    for (const AttrInfo& a : tableOf(o).attrs)
        if (a.holder != kNoNode)
            if (const std::optional<PlugRef> src = g.source({a.holder, a.attr}))
                if (std::optional<Plug> s = seeThroughSource(*src))
                    out.push_back({*s, {o, a, -1}});
    if (g.node(o.id)->type().registered().name == "skinCluster")
        for (const scene::skin::Influence& inf : scene::skin::influences(g, o.id))
            for (int attr : {int(scene::SkinInfluenceNode::kMatrix), int(scene::SkinInfluenceNode::kBindPreMatrix), int(scene::SkinInfluenceNode::kLockWeights)})
                if (const std::optional<PlugRef> src = g.source({inf.link, attr}))
                    if (std::optional<Plug> s = seeThroughSource(*src))
                        if (std::optional<Plug> d = influencePlug(inf.link, attr))
                            out.push_back({*s, *d});
    for (const AttrInfo& a : tableOf(o).attrs)
        if (a.kind == AttrKind::Link)
            for (const auto& [index, link] : linksOf({o, a, -1}))
                if (std::optional<Plug> s = linkTarget(*g.node(o.id), *link))
                    out.push_back({*s, {o, a, index}});
    return out;
}

std::vector<Connection> outgoingOf(const Obj& o)
{
    Graph& g = graph();
    std::vector<Connection> out;
    if (o.builtin >= 0)
        return out;
    const auto add = [&](const Plug& s, const PlugRef& dst) {
        for (const Plug& d : seeThroughDestinations(dst))
            out.push_back({s, d});
    };
    for (const auto& [dst, src] : g.outgoing(o.id))
    {
        // Helpers computing this node's matrices are listed below as the plugs they stand for.
        if (isHelper(dst.node) && meta(dst.node).value("helper", "") != "pack" && meta(dst.node).value("helper", "") != "follicle" &&
            !scene::morphs::isTarget(*g.node(dst.node)) &&
            g.node(dst.node)->type().registered().name != "skinInfluence")
            continue;
        std::optional<Plug> s = fromRef(src);
        // A child's matrix inputs read the parent's world matrix directly.
        if (s && s->obj == o)
            add({o, s->info, s->info.multi && s->element < 0 ? 0 : s->element}, dst);
    }
    if (o.shape && g.node(o.id)->type().isA("mesh"))
        for (const Plug& sg : shadingGroupsOf(o))
            out.push_back({{o, *infoOf(o, "instObjGroups"), 0}, sg});
    for (NodeId h : userTypedNodes())
    {
        const Node* n = g.node(h);
        if (!n->type().userOf)
            continue;
        const json& m = meta(h);
        if (m.contains("helper"))
        {
            if (ownerOf(h) != o.id || m.value("helper", "") == "pack" || m.value("helper", "") == "inheritsTransform")
                continue;
            for (const auto& [dst, src] : g.outgoing(h))
                if (std::optional<Plug> s = seeThroughSource(src); s && s->obj == o)
                    add(*s, dst);
            continue;
        }
        if (!m.contains("attrs"))
            continue;
        for (const Obj holder : {Obj{h, isShapeOnly(*n), -1}, Obj{h, true, -1}})
        {
            if (holder.shape && !isShapeOnly(*n) && !bearsShape(*n))
                continue;
            for (const AttrInfo& a : tableOf(holder).attrs)
                if (a.kind == AttrKind::Link)
                    for (const auto& [index, link] : linksOf({holder, a, -1}))
                        if (link->resolve(*n) == o.id && (link->shape || isShapeOnly(*g.node(o.id))) == o.shape)
                            if (std::optional<Plug> s = linkTarget(*n, *link))
                                out.push_back({*s, {holder, a, index}});
        }
    }
    return out;
}

std::string connectPlugs(const Plug& src, const Plug& dst, bool force)
{
    Graph& g = graph();
    const std::string shownAs = std::format("{} to {}", quoteError(src), quoteError(dst));
    if (!dst.info.writable || dst.info.kind == AttrKind::Message)
        throw CommandError(std::format("connectAttr: The destination attribute {} is not writable.", quoteError(dst)));
    if (isLocked(dst) && !force)
        throw CommandError(std::format("connectAttr: The destination attribute {} is locked.", quoteError(dst)));

    if (dst.info.kind == AttrKind::Link)
    {
        if (src.obj.builtin >= 0)
            throw Unsupported(std::format("connecting from '{}'", nameOf(src.obj)));
        PlugRef r{dst.obj.id, dst.info.attr, -1, dst.element};
        if (dst.info.multi && r.element < 0)
        {
            const std::vector<PlugRef> used = g.elements({r.node, r.attr});
            r.element = used.empty() ? 0 : used.back().element + 1;
        }
        Plug at = dst;
        at.element = r.element;
        if (const std::optional<Plug> now = sourceOf(at))
        {
            if (now->obj == src.obj && now->info.name == src.info.name && !force)
                throw CommandError(std::format("connectAttr: {} is already connected to {}.", quoteError(src), quoteError(at)));
            if (!force)
                throw CommandError(std::format("connectAttr: The attribute {} already has an incoming connection from {}.", quoteError(at), quoteError(*now)));
        }
        auto link = std::make_shared<LinkData>();
        link->id = src.obj.id;
        link->name = g.node(src.obj.id)->path();
        link->attr = attrPath(src);
        link->shape = src.obj.shape;
        g.setValue(r, scene::DataPtr(link));
        return plugName(at);
    }
    if (src.info.kind == AttrKind::Message || src.info.kind == AttrKind::Link)
        throw CommandError(std::format("connectAttr: The attribute {} cannot be connected to {}.", quoteError(src), quoteError(dst)));

    if (src.info.kind == AttrKind::Compound || dst.info.kind == AttrKind::Compound)
    {
        if (src.info.children.size() != dst.info.children.size())
            throw CommandError(std::format("connectAttr: Data types of {} don't match.", shownAs));
        for (size_t i = 0; i < src.info.children.size(); ++i)
            connectPlugs(childPlug(src, src.info.children[i]), childPlug(dst, dst.info.children[i]), force);
        return plugName(dst);
    }
    // Maya connects a whole vector to another's three components when only one side is a vector in Lila.
    Plug to = dst;
    if (dst.info.kind == AttrKind::Derived && dst.info.name == "visibility" && dst.obj.shape)
    {
        splitShape(dst.obj.id);
        to = {dst.obj, *infoOf(dst.obj, "visibility"), -1};
    }
    // Computed plugs that take a set value (shear, a deformer's weights) have nothing to connect into.
    if (to.info.kind == AttrKind::Derived)
        throw Unsupported(std::format("connecting into '{}'", plugName(to)));
    if (to.info.kind == AttrKind::Extra)
    {
        if (to.info.name == "inheritsTransform")
            throw Unsupported("connecting into inheritsTransform");
        for (const ExtraRow& r : extras())
            if ((r.drawn || drawsWhenSet(r.name)) && (to.info.name == r.name || to.info.parent == r.name))
                warnOnce(std::format("Lila keeps '{}' but does not draw by it", r.name));
    }
    if (const std::optional<Plug> now = sourceOf(to))
    {
        if (now->obj == src.obj && now->info.name == src.info.name && now->element == src.element && !force)
            throw CommandError(std::format("connectAttr: {} is already connected to {}.", quoteError(src), quoteError(to)));
        if (!force)
            throw CommandError(
                std::format("connectAttr: The attribute {} already has an incoming connection from {}.", quoteError(to), quoteError(*now)));
    }
    PlugRef s;
    if (src.obj.builtin >= 0)
        throw Unsupported(std::format("connecting from '{}'", plugName(src)));
    if (src.info.kind == AttrKind::Derived)
        s = derivedSource(src);
    else if (src.info.name == "parentMatrix" && g.node(src.obj.id)->type().dag && src.info.attr == Transform::kParentMatrix)
    {
        const NodeId up = g.parent(src.obj.id);
        s = up == kNoNode ? PlugRef{src.obj.id, Transform::kParentMatrix} : PlugRef{up, Transform::kWorldMatrix};
    }
    else
        s = ensureRef(src);
    PlugRef d = ensureRef(to);
    const bool wasLocked = force && isLocked(to);
    if (wasLocked)
        setLocked(to, false);
    if (d.element >= 0 && d.component >= 0)
    {
        const Graph::AllowLoops loops(g);
        const NodeId h = makePack({d.node, d.attr, -1, d.element}, force);
        g.connect(s, {h, g.node(h)->type().attrIndex("input1"), d.component}, true);
        return plugName(to);
    }
    // Whole vectors replace per-component connections only when forced, which Maya always allows.
    const AttrDef& dd = g.attr({d.node, d.attr});
    const AttrDef& sd = g.attr({s.node, s.attr});
    if (dd.type == PlugType::Vec3 && d.component < 0 && d.element < 0)
        for (int c = 0; c < 3; ++c)
            if (g.source({d.node, d.attr, c}) && !force)
                throw CommandError(std::format("connectAttr: The attribute {} already has an incoming connection.", quoteError(to)));
    const bool scalarToVec = dd.type == PlugType::Vec3 && d.component < 0 && d.element < 0 && (sd.type != PlugType::Vec3 || s.component >= 0);
    if (scalarToVec)
        throw CommandError(std::format("connectAttr: Data types of {} don't match.", shownAs));
    try
    {
        const Graph::AllowLoops loops(g);
        const PlugRef made = g.connect(s, d, true);
        to.element = made.element >= 0 ? made.element : to.element;
    }
    catch (const std::invalid_argument& e)
    {
        throw CommandError(std::format("connectAttr: The attribute {} cannot be connected to {}: {}", quoteError(src), quoteError(to), e.what()));
    }
    if (wasLocked)
        setLocked(to, true);
    return plugName(to);
}

bool disconnectPlugs(const Plug& src, const Plug& dst)
{
    Graph& g = graph();
    if (dst.info.kind == AttrKind::Link)
    {
        for (const auto& [index, link] : linksOf(dst))
        {
            const std::optional<Plug> s = linkTarget(*g.node(dst.obj.id), *link);
            if (!s || s->obj != src.obj || s->info.name != src.info.name)
                continue;
            const PlugRef r{dst.obj.id, dst.info.attr, -1, index};
            if (index >= 0)
                g.removeElement(r);
            else
                g.setValue(r, scene::DataPtr());
            return true;
        }
        return false;
    }
    if (dst.info.kind == AttrKind::Compound || (src.info.kind == AttrKind::Compound && src.info.children.size() == dst.info.children.size()))
    {
        bool any = false;
        for (size_t i = 0; i < std::min(src.info.children.size(), dst.info.children.size()); ++i)
            any = disconnectPlugs(childPlug(src, src.info.children[i]), childPlug(dst, dst.info.children[i])) || any;
        return any;
    }
    PlugRef r = dst.ref();
    if (!r.valid())
        return false;
    const std::optional<Plug> now = sourceOf(dst);
    if (!now || now->obj != src.obj || now->info.name != src.info.name)
        return false;
    if (r.element >= 0 && r.component >= 0)
    {
        const NodeId h = packOf({r.node, r.attr, -1, r.element});
        r = {h, g.node(h)->type().attrIndex("input1"), r.component};
    }
    // The helper behind a derived plug goes with its last connection.
    const std::optional<PlugRef> raw = g.source(r);
    g.disconnect(r);
    if (raw && isHelper(raw->node) && g.outgoing(raw->node).empty() && meta(raw->node).value("helper", "") != "pack")
        g.deleteNode(raw->node);
    return true;
}

void refreshParentHelpers(NodeId id)
{
    Graph& g = graph();
    for (NodeId h : userTypedNodes())
    {
        const Node* n = g.node(h);
        if (!n->type().userOf || !meta(h).contains("helper") || ownerOf(h) != id)
            continue;
        const std::string role = meta(h).value("helper", "");
        if (role != "parentInverseMatrix" && role != "inheritsTransform")
            continue;
        const PlugRef in{h, n->type().attrIndex("inputMatrix")};
        const NodeId up = g.parent(id);
        if (up == kNoNode)
        {
            g.disconnect(in);
            g.setValue(in, glm::dmat4(1.0));
        }
        else
            g.connect({up, Transform::kWorldMatrix}, in, true);
    }
}

std::vector<double> mayaKnots(const curve::Spline& s)
{
    std::vector<double> out;
    const int64_t n = int64_t(s.points.size());
    if (s.kind != curve::Kind::Nurbs)
    {
        for (int64_t k = 0; k < n + (s.closed ? 1 : 0); ++k)
            out.push_back(double(k));
        return out;
    }
    const int degree = s.degree;
    if (!s.closed)
    {
        if (int64_t(s.knots.size()) == n + degree + 1)
            return {s.knots.begin() + 1, s.knots.end() - 1};
        for (int64_t k = 0; k < n + degree - 1; ++k)
            out.push_back(double(std::clamp(k - (degree - 1), int64_t(0), n - degree)));
        return out;
    }
    std::vector<double> breaks = s.knots;
    if (int64_t(breaks.size()) != n + 1)
    {
        breaks.clear();
        for (int64_t i = 0; i <= n; ++i)
            breaks.push_back(double(i));
    }
    const double period = breaks.back() - breaks.front();
    for (int64_t k = 0; k < n + 2 * degree - 1; ++k)
    {
        const int64_t i = k - (degree - 1);
        const int64_t turn = i < 0 ? -1 : i > n ? 1 : 0;
        out.push_back(breaks[size_t(i - turn * n)] + double(turn) * period);
    }
    return out;
}

namespace
{
/** Helpers that stand for an object's parent, so reparenting it outside the layer can be followed without walking the scene. */
std::set<NodeId>& parentHelpers()
{
    static std::set<NodeId> ids;
    return ids;
}

void noteHelper(NodeId id)
{
    const Node* n = graph().node(id);
    if (!n || !n->type().userOf)
        return;
    const std::string role = meta(id).value("helper", "");
    if (role == "parentInverseMatrix" || role == "inheritsTransform")
        parentHelpers().insert(id);
}

void followParents(scene::Change c, NodeId id)
{
    using scene::Change;
    if (c == Change::Attrs || c == Change::Created)
        noteHelper(id);
    else if (c == Change::Value)
    {
        const PlugRef* p = graph().changedPlug();
        const Node* n = p ? graph().node(p->node) : nullptr;
        if (n && n->type().userOf && n->type().attrs[size_t(p->attr)].name == kMetaName)
            noteHelper(p->node);
    }
    else if (c == Change::Deleted)
        parentHelpers().erase(id);
    else if (c == Change::Cleared)
        parentHelpers().clear();
    // Undo and redo put a helper's connections back themselves.
    else if (c == Change::Reparented && !parentHelpers().empty() && !UndoStack::get().replaying())
        refreshParentHelpers(id);
}
} // namespace

void registerPlugKinds()
{
    static bool listening = false;
    if (!std::exchange(listening, true))
        graph().addListener(followParents, true);
    scene::data::registerKind("mayaLink", &LinkData::fromJson);
    if (!scene::types::find("mayaNode"))
    {
        scene::NodeType t;
        t.name = "mayaNode";
        t.doc = "A node Maya scripts keep data and connections on (network, controller, file), named by its Maya type.";
        t.create = [] { return std::make_unique<Node>(); };
        scene::types::registerType(std::move(t));
    }
    if (!scene::types::find("mayaShape"))
    {
        scene::NodeType t;
        t.name = "mayaShape";
        t.base = scene::types::find("transform");
        t.dag = true;
        t.doc = "A Maya shape Lila has no equivalent of (renderSphere, baseLattice), kept for the data and connections scripts put on it. It draws nothing.";
        t.create = [] { return std::make_unique<scene::Transform>(); };
        scene::types::registerType(std::move(t));
    }
}
NodeId makeFolliclePin(const Obj& follicle)
{
    const NodeId pin = makeHelper("surfacePin", graph().node(follicle.id)->name() + "_pin", "follicle", kNoNode);
    setOwner(pin, follicle.id);
    return pin;
}

NodeId folliclePin(NodeId follicle)
{
    for (NodeId h : userTypedNodes())
        if (meta(h).value("helper", "") == "follicle" && ownerOf(h) == follicle)
            return h;
    return kNoNode;
}

} // namespace lila::mayacompat
