#include "mayacompat/Commands.h"
#include "mayacompat/Plugs.h"

#include "curve/CurveNodes.h"
#include "geo/Mesh.h"
#include "scene/Components.h"
#include "scene/MeshNodes.h"
#include "scene/Modifiers.h"
#include "scene/Rig.h"
#include "scene/RigUtil.h"
#include "scene/Transform.h"

#include <glm/gtc/matrix_transform.hpp>

#include <algorithm>
#include <format>
#include <limits>

namespace lila::mayacompat
{
namespace
{
namespace xf
{
using T = FlagType;
using scene::RotateOrder;
using scene::Transform;

constexpr const char* kOrders[] = {"xyz", "yzx", "zxy", "xzy", "yxz", "zyx"};

glm::dvec3 vec(const json& j)
{
    return {j[0].get<double>(), j[1].get<double>(), j[2].get<double>()};
}

json list(const glm::dvec3& v)
{
    return json::array({v.x, v.y, v.z});
}

glm::dmat4 matrixAt(NodeId id, int attr)
{
    return std::get<glm::dmat4>(graph().value({id, attr}));
}

/** The frame translate lives in: the parent's world matrix times the offset parent matrix. */
glm::dmat4 frameOf(NodeId id)
{
    graph().evaluateUpstream({id});
    return graph().node(id)->as<glm::dmat4>(Transform::kParentMatrix);
}

glm::dvec3 stored(NodeId id, int attr)
{
    return std::get<glm::dvec3>(graph().value({id, attr}));
}

RotateOrder orderOf(NodeId id)
{
    return RotateOrder(graph().node(id)->as<int64_t>(Transform::kRotateOrder));
}

/** Sets a vector channel by channel so locked or driven components fail only when they would change. */
void setVec(NodeId id, int attr, const glm::dvec3& v)
{
    Graph& g = graph();
    const glm::dvec3 now = stored(id, attr);
    for (int c = 0; c < 3; ++c)
        if (now[c] != v[c])
        {
            const PlugRef p{id, attr, c};
            const auto driven = [&](const PlugRef& q) {
                const std::optional<PlugRef> s = g.source(q);
                return s && !posable({s->node, false});
            };
            if (g.isLocked(p) || driven(p) || driven({id, attr}))
                throw CommandError(std::format("The attribute '{}' is locked or connected and cannot be modified.", g.plugName(p)));
            g.setValue(p, v[c]);
        }
}

glm::dmat3 preOf(NodeId id)
{
    return glm::dmat3(dynamic_cast<const Transform&>(*graph().node(id)).preRotation());
}

glm::dmat3 axisOf(NodeId id)
{
    return glm::dmat3(dynamic_cast<const Transform&>(*graph().node(id)).rotateAxisMatrix());
}

glm::dmat3 rotationOf(const glm::dmat4& m)
{
    return scene::rigutil::orthonormal(glm::dmat3(m));
}

glm::dvec3 worldRotation(NodeId id)
{
    return scene::matrixToEuler(rotationOf(matrixAt(id, Transform::kWorldMatrix)), orderOf(id));
}

void setWorldRotation(NodeId id, const glm::dmat3& world)
{
    const glm::dmat3 local = glm::transpose(preOf(id)) * glm::transpose(rotationOf(frameOf(id))) * world * glm::transpose(axisOf(id));
    setVec(id, Transform::kRotate, scene::eulerNear(local, orderOf(id), stored(id, Transform::kRotate)));
}

glm::dvec3 worldPivot(NodeId id, int attr)
{
    return glm::dvec3(matrixAt(id, Transform::kWorldMatrix) * glm::dvec4(stored(id, attr), 1.0));
}

/** Moves a pivot; with preserve the pivot translate makes up for it and the object stays. */
void setPivot(NodeId id, int attr, const glm::dvec3& p, bool preserve)
{
    const glm::dvec3 before = glm::dvec3(matrixAt(id, Transform::kMatrix)[3]);
    setVec(id, attr, p);
    if (!preserve)
        return;
    const int comp = attr == Transform::kRotatePivot ? Transform::kRotatePivotTranslate : Transform::kScalePivotTranslate;
    const glm::dvec3 moved = glm::dvec3(matrixAt(id, Transform::kMatrix)[3]) - before;
    if (glm::length(moved) < 1e-13)
        return;
    glm::dvec3 fix = moved;
    if (attr == Transform::kScalePivot)
    {
        const glm::dmat3 r = preOf(id) * glm::dmat3(scene::eulerToMatrix(stored(id, Transform::kRotate), orderOf(id))) * axisOf(id);
        fix = glm::transpose(r) * moved;
    }
    setVec(id, comp, stored(id, comp) - fix);
}

/** A matrix given as 16 numbers in Maya's row order. */
glm::dmat4 matrixFrom(const json& v)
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
        throw CommandError("xform: a matrix takes 16 values");
    glm::dmat4 m;
    for (int c = 0; c < 4; ++c)
        for (int r = 0; r < 4; ++r)
            m[c][r] = flat[size_t(c * 4 + r)].get<double>();
    return m;
}

json matrixList(const glm::dmat4& m)
{
    json out = json::array();
    for (int c = 0; c < 4; ++c)
        for (int r = 0; r < 4; ++r)
            out.push_back(m[c][r]);
    return out;
}

// ------------------------------------------------------------------------------------------------ points

/** Points a component string names: the node holding them and their ids in its point provider or mesh. */
struct Points
{
    NodeId node = kNoNode;
    bool curve = false;
    std::vector<uint32_t> ids;
};

std::optional<Points> pointsNamed(const std::string& text)
{
    const auto [node, part] = splitPlug(text);
    const std::string kind = part.empty() ? std::string() : componentKind(part);
    if (kind.empty())
        return std::nullopt;
    json names = execute("ls", json::array({text}), {{"flatten", true}, {"long", true}});
    if (names.empty())
        throw CommandError(std::format("No object matches name: {}", text));
    Points p;
    Obj o = object(node);
    if (!o.shape)
    {
        const std::vector<Obj> shapes = shapesOf(o);
        o = shapes.at(0);
    }
    p.node = o.id;
    p.curve = graph().node(o.id)->type().isA("curve");
    std::vector<uint32_t> ids;
    for (const json& n : names)
    {
        const std::string s = n.get<std::string>();
        ids.push_back(uint32_t(std::atoi(s.c_str() + s.rfind('[') + 1)));
    }
    if (p.curve)
    {
        if (kind != "cv" && kind != "cp" && kind != "controlPoints")
            throw Unsupported(std::format("'{}' as points", text));
        const curve::Splines& splines = curve::shapeSplines(graph(), o.id);
        for (uint32_t id : ids)
        {
            size_t s = 0, at = id;
            while (s < splines.size() && at >= splines[s].points.size())
                at -= splines[s++].points.size();
            p.ids.push_back(curve::componentId(s, at, curve::PointRole::Point));
        }
        return p;
    }
    if (kind == "vtx" || kind == "pt" || kind == "cp" || kind == "controlPoints")
        p.ids = ids;
    else
    {
        const scene::MeshPtr mesh = std::get<scene::MeshPtr>(graph().value({o.id, scene::MeshNode::kOutMesh}));
        const scene::ComponentMode from = kind == "e" ? scene::ComponentMode::Edge : scene::ComponentMode::Face;
        if (kind != "e" && kind != "f")
            throw Unsupported(std::format("'{}' as points", text));
        p.ids = scene::components::convert(*mesh, from, ids, scene::ComponentMode::Vertex, true);
    }
    return p;
}

std::vector<glm::dvec3> positions(const Points& p)
{
    std::vector<glm::dvec3> out;
    if (p.curve)
    {
        const curve::Splines& splines = curve::shapeSplines(graph(), p.node);
        for (uint32_t id : p.ids)
        {
            size_t s = 0, at = 0;
            curve::PointRole role{};
            curve::decodeComponent(id, &s, &at, &role);
            out.push_back(splines[s].points[at]);
        }
        return out;
    }
    const scene::MeshPtr mesh = std::get<scene::MeshPtr>(graph().value({p.node, scene::MeshNode::kOutMesh}));
    for (uint32_t id : p.ids)
        out.push_back(mesh->position(geo::Index(id)));
    return out;
}

void setPositions(const Points& p, const std::vector<glm::dvec3>& to)
{
    Graph& g = graph();
    if (p.curve)
    {
        std::vector<std::pair<uint32_t, glm::dvec3>> moves;
        for (size_t i = 0; i < p.ids.size(); ++i)
            moves.emplace_back(p.ids[i], to[i]);
        if (const scene::components::PointProvider* provider = scene::components::pointProvider(*g.node(p.node)))
            provider->setPoints(g, p.node, moves);
        return;
    }
    const PlugRef base = scene::modifiers::editPlug(g, p.node);
    const scene::MeshPtr now = std::get<scene::MeshPtr>(g.value(base));
    if (!now)
        throw CommandError(std::format("{} has no mesh", g.path(p.node)));
    auto edited = std::make_shared<geo::Mesh>(*now, geo::Mesh::Share{});
    const std::span<glm::dvec3> points = edited->positions();
    for (size_t i = 0; i < p.ids.size(); ++i)
        if (edited->pointValid(geo::Index(p.ids[i])))
            points[p.ids[i]] = to[i];
    g.setValue(base, scene::MeshPtr(std::move(edited)));
}

json pointPosition(Call& c)
{
    const std::vector<std::string> names = c.names();
    if (names.empty())
        throw CommandError("pointPosition: expected a point");
    glm::dvec3 at(0.0);
    glm::dmat4 world(1.0);
    if (const std::optional<Points> p = pointsNamed(names[0]))
    {
        at = positions(*p).at(0);
        world = matrixAt(p->node, Transform::kWorldMatrix);
    }
    else
    {
        const Obj o = object(splitPlug(names[0]).first);
        world = matrixAt(o.id, Transform::kWorldMatrix);
        at = stored(o.id, Transform::kRotatePivot);
    }
    return list(c.on("local") ? at : glm::dvec3(world * glm::dvec4(at, 1.0)));
}

// ------------------------------------------------------------------------------------------------ xform

NodeId transformOf(const Obj& o)
{
    if (o.builtin >= 0)
        throw Unsupported(std::format("'{}'", nameOf(o)));
    const NodeId id = o.shape ? (isShapeOnly(*graph().node(o.id)) ? graph().parent(o.id) : o.id) : o.id;
    if (!graph().node(id)->type().dag)
        throw CommandError(std::format("{} is not a transform", nameOf(o)));
    return id;
}

json queryPoints(const std::vector<std::string>& names, bool world)
{
    json out = json::array();
    for (const std::string& n : names)
    {
        const Points p = *pointsNamed(n);
        const glm::dmat4 m = world ? matrixAt(p.node, Transform::kWorldMatrix) : glm::dmat4(1.0);
        for (const glm::dvec3& v : positions(p))
        {
            const glm::dvec3 w = glm::dvec3(m * glm::dvec4(v, 1.0));
            for (int i = 0; i < 3; ++i)
                out.push_back(w[i]);
        }
    }
    return out;
}

json worldBox(NodeId id, bool worldSpace)
{
    json box = execute("exactWorldBoundingBox", json::array({graph().fullPath(id)}), json::object());
    if (worldSpace)
        return box;
    // Object space is the parent's space, as boundingBoxMin/Max are.
    const json mn = getValue(plug(graph().fullPath(id) + ".boundingBoxMin"))[0]["__tuple__"];
    const json mx = getValue(plug(graph().fullPath(id) + ".boundingBoxMax"))[0]["__tuple__"];
    return json::array({mn[0], mn[1], mn[2], mx[0], mx[1], mx[2]});
}

/** A default camera has no parent, so world and local are the same. */
json queryDefaultCamera(Call& c, const DefaultCamera& cam)
{
    if (c.on("matrix"))
        return matrixList(cam.matrix());
    if (c.on("translation"))
        return list(cam.translate);
    if (c.on("rotation") || c.on("euler"))
        return list(cam.rotate);
    if (c.on("scale"))
        return list(glm::dvec3(1.0));
    throw Unsupported("cmds.xform: on Maya's default cameras, queries other than translation, rotation, scale and matrix");
}

/** persp moves the viewport's perspective camera; translation and rotation only, which are the same in world and object space. */
void moveDefaultCamera(Call& c, const std::string& name, DefaultCamera cam)
{
    if (!name.starts_with("persp"))
        throw Unsupported(std::format("moving Maya's default camera '{}': Lila's orthographic views stand still", name));
    for (const char* f : {"matrix", "scale", "shear", "rotateAxis", "rotateOrder", "pivots", "rotatePivot", "scalePivot"})
        if (c.has(f))
            throw Unsupported(std::format("cmds.xform: '{}' on Maya's default cameras", f));
    const bool relative = c.on("relative");
    if (c.has("translation"))
        cam.translate = vec(c.flags["translation"]) + (relative ? cam.translate : glm::dvec3(0.0));
    if (c.has("rotation"))
        cam.rotate = vec(c.flags["rotation"]) + (relative ? cam.rotate : glm::dvec3(0.0));
    placePersp(cam.translate, cam.rotate, cam.centerOfInterest);
}

json queryXform(Call& c, NodeId id)
{
    const bool world = c.on("worldSpace");
    if (c.on("matrix"))
        return matrixList(matrixAt(id, world ? Transform::kWorldMatrix : Transform::kMatrix));
    if (c.on("translation"))
        return list(world ? glm::dvec3(frameOf(id) * glm::dvec4(stored(id, Transform::kTranslate), 1.0)) : stored(id, Transform::kTranslate));
    if (c.on("rotation") || c.on("euler"))
        return list(world ? worldRotation(id) : stored(id, Transform::kRotate));
    if (c.on("scale"))
    {
        if (!world)
            return list(stored(id, Transform::kScale));
        const glm::dmat4 m = matrixAt(id, Transform::kWorldMatrix);
        return list({glm::length(m[0]), glm::length(m[1]), glm::length(m[2])});
    }
    if (c.on("shear"))
        return list(glm::dvec3(0.0));
    if (c.on("rotatePivot"))
        return list(world ? worldPivot(id, Transform::kRotatePivot) : stored(id, Transform::kRotatePivot));
    if (c.on("scalePivot"))
        return list(world ? worldPivot(id, Transform::kScalePivot) : stored(id, Transform::kScalePivot));
    if (c.on("pivots"))
    {
        json out = list(world ? worldPivot(id, Transform::kRotatePivot) : stored(id, Transform::kRotatePivot));
        for (const json& v : list(world ? worldPivot(id, Transform::kScalePivot) : stored(id, Transform::kScalePivot)))
            out.push_back(v);
        return out;
    }
    if (c.on("rotateTranslation"))
        return list(stored(id, Transform::kRotatePivotTranslate));
    if (c.on("scaleTranslation"))
        return list(stored(id, Transform::kScalePivotTranslate));
    if (c.on("rotateAxis"))
        return list(stored(id, Transform::kRotateAxis));
    if (c.on("rotateOrder"))
        return kOrders[size_t(orderOf(id))];
    if (c.on("boundingBox") || c.on("boundingBoxInvisible"))
        return worldBox(id, world);
    throw CommandError("xform: expected a flag to query");
}

json xform(Call& c)
{
    // Any unambiguous start of a flag's name is that flag.
    if (c.has("translate"))
        c.flags["translation"] = c.flags["translate"];
    Graph& g = graph();
    std::vector<std::string> names = c.names();
    const bool onPoints = !names.empty() && !componentKind(splitPlug(names[0]).second).empty();
    if (c.mode == Query)
    {
        if (onPoints)
            return queryPoints(names, c.on("worldSpace"));
        const std::vector<Obj> objs = objects(names);
        if (objs.empty())
            throw CommandError("xform: No object specified or selected.");
        if (objs.front().builtin >= 0)
            if (const std::optional<DefaultCamera> cam = defaultCamera(nameOf(objs.front())))
                return queryDefaultCamera(c, *cam);
        return queryXform(c, transformOf(objs.front()));
    }
    const bool world = c.on("worldSpace"), relative = c.on("relative");
    if (onPoints)
    {
        for (const std::string& n : names)
        {
            const Points p = *pointsNamed(n);
            if (!c.has("translation"))
                throw Unsupported("cmds.xform: components take only translation");
            const glm::dmat4 m = world ? matrixAt(p.node, Transform::kWorldMatrix) : glm::dmat4(1.0);
            const glm::dvec3 t = vec(c.flags["translation"]);
            std::vector<glm::dvec3> to = positions(p);
            for (glm::dvec3& v : to)
            {
                const glm::dvec3 w = glm::dvec3(m * glm::dvec4(v, 1.0));
                v = glm::dvec3(glm::inverse(m) * glm::dvec4(relative ? w + t : t, 1.0));
            }
            setPositions(p, to);
        }
        return nullptr;
    }
    for (const Obj& o : objects(names))
    {
        if (o.builtin >= 0)
            if (std::optional<DefaultCamera> cam = defaultCamera(nameOf(o)))
            {
                moveDefaultCamera(c, nameOf(o), *cam);
                continue;
            }
        const NodeId id = transformOf(o);
        if (c.has("rotateOrder"))
        {
            const std::string want = c.get<std::string>("rotateOrder");
            const auto it = std::ranges::find(kOrders, want, [](const char* s) { return std::string(s); });
            if (it == std::end(kOrders))
                throw CommandError(std::format("xform: unknown rotate order '{}'", want));
            const glm::dmat3 r = glm::dmat3(scene::eulerToMatrix(stored(id, Transform::kRotate), orderOf(id)));
            g.setValue({id, Transform::kRotateOrder}, int64_t(it - std::begin(kOrders)));
            if (!c.has("preserve") || c.on("preserve"))
                setVec(id, Transform::kRotate, scene::matrixToEuler(r, orderOf(id)));
        }
        if (c.has("rotateAxis"))
            setVec(id, Transform::kRotateAxis, vec(c.flags["rotateAxis"]));
        if (c.has("matrix"))
        {
            const glm::dmat4 m = matrixFrom(c.flags["matrix"]);
            Transform::setLocalMatrix(g, id, world ? glm::inverse(frameOf(id)) * m : m);
        }
        if (c.has("scale"))
        {
            glm::dvec3 s = vec(c.flags["scale"]);
            if (relative)
                s *= stored(id, Transform::kScale);
            else if (world)
            {
                const glm::dmat4 f = frameOf(id);
                s /= glm::dvec3(glm::length(f[0]), glm::length(f[1]), glm::length(f[2]));
            }
            setVec(id, Transform::kScale, s);
        }
        if (c.has("shear") && vec(c.flags["shear"]) != glm::dvec3(0.0))
            throw Unsupported("cmds.xform: shear");
        if (c.has("rotation"))
        {
            const glm::dvec3 r = vec(c.flags["rotation"]);
            if (world)
            {
                const glm::dmat3 add = glm::dmat3(scene::eulerToMatrix(r, orderOf(id)));
                setWorldRotation(id, relative ? add * rotationOf(matrixAt(id, Transform::kWorldMatrix)) : add);
            }
            else if (relative && !c.on("euler"))
                setVec(id, Transform::kRotate,
                       scene::eulerNear(glm::dmat3(scene::eulerToMatrix(stored(id, Transform::kRotate), orderOf(id)) *
                                                   scene::eulerToMatrix(r, orderOf(id))),
                                        orderOf(id), stored(id, Transform::kRotate)));
            else
                setVec(id, Transform::kRotate, relative ? stored(id, Transform::kRotate) + r : r);
        }
        if (c.has("translation"))
        {
            const glm::dvec3 t = vec(c.flags["translation"]);
            const glm::dmat4 f = frameOf(id);
            glm::dvec3 to = t;
            if (world && relative)
                to = stored(id, Transform::kTranslate) + glm::inverse(glm::dmat3(f)) * t;
            else if (world)
                to = glm::dvec3(glm::inverse(f) * glm::dvec4(t, 1.0));
            else if (relative)
                to = stored(id, Transform::kTranslate) + t;
            setVec(id, Transform::kTranslate, to);
        }
        const bool preserve = c.has("preserve") ? c.on("preserve") : true;
        const auto pivotAt = [&](const glm::dvec3& given, int attr) {
            if (world)
            {
                const glm::dmat4 m = matrixAt(id, Transform::kWorldMatrix);
                const glm::dvec3 w = relative ? worldPivot(id, attr) + given : given;
                return glm::dvec3(glm::inverse(m) * glm::dvec4(w, 1.0));
            }
            return relative ? stored(id, attr) + given : given;
        };
        if (c.has("pivots"))
        {
            json flat = c.flags["pivots"];
            if (flat.size() != 3 && flat.size() != 6)
                throw CommandError("xform: pivots takes 3 or 6 values");
            const glm::dvec3 rp = pivotAt(vec(flat), Transform::kRotatePivot);
            const glm::dvec3 sp = flat.size() == 6 ? pivotAt(vec(json::array({flat[3], flat[4], flat[5]})), Transform::kScalePivot)
                                                   : pivotAt(vec(flat), Transform::kScalePivot);
            setPivot(id, Transform::kRotatePivot, rp, preserve);
            setPivot(id, Transform::kScalePivot, sp, preserve);
        }
        if (c.has("rotatePivot"))
            setPivot(id, Transform::kRotatePivot, pivotAt(vec(c.flags["rotatePivot"]), Transform::kRotatePivot), preserve);
        if (c.has("scalePivot"))
            setPivot(id, Transform::kScalePivot, pivotAt(vec(c.flags["scalePivot"]), Transform::kScalePivot), preserve);
        if (c.on("centerPivots"))
        {
            const json box = execute("exactWorldBoundingBox", json::array({g.fullPath(id)}), json::object());
            const glm::dvec3 centre((box[0].get<double>() + box[3].get<double>()) * 0.5, (box[1].get<double>() + box[4].get<double>()) * 0.5,
                                    (box[2].get<double>() + box[5].get<double>()) * 0.5);
            const glm::dvec3 p = glm::dvec3(glm::inverse(matrixAt(id, Transform::kWorldMatrix)) * glm::dvec4(centre, 1.0));
            setPivot(id, Transform::kRotatePivot, p, true);
            setPivot(id, Transform::kScalePivot, p, true);
        }
        if (c.on("zeroTransformPivots"))
        {
            const glm::dmat4 m = matrixAt(id, Transform::kMatrix);
            for (int a : {Transform::kRotatePivot, Transform::kScalePivot, Transform::kRotatePivotTranslate, Transform::kScalePivotTranslate})
                setVec(id, a, glm::dvec3(0.0));
            Transform::setLocalMatrix(g, id, m);
        }
    }
    return nullptr;
}

// ------------------------------------------------------------------------------------------------ move, rotate, scale

/** Positional numbers then names: move(1, 2, 3, "a"), move(1, "a", x=True). */
struct Args
{
    std::vector<double> numbers;
    std::vector<std::string> names;
    /** Per number: 'l' when it was given with a length unit, 'a' with an angle unit, 0 plain. */
    std::vector<char> units;
};

/** "1in" or "10deg" in centimetres or degrees, with 'l' or 'a'; nullopt when the text is no number with a unit. */
std::optional<std::pair<double, char>> withUnit(const std::string& s)
{
    char* end = nullptr;
    const double d = std::strtod(s.c_str(), &end);
    const size_t used = size_t(end - s.c_str());
    if (used == 0 || used == s.size())
        return std::nullopt;
    static const std::vector<std::tuple<std::string_view, double, char>> units = {
        {"mm", 0.1, 'l'},  {"cm", 1.0, 'l'},   {"m", 100.0, 'l'},   {"km", 100000.0, 'l'}, {"in", 2.54, 'l'},
        {"ft", 30.48, 'l'}, {"yd", 91.44, 'l'}, {"mi", 160934.4, 'l'}, {"deg", 1.0, 'a'},    {"rad", 180.0 / glm::pi<double>(), 'a'},
        {"min", 1.0 / 60.0, 'a'}, {"sec", 1.0 / 3600.0, 'a'}};
    const std::string_view suffix = std::string_view(s).substr(used);
    for (const auto& [name, scale, kind] : units)
        if (suffix == name)
            return std::pair{d * scale, kind};
    return std::nullopt;
}

Args split(const json& objs)
{
    Args a;
    const std::function<void(const json&)> take = [&](const json& v) {
        if (v.is_number())
        {
            a.numbers.push_back(v.get<double>());
            a.units.push_back(0);
        }
        else if (v.is_string())
        {
            const std::string s = v.get<std::string>();
            char* end = nullptr;
            const double d = std::strtod(s.c_str(), &end);
            const size_t used = size_t(end - s.c_str());
            if (used == s.size() && !s.empty())
            {
                a.numbers.push_back(d);
                a.units.push_back(0);
            }
            else if (const std::optional<std::pair<double, char>> u = withUnit(s); u && a.names.empty())
            {
                a.numbers.push_back(u->first);
                a.units.push_back(u->second);
            }
            else
                a.names.push_back(s);
        }
        else if (v.is_object() && v.contains("__tuple__"))
            take(v["__tuple__"]);
        else if (v.is_array())
            for (const json& x : v)
                take(x);
    };
    take(objs);
    return a;
}

std::array<bool, 3> axesOf(const Call& c, const char* prefix)
{
    const std::string p = prefix;
    const std::array<bool, 3> single = {c.on(p + "X"), c.on(p + "Y"), c.on(p + "Z")};
    std::array<bool, 3> out = single;
    if (c.on(p + "XY"))
        out[0] = out[1] = true;
    if (c.on(p + "XZ"))
        out[0] = out[2] = true;
    if (c.on(p + "YZ"))
        out[1] = out[2] = true;
    if (!out[0] && !out[1] && !out[2])
        out = {true, true, true};
    return out;
}

glm::dvec3 amount(const Args& a, const std::array<bool, 3>& axes, double missing, const char* what)
{
    glm::dvec3 v(missing);
    const char allowed = std::string_view(what) == "move" ? 'l' : std::string_view(what) == "rotate" ? 'a' : 0;
    for (const char u : a.units)
        if (u && u != allowed)
            throw CommandError(std::format("{}: a value has a unit it can't take", what));
    const int wanted = int(axes[0]) + int(axes[1]) + int(axes[2]);
    if (a.numbers.size() == 3)
    {
        for (int i = 0; i < 3; ++i)
            if (axes[size_t(i)])
                v[i] = a.numbers[size_t(i)];
    }
    else if (a.numbers.size() == size_t(wanted) || a.numbers.size() == 1)
    {
        size_t k = 0;
        for (int i = 0; i < 3; ++i)
            if (axes[size_t(i)])
                v[i] = a.numbers[std::min(k++, a.numbers.size() - 1)];
    }
    else
        throw CommandError(std::format("{}: expected one to three values", what));
    return v;
}

struct Targets
{
    std::vector<NodeId> nodes;
    std::vector<Points> points;
};

Targets targetsOf(std::vector<std::string> names)
{
    Targets t;
    if (names.empty())
    {
        names = selectedComponents();
        if (names.empty())
            for (const Obj& o : selectedObjects())
                names.push_back(nameOf(o, true));
    }
    for (const std::string& n : names)
    {
        if (std::optional<Points> p = pointsNamed(n))
            t.points.push_back(std::move(*p));
        else
            for (const Obj& o : objects({n}, false))
                t.nodes.push_back(transformOf(o));
    }
    if (t.nodes.empty() && t.points.empty())
        throw CommandError("No object specified or selected.");
    return t;
}

json move(Call& c)
{
    const Args a = split(c.objects);
    const std::array<bool, 3> axes = axesOf(c, "move");
    const glm::dvec3 d = amount(a, axes, 0.0, "move");
    const bool relative = c.on("relative");
    const bool object = c.on("objectSpace"), local = c.on("localSpace");
    const Targets t = targetsOf(a.names);
    for (NodeId id : t.nodes)
    {
        const glm::dmat4 f = frameOf(id);
        if (relative)
        {
            glm::dvec3 delta = d;
            if (object)
                delta = rotationOf(matrixAt(id, Transform::kMatrix)) * d;
            else if (!local)
                delta = glm::inverse(glm::dmat3(f)) * d;
            setVec(id, Transform::kTranslate, stored(id, Transform::kTranslate) + delta);
            continue;
        }
        if (object || local)
        {
            glm::dvec3 v = stored(id, Transform::kTranslate);
            for (int i = 0; i < 3; ++i)
                if (axes[size_t(i)])
                    v[i] = d[i];
            setVec(id, Transform::kTranslate, v);
            continue;
        }
        // World moves put the rotate pivot (or with rpr the pivot's place) at the point.
        const bool byPivot = c.on("rotatePivotRelative") || c.on("worldSpaceDistance") || c.on("scalePivotRelative");
        const glm::dvec3 now = byPivot ? worldPivot(id, Transform::kRotatePivot)
                                       : glm::dvec3(f * glm::dvec4(stored(id, Transform::kTranslate), 1.0));
        glm::dvec3 to = now;
        for (int i = 0; i < 3; ++i)
            if (axes[size_t(i)])
                to[i] = d[i];
        setVec(id, Transform::kTranslate, stored(id, Transform::kTranslate) + glm::inverse(glm::dmat3(f)) * (to - now));
    }
    for (const Points& p : t.points)
    {
        const glm::dmat4 m = object || local ? glm::dmat4(1.0) : matrixAt(p.node, Transform::kWorldMatrix);
        std::vector<glm::dvec3> at = positions(p);
        for (glm::dvec3& v : at)
        {
            glm::dvec3 w = glm::dvec3(m * glm::dvec4(v, 1.0));
            for (int i = 0; i < 3; ++i)
                if (axes[size_t(i)])
                    w[i] = relative ? w[i] + d[i] : d[i];
            v = glm::dvec3(glm::inverse(m) * glm::dvec4(w, 1.0));
        }
        setPositions(p, at);
    }
    return nullptr;
}

std::optional<glm::dvec3> pivotFlag(const Call& c)
{
    return c.has("pivot") ? std::optional(vec(c.flags["pivot"])) : std::nullopt;
}

json rotate(Call& c)
{
    const Args a = split(c.objects);
    const std::array<bool, 3> axes = axesOf(c, "rotate");
    const glm::dvec3 d = amount(a, axes, 0.0, "rotate");
    const bool relative = c.on("relative");
    const Targets t = targetsOf(a.names);
    const std::optional<glm::dvec3> pivot = pivotFlag(c);
    for (NodeId id : t.nodes)
    {
        const glm::dvec3 before = worldPivot(id, Transform::kRotatePivot);
        if (!relative)
        {
            if (c.on("worldSpace"))
            {
                glm::dvec3 r = worldRotation(id);
                for (int i = 0; i < 3; ++i)
                    if (axes[size_t(i)])
                        r[i] = d[i];
                setWorldRotation(id, glm::dmat3(scene::eulerToMatrix(r, orderOf(id))));
            }
            else
            {
                glm::dvec3 r = stored(id, Transform::kRotate);
                for (int i = 0; i < 3; ++i)
                    if (axes[size_t(i)])
                        r[i] = d[i];
                setVec(id, Transform::kRotate, r);
            }
        }
        else if (c.on("euler"))
            setVec(id, Transform::kRotate, stored(id, Transform::kRotate) + d);
        else
        {
            const RotateOrder order = orderOf(id);
            const glm::dmat3 add = glm::dmat3(scene::eulerToMatrix(d, order));
            if (c.on("worldSpace"))
                setWorldRotation(id, add * rotationOf(matrixAt(id, Transform::kWorldMatrix)));
            else
                setVec(id, Transform::kRotate,
                       scene::eulerNear(glm::dmat3(scene::eulerToMatrix(stored(id, Transform::kRotate), order)) * add, order,
                                        stored(id, Transform::kRotate)));
        }
        if (pivot)
        {
            // Around a point of its own, the object swings as well as turns.
            const glm::dmat3 turn = glm::dmat3(scene::eulerToMatrix(d, RotateOrder::XYZ));
            const glm::dvec3 after = *pivot + turn * (before - *pivot);
            setVec(id, Transform::kTranslate,
                   stored(id, Transform::kTranslate) + glm::inverse(glm::dmat3(frameOf(id))) * (after - before));
        }
    }
    for (const Points& p : t.points)
    {
        const glm::dmat4 m = c.on("objectSpace") ? glm::dmat4(1.0) : matrixAt(p.node, Transform::kWorldMatrix);
        std::vector<glm::dvec3> at = positions(p);
        glm::dvec3 centre(0.0);
        for (glm::dvec3& v : at)
        {
            v = glm::dvec3(m * glm::dvec4(v, 1.0));
            centre += v / double(at.size());
        }
        if (pivot)
            centre = *pivot;
        else
            centre = c.on("objectSpace") ? stored(p.node, Transform::kRotatePivot) : worldPivot(p.node, Transform::kRotatePivot);
        const glm::dmat3 r = glm::dmat3(scene::eulerToMatrix(d, RotateOrder::XYZ));
        for (glm::dvec3& v : at)
            v = glm::dvec3(glm::inverse(m) * glm::dvec4(centre + r * (v - centre), 1.0));
        setPositions(p, at);
    }
    return nullptr;
}

json scaleBy(Call& c)
{
    const Args a = split(c.objects);
    const std::array<bool, 3> axes = axesOf(c, "scale");
    const bool relative = c.on("relative");
    const glm::dvec3 d = amount(a, axes, 1.0, "scale");
    const Targets t = targetsOf(a.names);
    const std::optional<glm::dvec3> pivot = pivotFlag(c);
    for (NodeId id : t.nodes)
    {
        const glm::dvec3 before = worldPivot(id, Transform::kScalePivot);
        glm::dvec3 s = stored(id, Transform::kScale);
        for (int i = 0; i < 3; ++i)
            if (axes[size_t(i)])
                s[i] = relative ? s[i] * d[i] : d[i];
        setVec(id, Transform::kScale, s);
        if (pivot)
            setVec(id, Transform::kTranslate,
                   stored(id, Transform::kTranslate) + glm::inverse(glm::dmat3(frameOf(id))) * ((before - *pivot) * d + *pivot - before));
    }
    for (const Points& p : t.points)
    {
        const glm::dmat4 m = c.on("objectSpace") ? glm::dmat4(1.0) : matrixAt(p.node, Transform::kWorldMatrix);
        const glm::dvec3 centre =
            pivot ? *pivot : c.on("objectSpace") ? stored(p.node, Transform::kScalePivot) : worldPivot(p.node, Transform::kScalePivot);
        std::vector<glm::dvec3> at = positions(p);
        for (glm::dvec3& v : at)
            v = glm::dvec3(glm::inverse(m) * glm::dvec4(centre + (glm::dvec3(m * glm::dvec4(v, 1.0)) - centre) * d, 1.0));
        setPositions(p, at);
    }
    return nullptr;
}

// ------------------------------------------------------------------------------------------------ freeze, match, bounds

/** Puts a node's geometry (its own shape and extra shapes) through a matrix. */
void bakeShapes(NodeId id, const glm::dmat4& m)
{
    Graph& g = graph();
    std::vector<NodeId> shapes;
    for (const Obj& s : shapesOf({id}))
        shapes.push_back(s.id);
    for (NodeId s : shapes)
    {
        const Node* n = g.node(s);
        Points p;
        p.node = s;
        if (n->type().isA("curve"))
        {
            p.curve = true;
            const curve::Splines& splines = curve::shapeSplines(g, s);
            for (size_t i = 0; i < splines.size(); ++i)
                for (size_t k = 0; k < splines[i].points.size(); ++k)
                    p.ids.push_back(curve::componentId(i, k, curve::PointRole::Point));
        }
        else if (n->type().isA("mesh"))
        {
            const scene::MeshPtr mesh = std::get<scene::MeshPtr>(g.value({s, scene::MeshNode::kOutMesh}));
            for (geo::Index i = 0; mesh && i < mesh->numPoints(); ++i)
                p.ids.push_back(uint32_t(i));
        }
        if (p.ids.empty())
            continue;
        std::vector<glm::dvec3> at = positions(p);
        for (glm::dvec3& v : at)
            v = glm::dvec3(m * glm::dvec4(v, 1.0));
        setPositions(p, at);
    }
}

void freeze(NodeId id, bool t, bool r, bool s, bool orient)
{
    Graph& g = graph();
    const Node* n = g.node(id);
    const bool joint = n->type().isA("joint");
    for (const auto& [on, attr] : {std::pair{t, int(Transform::kTranslate)}, {r, int(Transform::kRotate)}, {s, int(Transform::kScale)}})
        if (on)
        {
            const glm::dvec3 rest(attr == Transform::kScale ? 1.0 : 0.0);
            if (stored(id, attr) == rest)
                continue;
            for (int c = -1; c < 3; ++c)
                if (g.source({id, attr, c}) || g.isLocked({id, attr, c}))
                    throw CommandError(std::format("makeIdentity: Freeze Transform was not applied because {} has a locked or connected channel.",
                                                   g.plugName({id, attr})));
        }
    // Children first keep their worlds: each gets the part of this node's matrix that is about to go.
    std::vector<std::pair<NodeId, glm::dmat4>> kids;
    for (NodeId c : g.children(id))
        if (!isShapeOnly(*g.node(c)))
            kids.emplace_back(c, matrixAt(c, Transform::kWorldMatrix));
    const glm::dmat4 before = matrixAt(id, Transform::kMatrix);

    if (joint)
    {
        // A joint's rotation moves into its orient; its translation is its bone and stays.
        if (r)
        {
            const glm::dmat3 m = preOf(id) * glm::dmat3(scene::eulerToMatrix(stored(id, Transform::kRotate), orderOf(id))) * axisOf(id);
            const PlugRef jo{id, g.node(id)->type().attrIndex("jointOrient")};
            g.setValue(jo, scene::matrixToEuler(m, RotateOrder::XYZ));
            setVec(id, Transform::kRotate, glm::dvec3(0.0));
            setVec(id, Transform::kRotateAxis, glm::dvec3(0.0));
        }
        if (s)
        {
            const glm::dvec3 k = stored(id, Transform::kScale);
            setVec(id, Transform::kScale, glm::dvec3(1.0));
            for (NodeId c : g.children(id))
                if (!isShapeOnly(*g.node(c)))
                    setVec(c, Transform::kTranslate, stored(c, Transform::kTranslate) * k);
            return;
        }
        if (orient)
            g.setValue({id, g.node(id)->type().attrIndex("jointOrient")}, glm::dvec3(0.0));
    }
    const glm::dvec3 rp = worldPivot(id, Transform::kRotatePivot), sp = worldPivot(id, Transform::kScalePivot);
    if (!joint)
    {
        if (t)
            setVec(id, Transform::kTranslate, glm::dvec3(0.0));
        if (r)
        {
            setVec(id, Transform::kRotate, glm::dvec3(0.0));
            setVec(id, Transform::kRotateAxis, glm::dvec3(0.0));
        }
        if (s)
            setVec(id, Transform::kScale, glm::dvec3(1.0));
        if (t && r && s)
            for (int a : {Transform::kRotatePivot, Transform::kScalePivot, Transform::kRotatePivotTranslate, Transform::kScalePivotTranslate})
                setVec(id, a, glm::dvec3(0.0));
        const glm::dmat4 after = matrixAt(id, Transform::kMatrix);
        bakeShapes(id, glm::inverse(after) * before);
        if (t && r && s)
        {
            const glm::dmat4 in = glm::inverse(matrixAt(id, Transform::kWorldMatrix));
            setVec(id, Transform::kRotatePivot, glm::dvec3(in * glm::dvec4(rp, 1.0)));
            setVec(id, Transform::kScalePivot, glm::dvec3(in * glm::dvec4(sp, 1.0)));
        }
    }
    for (const auto& [c, world] : kids)
        Transform::setLocalMatrix(g, c, glm::inverse(frameOf(c)) * world);
}

json makeIdentity(Call& c)
{
    const bool any = c.has("translate") || c.has("rotate") || c.has("scale") || c.has("jointOrient");
    const bool t = any ? c.on("translate") : true, r = any ? c.on("rotate") : true, s = any ? c.on("scale") : true;
    if (c.has("normal") && c.get<int>("normal") == 2)
        warnOnce("makeIdentity keeps Lila's computed normals");
    for (const Obj& o : objects(c.names()))
    {
        const NodeId id = transformOf(o);
        if (!c.on("apply"))
        {
            // Without -apply the channels just go back to rest.
            if (t && !graph().node(id)->type().isA("joint"))
                setVec(id, Transform::kTranslate, glm::dvec3(0.0));
            if (r)
                setVec(id, Transform::kRotate, glm::dvec3(0.0));
            if (s)
                setVec(id, Transform::kScale, glm::dvec3(1.0));
            if (c.on("jointOrient") && graph().node(id)->type().isA("joint"))
                graph().setValue({id, graph().node(id)->type().attrIndex("jointOrient")}, glm::dvec3(0.0));
            continue;
        }
        std::vector<NodeId> order;
        std::function<void(NodeId)> down = [&](NodeId n) {
            order.push_back(n);
            for (NodeId k : graph().children(n))
                if (!isShapeOnly(*graph().node(k)))
                    down(k);
        };
        down(id);
        for (NodeId n : order)
            freeze(n, t, r, s, c.on("jointOrient"));
    }
    return nullptr;
}

json matchTransform(Call& c)
{
    std::vector<Obj> objs = objects(c.names());
    if (objs.size() < 2)
        throw CommandError("matchTransform: expected objects and a target");
    const NodeId target = transformOf(objs.back());
    objs.pop_back();
    const bool any = c.on("position") || c.on("rotation") || c.on("scale") || c.on("pivots") || c.on("positionX") || c.on("positionY") ||
                     c.on("positionZ") || c.on("rotationX") || c.on("rotationY") || c.on("rotationZ");
    for (const Obj& o : objs)
    {
        const NodeId id = transformOf(o);
        if (!any || c.on("scale"))
        {
            const glm::dmat4 w = matrixAt(target, Transform::kWorldMatrix), f = frameOf(id);
            setVec(id, Transform::kScale,
                   {glm::length(w[0]) / glm::length(f[0]), glm::length(w[1]) / glm::length(f[1]), glm::length(w[2]) / glm::length(f[2])});
        }
        if (!any || c.on("rotation"))
            setWorldRotation(id, rotationOf(matrixAt(target, Transform::kWorldMatrix)));
        else if (c.on("rotationX") || c.on("rotationY") || c.on("rotationZ"))
        {
            glm::dvec3 r = worldRotation(id);
            const glm::dvec3 want = scene::matrixToEuler(rotationOf(matrixAt(target, Transform::kWorldMatrix)), orderOf(id));
            const char* flags[] = {"rotationX", "rotationY", "rotationZ"};
            for (int i = 0; i < 3; ++i)
                if (c.on(flags[i]))
                    r[i] = want[i];
            setWorldRotation(id, glm::dmat3(scene::eulerToMatrix(r, orderOf(id))));
        }
        const glm::dvec3 to = worldPivot(target, Transform::kRotatePivot);
        if (c.on("pivots"))
        {
            const glm::dvec3 p = glm::dvec3(glm::inverse(matrixAt(id, Transform::kWorldMatrix)) * glm::dvec4(to, 1.0));
            setPivot(id, Transform::kRotatePivot, p, true);
            setPivot(id, Transform::kScalePivot, p, true);
        }
        const bool px = !any || c.on("position") || c.on("positionX"), py = !any || c.on("position") || c.on("positionY"),
                   pz = !any || c.on("position") || c.on("positionZ");
        const glm::dvec3 now = worldPivot(id, Transform::kRotatePivot);
        const glm::dvec3 want(px ? to.x : now.x, py ? to.y : now.y, pz ? to.z : now.z);
        if (glm::length(want - now) > 1e-13)
            setVec(id, Transform::kTranslate, stored(id, Transform::kTranslate) + glm::inverse(glm::dmat3(frameOf(id))) * (want - now));
    }
    return nullptr;
}

json exactWorldBoundingBox(Call& c)
{
    Graph& g = graph();
    g.evaluate();
    glm::dvec3 lo(std::numeric_limits<double>::max()), hi(-std::numeric_limits<double>::max());
    const auto grow = [&](const glm::dvec3& p, const glm::dmat4& m) {
        const glm::dvec3 w = glm::dvec3(m * glm::dvec4(p, 1.0));
        lo = glm::min(lo, w);
        hi = glm::max(hi, w);
    };
    std::function<void(NodeId)> add = [&](NodeId id) {
        const Node* n = g.node(id);
        const glm::dmat4 m = matrixAt(id, Transform::kWorldMatrix);
        if (c.on("ignoreInvisible") && !n->as<bool>(Transform::kVisibility))
            return;
        if (n->type().isA("mesh"))
        {
            if (const scene::MeshPtr mesh = std::get<scene::MeshPtr>(g.value({id, scene::MeshNode::kOutMesh})))
                for (geo::Index i = 0; i < mesh->pointCapacity(); ++i)
                    if (mesh->pointValid(i))
                        grow(mesh->position(i), m);
        }
        else if (n->type().isA("curve"))
        {
            for (const curve::Spline& s : curve::shapeSplines(g, id))
                for (const glm::dvec3& p : s.points)
                    grow(p, m);
        }
        else if (n->type().isA("locator"))
            for (int i = 0; i < 3; ++i)
                for (double s : {-1.0, 1.0})
                {
                    glm::dvec3 p(0.0);
                    p[i] = s;
                    grow(p, m);
                }
        for (NodeId k : g.children(id))
            add(k);
    };
    std::vector<std::string> names = c.names();
    if (names.empty())
        for (const Obj& o : selectedObjects())
            names.push_back(nameOf(o, true));
    for (const std::string& n : names)
    {
        if (const std::optional<Points> p = pointsNamed(n))
        {
            for (const glm::dvec3& v : positions(*p))
                grow(v, matrixAt(p->node, Transform::kWorldMatrix));
            continue;
        }
        // Nodes outside the hierarchy have no box and add nothing to it.
        for (const Obj& o : objects({n}, false))
            if (o.builtin >= 0 ? builtins()[size_t(o.builtin)].dag : g.node(o.id)->type().dag)
                add(transformOf(o));
    }
    if (lo.x > hi.x)
        return json::array({1e20, 1e20, 1e20, -1e20, -1e20, -1e20});
    return json::array({lo.x, lo.y, lo.z, hi.x, hi.y, hi.z});
}
} // namespace xf
} // namespace

