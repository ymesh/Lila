#include "scene/Debevel.h"

#include "ops/Command.h"
#include "core/Log.h"
#include "core/Profile.h"
#include "geo/FoldEdges.h"
#include "geo/Mesh.h"
#include "geo/PickFollower.h"
#include "scene/AutoBevel.h"
#include "scene/Components.h"
#include "scene/ExtrudeModifier.h"
#include "scene/Graph.h"
#include "scene/Instancing.h"
#include "scene/MeshNodes.h"

#include <algorithm>
#include <cmath>
#include <iterator>

namespace lila::scene
{
namespace
{
using geo::Index;

enum Attr
{
    kInMesh,
    kEnabled,
    kMaxWidth,
    kMinAngle,
    kTolerance,
    kHardEdges,
    kEditing,
    kOverrides,
    kEditBackup,
    kOutMesh,
    kState,
    kStrips,
    kSkipped,
    kLostOverrides,
};

/** Opaque json payload: the selection to restore when Edit Strips ends. */
struct JsonData final : Data
{
    json value;
    const char* kind() const override { return "debevelEditBackup"; }
    json toJson() const override { return {{"kind", kind()}, {"value", value}}; }
};

geo::DebevelOptions baseOptions(const Node& n)
{
    geo::DebevelOptions o;
    o.maxWidth = n.as<double>(kMaxWidth);
    o.minAngle = n.as<double>(kMinAngle);
    o.tolerance = n.as<double>(kTolerance);
    o.hardEdges = n.as<bool>(kHardEdges);
    return o;
}

bool sameTopology(const geo::Mesh& m, const DebevelOverrides& o)
{
    return m.pointCapacity() == o.points && m.edgeCapacity() == o.edges && m.faceCapacity() == o.faces;
}

/** The hand-picked faces found on m. */
void matchOverrides(const geo::Mesh& m, const Node& n, std::vector<Index>& add, std::vector<Index>& remove, int* lost)
{
    auto* o = dynamic_cast<const DebevelOverrides*>(n.as<DataPtr>(kOverrides).get());
    if (lost)
        *lost = 0;
    if (!o || (o->add.empty() && o->remove.empty()))
        return;
    geo::FaceMatcher matcher(m);
    const bool same = sameTopology(m, *o);
    for (auto [refs, out] : {std::pair{&o->add, &add}, {&o->remove, &remove}})
        for (const geo::FaceRef& r : *refs)
        {
            const Index f = matcher.find(r, same);
            if (f == geo::kInvalid)
            {
                if (lost)
                    ++*lost;
                continue;
            }
            out->push_back(f);
        }
}

geo::Mesh runDebevel(const geo::Mesh& in, const Node& n, geo::DebevelResult* r, int* lost)
{
    std::vector<Index> add, remove;
    matchOverrides(in, n, add, remove, lost);
    geo::DebevelOptions o = baseOptions(n);
    o.addFaces = add;
    o.removeFaces = remove;
    return geo::debevel(in, o, r);
}

class DebevelNode final : public ModifierNode
{
public:
    DebevelNode()
    {
        inAttr = kInMesh;
        enabledAttr = kEnabled;
        outAttr = kOutMesh;
        apply = [](const geo::Mesh& in, const Node& n) { return runDebevel(in, n, nullptr, nullptr); };
    }

    bool editingInput() const override { return as<bool>(kEditing); }

