#include "core/Events.h"
#include "core/Log.h"
#include "core/MainQueue.h"
#include "curve/CurveNodes.h"
#include "geo/Attribute.h"
#include "geo/Mesh.h"
#include "math/MathCore.h"
#include "mayacompat/Plugs.h"
#include "ops/Undo.h"
#include "python/Convert.h"
#include "python/Python.h"
#include "scene/Deformers.h"
#include "scene/MeshData.h"
#include "scene/MeshNodes.h"
#include "scene/Modifiers.h"
#include "scene/Skin.h"
#include "scene/Transform.h"

#include <nanobind/nanobind.h>
#include <nanobind/ndarray.h>
#include <nanobind/stl/pair.h>
#include <nanobind/stl/string.h>
#include <nanobind/stl/tuple.h>
#include <nanobind/stl/vector.h>

#include <algorithm>
#include <format>
#include <map>
#include <set>

namespace nb = nanobind;

namespace lila::python
{
namespace
{
namespace om
{
using namespace mayacompat;
using scene::MeshNode;
using Doubles = nb::ndarray<const double, nb::c_contig, nb::device::cpu>;
using Uints = nb::ndarray<const uint32_t, nb::c_contig, nb::device::cpu>;

int64_t handleOf(const Obj& o)
{
    return o.builtin >= 0 ? -int64_t(o.builtin) - 1 : int64_t(o.id);
}

Obj objOf(int64_t id, bool shape)
{
    if (id < 0)
        return {kNoNode, shape, int(-id - 1)};
    return redirected({NodeId(id), shape, -1});
}

/** Names of nodes being deleted, for the callbacks told about it. */
std::map<NodeId, std::string>& dying()
{
    static std::map<NodeId, std::string> names;
    return names;
}

bool alive(const Obj& o)
{
    return o.builtin >= 0 ? size_t(o.builtin) < builtins().size() : graph().node(o.id) != nullptr;
}

nb::object array(std::vector<double> v, std::vector<size_t> shape)
{
    auto* data = new std::vector<double>(std::move(v));
    nb::capsule owner(data, [](void* p) noexcept { delete static_cast<std::vector<double>*>(p); });
    return nb::cast(nb::ndarray<nb::numpy, double>(data->data(), shape.size(), shape.data(), owner));
}

// ------------------------------------------------------------------------------------------------ meshes

geo::Mesh meshFrom(const Doubles& points, const Uints& counts, const Uints& corners)
{
    geo::Mesh m;
    for (size_t i = 0; i < points.size() / 3; ++i)
        m.addPoint({points.data()[i * 3], points.data()[i * 3 + 1], points.data()[i * 3 + 2]});
    size_t at = 0;
    std::vector<geo::Index> face;
    for (size_t f = 0; f < counts.size(); ++f)
    {
        const size_t n = counts.data()[f];
        if (at + n > corners.size())
            throw CommandError("mesh: the face counts name more vertices than were given");
        face.clear();
        for (size_t k = 0; k < n; ++k)
        {
            const uint32_t p = corners.data()[at + k];
            if (p >= m.numPoints())
                throw CommandError("mesh: a face names a vertex that doesn't exist");
            face.push_back(geo::Index(p));
        }
        at += n;
        m.addFace(face);
    }
    return m;
}

std::string meshCreate(const Doubles& points, const Uints& counts, const Uints& corners, const std::string& parent)
{
    UndoChunk chunk("create mesh");
    auto mesh = std::make_shared<const geo::Mesh>(meshFrom(points, counts, corners));
    json flags = {{"skipSelect", true}};
    if (!parent.empty())
        flags["parent"] = parent;
    const Obj o = object(execute("createNode", json::array({"mesh"}), flags).get<std::string>());
    graph().setValue({o.id, MeshNode::kInMesh}, scene::MeshPtr(mesh));
    return nameOf(o, true);
}

void meshSet(int64_t id, const Doubles& points, const Uints& counts, const Uints& corners)
{
    UndoChunk chunk("set mesh");
    const PlugRef in{objOf(id, true).id, MeshNode::kInMesh};
    graph().disconnect(in);
    graph().setValue(in, scene::MeshPtr(std::make_shared<const geo::Mesh>(meshFrom(points, counts, corners))));
}

/** One uv per face corner, in mesh_uv_array's order. */
void meshSetUvs(int64_t id, const std::string& set, const nb::ndarray<const float, nb::c_contig, nb::device::cpu>& uvs)
{
    UndoChunk chunk("set uvs");
    const NodeId node = objOf(id, true).id;
    const PlugRef base = scene::modifiers::editPlug(graph(), node);
    const scene::MeshPtr now = std::get<scene::MeshPtr>(graph().value(base));
    if (!now || uvs.size() != size_t(now->numCorners()) * 2)
        throw CommandError("mesh uvs: expected one uv per face vertex");
    auto edited = std::make_shared<geo::Mesh>(*now, geo::Mesh::Share{});
    std::span<glm::vec2> dst = edited->cornerAttrs().getOrAdd<glm::vec2>(set.empty() ? "uv0" : set);
    size_t at = 0;
    for (geo::Index f = 0; f < edited->faceCapacity(); ++f)
    {
        if (!edited->faceValid(f))
            continue;
        geo::Index c = edited->faceCorner(f);
        for (geo::Index k = 0; k < edited->faceSize(f); ++k, c = edited->cornerNext(c), ++at)
            dst[c] = {uvs.data()[at * 2], uvs.data()[at * 2 + 1]};
    }
    graph().setValue(base, scene::MeshPtr(std::move(edited)));
}

int64_t meshVersion(int64_t id)
{
    const scene::MeshPtr m = std::get<scene::MeshPtr>(graph().value({objOf(id, true).id, MeshNode::kOutMesh}));
    return int64_t(reinterpret_cast<intptr_t>(m.get()));
}

// ------------------------------------------------------------------------------------------------ curves

nb::tuple curveGet(int64_t id)
{
    const curve::Splines& all = curve::shapeSplines(graph(), objOf(id, true).id);
    if (all.empty())
        return nb::make_tuple(1, 1, array({}, {0, 4}), array({}, {0}));
    const curve::Spline& s = all.front();
    std::vector<double> cvs, knots;
    const auto cv = [&](const glm::dvec3& p, double w) { cvs.insert(cvs.end(), {p.x, p.y, p.z, w}); };
    int degree = s.degree;
    if (s.kind == curve::Kind::Bezier)
    {
        degree = 3;
        for (size_t i = 0; i < s.points.size(); ++i)
        {
            if (i > 0)
                cv(s.handleL[i], 1.0);
            cv(s.points[i], 1.0);
            if (i + 1 < s.points.size() || s.closed)
                cv(s.handleR[i], 1.0);
        }
        if (s.closed)
        {
            cv(s.handleL[0], 1.0);
            cv(s.points[0], 1.0);
        }
        const size_t spans = (cvs.size() / 4 - 1) / 3;
        for (size_t k = 0; k <= spans; ++k)
            knots.insert(knots.end(), 3, double(k));
    }
    else if (s.kind == curve::Kind::Poly)
    {
        degree = 1;
        for (const glm::dvec3& p : s.points)
            cv(p, 1.0);
        if (s.closed && !s.points.empty())
            cv(s.points.front(), 1.0);
        for (size_t k = 0; k < cvs.size() / 4; ++k)
            knots.push_back(double(k));
    }
    else
    {
        const size_t n = s.points.size();
        const size_t total = s.closed ? n + size_t(degree) : n;
        for (size_t i = 0; i < total; ++i)
            cv(s.points[i % n], s.weight(i % n));
        knots = mayaKnots(s);
    }
    const int form = s.closed ? (s.kind == curve::Kind::Nurbs ? 3 : 2) : 1;
    const size_t cvCount = cvs.size() / 4, knotCount = knots.size();
    return nb::make_tuple(form, degree, array(std::move(cvs), {cvCount, 4}), array(std::move(knots), {knotCount}));
}

void curveSet(int64_t id, const Doubles& cvs)
{
    UndoChunk chunk("move cvs");
    const NodeId node = objOf(id, true).id;
    curve::Splines all = curve::shapeSplines(graph(), node);
    if (all.empty() || all.front().kind == curve::Kind::Bezier)
        throw Unsupported("setting the cvs of a Bezier curve");
    curve::Spline& s = all.front();
    if (cvs.size() / 4 < s.points.size())
        throw CommandError("curve: fewer cvs than the curve has");
    for (size_t i = 0; i < s.points.size(); ++i)
        s.points[i] = {cvs.data()[i * 4], cvs.data()[i * 4 + 1], cvs.data()[i * 4 + 2]};
    const PlugRef in{node, curve::CurveShape::kCreate};
    graph().disconnect(in);
    graph().setValue(in, curve::makeCurveData(std::move(all)));
}

// ------------------------------------------------------------------------------------------------ skin

std::vector<scene::skin::Influence> influencesOf(NodeId skin)
{
    return scene::skin::influences(graph(), skin);
}

NodeId skinOf(int64_t id)
{
    const Node* n = graph().node(NodeId(id));
    if (!n || n->type().registered().name != "skinCluster")
        throw CommandError("not a skinCluster");
    return NodeId(id);
}

nb::object skinGet(int64_t id)
{
    const NodeId skin = skinOf(id);
    const std::vector<scene::skin::Influence> infs = influencesOf(skin);
    const scene::WeightTable t = scene::skin::table(graph(), skin);
    std::vector<double> out(t.points.size() * infs.size(), 0.0);
    std::map<uint32_t, size_t> column;
    for (size_t i = 0; i < infs.size(); ++i)
        column[infs[i].index] = i;
    for (size_t p = 0; p < t.points.size(); ++p)
        for (const auto& [inf, w] : t.points[p])
            if (auto it = column.find(inf); it != column.end())
                out[p * infs.size() + it->second] = double(w);
    return array(std::move(out), {t.points.size(), infs.size()});
}

/** Like skinGet, for the given vertices only. */
nb::object skinRows(int64_t id, const Uints& vertices)
{
    const NodeId skin = skinOf(id);
    const std::vector<scene::skin::Influence> infs = influencesOf(skin);
    const std::vector<uint32_t> points(vertices.data(), vertices.data() + vertices.size());
    const scene::WeightTable t = scene::skin::rows(graph(), skin, points);
    std::vector<double> out(points.size() * infs.size(), 0.0);
    std::map<uint32_t, size_t> column;
    for (size_t i = 0; i < infs.size(); ++i)
        column[infs[i].index] = i;
    for (size_t p = 0; p < points.size(); ++p)
        for (const auto& [inf, w] : t.points[p])
            if (auto it = column.find(inf); it != column.end())
                out[p * infs.size() + it->second] = double(w);
    return array(std::move(out), {points.size(), infs.size()});
}

void skinSet(int64_t id, const Uints& vertices, const Uints& influences, const Doubles& weights, bool normalize)
{
    UndoChunk chunk("skin weights");
    const NodeId skin = skinOf(id);
    const std::vector<scene::skin::Influence> infs = influencesOf(skin);
    if (weights.size() != vertices.size() * influences.size())
        throw CommandError("skin weights: expected one weight per vertex and influence");
    const scene::MeshPtr in = scene::skin::inputMesh(graph(), skin);
    const std::vector<uint32_t> points(vertices.data(), vertices.data() + vertices.size());
    // Only the vertices given are read and written: a script setting one vertex at a time stays cheap on a large mesh.
    scene::WeightTable t = scene::skin::rows(graph(), skin, points);
    for (size_t v = 0; v < vertices.size(); ++v)
    {
        const uint32_t p = uint32_t(v);
        if (!in || points[v] >= in->pointCapacity())
            throw CommandError(std::format("skin weights: no vertex {}", points[v]));
        std::vector<char> given = scene::skin::lockMask(infs);
        for (size_t k = 0; k < influences.size(); ++k)
        {
            if (influences.data()[k] >= infs.size())
                throw CommandError(std::format("skin weights: no influence {}", influences.data()[k]));
            const uint32_t index = infs[influences.data()[k]].index;
            t.set(p, index, float(weights.data()[v * influences.size() + k]));
            if (index >= given.size())
                given.resize(index + 1, 0);
            given[index] = 1;
        }
        if (normalize)
            t.normalize(p, influences.size() < infs.size() ? given : scene::skin::lockMask(infs));
    }
    scene::skin::setRows(graph(), skin, points, t);
}

std::vector<std::pair<int64_t, bool>> deformedShapes(int64_t id)
{
    std::vector<std::pair<int64_t, bool>> out;
    NodeId at = NodeId(id);
    // A modifier feeds the next one down to the mesh it ends at.
    for (int guard = 0; guard < 256 && at != kNoNode; ++guard)
    {
        NodeId next = kNoNode;
        for (const auto& [dst, src] : graph().outgoing(at))
        {
            const Node* n = graph().node(dst.node);
            if (n->type().isA("mesh") && dst.attr == MeshNode::kInMesh)
                out.emplace_back(int64_t(dst.node), true);
            else if (n->traits() & Node::kModifier)
                next = dst.node;
        }
        at = out.empty() ? next : kNoNode;
    }
    return out;
}

// ------------------------------------------------------------------------------------------------ clusters

std::string clusterMesh(NodeId mesh, NodeId handle, const std::vector<uint32_t>& ids, const std::string& name)
{
    Graph& g = graph();
    const NodeId id = scene::deformers::addDeformer(g, "softMod", {mesh}, name).at(0);
    const scene::NodeType& t = g.node(id)->type();
    g.connect({handle, scene::Transform::kWorldMatrix}, {id, t.attrIndex("handleMatrix")}, true);
    g.setValue({id, t.attrIndex("bindMatrix")}, glm::inverse(std::get<glm::dmat4>(g.value({handle, scene::Transform::kWorldMatrix}))));
    // No falloff: the whole of a point's weight follows the handle.
    g.setValue({id, t.attrIndex("falloffRadius")}, 0.0);
    if (!ids.empty())
        ops::execute("setDeformerMembership", {{"args", {g.path(id)}}, {"mode", "replace"}, {"points", ids}});
    setMeta(id, "type", "cluster");
    return g.path(id);
}

/** A cluster on curve points is their control: the curve has no deformer stack, so the node is only the cluster's name. */
std::string clusterCurve(NodeId node, NodeId handle, std::vector<uint32_t> ids, const std::string& name)
{
    Graph& g = graph();
    const scene::NodeType& t = g.node(node)->type();
    const int matrix = t.attrIndex("controls.matrix"), point = t.attrIndex("controls.point"), offset = t.attrIndex("controls.offset");
    const curve::Splines splines = curve::shapeSplines(g, node);
    std::vector<std::pair<size_t, size_t>> points;
    for (size_t s = 0; s < splines.size(); ++s)
        for (size_t p = 0; p < splines[s].points.size(); ++p)
            points.emplace_back(s, p);
    if (ids.empty())
        for (uint32_t i = 0; i < points.size(); ++i)
            ids.push_back(i);
    const glm::dmat4 world = std::get<glm::dmat4>(g.value({node, scene::Transform::kWorldMatrix}));
    const glm::dmat4 into = glm::inverse(std::get<glm::dmat4>(g.value({handle, scene::Transform::kWorldMatrix})));
    std::set<int64_t> taken;
    int next = 0;
    for (int e : g.groupIndices(node, "controls"))
    {
        next = std::max(next, e + 1);
        if (const PlugValue* v = g.node(node)->element(point, e))
            taken.insert(std::get<int64_t>(*v));
    }
    for (uint32_t id : ids)
    {
        if (id >= points.size())
            continue;
        const auto [s, p] = points[id];
        const uint32_t component = curve::componentId(s, p, curve::PointRole::Point);
        if (taken.contains(component))
            throw Unsupported("a second cluster on the same curve point");
        const glm::dvec3 at = glm::dvec3(into * world * glm::dvec4(splines[s].points[p], 1.0));
        glm::dmat4 local(1.0);
        local[3] = glm::dvec4(at, 1.0);
        g.setValue({node, point, -1, next}, int64_t(component));
        g.setValue({node, offset, -1, next}, local);
        g.connect({handle, scene::Transform::kWorldMatrix}, {node, matrix, -1, next});
        ++next;
    }
    const NodeId id = makeNode("mayaNode", name);
    setMeta(id, "type", "cluster");
    return g.path(id);
}

std::string makeCluster(const std::string& shape, const std::string& handle, const std::vector<uint32_t>& ids, const std::string& name)
{
    UndoChunk chunk("cluster");
    const Obj o = object(shape), h = object(handle);
    if (graph().node(o.id)->type().isA("curve"))
        return clusterCurve(o.id, h.id, ids, name);
    if (!graph().node(o.id)->type().isA("mesh"))
        throw Unsupported("a cluster on '" + typeOf(o) + "'");
    return clusterMesh(o.id, h.id, ids, name);
}

// ------------------------------------------------------------------------------------------------ callbacks

struct Callback
{
    std::string kind;
    std::shared_ptr<PyObject> fn;
    NodeId id = kNoNode;
    bool shape = false;
};

std::map<int, Callback>& callbacks()
{
    static std::map<int, Callback> c;
    return c;
}

int nextToken = 1;

template <class... A> nb::object fire(const Callback& c, A&&... args)
{
    try
    {
        return nb::borrow<nb::object>(c.fn.get())(std::forward<A>(args)...);
    }
    catch (nb::python_error& e)
    {
        e.restore();
        PyErr_Print();
        return nb::none();
    }
}

/** Runs the callbacks of some kinds; a copy, since they may add and remove others. */
template <class F> void each(std::initializer_list<const char*> kinds, F&& run)
{
    std::vector<int> tokens;
    for (const auto& [token, c] : callbacks())
        if (std::ranges::any_of(kinds, [&](const char* k) { return c.kind == k; }))
            tokens.push_back(token);
    if (tokens.empty() || !initialized())
        return;
    Gil gil;
    for (int token : tokens)
        if (auto it = callbacks().find(token); it != callbacks().end())
        {
            const Callback c = it->second;
            run(c);
        }
}

std::map<NodeId, std::string>& lastNames()
{
    static std::map<NodeId, std::string> names;
    return names;
}

/** Nodes whose callbacks ran before a script deleted them. */
std::set<NodeId>& told()
{
    static std::set<NodeId> ids;
    return ids;
}

void aboutToDelete(NodeId id)
{
    if (callbacks().empty() || isHelper(id))
        return;
    told().insert(id);
    const bool only = isShapeOnly(*graph().node(id));
    each({"nodeRemoved"}, [&](const Callback& c) {
        fire(c, int64_t(id), only);
        if (const Node* n = graph().node(id); n && bearsShape(*n) && !only)
            fire(c, int64_t(id), true);
    });
    each({"preRemoval", "destroyed"}, [&](const Callback& c) {
        if (c.id == id)
            fire(c);
    });
}

void onChange(scene::Change change, NodeId id)
{
    using scene::Change;
    Graph& g = graph();
    if (callbacks().empty())
    {
        if ((change == Change::Created || change == Change::Renamed) && g.node(id))
            lastNames()[id] = g.node(id)->name();
        return;
    }
    switch (change)
    {
    case Change::Created:
        if (g.node(id) && !isHelper(id))
            each({"nodeAdded"}, [&](const Callback& c) {
                fire(c, int64_t(id), isShapeOnly(*g.node(id)));
                if (const Node* n = g.node(id); n && bearsShape(*n) && !isShapeOnly(*n))
                    fire(c, int64_t(id), true);
            });
        if (g.node(id))
            lastNames()[id] = g.node(id)->name();
        break;
    case Change::Deleted:
        if (told().erase(id))
        {
            lastNames().erase(id);
            break;
        }
        dying()[id] = lastNames()[id];
        each({"nodeRemoved"}, [&](const Callback& c) { fire(c, int64_t(id), false); });
        each({"preRemoval", "destroyed"}, [&](const Callback& c) {
            if (c.id == id)
                fire(c);
        });
        lastNames().erase(id);
        dying().erase(id);
        break;
    case Change::Renamed:
    {
        const std::string old = lastNames()[id];
        each({"renamed"}, [&](const Callback& c) {
            if (c.id == kNoNode || c.id == id)
                fire(c, int64_t(id), c.id != kNoNode && c.shape, old);
        });
        if (g.node(id))
            lastNames()[id] = g.node(id)->name();
        break;
    }
    case Change::Value:
    case Change::Connection:
    {
        const PlugRef* p = g.changedPlug();
        if (!p || !g.node(id))
            break;
        const bool connection = change == Change::Connection;
        const std::optional<PlugRef> src = connection ? g.source(*p) : std::nullopt;
        const std::string name = g.plugName(*p), other = src ? g.plugName(*src) : std::string();
        const int msg = connection ? (src ? 1 : 2) | 2048 | 16384 : 8;
        each({"attrChanged"}, [&](const Callback& c) {
            if (c.id == id)
                fire(c, msg, name, other);
        });
        if (connection)
            each({"connection"}, [&](const Callback& c) { fire(c, other, name, src.has_value()); });
        break;
    }
    case Change::Attrs:
        each({"attrAddedRemoved"}, [&](const Callback& c) {
            if (c.id == id)
                fire(c, 64, g.path(id) + "." + (g.node(id)->type().attrs.empty() ? std::string() : g.node(id)->type().attrs.back().name));
        });
        break;
    default: break;
    }
}

/** How many times nodes were made, deleted, reparented or connected in the current graph since this was first asked. */
uint64_t structureCount()
{
    static uint64_t count = 0;
    static const Graph* listening = nullptr;
    if (listening != &graph())
    {
        listening = &graph();
        graph().addListener(
            [](scene::Change c, NodeId) {
                using scene::Change;
                if (c == Change::Created || c == Change::Deleted || c == Change::Reparented || c == Change::Connection || c == Change::Cleared ||
                    c == Change::Reset)
                    ++count;
            },
            true);
    }
    return count;
}

bool fireKind(const std::string& kind);
std::set<std::string>& busy();

/** Lila's events as callback kinds, "event:sceneNew": whatever made them happen, a script or the window. */
void followEvents()
{
    static bool following = false;
    if (std::exchange(following, true))
        return;
    for (int i = 0; i < int(events::Event::Count); ++i)
        if (const events::Event e = events::Event(i); e != events::Event::AppIdle)
            events::subscribe(e, [e](const events::EventData&) {
                if (e == events::Event::TimeChanged)
                    fireKind("time");
                fireKind("event:" + std::string(events::name(e)));
                // Nothing may reach Python once it is gone. Released outside the map: a released function's owner can
                // remove its other callbacks as it goes.
                if (e == events::Event::Shutdown)
                {
                    std::map<int, Callback> gone;
                    gone.swap(callbacks());
                }
            });
    ops::addExecuteListener([](const ExecuteEvent& e) {
        static const std::map<std::string, std::string, std::less<>> kinds = {{"newScene", "New"}, {"openScene", "Open"}, {"saveScene", "Save"}};
        // cmds.file tells its own callbacks, and can be stopped by them.
        if (const auto it = kinds.find(e.name); it != kinds.end() && !e.done && busy().empty())
            fireKind("scene:Before" + it->second);
    });
}

int addCallback(const std::string& kind, nb::callable fn, int64_t id, bool shape)
{
    static const std::vector<std::string> kinds = {"nodeAdded", "nodeRemoved", "renamed",  "preRemoval", "destroyed", "attrChanged",
                                                   "attrAddedRemoved", "connection", "time"};
    if (!kind.starts_with("scene:") && !kind.starts_with("check:") && !kind.starts_with("event:") && std::ranges::find(kinds, kind) == kinds.end())
        throw Unsupported("callback '" + kind + "'");
    static const Graph* listening = nullptr;
    if (listening != &graph())
    {
        listening = &graph();
        for (NodeId n : graph().nodes())
            lastNames()[n] = graph().node(n)->name();
        graph().addListener([](scene::Change c, NodeId n) { onChange(c, n); });
    }
    followEvents();
    beforeDelete() = aboutToDelete;
    callbacks()[nextToken] = {kind, hold(fn), id > 0 ? objOf(id, shape).id : kNoNode, shape};
    return nextToken++;
}

/** What cmds.file is in the middle of ("newing", "opening", "saving" ...). */
std::set<std::string>& busy()
{
    static std::set<std::string> kinds;
    return kinds;
}

/** Runs a kind's callbacks; false when one of a check's returned False. */
bool fireKind(const std::string& kind)
{
    bool ok = true;
    each({kind.c_str()}, [&](const Callback& c) {
        const nb::object r = fire(c);
        if (nb::isinstance<nb::bool_>(r) && !nb::cast<bool>(r))
            ok = false;
    });
    return ok;
}
} // namespace om
} // namespace

/** _lila.maya.om_*: what the OpenMaya modules need beyond commands. */
void bindOm(nb::module_& r)
{
    using namespace om;
    r.def("om_id", [](const std::string& name) -> std::pair<int64_t, bool> {
        const std::vector<Obj> found = findObjects(name);
        if (found.size() != 1)
            return {0, false};
        return {handleOf(found[0]), found[0].shape};
    });
    r.def("om_name", [](int64_t id, bool shape, bool full) -> std::string {
        if (id == 0)
            return {};
        const Obj o = objOf(id, shape);
        if (alive(o))
            return nameOf(o, full);
        const auto gone = dying().find(o.id);
        return gone == dying().end() ? std::string() : gone->second;
    });
    r.def("om_uuid", [](int64_t id, bool shape) -> std::string {
        const json u = execute("ls", json::array({nameOf(objOf(id, shape), true)}), {{"uuid", true}});
        return u.empty() ? std::string() : u[0].get<std::string>();
    });
    r.def("om_set_uuid", [](int64_t id, bool shape, const std::string& uuid) {
        const Obj o = objOf(id, shape);
        setMeta(o.id, o.shape && !isShapeOnly(*graph().node(o.id)) ? "shapeUuid" : "uuid", uuid);
    });
    r.def(
        "om_log_listen",
        [](nb::callable fn) {
            // Main thread only, and not again while one runs: a listener that prints would hear itself.
            // Dropped without a decref once Python has shut down: the sink can outlive it until the process exits.
            auto held = std::shared_ptr<nb::callable>(new nb::callable(std::move(fn)), [](nb::callable* c) {
                if (Py_IsInitialized())
                {
                    nb::gil_scoped_acquire gil;
                    delete c;
                }
            });
            return log::addSink([held](const LogEntry& e) {
                static bool busy = false;
                if (!mainq::isMainThread() || busy)
                    return;
                busy = true;
                {
                    nb::gil_scoped_acquire gil;
                    try
                    {
                        (*held)(int(e.level), e.text);
                    }
                    catch (nb::python_error& err)
                    {
                        err.restore();
                        PyErr_Print();
                    }
                }
                busy = false;
            });
        },
        nb::arg("fn"), "Calls fn(level, text) for each log entry written on the main thread. Returns an id for om_log_unlisten.");
    r.def("om_log_unlisten", [](int id) { log::removeSink(id); });
    r.def("om_undo_mark", [] {
        UndoStack& u = UndoStack::get();
        return nb::make_tuple(u.chunkOpen(), u.openEdits(), u.newestId());
    });
    r.def("om_undo_rollback", [](size_t edits) { UndoStack::get().rollbackTo(edits); });
    r.def("om_structure", &structureCount, "A number that changes whenever a node is made, deleted, reparented or connected.");
    r.def("om_mesh_version", &meshVersion);
    r.def("om_mesh_create", &meshCreate);
    r.def("om_mesh_set", &meshSet);
    r.def("om_mesh_set_uvs", &meshSetUvs);
    r.def("om_busy", [](const std::string& what) {
        return what == "undoing" || what == "redoing" ? UndoStack::get().replaying() : busy().contains(what);
    });
    r.def("om_set_busy", [](const std::string& what, bool on) { on ? (void)busy().insert(what) : (void)busy().erase(what); });
    r.def("om_curve_get", &curveGet);
    r.def("om_curve_set", &curveSet);
    r.def("om_skin_get", &skinGet);
    r.def("om_skin_rows", &skinRows);
    r.def("om_skin_set", &skinSet);
    r.def("om_skin_blend_get", [](int64_t id) {
        const size_t count = scene::skin::table(graph(), skinOf(id)).points.size();
        std::vector<double> out(count, 0.0);
        const json stored = meta(NodeId(id)).value("blendWeights", json::object());
        for (const auto& [v, w] : stored.items())
            if (const size_t i = size_t(std::atoll(v.c_str())); i < count)
                out[i] = w.get<double>();
        return array(std::move(out), {count});
    });
    r.def("om_skin_blend_set", [](int64_t id, const Uints& vertices, const Doubles& weights) {
        json m = meta(skinOf(id)).value("blendWeights", json::object());
        for (size_t i = 0; i < vertices.size() && i < weights.size(); ++i)
            m[std::to_string(vertices.data()[i])] = weights.data()[i];
        setMeta(NodeId(id), "blendWeights", m);
    });
    r.def("om_skin_geometry", &deformedShapes);
    r.def("skin_influences", [](int64_t id) {
        std::vector<int64_t> out;
        for (const scene::skin::Influence& i : influencesOf(skinOf(id)))
            out.push_back(int64_t(i.joint));
        return out;
    });
    r.def("skin_links", [](int64_t id) {
        std::vector<std::pair<int64_t, int64_t>> out;
        for (const scene::skin::Influence& i : influencesOf(skinOf(id)))
            out.emplace_back(int64_t(i.link), int64_t(i.joint));
        return out;
    });
    r.def("om_callback_add", &addCallback, nb::arg("kind"), nb::arg("fn"), nb::arg("id") = 0, nb::arg("shape") = false);
    r.def("om_callback_remove", [](int token) {
        // Released once the map is whole again, since releasing it can run a __del__ that removes others.
        auto gone = callbacks().extract(token);
    });
    r.def("om_fire", &fireKind);
    r.def("set_time", [](double seconds) {
        graph().setTime(seconds, false);
        graph().evaluate();
    });
    r.def("lila_plug", [](const std::string& name) { return graph().fullPlugName(ensureRef(plug(name))); });
    r.def("lila_plug_short", [](const std::string& name) { return graph().plugName(ensureRef(plug(name))); });
    r.def("split_shape", [](const std::string& name) { return nameOf({splitShape(object(name).id), true}, true); });
    r.def("get_meta", [](const std::string& name, const std::string& key) -> nb::object {
        const json& m = meta(object(name).id);
        return m.contains(key) ? toPy(m[key]) : nb::none();
    });
    r.def("set_meta", [](const std::string& name, const std::string& key, nb::handle value) { setMeta(object(name).id, key, toJson(value)); },
          nb::arg("name"), nb::arg("key"), nb::arg("value").none());
    r.def("make_helper", [](const std::string& type, const std::string& name, const std::string& role) {
        return nameOf({makeHelper(type, name, role, kNoNode)}, true);
    });
    r.def("om_set_transient", [](uint32_t id, bool on) {
        scene::Node* n = graph().node(NodeId(id));
        if (n)
            n->setTransient(on);
    });
    r.def("om_transient", [](uint32_t id) { const scene::Node* n = graph().node(NodeId(id)); return n && n->transient(); });
    r.def("cluster", &makeCluster, nb::arg("shape"), nb::arg("handle"), nb::arg("ids"), nb::arg("name"),
          "A cluster on some (or, given none, all) of a mesh's or curve's points, following a transform. Returns its node.");
    r.def("print_warning", &printWarning);
    r.def("up_axis", [] { return std::string(math::upAxis() == math::UpAxis::Z ? "z" : "y"); });
}
} // namespace lila::python