void registerTransformCommands()
{
    using namespace xf;
    const auto flag = [](const char* name, const char* shortName, T type = T::Bool, uint8_t modes = Create, bool multi = false) {
        return Flag{name, shortName, type, modes, multi};
    };
    registerCommand({"xform",
                     {flag("translation", "t", T::Vec3, AllModes), flag("translate", "tr_", T::Vec3, AllModes), flag("rotation", "ro", T::Vec3, AllModes), flag("scale", "s", T::Vec3, AllModes),
                      flag("shear", "sh", T::Vec3, AllModes), Flag{"matrix", "m", T::Any, AllModes, false, 16}, flag("pivots", "piv", T::List, AllModes),
                      flag("rotatePivot", "rp", T::Vec3, AllModes), flag("scalePivot", "sp", T::Vec3, AllModes),
                      flag("rotateTranslation", "rt", T::Vec3, Query), flag("scaleTranslation", "st", T::Vec3, Query),
                      flag("rotateAxis", "ra", T::Vec3, AllModes), flag("rotateOrder", "roo", T::String, AllModes),
                      flag("worldSpace", "ws", T::Bool, AllModes), flag("objectSpace", "os", T::Bool, AllModes),
                      flag("absolute", "a", T::Bool, AllModes), flag("relative", "r", T::Bool, AllModes), flag("euler", "eu", T::Bool, AllModes),
                      flag("preserve", "p", T::Bool, CreateEdit), flag("centerPivots", "cp", T::Bool, CreateEdit),
                      flag("zeroTransformPivots", "ztp", T::Bool, CreateEdit), flag("boundingBox", "bb", T::Bool, Query),
                      flag("boundingBoxInvisible", "bbi", T::Bool, Query), flag("worldSpaceDistance", "wd", T::Bool, CreateEdit)},
                     xform});
    const auto moves = [&](const char* p) {
        std::vector<Flag> out = {flag("relative", "r"), flag("absolute", "a"), flag("worldSpace", "ws"), flag("objectSpace", "os"),
                                 flag("localSpace", "ls"), flag("euler", "eu"), flag("pivot", "p", T::Vec3), flag("preserveGeometryPosition", "pgp"),
                                 flag("preserveChildPosition", "pcp"), flag("rotatePivotRelative", "rpr"), flag("scalePivotRelative", "spr"),
                                 flag("worldSpaceDistance", "wd"), flag("preserveUV", "puv"), flag("forceOrderXYZ", "fo"), flag("xformConstraint", "xc", T::String)};
        for (const char* axis : {"X", "Y", "Z", "XY", "XZ", "YZ", "XYZ"})
        {
            std::string low = axis;
            for (char& ch : low)
                ch = char(std::tolower(uint8_t(ch)));
            out.push_back({std::string(p) + axis, low});
        }
        return out;
    };
    const auto refuse = [](const char* name, json (*fn)(Call&)) {
        return [name, fn](Call& c) -> json {
            if (c.on("preserveChildPosition") || c.on("preserveGeometryPosition"))
                throw Unsupported(std::format("cmds.{}: flag '{}'", name, c.on("preserveChildPosition") ? "preserveChildPosition" : "preserveGeometryPosition"));
            if (c.has("xformConstraint") && c.get<std::string>("xformConstraint") != "none")
                throw Unsupported(std::format("cmds.{}: flag 'xformConstraint'", name));
            return fn(c);
        };
    };
    registerCommand({"move", moves("move"), refuse("move", move)});
    registerCommand({"rotate", moves("rotate"), refuse("rotate", rotate)});
    registerCommand({"scale", moves("scale"), refuse("scale", scaleBy)});
    registerCommand({"makeIdentity",
                     {flag("apply", "a"), flag("translate", "t"), flag("rotate", "r"), flag("scale", "s"), flag("jointOrient", "jo"),
                      flag("normal", "n", T::Int), flag("preserveNormals", "pn")},
                     makeIdentity});
    registerCommand({"matchTransform",
                     {flag("position", "pos"), flag("rotation", "rot"), flag("scale", "scl"), flag("pivots", "piv"), flag("positionX", "px"),
                      flag("positionY", "py"), flag("positionZ", "pz"), flag("rotationX", "rx"), flag("rotationY", "ry"), flag("rotationZ", "rz")},
                     matchTransform});
    registerCommand({"pointPosition", {flag("local", "l"), flag("world", "w")}, pointPosition, false});
    registerCommand({"exactWorldBoundingBox", {flag("ignoreInvisible", "ii"), flag("calculateExactly", "ce")}, exactWorldBoundingBox, false});
}
} // namespace lila::mayacompat