    void compute(const EvalContext&) override
    {
        LILA_ZONE();

        const MeshPtr& in = as<MeshPtr>(kInMesh);
        auto st = std::make_shared<DebevelState>();
        st->mesh = in;
        setOutput(kOutMesh, in);
        setOutput(kStrips, int64_t(0));
        setOutput(kSkipped, int64_t(0));
        setOutput(kLostOverrides, int64_t(0));
        if (!in || (!as<bool>(kEnabled) && !as<bool>(kEditing)) || modifiers::bypassed(in))
        {
            setOutput(kState, DataPtr(st));
            return;
        }
        try
        {
            auto out = std::make_shared<geo::Mesh>(runDebevel(*modifiers::markedInput(*this, in), *this, &st->result, &st->lost));
            setOutput(kStrips, int64_t(st->result.strips));
            setOutput(kSkipped, int64_t(st->result.skipped));
            setOutput(kLostOverrides, int64_t(st->lost));
            if (as<bool>(kEditing))
            {
                auto shown = std::make_shared<geo::Mesh>(*in);
                shown->pointAttrs().add(modifiers::kBypassLayer, geo::AttrType::Bool);
                setOutput(kOutMesh, MeshPtr(std::move(shown)));
            }
            else if (!st->result.faces.empty())
                setOutput(kOutMesh, MeshPtr(std::move(out)));
        }
        catch (const std::exception& e)
        {
            log::warn("{}: {}", name(), e.what());
            setOutput(kOutMesh, in);
        }
        setOutput(kState, DataPtr(st));
    }
};

json refToJson(const geo::FaceRef& r) { return json::array({r.face, r.size, r.centroid.x, r.centroid.y, r.centroid.z, r.radius}); }

geo::FaceRef refFromJson(const json& j)
{
    geo::FaceRef r;
    if (!j.is_array() || j.size() != 6)
        return r;
    r.face = j[0].get<Index>();
    r.size = j[1].get<Index>();
    r.centroid = {j[2].get<double>(), j[3].get<double>(), j[4].get<double>()};
    r.radius = j[5].get<double>();
    return r;
}

AttrDef param(std::string name, PlugType type, PlugValue def, std::string doc, uint32_t extra = AttrKeyable, std::optional<double> lo = {},
              std::optional<double> hi = {})
{
    return {.name = std::move(name), .type = type, .defaultValue = std::move(def), .flags = AttrInput | AttrStorable | extra,
            .doc = std::move(doc), .minValue = lo, .maxValue = hi};
}

/** A named debevelModifier, or the one editing (else the first) in a named or selected mesh's stack. */
Node& modifierArg(const Args& a, const char* cmd)
{
    Graph& g = Graph::current();
    for (const std::string& name : a.objects())
    {
        Node* n = g.find(name);
        if (!n)
            continue;
        if (debevel::isDebevel(*n))
            return *n;
        if (n->type().isA("mesh"))
        {
            std::vector<NodeId> s = modifiers::stack(g, n->id());
            for (NodeId id : s)
                if (debevel::editing(*g.node(id)))
                    return *g.node(id);
            for (NodeId id : s)
                if (debevel::isDebevel(*g.node(id)))
                    return *g.node(id);
        }
    }
    throw CommandError(std::string(cmd) + ": give a debevel modifier or a mesh that has one");
}

void endEdit(Graph& g, Node& mod)
{
    const NodeId mesh = modifiers::meshOf(g, mod.id());
    json backup;
    if (auto* d = dynamic_cast<const JsonData*>(mod.as<DataPtr>(kEditBackup).get()))
        backup = d->value;
    g.setValue({mod.id(), kEditing, -1}, false);
    g.setValue({mod.id(), kEditBackup, -1}, DataPtr());
    if (mesh != kNoNode)
        modifiers::restoreSelection(g, mesh, backup);
}

Node& editingArg(const Args& a, const char* cmd)
{
    Node& mod = modifierArg(a, cmd);
    if (!debevel::editing(mod))
        throw CommandError(std::string(cmd) + ": " + mod.path() + " is not editing its strips");
    return mod;
}

json infoJson(const Node& mod, const DebevelState* st)
{
    if (!st)
        return {{"strips", 0}, {"skipped", 0}, {"faces", json::array()}, {"skippedFaces", json::array()}, {"edges", json::array()},
                {"lost", 0}, {"editing", debevel::editing(mod)}};
    const geo::DebevelResult& r = st->result;
    return {{"strips", r.strips}, {"skipped", r.skipped}, {"faces", r.faces}, {"skippedFaces", r.skippedFaces}, {"edges", r.edges},
            {"width", r.width}, {"segments", r.segments}, {"profile", r.profile}, {"lost", st->lost}, {"editing", debevel::editing(mod)}};
}

/** Puts a new autoBevel above the debevel, bevelling exactly the restored edges with the measured shape. */
NodeId addRebevel(Graph& g, Node& mod, NodeId mesh)
{
    const auto st = debevel::state(g, mod.id());
    if (!st || st->result.edges.empty())
        return kNoNode;
    const auto dsts = g.destinations({mod.id(), kOutMesh, -1});
    if (dsts.empty())
        return kNoNode;
    const PlugRef into = dsts[0];
    Node* bevel = g.createNode(*types::find("autoBevelModifier"), {}, kNoNode, true);
    modifiers::insert(g, *bevel, mesh, into);
    const geo::DebevelResult& r = st->result;
    auto set = [&](const char* attr, PlugValue v) { g.setValue(g.plug(bevel->path() + "." + attr), std::move(v)); };
    set("mode", int64_t(2)); // manual
    if (r.width > 0.0)
        set("offset", r.width);
    if (r.segments > 0)
        set("segments", int64_t(std::clamp(r.segments, 1, 32)));
    set("profile", r.profile);
    g.evaluate();
    const MeshPtr sharp = mod.as<MeshPtr>(kOutMesh);
    if (!sharp)
        return bevel->id();
    auto o = std::make_shared<BevelOverrides>();
    o->points = sharp->pointCapacity();
    o->edges = sharp->edgeCapacity();
    o->faces = sharp->faceCapacity();
    for (Index e : r.edges)
        o->add.push_back(geo::edgeRef(*sharp, e));
    set("overrides", DataPtr(o));
    return bevel->id();
}
} // namespace

json DebevelOverrides::toJson() const
{
    json added = json::array(), removed = json::array();
    for (const geo::FaceRef& r : add)
        added.push_back(refToJson(r));
    for (const geo::FaceRef& r : remove)
        removed.push_back(refToJson(r));
    return {{"kind", kind()}, {"points", points}, {"edges", edges}, {"faces", faces}, {"add", added}, {"remove", removed}};
}

DataPtr DebevelOverrides::fromJson(const json& j)
{
    auto o = std::make_shared<DebevelOverrides>();
    o->points = j.value("points", Index(0));
    o->edges = j.value("edges", Index(0));
    o->faces = j.value("faces", Index(0));
    for (const json& r : j.value("add", json::array()))
        o->add.push_back(refFromJson(r));
    for (const json& r : j.value("remove", json::array()))
        o->remove.push_back(refFromJson(r));
    return o;
}

namespace debevel
{
bool isDebevel(const Node& n) { return dynamic_cast<const DebevelNode*>(&n) != nullptr; }

bool editing(const Node& modifier) { return isDebevel(modifier) && modifier.as<bool>(kEditing); }

std::shared_ptr<const DebevelState> state(Graph& g, NodeId modifier)
{
    Node* n = g.node(modifier);
    if (!n || !isDebevel(*n))
        return nullptr;
    g.evaluate();
    return std::dynamic_pointer_cast<const DebevelState>(n->as<DataPtr>(kState));
}

void baseRemapped(Graph& g, Node& modifier, const geo::PickMap& follow, const geo::Mesh& before, const geo::Mesh& base)
{
    if (!isDebevel(modifier))
        return;
    auto* o = dynamic_cast<const DebevelOverrides*>(modifier.as<DataPtr>(kOverrides).get());
    if (!o || (o->add.empty() && o->remove.empty()))
        return;
    const geo::FaceMatcher matcher(before);
    const bool same = sameTopology(before, *o);
    auto followed = [&](const std::vector<geo::FaceRef>& refs) {
        std::vector<Index> faces;
        std::vector<geo::FaceRef> out;
        for (geo::FaceRef r : refs)
            if (const auto now = follow.face(matcher.find(r, same)))
                std::ranges::copy(*now, std::back_inserter(faces));
            else
            {
                // Only its position can find it again.
                r.face = geo::kInvalid;
                out.push_back(r);
            }
        std::ranges::sort(faces);
        faces.erase(std::ranges::unique(faces).begin(), faces.end());
        for (Index f : faces)
            out.push_back(geo::faceRef(base, f));
        return out;
    };
    auto next = std::make_shared<DebevelOverrides>();
    next->add = followed(o->add);
    next->remove = followed(o->remove);
    next->points = base.pointCapacity();
    next->edges = base.edgeCapacity();
    next->faces = base.faceCapacity();
    g.setValue({modifier.id(), kOverrides, -1}, DataPtr(next));
}

int dropLost(Graph& g, Node& modifier)
{
    if (!isDebevel(modifier))
        return 0;
    auto* o = dynamic_cast<const DebevelOverrides*>(modifier.as<DataPtr>(kOverrides).get());
    const MeshPtr in = modifier.as<MeshPtr>(kInMesh);
    if (!o || !in)
        return 0;
    const geo::FaceMatcher matcher(*in);
    const bool same = sameTopology(*in, *o);
    auto next = std::make_shared<DebevelOverrides>(*o);
    size_t dropped = 0;
    for (auto* refs : {&next->add, &next->remove})
        dropped += std::erase_if(*refs, [&](const geo::FaceRef& r) { return matcher.find(r, same) == geo::kInvalid; });
    if (dropped > 0)
        g.setValue({modifier.id(), kOverrides, -1}, DataPtr(next));
    return int(dropped);
}

void baseTransformed(Graph& g, Node& modifier, const glm::dmat4& m)
{
    if (!isDebevel(modifier))
        return;
    auto* o = dynamic_cast<const DebevelOverrides*>(modifier.as<DataPtr>(kOverrides).get());
    if (!o || (o->add.empty() && o->remove.empty()))
        return;
    auto next = std::make_shared<DebevelOverrides>(*o);
    const double scale = std::cbrt(std::abs(glm::determinant(glm::dmat3(m))));
    for (auto* refs : {&next->add, &next->remove})
        for (geo::FaceRef& r : *refs)
        {
            r.centroid = glm::dvec3(m * glm::dvec4(r.centroid, 1.0));
            r.radius *= scale;
        }
    g.setValue({modifier.id(), kOverrides, -1}, DataPtr(next));
}

void registerTypes()
{
    if (types::find("debevelModifier"))
        return;
    data::registerKind("debevelOverrides", &DebevelOverrides::fromJson);
    data::registerKind("debevelEditBackup", [](const json& j) -> DataPtr {
        auto d = std::make_shared<JsonData>();
        d->value = j.value("value", json());
        return d;
    });

    NodeType t;
    t.name = "debevelModifier";
    t.icon = "stack-2";
    t.doc = "Finds bevels baked into its input (strips of narrow faces between two larger ones, and their corner patches) and "
            "collapses them back to sharp edges. Use it under an Auto Bevel to swap an imported mesh's baked bevels for live ones.";
    t.ownAttrs = {
        {.name = "inMesh", .type = PlugType::Mesh, .defaultValue = MeshPtr(), .flags = AttrInput | AttrHidden},
        param("enabled", PlugType::Bool, true, "Turn the modifier off without removing it."),
        param("maxWidth", PlugType::Float, 2.0, "Widest bevel to remove, measured across the strip, cm. Keep it under the thickness of thin parts.",
              AttrKeyable, 0.0),
        param("minAngle", PlugType::Float, 20.0, "Smallest fold to restore, degrees between the faces either side of a strip.", AttrKeyable, 0.0, 180.0),
        param("tolerance", PlugType::Float, 0.5,
              "How much more a strip may turn than the fold it rounds, as a fraction of the fold. Higher accepts wavier strips. Ridges "
              "and grooves still stay.",
              AttrKeyable, 0.0, 4.0),
        param("hardEdges", PlugType::Bool, true, "Mark the restored edges hard."),
        param("editing", PlugType::Bool, false, "Edit Strips is in progress.", AttrHidden),
        {.name = "overrides", .type = PlugType::Data, .defaultValue = DataPtr(), .flags = AttrInput | AttrStorable | AttrHidden,
         .doc = "Faces added and removed by hand."},
        {.name = "editBackup", .type = PlugType::Data, .defaultValue = DataPtr(), .flags = AttrInput | AttrStorable | AttrHidden,
         .doc = "Selection to restore when Edit Strips ends."},
        {.name = "outMesh", .type = PlugType::Mesh, .defaultValue = MeshPtr(), .flags = AttrOutput | AttrHidden},
        {.name = "state", .type = PlugType::Data, .defaultValue = DataPtr(), .flags = AttrOutput | AttrHidden},
        {.name = "strips", .type = PlugType::Int, .defaultValue = int64_t(0), .flags = AttrOutput, .doc = "Strip cross-sections collapsed."},
        {.name = "skipped", .type = PlugType::Int, .defaultValue = int64_t(0), .flags = AttrOutput,
         .doc = "Cross-sections that looked like a bevel but failed the rules."},
        {.name = "lostOverrides", .type = PlugType::Int, .defaultValue = int64_t(0), .flags = AttrOutput,
         .doc = "Hand-picked faces no longer found on the input mesh."},
        {.name = "exportEnabled", .type = PlugType::Bool, .defaultValue = true, .flags = AttrInput | AttrStorable,
         .doc = "Apply the modifier when exporting."},
    };
    t.create = [] { return std::make_unique<DebevelNode>(); };
    types::registerType(std::move(t));
}

void registerCommands()
{
    using T = ArgType;
    ops::registerCommand({
        .name = "debevel",
        .doc = "Add a debevel modifier at the bottom of each mesh's stack, collapsing its baked bevels to sharp edges, and with "
               "rebevel an Auto Bevel right above it that bevels the restored edges at the measured width, segments and profile. "
               "Returns [{debevel, autoBevel, strips, skipped}].",
        .positionalDoc = "meshes",
        .flags = {{"maxWidth", "", T::Float, 2.0, "Widest bevel to remove, cm.", {}, {}, 0.0},
                  {"minAngle", "", T::Float, 20.0, "Smallest fold to restore, degrees.", {}, {}, 0.0, 180.0},
                  {"tolerance", "", T::Float, 0.5, "How much more a strip may turn than its fold, as a fraction.", {}, {}, 0.0, 4.0},
                  {"hardEdges", "", T::Bool, true, "Mark the restored edges hard."},
                  {"rebevel", "", T::Bool, true, "Add an Auto Bevel that bevels the restored edges."}},
        .run = [](const Args& a) -> json {
            Graph& g = Graph::current();
            json out = json::array();
            for (const std::string& name : withGroupMeshes(a.objects()))
            {
                Node* picked = g.find(name);
                if (!picked || !picked->type().isA("mesh"))
                    continue;
                const NodeId mesh = instancing::root(g, picked->id());
                Node* mod = g.createNode(*types::find("debevelModifier"), {}, kNoNode, true);
                const std::vector<NodeId> stack = modifiers::stack(g, mesh);
                const PlugRef into = stack.empty() ? PlugRef{mesh, MeshNode::kInMesh, -1}
                                                   : PlugRef{stack.front(), modifiers::asModifier(g.node(stack.front()))->inAttr, -1};
                modifiers::insert(g, *mod, mesh, into);
                g.setValue({mod->id(), kMaxWidth, -1}, a.get<double>("maxWidth"));
                g.setValue({mod->id(), kMinAngle, -1}, a.get<double>("minAngle"));
                g.setValue({mod->id(), kTolerance, -1}, a.get<double>("tolerance"));
                g.setValue({mod->id(), kHardEdges, -1}, a.get<bool>("hardEdges"));
                const NodeId bevel = a.get<bool>("rebevel") ? addRebevel(g, *mod, mesh) : kNoNode;
                const auto st = debevel::state(g, mod->id());
                out.push_back({{"debevel", mod->path()},
                               {"autoBevel", bevel != kNoNode ? json(g.node(bevel)->path()) : json()},
                               {"strips", st ? st->result.strips : 0},
                               {"skipped", st ? st->result.skipped : 0}});
            }
            if (out.empty())
                throw CommandError("debevel: select or name a mesh");
            return out;
        },
    });

    ops::registerCommand({
        .name = "debevelInfo",
        .doc = "What a debevel modifier found: {strips, skipped, faces, skippedFaces, edges, width, segments, profile, lost, editing}. "
               "faces and skippedFaces are ids on its input mesh, edges on its output.",
        .positionalDoc = "modifier or mesh",
        .undoable = false,
        .run = [](const Args& a) -> json {
            Node& mod = modifierArg(a, "debevelInfo");
            const auto st = state(Graph::current(), mod.id());
            return infoJson(mod, st.get());
        },
    });

    ops::registerCommand({
        .name = "debevelEditStrips",
        .doc = "Show a debevel modifier's input mesh (it and later modifiers pass through) with the faces it removes selected, so "
               "they can be changed with the normal selection tools. Finish with debevelApplyStrips or debevelCancelStrips.",
        .positionalDoc = "modifier or mesh",
        .run = [](const Args& a) -> json {
            Graph& g = Graph::current();
            Node& mod = modifierArg(a, "debevelEditStrips");
            const NodeId mesh = modifiers::meshOf(g, mod.id());
            if (mesh == kNoNode)
                throw CommandError("debevelEditStrips: " + mod.path() + " feeds no mesh");
            for (NodeId id : modifiers::stack(g, mesh))
                if (id != mod.id() && modifiers::asModifier(g.node(id))->editingInput())
                    throw CommandError("debevelEditStrips: " + g.node(id)->path() + " is already editing");
            if (!editing(mod))
            {
                g.evaluate();
                auto backup = std::make_shared<JsonData>();
                backup->value = modifiers::selectionSnapshot(g, mesh);
                g.setValue({mod.id(), kEditBackup, -1}, DataPtr(backup));
                g.setValue({mod.id(), kEditing, -1}, true);
            }
            const auto st = state(g, mod.id());
            g.select({mesh});
            components::select(mesh, ComponentMode::Face, st ? st->result.faces : components::Ids{});
            components::setMode(ComponentMode::Face);
            return mod.path();
        },
    });

    ops::registerCommand({
        .name = "debevelSelectSkipped",
        .doc = "While editing a debevel modifier's strips, add the faces of the strips it skipped to the selection. Returns how many.",
        .positionalDoc = "modifier or mesh",
        .run = [](const Args& a) -> json {
            Graph& g = Graph::current();
            Node& mod = editingArg(a, "debevelSelectSkipped");
            const NodeId mesh = modifiers::meshOf(g, mod.id());
            const auto st = state(g, mod.id());
            const components::Ids faces = st ? st->result.skippedFaces : components::Ids{};
            components::select(mesh, ComponentMode::Face, faces, components::Op::Add);
            components::setMode(ComponentMode::Face);
            return faces.size();
        },
    });

    ops::registerCommand({
        .name = "debevelApplyStrips",
        .doc = "Store the selected faces as the faces a debevel modifier removes (as overrides of its rules) and end Edit Strips. "
               "Returns {added, removed}.",
        .positionalDoc = "modifier or mesh",
        .run = [](const Args& a) -> json {
            Graph& g = Graph::current();
            Node& mod = editingArg(a, "debevelApplyStrips");
            const NodeId mesh = modifiers::meshOf(g, mod.id());
            g.evaluate();
            const MeshPtr in = mod.as<MeshPtr>(kInMesh);
            if (!in || mesh == kNoNode)
                throw CommandError("debevelApplyStrips: " + mod.path() + " has no input mesh");
            const geo::Mesh& m = *in;
            std::vector<uint8_t> want(m.faceCapacity(), 0), rule(m.faceCapacity(), 0);
            for (uint32_t f : components::selected(mesh, ComponentMode::Face))
                if (m.faceValid(f))
                    want[f] = 1;
            geo::DebevelResult r;
            geo::debevel(m, baseOptions(mod), &r);
            for (Index f : r.faces)
                rule[f] = 1;
            auto o = std::make_shared<DebevelOverrides>();
            o->points = m.pointCapacity();
            o->edges = m.edgeCapacity();
            o->faces = m.faceCapacity();
            for (Index f = 0; f < m.faceCapacity(); ++f)
            {
                if (want[f] && !rule[f])
                    o->add.push_back(geo::faceRef(m, f));
                else if (!want[f] && rule[f])
                    o->remove.push_back(geo::faceRef(m, f));
            }
            const json counts = {{"added", o->add.size()}, {"removed", o->remove.size()}};
            g.setValue({mod.id(), kOverrides, -1}, o->add.empty() && o->remove.empty() ? DataPtr() : DataPtr(o));
            endEdit(g, mod);
            return counts;
        },
    });

    ops::registerCommand({
        .name = "debevelCancelStrips",
        .doc = "End a debevel modifier's Edit Strips without changing its faces.",
        .positionalDoc = "modifier or mesh",
        .run = [](const Args& a) -> json {
            Graph& g = Graph::current();
            endEdit(g, editingArg(a, "debevelCancelStrips"));
            return nullptr;
        },
    });

    ops::registerCommand({
        .name = "debevelClearOverrides",
        .doc = "Drop a debevel modifier's hand-picked faces, going back to its rules.",
        .positionalDoc = "modifier or mesh",
        .run = [](const Args& a) -> json {
            Node& mod = modifierArg(a, "debevelClearOverrides");
            Graph::current().setValue({mod.id(), kOverrides, -1}, DataPtr());
            return nullptr;
        },
    });
}
} // namespace debevel
} // namespace lila::scene
