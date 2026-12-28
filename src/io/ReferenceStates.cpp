#include "io/ReferenceStates.h"

#include "core/Log.h"
#include "core/Paths.h"
#include "core/Profile.h"
#include "core/Progress.h"
#include "geo/Ops.h"
#include "geo/Proxy.h"
#include "ops/Command.h"
#include "ops/Undo.h"
#include "scene/Graph.h"
#include "scene/MeshNodes.h"
#include "scene/Relocate.h"
#include "scene/StandIns.h"
#include "scene/Transform.h"

#include <algorithm>
#include <limits>
#include <optional>
#include <set>

namespace lila::io::refs
{
namespace fs = std::filesystem;
using json = nlohmann::json;
using scene::Graph;
using scene::Node;
using scene::NodeId;

namespace
{
// A light mesh keeps its shape: below the minimum it is shown as it is.
constexpr size_t kMinTriangles = 500, kMaxTriangles = 20000;

/** One stand-in, as it is or as it will be made. */
struct StandIn
{
    std::string name;
    std::string root; // the baseline key of the object it stands for
    std::optional<std::string> parent;
    json attrs = json::object();
    json placed = json::object(); // parent and attrs when it was made, which tell what was changed since
    scene::MeshPtr mesh;
    glm::dvec3 min{0.0}, max{0.0};
};

int attrOf(const Node& n, const char* name) { return n.type().attrIndex(name); }

/** The values that place and show a node, by attribute name. */
json placement(const Node& n)
{
    const scene::NodeType& transform = *scene::types::find("transform");
    json out = json::object();
    for (const scene::AttrDef& def : transform.attrs)
    {
        const int i = attrOf(n, def.name.c_str());
        if (i < 0 || !(def.flags & scene::AttrInput) || !(def.flags & scene::AttrStorable) || (def.flags & (scene::AttrArray | scene::AttrInherits)))
            continue;
        if (def.type == scene::PlugType::Vec3 || def.type == scene::PlugType::Float || def.type == scene::PlugType::Bool ||
            def.type == scene::PlugType::Int || def.type == scene::PlugType::Enum)
            out[def.name] = scene::toJson(n.value(i));
    }
    return out;
}

/** The simplified copy and the box of every mesh at and below a node, in the node's space. */
void gather(const Reference& r, NodeId root, bool proxy, StandIn& out)
{
    Graph& g = Graph::current();
    const glm::dmat4 toRoot = glm::inverse(g.node(root)->as<glm::dmat4>(scene::Transform::kWorldMatrix));
    std::vector<geo::Mesh> pieces;
    glm::dvec3 lo(std::numeric_limits<double>::max()), hi(std::numeric_limits<double>::lowest());
    std::vector<NodeId> nodes{root};
    for (NodeId d : g.descendants(root))
        nodes.push_back(d);
    for (NodeId id : nodes)
    {
        const Node* n = g.node(id);
        if (!n || n->referenceId() != r.id || !n->type().isA("mesh") || !scene::effectivelyVisible(g, id))
            continue;
        const scene::MeshPtr mesh = n->as<scene::MeshPtr>(scene::MeshNode::kOutMesh);
        if (!mesh || !mesh->numFaces())
            continue;
        const glm::dmat4 at = toRoot * n->as<glm::dmat4>(scene::Transform::kWorldMatrix);
        for (geo::Index p = 0; p < mesh->pointCapacity(); ++p)
            if (mesh->pointValid(p))
            {
                const glm::dvec3 q(at * glm::dvec4(mesh->position(p), 1.0));
                lo = glm::min(lo, q);
                hi = glm::max(hi, q);
            }
        if (!proxy)
            continue;
        if (geo::Mesh piece = geo::makeProxy(*mesh, 0.05, kMinTriangles, kMaxTriangles); piece.numFaces())
        {
            geo::transformMesh(piece, at);
            pieces.push_back(std::move(piece));
        }
    }
    if (lo.x <= hi.x)
        out.min = lo, out.max = hi;
    if (pieces.empty())
        return;
    std::vector<const geo::Mesh*> all;
    for (const geo::Mesh& m : pieces)
        all.push_back(&m);
    out.mesh = std::make_shared<geo::Mesh>(geo::combine(all));
}

bool sameShape(const geo::Mesh& a, const geo::Mesh& b)
{
    if (a.pointCapacity() != b.pointCapacity() || a.numFaces() != b.numFaces() || a.materialNames() != b.materialNames())
        return false;
    for (geo::Index p = 0; p < a.pointCapacity(); ++p)
        if (a.position(p) != b.position(p))
            return false;
    return true;
}

/** Copies of one file show the same mesh, held once. */
scene::MeshPtr shared(const Reference& r, const StandIn& s)
{
    Graph& g = Graph::current();
    for (const Reference& other : all())
    {
        if (&other == &r || other.loaded || other.path != r.path)
            continue;
        for (NodeId id : standInsOf(other))
        {
            const Node& n = *g.node(id);
            const scene::MeshPtr mesh = n.as<scene::MeshPtr>(attrOf(n, scene::standIns::kMesh));
            if (mesh && n.as<std::string>(attrOf(n, "root")) == s.root && (mesh == s.mesh || sameShape(*mesh, *s.mesh)))
                return mesh;
        }
    }
    return s.mesh;
}

/** A stand-in for each top object of a loaded reference; for the first alone, drawn as a marker, when none has a mesh. */
std::vector<StandIn> describe(const Reference& r, bool proxy)
{
    Graph& g = Graph::current();
    g.evaluate();
    std::vector<StandIn> out, bare;
    for (const auto& [id, key] : r.baselineKeys)
    {
        const Node* n = g.node(id);
        if (!n || !n->type().isA("transform"))
            continue;
        const NodeId parent = g.parent(id);
        if (parent != scene::kNoNode && g.node(parent)->referenceId() == r.id)
            continue;
        StandIn s{.name = n->name(), .root = key, .attrs = placement(*n)};
        if (parent != scene::kNoNode)
            s.parent = g.fullPath(parent);
        s.placed = {{"attrs", s.attrs}, {"parent", s.parent ? json(*s.parent) : json(nullptr)}};
        gather(r, id, proxy, s);
        (s.min == s.max ? bare : out).push_back(std::move(s));
    }
    if (out.empty() && !bare.empty())
        out.push_back(std::move(bare.front()));
    return out;
}

void make(const Reference& r, const std::vector<StandIn>& standIns)
{
    Graph& g = Graph::current();
    const scene::NodeType* type = scene::types::find(kStandInType);
    for (const StandIn& s : standIns)
    {
        const Node* parent = s.parent ? g.find(*s.parent) : nullptr;
        Node* n = g.createNode(*type, s.name, parent ? parent->id() : scene::kNoNode, false);
        const auto set = [&](const char* attr, scene::PlugValue v) { g.setValue({n->id(), attrOf(*n, attr), -1}, std::move(v)); };
        for (const auto& [name, value] : s.attrs.items())
            set(name.c_str(), scene::fromJson(type->attrs[size_t(type->attrIndex(name))], value));
        set("reference", r.ns);
        set("root", s.root);
        set("placed", s.placed.dump());
        set(scene::standIns::kMesh, s.mesh);
        set(scene::standIns::kMin, s.min);
        set(scene::standIns::kMax, s.max);
    }
}

StandIn read(const Node& n)
{
    const Graph& g = Graph::current();
    StandIn s{.name = n.name(), .root = n.as<std::string>(attrOf(n, "root")), .attrs = placement(n)};
    if (const NodeId p = g.parent(n.id()); p != scene::kNoNode)
        s.parent = g.fullPath(p);
    s.placed = json::parse(n.as<std::string>(attrOf(n, "placed")), nullptr, false);
    s.mesh = n.as<scene::MeshPtr>(attrOf(n, scene::standIns::kMesh));
    s.min = n.as<glm::dvec3>(attrOf(n, scene::standIns::kMin));
    s.max = n.as<glm::dvec3>(attrOf(n, scene::standIns::kMax));
    return s;
}

/** What was done to a stand-in since it was made, as edits of its object. */
void keepMoves(Reference& r, const StandIn& s)
{
    if (!s.placed.is_object())
        return;
    json attrs = json::object();
    const json was = s.placed.value("attrs", json::object());
    for (const auto& [name, value] : s.attrs.items())
        if (!was.contains(name) || was[name] != value)
            attrs[name] = value;
    const json parent = s.parent ? json(*s.parent) : json(nullptr);
    const bool moved = parent != s.placed.value("parent", json(nullptr));
    if (attrs.empty() && !moved)
        return;
    auto it = std::ranges::find_if(r.edits, [&](const json& e) { return e.value("node", "") == s.root; });
    if (it == r.edits.end())
    {
        r.edits.push_back({{"node", s.root}});
        it = r.edits.end() - 1;
    }
    for (const auto& [name, value] : attrs.items())
    {
        // Edits name a vector's components, which would win over the whole of it or lose to it by order alone.
        const scene::NodeType& t = *scene::types::find("transform");
        for (const std::string& child : t.attrs[size_t(t.attrIndex(name))].childNames)
            if (it->contains("attrs"))
                (*it)["attrs"].erase(child);
        (*it)["attrs"][name] = value;
    }
    if (moved)
        (*it)["parent"] = parent;
}

/** Children the scene put under a reference's top objects go on under their stand-ins. */
void adoptChildren(Reference& r)
{
    Graph& g = Graph::current();
    json left = json::array();
    for (const json& pair : r.children)
    {
        const Node* c = g.find(pair[0].get<std::string>());
        const Node* p = g.find(pair[1].get<std::string>());
        if (c && p && p->type().isA(kStandInType))
            g.setParent(c->id(), p->id(), true);
        else
            left.push_back(pair);
    }
    r.children = std::move(left);
}

struct NoUndo
{
    bool was = UndoStack::get().enabled();
    NoUndo() { UndoStack::get().setEnabled(false); }
    ~NoUndo()
    {
        UndoStack::get().setEnabled(was);
        UndoStack::get().clear();
    }
    NoUndo(const NoUndo&) = delete;
    NoUndo& operator=(const NoUndo&) = delete;
};

State parseState(const std::string& s)
{
    return s == "proxy" ? State::Proxy : s == "unloaded" ? State::Unloaded : State::Full;
}

/** The references named by namespace, or by any object of theirs; the selection's when none are named. */
std::vector<std::string> referencesArg(const Args& a, const char* cmd)
{
    Graph& g = Graph::current();
    std::vector<std::string> out;
    const auto add = [&](const Reference* r) {
        if (r && std::ranges::find(out, r->ns) == out.end())
            out.push_back(r->ns);
    };
    // A group stands for the references under it.
    const auto addNode = [&](NodeId id) {
        add(of(id));
        for (NodeId d : g.descendants(id))
            add(of(d));
    };
    for (const json& p : a.positional)
    {
        const std::string name = p.get<std::string>();
        if (const Reference* r = find(name))
            add(r);
        else if (const Node* n = g.find(name))
            addNode(n->id());
        else
            throw CommandError(std::string(cmd) + ": no reference or object '" + name + "'");
    }
    if (a.positional.empty())
        for (NodeId id : std::vector<NodeId>(g.selection()))
            addNode(id);
    if (out.empty())
        throw CommandError(std::string(cmd) + ": name a reference, or select something in one");
    return out;
}

void registerStandInType()
{
    if (scene::types::find(kStandInType))
        return;
    const scene::NodeType* base = scene::types::find(scene::standIns::kType);
    const uint32_t flags = scene::AttrInput | scene::AttrStorable | scene::AttrHidden;
    scene::NodeType t{.name = kStandInType, .base = base, .dag = true, .icon = "box", .create = base->create};
    t.standIn = true;
    t.doc = "Stands for an object of a reference that isn't loaded in full: its proxy or its bounding box. Moving, hiding or "
            "parenting it does the same to the object. referenceState loads it.";
    t.ownAttrs = {
        {.name = "reference", .type = scene::PlugType::String, .defaultValue = std::string(), .flags = flags, .doc = "The reference's namespace."},
        {.name = "root", .type = scene::PlugType::String, .defaultValue = std::string(), .flags = flags, .doc = "The object it stands for."},
        {.name = "placed", .type = scene::PlugType::String, .defaultValue = std::string(), .flags = flags, .doc = "Where the object was when this was made."},
    };
    scene::relocate::registerNeutral(t.name);
    scene::types::registerType(std::move(t));
}
} // namespace

const char* stateName(State s) { return s == State::Full ? "full" : s == State::Proxy ? "proxy" : "unloaded"; }

std::vector<NodeId> standInsOf(const Reference& r)
{
    const Graph& g = Graph::current();
    std::vector<NodeId> out;
    if (r.loaded)
        return out;
    for (NodeId id : g.nodes())
        if (const Node* n = g.node(id); n && !n->referenceId() && n->type().isA(kStandInType) && n->as<std::string>(attrOf(*n, "reference")) == r.ns)
            out.push_back(id);
    return out;
}

State stateOf(const Reference& r)
{
    if (r.loaded)
        return State::Full;
    const Graph& g = Graph::current();
    return std::ranges::any_of(standInsOf(r), [&](NodeId id) { return g.node(id)->as<scene::MeshPtr>(attrOf(*g.node(id), scene::standIns::kMesh)) != nullptr; })
               ? State::Proxy
               : State::Unloaded;
}

Reference* of(NodeId id)
{
    const Node* n = Graph::current().node(id);
    if (!n)
        return nullptr;
    if (!n->referenceId())
        return n->type().isA(kStandInType) ? find(n->as<std::string>(attrOf(*n, "reference"))) : nullptr;
    for (Reference& r : all())
        if (r.id == n->referenceId())
            return &r;
    return nullptr;
}

void removeStandIns(Reference& r)
{
    Graph& g = Graph::current();
    const std::vector<NodeId> ids = standInsOf(r);
    if (ids.empty())
        return;
    Graph::Batch batch;
    std::set<std::string> done;
    std::vector<std::pair<NodeId, std::string>> children;
    for (NodeId id : ids)
    {
        const StandIn s = read(*g.node(id));
        if (done.insert(s.root).second)
            keepMoves(r, s);
        else
            log::warn("{}: a copy of a stand-in goes with it. Reference the file again for another copy", g.path(id));
        for (NodeId c : g.children(id))
            children.push_back({c, g.fullPath(id)});
    }
    for (const auto& [c, parent] : children)
    {
        g.setParent(c, scene::kNoNode, true);
        r.children.push_back({g.fullPath(c), parent});
    }
    g.deleteNodes(ids);
}

bool setState(Reference& r, State state, std::vector<std::string>& warnings)
{
    LILA_ZONE();

    const State was = stateOf(r);
    const std::vector<NodeId> old = standInsOf(r);
    if (state == was && (state == State::Full || !old.empty()))
        return false;
    Graph& g = Graph::current();
    if (state == State::Unloaded && !old.empty())
    {
        for (NodeId id : old)
            g.setValue({id, attrOf(*g.node(id), scene::standIns::kMesh), -1}, scene::MeshPtr());
        return true;
    }
    if (was != State::Full)
    {
        std::vector<StandIn> kept;
        for (NodeId id : old)
            kept.push_back(read(*g.node(id)));
        const json edits = r.edits;
        removeStandIns(r);
        try
        {
            if (std::error_code ec; !fs::exists(r.path, ec))
                throw std::runtime_error("no file " + paths::toUtf8(r.path));
            load(r, warnings);
        }
        catch (...)
        {
            r.edits = edits;
            make(r, kept);
            adoptChildren(r);
            throw;
        }
    }
    if (state == State::Full)
        return true;
    std::vector<StandIn> next = describe(r, state == State::Proxy);
    for (StandIn& s : next)
        if (s.mesh)
            s.mesh = shared(r, s);
    unload(r);
    make(r, next);
    adoptChildren(r);
    return true;
}

void registerStateCommands()
{
    registerStandInType();
    scene::standIns::add({.nodeType = kStandInType, .load = [](const std::vector<std::string>& standIns) {
                                    Graph& g = Graph::current();
                                    json names = json::array();
                                    for (const std::string& path : standIns)
                                    {
                                        const Node* n = g.find(path);
                                        if (const Reference* inside = n && n->referenceId() ? of(n->id()) : nullptr)
                                            throw CommandError(path + " is a proxy or a box in " + paths::toUtf8(inside->path.filename()) +
                                                               ". Open that file and load it in full there");
                                        names.push_back(path);
                                    }
                                    ops::execute("referenceState", {{"args", names}, {"state", "full"}});
                                }});

    ops::registerCommand({
        .name = "referenceState",
        .doc = "How much of references is loaded: full, proxy (a simplified copy of each top object, for display) or unloaded (its bounding box). "
               "A proxy or box can be moved, hidden and parented, and the objects follow when they load. The scene saves the states, and "
               "opens without reading files that aren't loaded in full. Exports, bakes and sends to Unreal load what they need first. "
               "Returns the state of each reference by namespace, so calling it without state reads them. Clears undo.",
        .positionalDoc = "namespaces, or objects in the references (default the selection)",
        .flags = {{"state", "s", ArgType::String, nullptr, "What to load.", {"full", "proxy", "unloaded"}},
                  {"only", "", ArgType::Bool, false, "Show every other fully loaded reference as a proxy."}},
        .undoable = false,
        .run = [](const Args& a) -> json {
            const std::vector<std::string> names = referencesArg(a, "referenceState");
            json out = json::object();
            if (a.has("state") && !a.flags["state"].is_null())
            {
                const State state = parseState(a.get<std::string>("state"));
                std::vector<std::pair<std::string, State>> todo;
                for (const std::string& ns : names)
                    todo.push_back({ns, state});
                if (a.get<bool>("only", false))
                    for (const Reference& r : all())
                        if (r.loaded && std::ranges::find(names, r.ns) == names.end())
                            todo.push_back({r.ns, State::Proxy});
                std::vector<std::string> warnings;
                std::string failed;
                {
                    NoUndo guard;
                    for (const auto& [ns, want] : todo)
                        try
                        {
                            setState(*find(ns), want, warnings);
                        }
                        catch (const progress::Cancelled&)
                        {
                            throw;
                        }
                        catch (const std::exception& e)
                        {
                            failed += (failed.empty() ? "" : "; ") + ns + ": " + e.what();
                        }
                }
                for (const std::string& w : warnings)
                    log::warn("{}", w);
                if (!failed.empty())
                    throw CommandError("referenceState: " + failed);
            }
            for (const std::string& ns : names)
                out[ns] = stateName(stateOf(*find(ns)));
            return out;
        },
        .examples = {"referenceState(\"hero\", state=\"proxy\")"},
    });
}
} // namespace lila::io::refs
