#include "mayacompat/Scene.h"

#include "core/Log.h"
#include "scene/Components.h"
#include "scene/Light.h"
#include "scene/ObjectSets.h"
#include "scene/Transform.h"
#include "ops/Command.h"

#include <algorithm>
#include <format>
#include <set>
#include <unordered_map>

namespace lila::mayacompat
{
namespace
{
constexpr const char* kMetaAttr = "mayaData";

struct MetaEntry
{
    std::string text;
    json value = json::object();
};

std::unordered_map<NodeId, MetaEntry>& metaCache()
{
    static std::unordered_map<NodeId, MetaEntry> cache;
    return cache;
}

/** Shape names of combined nodes, kept in step with the graph by a listener. */
struct ShapeIndex
{
    std::unordered_map<std::string, std::set<NodeId>> byName;
    std::unordered_map<NodeId, std::string> names;
    bool built = false;

    void drop(NodeId id)
    {
        auto it = names.find(id);
        if (it == names.end())
            return;
        auto set = byName.find(it->second);
        set->second.erase(id);
        if (set->second.empty())
            byName.erase(set);
        names.erase(it);
    }

    void put(NodeId id)
    {
        drop(id);
        const Node* n = graph().node(id);
        if (!n || !bearsShape(*n) || isShapeOnly(*n))
            return;
        std::string name = shapeName(id);
        byName[name].insert(id);
        names[id] = std::move(name);
    }

    void build()
    {
        byName.clear();
        names.clear();
        built = true;
        for (NodeId id : graph().nodes())
            put(id);
    }
};

ShapeIndex& shapeIndex()
{
    static ShapeIndex index;
    static const Graph* listening = nullptr;
    Graph& g = graph();
    if (listening != &g)
    {
        listening = &g;
        index.built = false;
        g.addListener(
            [](scene::Change c, NodeId id) {
                using scene::Change;
                ShapeIndex& ix = index;
                if (!ix.built)
                    return;
                if (c == Change::Cleared || c == Change::Reset)
                {
                    ix.built = false;
                    metaCache().clear();
                }
                else if (c == Change::Deleted)
                {
                    ix.drop(id);
                    metaCache().erase(id);
                }
                else if (c == Change::Created || c == Change::Renamed || c == Change::Attrs)
                    ix.put(id);
            },
            true);
    }
    if (!index.built)
        index.build();
    return index;
}

std::vector<std::string_view> split(std::string_view s, char sep)
{
    std::vector<std::string_view> out;
    size_t start = 0;
    for (size_t i = 0; i <= s.size(); ++i)
        if (i == s.size() || s[i] == sep)
        {
            out.push_back(s.substr(start, i - start));
            start = i + 1;
        }
    return out;
}

bool hasGlob(std::string_view s)
{
    return s.find_first_of("*?") != std::string_view::npos;
}

struct TypeRow
{
    const char* maya;
    const char* lila;
    /** The types above it, nearest first, up to a name with a row of its own or a root. */
    const char* base;
};

const std::vector<TypeRow>& typeRows()
{
    static const std::vector<TypeRow> rows = {
        {"dagNode", "", "entity"},
        {"entity", "", "containerBase"},
        {"containerBase", "", ""},
        {"transform", "transform", "dagNode"},
        {"joint", "joint", "transform"},
        {"ikHandle", "ikHandle", "transform"},
        {"lodGroup", "lodGroup", "transform"},
        {"ikEffector", "", "transform"},
        {"shape", "", "dagNode"},
        {"geometryShape", "", "shape"},
        {"deformableShape", "", "geometryShape"},
        {"controlPoint", "", "deformableShape"},
        {"surfaceShape", "", "controlPoint"},
        {"curveShape", "", "controlPoint"},
        {"mesh", "mesh", "surfaceShape"},
        {"nurbsCurve", "curve", "curveShape"},
        {"lattice", "lattice", "controlPoint"},
        {"locator", "locator", "geometryShape"},
        {"camera", "camera", "shape"},
        {"imagePlane", "imagePlane", "geometryShape"},
        {"follicle", "locator", "shape"},
        {"light", "", "shape"},
        {"renderLight", "", "light"},
        {"nonAmbientLightShapeNode", "", "renderLight"},
        {"nonExtendedLightShapeNode", "", "nonAmbientLightShapeNode"},
        {"pointLight", "light", "nonExtendedLightShapeNode"},
        {"spotLight", "light", "nonExtendedLightShapeNode"},
        {"areaLight", "light", "nonExtendedLightShapeNode"},
        {"directionalLight", "light", "nonExtendedLightShapeNode"},
        {"ambientLight", "light", "renderLight"},
        {"constraint", "", "transform"},
        {"parentConstraint", "parentConstraint", "constraint"},
        {"pointConstraint", "pointConstraint", "constraint"},
        {"orientConstraint", "orientConstraint", "constraint"},
        {"aimConstraint", "aimConstraint", "constraint"},
        {"scaleConstraint", "scaleConstraint", "constraint"},
        {"poleVectorConstraint", "poleVectorConstraint", "pointConstraint"},
        {"objectSet", "objectSet", "entity"},
        {"shadingEngine", "objectSet", "objectSet"},
        {"displayLayer", "displayLayer", ""},
        {"shadingDependNode", "", ""},
        {"lambert", "material", "shadingDependNode"},
        {"reflect", "", "lambert"},
        {"blinn", "material", "reflect"},
        {"phong", "material", "reflect"},
        {"phongE", "material", "reflect"},
        {"surfaceShader", "material", "shadingDependNode"},
        {"standardSurface", "material", "shadingDependNode"},
        {"openPBRSurface", "material", "shadingDependNode"},
        {"geometryFilter", "", ""},
        {"skinCluster", "skinCluster", "geometryFilter"},
        {"blendShape", "morph", "geometryFilter"},
        {"deltaMush", "deltaMush", "geometryFilter"},
        {"wrap", "wrap", "geometryFilter"},
        {"softMod", "softMod", "geometryFilter"},
        {"cluster", "", "geometryFilter"},
        {"ffd", "ffd", "geometryFilter"},
        {"nonLinear", "", "geometryFilter"},
        {"animCurve", "", ""},
        {"animCurveTL", "animCurveTL", "animCurve"},
        {"animCurveTA", "animCurveTA", "animCurve"},
        {"animCurveTU", "animCurveTU", "animCurve"},
        {"animCurveUU", "animCurveUU", "animCurve"},
        {"animCurveUA", "animCurveUA", "animCurve"},
        {"animCurveUL", "animCurveUL", "animCurve"},
        {"animCurveUT", "animCurveUT", "animCurve"},
        {"renderSphere", "", "shape"},
        {"baseLattice", "", "shape"},
        {"animBlendNodeBase", "", ""},
        {"animBlendNodeAdditiveDL", "", "animBlendNodeBase"},
        {"animBlendVector", "animBlendVector", "animBlendNodeBase"},
        {"polyBase", "", ""},
        {"polyCreator", "", "polyBase"},
        {"polyPrimitive", "", "polyCreator"},
        {"polyCube", "polyCube", "polyPrimitive"},
        {"polySphere", "polySphere", "polyPrimitive"},
        {"polyCylinder", "polyCylinder", "polyPrimitive"},
        {"polyPlane", "polyPlane", "polyPrimitive"},
        {"polyCone", "polyCone", "polyPrimitive"},
        {"polyTorus", "polyTorus", "polyPrimitive"},
        // Lila's own quatSlerp is a function node with other plugs.
        {"quatSlerp", "mayaQuatSlerp", ""},
        {"lerp", "mayaLerp", ""},
    };
    return rows;
}

const TypeRow* typeRow(std::string_view maya)
{
    for (const TypeRow& r : typeRows())
        if (maya == r.maya)
            return &r;
    return nullptr;
}

/** Lila types that carry no Maya row of their own but a Maya name a script would know them by. */
std::string mayaTypeOfLila(const Node& n)
{
    static const std::unordered_map<std::string, std::string> names = {
        {"morph", "blendShape"},         {"curve", "nurbsCurve"},   
        {"animCurveRQ", "animCurveTA"},  {"surfacePin", "uvPin"},   {"animBlend", "animBlendNodeAdditiveDL"},
        {"material", "lambert"},        {"mayaQuatSlerp", "quatSlerp"}, {"mayaLerp", "lerp"},
    };
    const std::string& t = n.type().registered().name;
    for (const char* kind : {"bendDeformer", "twistDeformer", "taperDeformer", "flareDeformer", "squashDeformer", "sineDeformer", "waveDeformer"})
        if (t == kind)
            return "nonLinear";
    auto it = names.find(t);
    return it == names.end() ? t : it->second;
}

std::string lightType(const Node& n)
{
    using scene::lights::Kind;
    switch (Kind(n.as<int64_t>(n.type().attrIndex("lightType"))))
    {
    case Kind::Directional: return "directionalLight";
    case Kind::Spot: return "spotLight";
    case Kind::Area: return "areaLight";
    case Kind::Dome: return "ambientLight";
    default: return "pointLight";
    }
}

/** The blend a constraint goes through to share its channels with keys. */
bool isBlend(const Node& n)
{
    return n.type().registered().name.starts_with("animBlend");
}

/** Where a constraint sits in Maya's DAG: under the object it drives. */
NodeId constrained(const Node& n)
{
    const std::string& t = n.type().registered().name;
    if (!t.ends_with("Constraint"))
        return kNoNode;
    for (const auto& [dst, src] : graph().outgoing(n.id()))
        if (const Node* d = graph().node(dst.node); d && d->type().isA("transform"))
            return dst.node;
        else if (d && (isHelper(dst.node) || isBlend(*d)))
            for (const auto& [dst2, src2] : graph().outgoing(dst.node))
                if (const Node* d2 = graph().node(dst2.node); d2 && d2->type().isA("transform"))
                    return dst2.node;
    return kNoNode;
}

Obj main(NodeId id)
{
    const Node* n = graph().node(id);
    return {id, n && isShapeOnly(*n), -1};
}

/** Selected as shapes by a script, until the selection changes. */
struct SelectedShapes
{
    uint64_t serial = 0;
    std::set<NodeId> ids;
};

SelectedShapes& selectedShapes()
{
    static SelectedShapes s;
    return s;
}

void appendFind(std::vector<Obj>& out, const Obj& o)
{
    if (!isHelper(o.id) && std::ranges::find(out, o) == out.end())
        out.push_back(o);
}
} // namespace

const std::vector<Builtin>& builtins()
{
    static const std::vector<Builtin> list = {
        {"time1", "time", false},
        {"sequenceManager1", "sequenceManager", false},
        {"hardwareRenderingGlobals", "hardwareRenderingGlobals", false},
        {"renderPartition", "partition", false},
        {"renderGlobalsList1", "renderGlobalsList", false},
        {"defaultLightList1", "lightList", false},
        {"defaultShaderList1", "defaultShaderList", false},
        {"defaultTextureList1", "defaultTextureList", false},
        {"defaultRenderUtilityList1", "defaultRenderUtilityList", false},
        {"defaultRenderingList1", "defaultRenderingList", false},
        {"postProcessList1", "postProcessList", false},
        {"lambert1", "lambert", false},
        {"standardSurface1", "standardSurface", false},
        {"particleCloud1", "particleCloud", false},
        {"initialShadingGroup", "shadingEngine", false},
        {"initialParticleSE", "shadingEngine", false},
        {"defaultRenderGlobals", "renderGlobals", false},
        {"defaultResolution", "resolution", false},
        {"defaultObjectSet", "objectSet", false},
        {"defaultLightSet", "objectSet", false},
        {"defaultLayer", "displayLayer", false},
        {"layerManager", "displayLayerManager", false},
        {"defaultRenderLayer", "renderLayer", false},
        {"renderLayerManager", "renderLayerManager", false},
        {"lightLinker1", "lightLinker", false},
        {"persp", "transform", true},
        {"perspShape", "camera", true},
        {"top", "transform", true},
        {"topShape", "camera", true},
        {"front", "transform", true},
        {"frontShape", "camera", true},
        {"side", "transform", true},
        {"sideShape", "camera", true},
    };
    return list;
}

namespace
{
/** persp's pose where there is no viewport (lilabatch): Maya's own default view, looking at the origin. */
json& batchPersp()
{
    static const json initial = {{"target", {0.0, 0.0, 0.0}}, {"distance", std::sqrt(28.0 * 28.0 * 2.0 + 21.0 * 21.0)}, {"yaw", 45.0},
                                 {"pitch", glm::degrees(std::asin(-21.0 / std::sqrt(28.0 * 28.0 * 2.0 + 21.0 * 21.0)))}, {"focalLength", 35.0}};
    static json pose = initial;
    static const Graph* listening = nullptr;
    // A new scene starts from Maya's default view again.
    if (listening != &graph())
    {
        listening = &graph();
        pose = initial;
        graph().addListener([](scene::Change c, NodeId) {
            if (c == scene::Change::Cleared)
                pose = initial;
        });
    }
    return pose;
}

json perspPose()
{
    if (ops::find("viewCamera"))
    {
        try
        {
            const json state = ops::execute("viewCamera", json::object());
            if (state.contains("persp") && state["persp"].contains("target"))
                return state["persp"];
        }
        catch (const std::exception&)
        {
        }
    }
    return batchPersp();
}

/** Where a camera at yaw and pitch (degrees) looks: yaw turns about +Y from -Z, pitch tilts towards +Y. */
glm::dvec3 lookDirection(double yaw, double pitch)
{
    const double y = glm::radians(yaw), p = glm::radians(pitch);
    return {-std::sin(y) * std::cos(p), std::sin(p), -std::cos(y) * std::cos(p)};
}
} // namespace

glm::dmat4 DefaultCamera::matrix() const
{
    glm::dmat4 m = scene::eulerToMatrix(rotate, scene::RotateOrder::XYZ);
    m[3] = glm::dvec4(translate, 1.0);
    return m;
}

std::optional<DefaultCamera> defaultCamera(std::string_view name)
{
    if (name.ends_with("Shape"))
        name.remove_suffix(5);
    DefaultCamera c;
    if (name == "persp")
    {
        const json pose = perspPose();
        const glm::dvec3 target(pose["target"][0].get<double>(), pose["target"][1].get<double>(), pose["target"][2].get<double>());
        const double yaw = pose.value("yaw", 0.0), pitch = pose.value("pitch", 0.0);
        c.centerOfInterest = pose.value("distance", 1.0);
        c.translate = target - lookDirection(yaw, pitch) * c.centerOfInterest;
        c.rotate = {pitch, yaw, 0.0};
        c.focalLength = pose.value("focalLength", 35.0);
        return c;
    }
    // Maya's orthographic cameras stand 1000.1 units out along their axis.
    c.orthographic = true;
    c.centerOfInterest = 1000.1;
    if (name == "top")
        c.translate = {0.0, 1000.1, 0.0}, c.rotate = {-90.0, 0.0, 0.0};
    else if (name == "front")
        c.translate = {0.0, 0.0, 1000.1};
    else if (name == "side")
        c.translate = {1000.1, 0.0, 0.0}, c.rotate = {0.0, 90.0, 0.0};
    else
        return std::nullopt;
    return c;
}

void placePersp(const glm::dvec3& translate, const glm::dvec3& rotate, double centerOfInterest)
{
    if (std::abs(rotate.z) > 1e-9)
        throw Unsupported("rolling persp: Lila's perspective view keeps its horizon level");
    if (centerOfInterest <= 1e-6)
        throw CommandError("persp: centerOfInterest must be above 0");
    const glm::dvec3 target = translate + lookDirection(rotate.y, rotate.x) * centerOfInterest;
    if (ops::find("viewCamera"))
    {
        try
        {
            ops::execute("viewCamera", {{"eye", {translate.x, translate.y, translate.z}}, {"lookAt", {target.x, target.y, target.z}}});
            return;
        }
        catch (const CommandError&)
        {
        }
    }
    json& pose = batchPersp();
    pose["target"] = {target.x, target.y, target.z};
    pose["distance"] = centerOfInterest;
    pose["yaw"] = rotate.y;
    pose["pitch"] = rotate.x;
}

const json& meta(NodeId id)
{
    static const json empty = json::object();
    const Node* n = graph().node(id);
    if (!n || !n->type().userOf)
        return empty;
    const int attr = n->type().attrIndex(kMetaAttr);
    if (attr < 0)
        return empty;
    const std::string& text = n->as<std::string>(attr);
    MetaEntry& entry = metaCache()[id];
    if (entry.text != text)
    {
        entry.text = text;
        entry.value = json::parse(text, nullptr, false);
        if (!entry.value.is_object())
            entry.value = json::object();
    }
    return entry.value;
}

void setMeta(NodeId id, const std::string& key, json value)
{
    if (!graph().node(id))
        throw CommandError("A default node of Maya's can't be changed in Lila.");
    json m = meta(id);
    if (value.is_null())
        m.erase(key);
    else
        m[key] = std::move(value);
    Graph& g = graph();
    int attr = g.node(id)->type().attrIndex(kMetaAttr);
    if (attr < 0)
    {
        scene::AttrDef def{.name = kMetaAttr,
                           .type = PlugType::String,
                           .defaultValue = std::string(),
                           .flags = scene::AttrInput | scene::AttrStorable | scene::AttrHidden};
        def.doc = "Maya Compatibility: what Maya scripts know this node by.";
        attr = g.addAttr(id, std::move(def));
    }
    g.setValue({id, attr}, m.dump());
    shapeIndex().put(id);
}

bool isShapeOnly(const Node& n)
{
    return n.type().userOf && meta(n.id()).value("shapeOnly", false);
}

bool bearsShape(const Node& n)
{
    const scene::NodeType& t = n.type();
    return t.dag && (t.isA("mesh") || t.isA("curve") || t.isA("camera") || t.isA("light") || t.isA("locator") || t.isA("imagePlane") ||
                     t.isA("mayaShape"));
}

bool isHelper(NodeId id)
{
    const Node* n = graph().node(id);
    return n && (n->type().registered().name == "skinInfluence" || n->type().registered().name == "morphTarget" ||
                 (n->type().userOf && meta(id).contains("helper")));
}

std::string defaultShapeName(std::string_view transform)
{
    size_t digits = transform.size();
    while (digits > 0 && transform[digits - 1] >= '0' && transform[digits - 1] <= '9')
        --digits;
    return std::string(transform.substr(0, digits)) + "Shape" + std::string(transform.substr(digits));
}

std::string shapeName(NodeId id)
{
    const Node* n = graph().node(id);
    if (isShapeOnly(*n))
        return n->name();
    const std::string given = meta(id).value("shape", "");
    return given.empty() ? defaultShapeName(n->name()) : given;
}

bool globMatch(std::string_view p, std::string_view t)
{
    size_t pi = 0, ti = 0, star = std::string_view::npos, mark = 0;
    while (ti < t.size())
    {
        if (pi < p.size() && p[pi] == '*')
        {
            star = pi++;
            mark = ti;
        }
        else if (pi < p.size() && (p[pi] == '?' || p[pi] == t[ti]))
        {
            ++pi;
            ++ti;
        }
        else if (star != std::string_view::npos)
        {
            pi = star + 1;
            ti = ++mark;
        }
        else
            return false;
    }
    while (pi < p.size() && p[pi] == '*')
        ++pi;
    return pi == p.size();
}

namespace
{
/** Glob names: a namespace must match namespace by namespace, and "*" alone stays in the root namespace. */
bool nameGlob(std::string_view pattern, std::string_view name)
{
    const auto a = split(pattern, ':'), b = split(name, ':');
    if (a.size() != b.size())
        return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (!globMatch(a[i], b[i]))
            return false;
    return true;
}

bool pathGlob(const std::vector<std::string_view>& segs, bool absolute, const std::string& full)
{
    const std::vector<std::string_view> have = split(std::string_view(full).substr(full.starts_with('|') ? 1 : 0), '|');
    if (segs.size() > have.size() || (absolute && segs.size() != have.size()))
        return false;
    for (size_t i = 0; i < segs.size(); ++i)
        if (!nameGlob(segs[segs.size() - 1 - i], have[have.size() - 1 - i]))
            return false;
    return true;
}

std::string_view lastSegment(std::string_view path)
{
    const size_t bar = path.rfind('|');
    return bar == std::string_view::npos ? path : path.substr(bar + 1);
}
} // namespace

std::vector<Obj> findObjects(std::string_view given)
{
    std::vector<Obj> out;
    if (given.empty() || given == "|")
        return out;
    std::string cleaned;
    // ":name" is the root namespace's name, also inside a path.
    for (size_t i = 0; i < given.size(); ++i)
        if (!(given[i] == ':' && (i == 0 || given[i - 1] == '|')))
            cleaned += given[i];
    const std::string_view name = cleaned;

    if (hasGlob(name))
    {
        const bool absolute = name.starts_with('|');
        const std::vector<std::string_view> segs = split(absolute ? name.substr(1) : name, '|');
        for (const Obj& o : allObjects())
            if (nameGlob(segs.back(), shortName(o)) && pathGlob(segs, absolute, nameOf(o, true)))
                out.push_back(o);
        return out;
    }

    for (NodeId id : graph().findAll(name))
        appendFind(out, main(id));
    const std::string_view last = lastSegment(name);
    const ShapeIndex& ix = shapeIndex();
    if (auto it = ix.byName.find(std::string(last)); it != ix.byName.end())
    {
        const std::string_view prefix = last.size() == name.size() ? std::string_view() : name.substr(0, name.size() - last.size() - 1);
        const std::vector<NodeId> parents = prefix.empty() ? std::vector<NodeId>() : graph().findAll(prefix);
        for (NodeId id : it->second)
            if (prefix.empty() ? !name.starts_with('|') : std::ranges::find(parents, id) != parents.end())
                appendFind(out, {id, true, -1});
    }
    // Constraints are children in Maya's DAG and have no place in Lila's, so their paths need the parent checked by hand.
    if (out.empty() && last.size() != name.size())
        for (NodeId id : graph().findAll(last))
            if (const Obj o = main(id); constrained(*graph().node(id)) != kNoNode)
                if (pathGlob(split(name.starts_with('|') ? name.substr(1) : name, '|'), name.starts_with('|'), nameOf(o, true)))
                    appendFind(out, o);
    if (out.empty())
        for (size_t i = 0; i < builtins().size(); ++i)
        {
            const std::string b = builtins()[i].name;
            if (name == b || name == "|" + b || (b.ends_with("Shape") && last == b && nameOf({kNoNode, true, int(i)}, true).ends_with(name)))
                out.push_back({kNoNode, b.ends_with("Shape"), int(i)});
        }
    return out;
}

std::optional<Obj> tryObject(std::string_view name)
{
    const std::vector<Obj> found = findObjects(name);
    return found.empty() ? std::nullopt : std::optional(found.front());
}

Obj object(std::string_view name)
{
    const std::vector<Obj> found = findObjects(name);
    if (found.empty())
        throw CommandError(std::format("No object matches name: {}", name));
    if (found.size() > 1)
        throw CommandError(std::format("More than one object matches name: {}", name));
    return found.front();
}

std::string shortName(const Obj& o)
{
    if (o.builtin >= 0)
        return builtins()[size_t(o.builtin)].name;
    return o.shape ? shapeName(o.id) : graph().node(o.id)->name();
}

std::string nameOf(const Obj& o, bool full)
{
    if (o.builtin >= 0)
    {
        const Builtin& b = builtins()[size_t(o.builtin)];
        std::string n = b.name;
        if (!full || !b.dag)
            return n;
        return n.ends_with("Shape") ? "|" + n.substr(0, n.size() - 5) + "|" + n : "|" + n;
    }
    const Node* n = graph().node(o.id);
    if (!n)
        return {};
    if (!n->type().dag)
    {
        if (const NodeId under = constrained(*n); full && under != kNoNode)
            return graph().fullPath(under) + "|" + n->name();
        return n->name();
    }
    if (!o.shape || isShapeOnly(*n))
        return full ? graph().fullPath(o.id) : graph().path(o.id);
    const std::string shape = shapeName(o.id);
    if (full)
        return graph().fullPath(o.id) + "|" + shape;
    const ShapeIndex& ix = shapeIndex();
    auto it = ix.byName.find(shape);
    const bool unique = (it == ix.byName.end() || it->second.size() < 2) && graph().findAll(shape).empty();
    return unique ? shape : graph().path(o.id) + "|" + shape;
}

std::string typeOf(const Obj& o)
{
    if (o.builtin >= 0)
        return builtins()[size_t(o.builtin)].type;
    const Node& n = *graph().node(o.id);
    const bool bears = bearsShape(n);
    if (bears && !o.shape)
        return "transform";
    if (n.type().userOf)
        if (const std::string t = meta(o.id).value("type", ""); !t.empty())
            return t;
    if (bears)
    {
        if (n.type().isA("mayaShape"))
            return meta(o.id).value("type", "transform");
        if (n.type().isA("lattice"))
            return "lattice";
        if (n.type().isA("mesh"))
            return "mesh";
        if (n.type().isA("curve"))
            return "nurbsCurve";
        if (n.type().isA("camera"))
            return "camera";
        if (n.type().isA("light"))
            return lightType(n);
        if (n.type().isA("imagePlane"))
            return "imagePlane";
        return "locator";
    }
    return mayaTypeOfLila(n);
}

std::vector<std::string> inheritedTypes(const std::string& mayaType)
{
    std::vector<std::string> out{mayaType};
    for (const TypeRow* r = typeRow(mayaType); r && *r->base; r = typeRow(r->base))
        out.push_back(r->base);
    std::ranges::reverse(out);
    return out;
}

bool isOfType(const Obj& o, const std::string& mayaType)
{
    const std::vector<std::string> chain = inheritedTypes(typeOf(o));
    return mayaType == "dependNode" || mayaType == "node" || std::ranges::find(chain, mayaType) != chain.end();
}

/** Maya types whose names Lila's own nodes have, with other plugs and meanings: a script asking for Maya's gets none. */
bool lilaOwnName(std::string_view mayaType)
{
    static const std::set<std::string_view> names = {"sin", "cos", "tan", "asin", "acos", "atan", "atan2", "log", "rotateVector", "morph", "field"};
    return names.contains(mayaType);
}

std::string lilaTypeFor(const std::string& mayaType)
{
    if (const TypeRow* r = typeRow(mayaType))
        return r->lila;
    if (lilaOwnName(mayaType))
        return {};
    const scene::NodeType* t = scene::types::find(mayaType);
    return t && t->create ? mayaType : std::string();
}

std::vector<std::string> creatableTypes()
{
    std::set<std::string> out;
    for (const TypeRow& r : typeRows())
        if (*r.lila && scene::types::find(r.lila))
            out.insert(r.maya);
    for (const scene::NodeType* t : scene::types::all())
        if (t->create && !lilaOwnName(t->name) &&
            (typeRow(t->name) || std::ranges::none_of(typeRows(), [&](const TypeRow& r) { return t->name == r.lila; })))
            out.insert(t->name);
    return {out.begin(), out.end()};
}

bool isDag(const Obj& o)
{
    if (o.builtin >= 0)
        return builtins()[size_t(o.builtin)].dag;
    const Node* n = graph().node(o.id);
    return n->type().dag || constrained(*n) != kNoNode;
}

std::optional<Obj> parentOf(const Obj& o)
{
    if (o.builtin >= 0)
    {
        const std::string n = builtins()[size_t(o.builtin)].name;
        return n.ends_with("Shape") ? tryObject(n.substr(0, n.size() - 5)) : std::nullopt;
    }
    const Node* n = graph().node(o.id);
    if (o.shape && !isShapeOnly(*n))
        return Obj{o.id, false, -1};
    const NodeId p = n->type().dag ? graph().parent(o.id) : constrained(*n);
    return p == kNoNode ? std::nullopt : std::optional(Obj{p, false, -1});
}

std::vector<Obj> shapesOf(const Obj& o)
{
    std::vector<Obj> out;
    if (o.builtin >= 0 && builtins()[size_t(o.builtin)].dag && !std::string_view(builtins()[size_t(o.builtin)].name).ends_with("Shape"))
        if (std::optional<Obj> s = tryObject(std::string(builtins()[size_t(o.builtin)].name) + "Shape"))
            out.push_back(*s);
    if (o.builtin >= 0 || o.shape)
        return out;
    const Node* n = graph().node(o.id);
    if (bearsShape(*n))
        out.push_back({o.id, true, -1});
    for (NodeId c : graph().children(o.id))
        if (isShapeOnly(*graph().node(c)))
            out.push_back({c, true, -1});
    return out;
}

std::vector<Obj> childrenOf(const Obj& o)
{
    std::vector<Obj> out = shapesOf(o);
    if (o.builtin >= 0 || o.shape || !graph().node(o.id)->type().dag)
        return out;
    for (NodeId c : graph().children(o.id))
        if (!isShapeOnly(*graph().node(c)) && !isHelper(c))
            out.push_back({c, false, -1});
    for (const auto& [dst, src] : graph().incoming(o.id))
    {
        NodeId from = src.node;
        if (const Node* fromNode = graph().node(from); isHelper(from) || (fromNode && isBlend(*fromNode)))
            for (const auto& [d2, s2] : graph().incoming(from))
                if (constrained(*graph().node(s2.node)) == o.id)
                    from = s2.node;
        if (const Node* n = graph().node(from); n && !n->type().dag && constrained(*n) == o.id)
            if (const Obj c{from, false, -1}; std::ranges::find(out, c) == out.end())
                out.push_back(c);
    }
    return out;
}

std::vector<Obj> rootObjects()
{
    std::vector<Obj> out;
    for (NodeId id : graph().roots())
        if (graph().node(id)->type().dag && !isHelper(id))
            out.push_back(main(id));
    return out;
}

void walk(const Obj& o, const std::function<void(const Obj&)>& visit)
{
    visit(o);
    for (const Obj& c : childrenOf(o))
        walk(c, visit);
}

std::vector<Obj> allObjects()
{
    std::vector<Obj> out;
    for (NodeId id : graph().nodes())
    {
        if (isHelper(id))
            continue;
        const Node* n = graph().node(id);
        out.push_back(main(id));
        if (bearsShape(*n) && !isShapeOnly(*n))
            out.push_back({id, true, -1});
    }
    return out;
}

NodeId makeNode(const std::string& lilaType, const std::string& name, NodeId parent)
{
    const scene::NodeType* t = scene::types::find(lilaType);
    if (!t)
        throw Unsupported(std::format("node type '{}'", lilaType));
    return graph().createNode(*t, name, parent, false)->id();
}

NodeId makeHelper(const std::string& lilaType, const std::string& name, const std::string& role, NodeId owner)
{
    const NodeId id = makeNode(lilaType, name);
    setMeta(id, "helper", role);
    if (owner != kNoNode)
        setMeta(id, "owner", graph().node(owner)->name());
    return id;
}

namespace
{
std::unordered_map<NodeId, NodeId>& splits()
{
    static std::unordered_map<NodeId, NodeId> s;
    return s;
}
} // namespace

Obj redirected(const Obj& o)
{
    const Node* n = o.builtin < 0 ? graph().node(o.id) : nullptr;
    if (!n || !isShapeOnly(*n) || o.shape)
        return o;
    auto it = splits().find(o.id);
    return it != splits().end() && graph().node(it->second) ? Obj{it->second, false, -1} : o;
}

NodeId splitShape(NodeId id)
{
    Graph& g = graph();
    Node* n = g.node(id);
    if (isShapeOnly(*n))
        return id;
    const std::string name = n->name();
    const std::string shape = shapeName(id);
    const NodeId parent = g.parent(id);
    size_t index = SIZE_MAX;
    if (parent != kNoNode)
    {
        const std::vector<NodeId>& siblings = g.children(parent);
        index = size_t(std::ranges::find(siblings, id) - siblings.begin());
    }
    const std::vector<NodeId> selection = g.selection();
    g.rename(id, shape);
    const NodeId xf = makeNode("transform", name, parent);
    if (index != SIZE_MAX)
        g.setParent(xf, parent, false, index);

    // Values and connections of everything a plain transform has move to the new node; the shape keeps identity.
    using scene::Transform;
    std::vector<std::pair<PlugRef, PlugRef>> in, out;
    for (const auto& c : g.incoming(id))
        if (c.first.attr < Transform::kCount)
            in.push_back(c);
    for (const auto& c : g.outgoing(id))
        if (c.second.attr < Transform::kCount && c.second.attr != Transform::kWorldMatrix)
            out.push_back(c);
    for (const auto& [dst, src] : in)
        g.disconnect(dst);
    for (int a = 0; a < Transform::kCount; ++a)
    {
        const scene::AttrDef& def = n->type().attrs[size_t(a)];
        if (!(def.flags & scene::AttrInput) || a == Transform::kSpaceFrames || a == Transform::kLinkId || a == Transform::kDisplayLayer)
            continue;
        if (n->lockMask(a))
            g.setLocked({id, a}, false);
        const PlugValue v = g.storedValue({id, a});
        if (v == def.defaultValue)
            continue;
        g.setValue({xf, a}, v);
        g.setValue({id, a}, def.defaultValue);
    }
    for (const auto& [dst, src] : in)
        g.connect(src, {xf, dst.attr, dst.component, dst.element}, true);
    for (const auto& [dst, src] : out)
    {
        g.disconnect(dst);
        g.connect({xf, src.attr, src.component, src.element}, dst, true);
    }
    for (NodeId c : std::vector<NodeId>(g.children(id)))
        g.setParent(c, xf, false);
    // Added attributes belong to the transform unless they were put on the shape.
    for (int a = int(n->type().attrs.size()) - 1; a >= 0; --a)
    {
        const scene::AttrDef def = n->type().attrs[size_t(a)];
        if (!(def.flags & scene::AttrUser) || def.name == kMetaAttr || def.name.starts_with("shape_"))
            continue;
        const PlugValue v = g.storedValue({id, a});
        std::vector<std::pair<PlugRef, PlugRef>> links;
        for (const auto& c : g.incoming(id))
            if (c.first.attr == a)
                links.push_back(c);
        const size_t inputs = links.size();
        for (const auto& c : g.outgoing(id))
            if (c.second.attr == a)
                links.push_back(c);
        for (const auto& l : links)
            g.disconnect(l.first);
        g.deleteAttr({id, a});
        const int b = g.addAttr(xf, def);
        if (!(def.flags & scene::AttrArray))
            g.setValue({xf, b}, v);
        for (size_t i = 0; i < links.size(); ++i)
        {
            auto [dst, src] = links[i];
            (i < inputs ? dst : src).node = xf;
            (i < inputs ? dst : src).attr = b;
            g.connect(src, dst, true);
        }
    }
    const json attrs = meta(id).value("attrs", json());
    setMeta(id, "shape", nullptr);
    setMeta(id, "attrs", nullptr);
    setMeta(id, "shapeOnly", true);
    splits()[id] = xf;
    if (!attrs.is_null())
        setMeta(xf, "attrs", attrs);
    g.setParent(id, xf, false, 0);
    std::vector<NodeId> now;
    for (NodeId s : selection)
        now.push_back(s == id ? xf : s);
    if (now != selection)
        g.select(now);
    return id;
}

std::vector<Obj> objects(const std::vector<std::string>& names, bool orSelection)
{
    if (names.empty())
        return orSelection ? selectedObjects() : std::vector<Obj>();
    std::vector<Obj> out;
    for (const std::string& name : names)
    {
        const std::string node = splitPlug(name).first;
        std::vector<Obj> found = findObjects(node);
        if (found.empty())
            throw CommandError(std::format("No object matches name: {}", name));
        if (found.size() > 1 && !hasGlob(node))
            throw CommandError(std::format("More than one object matches name: {}", name));
        for (const Obj& o : found)
            out.push_back(o);
    }
    return out;
}

std::vector<Obj> selectedObjects()
{
    Graph& g = graph();
    const SelectedShapes& shapes = selectedShapes();
    std::vector<Obj> out;
    for (NodeId id : g.selection())
    {
        const Node* n = g.node(id);
        const bool asShape = shapes.serial == g.selectionSerial() && shapes.ids.contains(id);
        if (isShapeOnly(*n) && !asShape && g.parent(id) != kNoNode)
        {
            if (const Obj p{g.parent(id), false, -1}; std::ranges::find(out, p) == out.end())
                out.push_back(p);
        }
        else
            out.push_back({id, asShape, -1});
    }
    return out;
}

void selectObjects(const std::vector<Obj>& objs, bool keepComponents)
{
    std::vector<NodeId> ids;
    std::set<NodeId> shapes;
    for (const Obj& o : objs)
    {
        if (o.builtin >= 0)
            continue;
        if (o.shape)
            shapes.insert(o.id);
        if (std::ranges::find(ids, o.id) == ids.end())
            ids.push_back(o.id);
    }
    if (!keepComponents && ids != graph().selection() && scene::components::mode() != scene::ComponentMode::Object)
    {
        scene::components::clear();
        scene::components::setModeUndoable(scene::ComponentMode::Object);
    }
    graph().select(ids);
    selectedShapes() = {graph().selectionSerial(), std::move(shapes)};
}

std::vector<std::string> selectedComponents()
{
    namespace c = scene::components;
    std::vector<std::string> out;
    const auto add = [&](scene::ComponentMode kind, const char* name, NodeId id) {
        const c::Ids ids = c::selected(id, kind);
        for (size_t i = 0; i < ids.size();)
        {
            size_t j = i;
            while (j + 1 < ids.size() && ids[j + 1] == ids[j] + 1)
                ++j;
            out.push_back(i == j ? std::format("{}.{}[{}]", graph().path(id), name, ids[i])
                                 : std::format("{}.{}[{}:{}]", graph().path(id), name, ids[i], ids[j]));
            i = j + 1;
        }
    };
    std::set<NodeId> holders;
    for (const scene::ComponentMode kind : {scene::ComponentMode::Vertex, scene::ComponentMode::Edge, scene::ComponentMode::Face})
        for (const auto& [id, ids] : c::selected(kind))
            if (!ids.empty())
                holders.insert(id);
    for (NodeId id : holders)
        if (const Node* n = graph().node(id); n && n->type().isA("mesh"))
        {
            add(scene::ComponentMode::Vertex, "vtx", id);
            add(scene::ComponentMode::Edge, "e", id);
            add(scene::ComponentMode::Face, "f", id);
        }
    return out;
}

std::pair<std::string, std::string> splitPlug(std::string_view path)
{
    const size_t dot = path.find('.');
    if (dot == std::string_view::npos)
        return {std::string(path), {}};
    return {std::string(path.substr(0, dot)), std::string(path.substr(dot + 1))};
}

std::optional<std::array<int, 3>> latticeDivisions(const Obj& o)
{
    Graph& g = graph();
    const Node* n = g.node(o.id);
    if (!n || !n->type().isA("lattice"))
        return std::nullopt;
    for (const auto& [dst, src] : g.outgoing(o.id))
        if (const Node* d = g.node(dst.node); d && d->type().registered().name == "ffd" && d->type().attrs[size_t(dst.attr)].name == "lattice")
        {
            const glm::dvec3 v = d->as<glm::dvec3>(d->type().attrIndex("divisions"));
            return std::array<int, 3>{int(v.x), int(v.y), int(v.z)};
        }
    return std::nullopt;
}

std::optional<std::vector<int64_t>> latticePoints(const Obj& o, std::string_view part)
{
    if (!part.starts_with("pt[") || std::ranges::count(part, '[') != 3)
        return std::nullopt;
    const std::optional<std::array<int, 3>> n = latticeDivisions(o);
    if (!n)
        return std::nullopt;
    std::array<std::pair<int64_t, int64_t>, 3> spans;
    size_t at = 0;
    for (int axis = 0; axis < 3; ++axis)
    {
        const size_t open = part.find('[', at), close = part.find(']', open);
        if (open == std::string_view::npos || close == std::string_view::npos)
            return std::nullopt;
        const std::string inner(part.substr(open + 1, close - open - 1));
        const size_t colon = inner.find(':');
        const int64_t last = (*n)[size_t(axis)] - 1;
        spans[size_t(axis)] = inner == "*" ? std::pair<int64_t, int64_t>{0, last}
                              : colon == std::string::npos
                                  ? std::pair<int64_t, int64_t>{std::atoll(inner.c_str()), std::atoll(inner.c_str())}
                                  : std::pair<int64_t, int64_t>{std::atoll(inner.c_str()), std::atoll(inner.c_str() + colon + 1)};
        spans[size_t(axis)].second = std::min(spans[size_t(axis)].second, last);
        at = close + 1;
    }
    std::vector<int64_t> out;
    for (int64_t u = spans[2].first; u <= spans[2].second; ++u)
        for (int64_t t = spans[1].first; t <= spans[1].second; ++t)
            for (int64_t s = spans[0].first; s <= spans[0].second; ++s)
                out.push_back(s + (*n)[0] * (t + (*n)[1] * u));
    std::ranges::sort(out);
    return out;
}

std::string componentKind(std::string_view part)
{
    const size_t open = part.find('[');
    if (open == std::string_view::npos)
        return {};
    const std::string_view head = part.substr(0, open);
    for (const char* k : {"vtx", "e", "f", "map", "cv", "ep", "u", "pt", "vtxFace", "uv", "cp", "controlPoints"})
        if (head == k)
            return std::string(head);
    return {};
}

std::function<void(NodeId)>& beforeDelete()
{
    static std::function<void(NodeId)> fn;
    return fn;
}

void printWarning(const std::string& text)
{
    log::write(LogLevel::Warning, "# Warning: " + text + " #\n");
}

void warnOnce(const std::string& text)
{
    static std::set<std::string> said;
    if (said.insert(text).second)
        printWarning(text);
}
} // namespace lila::mayacompat
