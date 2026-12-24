#include "scene/Components.h"

#include "ops/Command.h"
#include "ops/Undo.h"
#include "geo/ComponentPaths.h"
#include "geo/Mesh.h"
#include "geo/Topology.h"
#include "scene/Graph.h"
#include "scene/Isolation.h"
#include "scene/MeshNodes.h"
#include "scene/Modifiers.h"
#include "uv/Uv.h"

#include <algorithm>
#include <set>
#include <stdexcept>
#include <utility>

namespace lila::scene::components
{
namespace
{
struct State
{
    ComponentMode mode = ComponentMode::Object;
    std::vector<NodeId> whole; // objects selectModeOn kept out of the component mode
    std::map<NodeId, Ids> sets[3]; // vertex, edge, face
    std::map<NodeId, Ids> uvCorners;
    /** Picks per kind, newest last; entries may since be deselected or repeated, ordered() sorts that out. */
    std::vector<std::pair<NodeId, uint32_t>> picks[3];
    std::map<int, std::function<void()>> listeners;
    int nextListener = 1;
    int graphListener = 0;
    bool commandRunning = false;
    std::set<NodeId> created; // by the top-level command now running
    bool keepMode = false;    // the running command's new nodes stay in component mode
    std::vector<NodeId> selectedBefore; // objects selected when a UI select began
    uint64_t serial = 0;
    uint64_t selectionAtChange = 0; // the object selection's serial at the last change
    std::map<NodeId, int> pickedWedge;
};

State& st()
{
    static State s;
    return s;
}

int slot(ComponentMode kind)
{
    switch (kind)
    {
    case ComponentMode::Vertex: return 0;
    case ComponentMode::Edge: return 1;
    case ComponentMode::Face: return 2;
    default: throw std::invalid_argument("object mode has no components");
    }
}

void notify()
{
    st().selectionAtChange = Graph::current().selectionSerial();
    ++st().serial;
    auto copy = st().listeners;
    for (auto& [id, fn] : copy)
        fn();
}

struct Snapshot
{
    std::map<NodeId, Ids> sets[3];
    std::map<NodeId, Ids> uvCorners;

    size_t bytes() const
    {
        size_t n = 0;
        for (const auto* set : {&sets[0], &sets[1], &sets[2], &uvCorners})
            for (const auto& [id, ids] : *set)
                n += 64 + ids.capacity() * sizeof(uint32_t);
        return n;
    }
};

Snapshot snapshot()
{
    Snapshot s;
    for (int i = 0; i < 3; ++i)
        s.sets[i] = st().sets[i];
    s.uvCorners = st().uvCorners;
    return s;
}

void restore(const Snapshot& s)
{
    for (int i = 0; i < 3; ++i)
        st().sets[i] = s.sets[i];
    st().uvCorners = s.uvCorners;
    notify();
}

struct SelectionAction final : UndoAction
{
    Snapshot before, after;
    void undo() override { restore(before); }
    void redo() override { restore(after); }
    bool selectionOnly() const override { return true; }
    size_t bytes() const override { return sizeof(*this) + before.bytes() + after.bytes(); }
};

/** A mode switch made inside an undoable command, so undoing it lands back in the mode it started from. */
struct ModeAction final : UndoAction
{
    ComponentMode before, after;
    ModeAction(ComponentMode b, ComponentMode a) : before(b), after(a) {}
    void undo() override { setMode(before); }
    void redo() override { setMode(after); }
    bool selectionOnly() const override { return true; }
};

/** A mode switch that kept some selected objects whole. */
struct ModeOnAction final : UndoAction
{
    ComponentMode modeBefore, modeAfter;
    std::vector<NodeId> wholeBefore, wholeAfter;
    void undo() override { apply(modeBefore, wholeBefore); }
    void redo() override { apply(modeAfter, wholeAfter); }
    bool selectionOnly() const override { return true; }

    static void apply(ComponentMode m, const std::vector<NodeId>& whole)
    {
        st().mode = m;
        st().whole = whole;
        notify();
    }
};

void record(Snapshot before)
{
    auto a = std::make_unique<SelectionAction>();
    a->before = std::move(before);
    a->after = snapshot();
    UndoStack::get().record(std::move(a));
}

void ensureGraphListener()
{
    if (st().graphListener)
        return;
    // Deleted nodes and new scenes drop their components.
    st().graphListener = Graph::current().addListener([](Change c, NodeId id) {
        if (c == Change::Cleared)
        {
            for (auto& s : st().sets)
                s.clear();
            st().uvCorners.clear();
            st().whole.clear();
            for (auto& p : st().picks)
                p.clear();
            notify();
        }
        else if (c == Change::Created && st().commandRunning)
            st().created.insert(id);
        else if (c == Change::Deleted)
        {
            bool any = false;
            for (auto& s : st().sets)
                any |= s.erase(id) > 0;
            st().uvCorners.erase(id);
            if (any)
                notify();
        }
    }, true);
}

/** Picking another object from the UI (outliner, viewport, menus) leaves component mode, Maya style. Scripts keep it. */
bool pickedAnotherObject(const ExecuteEvent& e, const std::vector<NodeId>& before)
{
    if (e.name != "select" || e.source != CallSource::UI)
        return false;
    return std::ranges::any_of(Graph::current().selection(), [&](NodeId id) { return std::ranges::find(before, id) == before.end(); });
}

/** Whatever command creates something and selects it, the result lands in object mode so the new node shows as selected. */
void watchCreations()
{
    ops::addExecuteListener([](const ExecuteEvent& e) {
        State& s = st();
        if (!e.done)
        {
            ensureGraphListener();
            s.created.clear();
            s.keepMode = false;
            s.commandRunning = true;
            s.selectedBefore = Graph::current().selection();
            return;
        }
        s.commandRunning = false;
        if (e.ok && s.mode != ComponentMode::Object && !std::exchange(s.keepMode, false))
        {
            bool created = std::ranges::any_of(Graph::current().selection(), [&](NodeId id) { return s.created.contains(id); });
            if (created || pickedAnotherObject(e, s.selectedBefore))
                setMode(ComponentMode::Object);
        }
        s.created.clear();
        s.selectedBefore.clear();
    });
}

MeshPtr meshOf(NodeId node)
{
    Graph& g = Graph::current();
    Node* n = g.node(node);
    if (!n || !n->type().isA("mesh"))
        return nullptr;
    // Components index the cage: the base mesh under any modifiers.
    return modifiers::cage(g, node);
}

Ids sortedUnique(Ids v)
{
    std::sort(v.begin(), v.end());
    v.erase(std::unique(v.begin(), v.end()), v.end());
    return v;
}
} // namespace

ComponentMode mode() { return st().mode; }

void setMode(ComponentMode m)
{
    ensureGraphListener();
    if (st().mode == m)
        return;
    st().mode = m;
    if (m == ComponentMode::Object)
        st().whole.clear();
    notify();
}

std::vector<NodeId> wholeObjects()
{
    const std::vector<NodeId>& selection = Graph::current().selection();
    std::vector<NodeId> out;
    if (mode() != ComponentMode::Object)
        for (NodeId id : selection)
            if (std::ranges::find(st().whole, id) != st().whole.end())
                out.push_back(id);
    // With nothing left to edit (the live mesh was deselected), the mode goes back to the whole selection.
    if (out.size() == selection.size())
        out.clear();
    return out;
}

std::vector<NodeId> liveSelection()
{
    std::vector<NodeId> out = Graph::current().selection();
    const std::vector<NodeId> whole = wholeObjects();
    std::erase_if(out, [&](NodeId id) { return std::ranges::find(whole, id) != whole.end(); });
    return out;
}

std::vector<NodeId> hilitedMeshes()
{
    std::vector<NodeId> out;
    const Graph& g = Graph::current();
    std::set<NodeId> seen;
    auto add = [&](NodeId id) {
        if (const Node* n = g.node(id); n && n->type().isA("mesh") && seen.insert(id).second)
            out.push_back(id);
    };
    for (NodeId id : liveSelection())
    {
        add(id);
        if (const Node* n = g.node(id); n && !n->type().isA("mesh"))
            for (NodeId d : g.descendants(id))
                add(d);
    }
    return out;
}

void keepModeAfterCreate() { st().keepMode = true; }

void setModeUndoable(ComponentMode m)
{
    if (mode() != m)
        UndoStack::get().record(std::make_unique<ModeAction>(mode(), m));
    setMode(m);
}

const char* modeName(ComponentMode m)
{
    switch (m)
    {
    case ComponentMode::Object: return "object";
    case ComponentMode::Vertex: return "vertex";
    case ComponentMode::Edge: return "edge";
    case ComponentMode::Face: return "face";
    }
    return "object";
}

ComponentMode modeFromName(const std::string& name)
{
    if (name == "object")
        return ComponentMode::Object;
    if (name == "vertex" || name == "point" || name == "points" || name == "vertices")
        return ComponentMode::Vertex;
    if (name == "edge" || name == "edges")
        return ComponentMode::Edge;
    if (name == "face" || name == "faces")
        return ComponentMode::Face;
    throw std::invalid_argument("mode must be object, vertex, edge or face");
}

const std::map<NodeId, Ids>& selected(ComponentMode kind) { return st().sets[slot(kind)]; }

uint64_t serial() { return st().serial; }

bool objectsSelectedSince() { return Graph::current().selectionSerial() != st().selectionAtChange; }

const Ids& selected(NodeId node, ComponentMode kind)
{
    static const Ids empty;
    const auto& m = st().sets[slot(kind)];
    auto it = m.find(node);
    return it == m.end() ? empty : it->second;
}

void select(NodeId node, ComponentMode kind, const Ids& ids, Op op)
{
    ensureGraphListener();
    Snapshot before = snapshot();
    if (kind == ComponentMode::Vertex)
    {
        if (op == Op::Replace)
            st().uvCorners.clear();
        else
            st().uvCorners.erase(node);
    }
    auto& sets = st().sets[slot(kind)];
    Ids& cur = sets[node];
    Ids in = sortedUnique(ids);
    switch (op)
    {
    case Op::Replace:
        sets.clear();
        sets[node] = in;
        break;
    case Op::Add:
    {
        Ids out;
        std::set_union(cur.begin(), cur.end(), in.begin(), in.end(), std::back_inserter(out));
        cur = std::move(out);
        break;
    }
    case Op::Remove:
    {
        Ids out;
        std::set_difference(cur.begin(), cur.end(), in.begin(), in.end(), std::back_inserter(out));
        cur = std::move(out);
        break;
    }
    case Op::Toggle:
    {
        Ids out;
        std::set_symmetric_difference(cur.begin(), cur.end(), in.begin(), in.end(), std::back_inserter(out));
        cur = std::move(out);
        break;
    }
    }
    if (auto it = sets.find(node); it != sets.end() && it->second.empty())
        sets.erase(it);
    auto& picks = st().picks[slot(kind)];
    if (op == Op::Replace)
        picks.clear();
    if (op != Op::Remove)
        for (uint32_t id : ids)
            picks.emplace_back(node, id);
    if (picks.size() > 4096 && picks.size() > 4 * ordered(kind).size())
        picks = ordered(kind);
    record(std::move(before));
    notify();
}

std::vector<std::pair<NodeId, uint32_t>> ordered(ComponentMode kind)
{
    const auto& sets = st().sets[slot(kind)];
    const auto& picks = st().picks[slot(kind)];
    auto isSelected = [&](NodeId node, uint32_t id) {
        auto it = sets.find(node);
        return it != sets.end() && std::binary_search(it->second.begin(), it->second.end(), id);
    };
    std::set<std::pair<NodeId, uint32_t>> seen;
    std::vector<std::pair<NodeId, uint32_t>> out;
    for (auto it = picks.rbegin(); it != picks.rend(); ++it)
        if (isSelected(it->first, it->second) && seen.insert(*it).second)
            out.push_back(*it);
    std::reverse(out.begin(), out.end());
    for (const auto& [node, ids] : sets)
        for (uint32_t id : ids)
            if (!seen.contains({node, id}))
                out.emplace_back(node, id);
    return out;
}

void clear()
{
    Snapshot before = snapshot();
    for (auto& s : st().sets)
        s.clear();
    st().uvCorners.clear();
    for (auto& p : st().picks)
        p.clear();
    record(std::move(before));
    notify();
}

void setAll(std::map<NodeId, Ids> points, std::map<NodeId, Ids> edges, std::map<NodeId, Ids> faces, std::map<NodeId, Ids> uvCorners)
{
    ensureGraphListener();
    Snapshot before = snapshot();
    st().sets[0] = std::move(points);
    st().sets[1] = std::move(edges);
    st().sets[2] = std::move(faces);
    st().uvCorners = std::move(uvCorners);
    for (auto& p : st().picks)
        p.clear();
    record(std::move(before));
    notify();
}

const std::map<NodeId, Ids>& uvCorners() { return st().uvCorners; }

const Ids& uvCorners(NodeId node)
{
    static const Ids empty;
    auto it = st().uvCorners.find(node);
    return it == st().uvCorners.end() ? empty : it->second;
}

Ids uvRows(NodeId node) { return uvRows(node, uvCorners(node)); }

Ids uvRows(NodeId node, const Ids& corners)
{
    MeshPtr m = corners.empty() ? nullptr : meshOf(node);
    if (!m)
        return {};
    const std::vector<geo::Index> rows = geo::faceVertexRows(*m);
    Ids out;
    for (uint32_t c : corners)
        if (c < rows.size() && rows[c] != geo::kInvalid)
            out.push_back(rows[c]);
    std::sort(out.begin(), out.end());
    return out;
}

void selectUvCorners(NodeId node, const Ids& corners, Op op)
{
    ensureGraphListener();
    MeshPtr m = meshOf(node);
    if (!m)
        return;
    Snapshot before = snapshot();
    Ids cur = uvCorners(node);
    if (cur.empty() && op != Op::Replace)
        for (uint32_t p : selected(node, ComponentMode::Vertex))
            if (m->pointValid(p))
                m->forEachPointCorner(p, [&](geo::Index c) { cur.push_back(c); });
    cur = sortedUnique(std::move(cur));
    Ids in;
    for (uint32_t c : corners)
        if (m->cornerValid(c))
            in.push_back(c);
    in = sortedUnique(std::move(in));
    Ids out;
    switch (op)
    {
    case Op::Replace: out = std::move(in); break;
    case Op::Add: std::set_union(cur.begin(), cur.end(), in.begin(), in.end(), std::back_inserter(out)); break;
    case Op::Remove: std::set_difference(cur.begin(), cur.end(), in.begin(), in.end(), std::back_inserter(out)); break;
    case Op::Toggle: std::set_symmetric_difference(cur.begin(), cur.end(), in.begin(), in.end(), std::back_inserter(out)); break;
    }
    Ids points;
    for (uint32_t c : out)
        points.push_back(m->cornerPoint(c));
    points = sortedUnique(std::move(points));
    auto& sets = st().sets[slot(ComponentMode::Vertex)];
    auto& picks = st().picks[slot(ComponentMode::Vertex)];
    if (op == Op::Replace)
    {
        sets.clear();
        st().uvCorners.clear();
        picks.clear();
    }
    if (out.empty())
    {
        sets.erase(node);
        st().uvCorners.erase(node);
    }
    else
    {
        sets[node] = points;
        st().uvCorners[node] = std::move(out);
    }
    if (op != Op::Remove)
        for (uint32_t c : in)
            picks.emplace_back(node, m->cornerPoint(c));
    record(std::move(before));
    notify();
}

Ids pointsOf(NodeId node)
{
    MeshPtr m = meshOf(node);
    if (!m)
        return {};
    Ids out;
    switch (mode())
    {
    case ComponentMode::Vertex:
        for (uint32_t p : selected(node, ComponentMode::Vertex))
            if (m->pointValid(p))
                out.push_back(p);
        break;
    case ComponentMode::Edge:
        for (uint32_t e : selected(node, ComponentMode::Edge))
            if (m->edgeValid(e))
            {
                out.push_back(m->edgePoint(e, 0));
                out.push_back(m->edgePoint(e, 1));
            }
        break;
    case ComponentMode::Face:
        for (uint32_t f : selected(node, ComponentMode::Face))
            if (m->faceValid(f))
                m->forEachFaceCorner(f, [&](geo::Index c) { out.push_back(m->cornerPoint(c)); });
        break;
    default: break;
    }
    return sortedUnique(std::move(out));
}

int addListener(std::function<void()> fn)
{
    ensureGraphListener();
    st().listeners[st().nextListener] = std::move(fn);
    return st().nextListener++;
}

void removeListener(int id) { st().listeners.erase(id); }

namespace
{
std::vector<PointProvider>& providers()
{
    static std::vector<PointProvider> p;
    return p;
}
} // namespace

void registerPointProvider(PointProvider p)
{
    for (PointProvider& q : providers())
        if (q.nodeType == p.nodeType)
        {
            q = std::move(p);
            return;
        }
    providers().push_back(std::move(p));
}

const PointProvider* pointProvider(const Node& n)
{
    for (const NodeType* t = &n.type(); t; t = t->base)
        for (const PointProvider& p : providers())
            if (p.nodeType == t->name)
                return &p;
    return nullptr;
}

bool selectionHasPointNodes(const Graph& g)
{
    return std::ranges::any_of(g.selection(), [&](NodeId id) {
        const Node* n = g.node(id);
        return n && pointProvider(*n);
    });
}

namespace
{
Node& meshNode(const std::string& name, const char* cmd)
{
    Node* n = Graph::current().find(name);
    if (!n)
        throw CommandError(std::string(cmd) + ": no node named '" + name + "'");
    if (!n->type().isA("mesh"))
        throw CommandError(std::string(cmd) + ": " + name + " is not a mesh");
    return *n;
}

Ids idsArg(const json& j)
{
    Ids out;
    for (const json& v : j)
    {
        if (v.is_array() && v.size() == 2) // [first, last] range
            for (uint32_t i = v[0].get<uint32_t>(); i <= v[1].get<uint32_t>(); ++i)
                out.push_back(i);
        else
            out.push_back(v.get<uint32_t>());
    }
    return out;
}

} // namespace

Ids convert(const geo::Mesh& m, ComponentMode from, const Ids& ids, ComponentMode to, bool touching)
{
    Ids out;
    if (from == to)
        return ids;
    auto pointsOfIds = [&] {
        Ids pts;
        if (from == ComponentMode::Edge)
            for (uint32_t e : ids)
            {
                if (!m.edgeValid(e))
                    continue;
                pts.push_back(m.edgePoint(e, 0));
                pts.push_back(m.edgePoint(e, 1));
            }
        else if (from == ComponentMode::Face)
        {
            for (uint32_t f : ids)
                if (m.faceValid(f))
                    m.forEachFaceCorner(f, [&](geo::Index c) { pts.push_back(m.cornerPoint(c)); });
        }
        else
            pts = ids;
        return sortedUnique(pts);
    };
    if (to == ComponentMode::Vertex)
        return pointsOfIds();
    if (to == ComponentMode::Edge)
    {
        if (from == ComponentMode::Face)
        {
            for (uint32_t f : ids)
                if (m.faceValid(f))
                    m.forEachFaceCorner(f, [&](geo::Index c) { out.push_back(m.cornerEdge(c)); });
            return sortedUnique(out);
        }
        // Edges with both ends selected, or either end when touching.
        Ids pts = pointsOfIds();
        std::set<uint32_t> in(pts.begin(), pts.end());
        for (uint32_t p : pts)
            m.forEachPointEdge(p, [&](geo::Index e) {
                if (touching || in.contains(m.edgeOtherPoint(e, p)))
                    out.push_back(e);
            });
        return sortedUnique(out);
    }
    if (touching && from == ComponentMode::Edge)
    {
        for (uint32_t e : ids)
            if (m.edgeValid(e))
                m.forEachEdgeCorner(e, [&](geo::Index c) { out.push_back(m.cornerFace(c)); });
        return sortedUnique(out);
    }
    // Faces fully covered by the selected points.
    Ids pts = pointsOfIds();
    std::set<uint32_t> in(pts.begin(), pts.end());
    for (uint32_t p : pts)
        for (geo::Index f : m.pointFaces(p))
        {
            bool all = true;
            if (!touching)
                m.forEachFaceCorner(f, [&](geo::Index c) { all = all && in.contains(m.cornerPoint(c)); });
            if (all)
                out.push_back(f);
        }
    return sortedUnique(out);
}

namespace
{
Ids allIds(const geo::Mesh& m, ComponentMode k)
{
    Ids all;
    geo::Index cap = k == ComponentMode::Vertex ? m.pointCapacity() : k == ComponentMode::Edge ? m.edgeCapacity() : m.faceCapacity();
    for (geo::Index i = 0; i < cap; ++i)
        if (k == ComponentMode::Vertex ? m.pointValid(i) : k == ComponentMode::Edge ? m.edgeValid(i) : m.faceValid(i))
            all.push_back(i);
    return all;
}
} // namespace

Ids withSymmetry(NodeId node, ComponentMode kind, const Ids& ids)
{
    Graph& g = Graph::current();
    const Node* n = g.node(node);
    if (!n || ids.empty() || kind == ComponentMode::Object || !n->type().isA("mesh"))
        return ids;
    const MeshPtr cage = modifiers::cage(g, node);
    if (!cage)
        return ids;
    geo::Mesh m = *cage;
    const std::optional<geo::SymmetryMap> map = symmetryMapFor(*n, m);
    if (!map || map->empty())
        return ids;
    st().pickedWedge[node] = map->majorityWedge(convert(m, kind, ids, ComponentMode::Vertex));
    Ids out = kind == ComponentMode::Vertex ? map->expandPoints(ids) : kind == ComponentMode::Edge ? map->expandEdges(m, ids) : map->expandFaces(m, ids);
    std::ranges::sort(out);
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

int pickedWedge(NodeId node)
{
    auto it = st().pickedWedge.find(node);
    return it == st().pickedWedge.end() ? -1 : it->second;
}

void registerCommands()
{
    using T = ArgType;
    watchCreations();
    registerPathCommands();

    ops::registerCommand({
        .name = "selectMode",
        .doc = "Switch between object, vertex, edge and face selection. With no argument, returns the current mode.",
        .positionalDoc = "[mode]",
        .undoable = false,
        .run = [](const Args& a) -> json {
            if (!a.positional.empty())
            {
                try
                {
                    ComponentMode next = modeFromName(a.positional[0].get<std::string>());
                    // Each kind keeps its own selection, so coming back to a mode brings back what was selected in it.
                    setMode(next);
                }
                catch (const std::invalid_argument& e)
                {
                    throw CommandError(std::string("selectMode: ") + e.what());
                }
            }
            return modeName(mode());
        },
    });

    ops::registerCommand({
        .name = "selectModeOn",
        .doc = "Add a mesh to the selection and switch to vertex, edge or face selection on it alone. The objects already selected "
               "stay as they are: whole when coming from object mode, or still editable in a component mode. A command can then "
               "work from the whole ones to the picked components (copySkinWeights). Returning to object mode ends it.",
        .positionalDoc = "mesh, mode",
        .run = [](const Args& a) -> json {
            if (a.positional.size() != 2 || !a.positional[0].is_string() || !a.positional[1].is_string())
                throw CommandError("selectModeOn: give a mesh and vertex, edge or face");
            Graph& g = Graph::current();
            const NodeId mesh = meshNode(a.positional[0].get<std::string>(), "selectModeOn").id();
            ComponentMode to = ComponentMode::Object;
            try
            {
                to = modeFromName(a.positional[1].get<std::string>());
            }
            catch (const std::invalid_argument&)
            {
            }
            if (to == ComponentMode::Object)
                throw CommandError("selectModeOn: mode is vertex, edge or face");

            UndoChunk chunk("Component Mode");
            auto action = std::make_unique<ModeOnAction>();
            action->modeBefore = mode();
            action->wholeBefore = st().whole;
            action->modeAfter = to;
            for (NodeId id : g.selection())
                if (id != mesh && (mode() == ComponentMode::Object || std::ranges::find(st().whole, id) != st().whole.end()))
                    action->wholeAfter.push_back(id);
            // Component edits act on every mesh with picks, so objects kept whole must hold none.
            for (NodeId id : action->wholeAfter)
            {
                std::vector<NodeId> under = g.descendants(id);
                under.push_back(id);
                for (NodeId n : under)
                    for (ComponentMode kind : {ComponentMode::Vertex, ComponentMode::Edge, ComponentMode::Face})
                        if (const Ids ids = selected(n, kind); n != mesh && !ids.empty())
                            select(n, kind, ids, Op::Remove);
            }
            if (!g.isSelected(mesh))
                g.select({mesh}, SelectMode::Add);
            ensureGraphListener();
            action->redo();
            UndoStack::get().record(std::move(action));
            return nullptr;
        },
    });

    ops::registerCommand({
        .name = "selectComponents",
        .doc = "Select vertices, edges, faces or uvs of a mesh by id. Ids may be [first, last] ranges. Without add/deselect/toggle "
               "it replaces the selection of that kind. uvs are face-vertex rows (Node.uvs_array's rows), each widened to its whole "
               "uv vertex. They select in vertex mode, and uv tools then move just those uvs.",
        .positionalDoc = "mesh",
        .flags = {
            {"vertices", "", T::List, nullptr, "Point ids."},
            {"edges", "", T::List, nullptr, "Edge ids."},
            {"faces", "", T::List, nullptr, "Face ids."},
            {"uvs", "", T::List, nullptr, "Face-vertex rows, as in Node.uvs_array."},
            {"uvSet", "", T::String, "", "Set whose uv vertices the uvs widen to. Empty for the current one."},
            {"add", "", T::Bool, false, "Add to the selection."},
            {"deselect", "", T::Bool, false, "Remove from the selection."},
            {"toggle", "", T::Bool, false, "Toggle."},
            {"symmetric", "", T::Bool, false, "Also the mirror images, when the mesh's symmetry is on."},
        },
        .run = [](const Args& a) -> json {
            auto objs = a.objects();
            if (objs.empty())
                throw CommandError("selectComponents: no mesh");
            Node* found = Graph::current().find(objs.back());
            if (found && pointProvider(*found) && (a.has("edges") || a.has("faces") || a.has("uvs")))
                throw CommandError("selectComponents: " + objs.back() + " has only points");
            Node& n = found && pointProvider(*found) ? *found : meshNode(objs.back(), "selectComponents");
            Op op = a.get<bool>("add") ? Op::Add : a.get<bool>("deselect") ? Op::Remove : a.get<bool>("toggle") ? Op::Toggle : Op::Replace;
            UndoChunk chunk("Select Components");
            bool any = false;
            for (auto [flag, kind] : {std::pair{"vertices", ComponentMode::Vertex}, {"edges", ComponentMode::Edge}, {"faces", ComponentMode::Face}})
                if (a.has(flag))
                {
                    const Ids ids = idsArg(a.flags[flag]);
                    select(n.id(), kind, a.get<bool>("symmetric") ? withSymmetry(n.id(), kind, ids) : ids, op);
                    if (mode() == ComponentMode::Object || !any)
                        setMode(kind);
                    any = true;
                }
            if (a.has("uvs"))
            {
                MeshPtr m = meshOf(n.id());
                if (!m)
                    throw CommandError("selectComponents: " + objs.back() + " has no mesh");
                const std::vector<geo::Index> rows = geo::faceVertexCorners(*m);
                std::vector<geo::Index> corners;
                for (uint32_t r : idsArg(a.flags["uvs"]))
                {
                    if (r >= rows.size())
                        throw CommandError("selectComponents: uv " + std::to_string(r) + " out of range (" + std::to_string(rows.size()) + " face-vertices)");
                    corners.push_back(rows[r]);
                }
                std::string set = a.get<std::string>("uvSet", "");
                corners = geo::uvVertexCorners(*m, set.empty() ? uv::currentUvSet() : set, corners);
                selectUvCorners(n.id(), Ids(corners.begin(), corners.end()), op);
                if (!any)
                    setMode(ComponentMode::Vertex);
                any = true;
            }
            if (!any)
                throw CommandError("selectComponents: give vertices=, edges=, faces= or uvs=");
            return nullptr;
        },
    });

    ops::registerCommand({
        .name = "symmetrizeSelection",
        .doc = "Add the mirror images of the component selection, on each mesh whose symmetry is on.",
        .run = [](const Args&) -> json {
            const ComponentMode kind = mode();
            if (kind == ComponentMode::Object)
                throw CommandError("symmetrizeSelection: select components");
            UndoChunk chunk("Symmetrize Selection");
            const std::map<NodeId, Ids> current = selected(kind);
            for (const auto& [node, ids] : current)
                select(node, kind, withSymmetry(node, kind, ids), Op::Add);
            return nullptr;
        },
    });

    ops::registerCommand({
        .name = "componentSelection",
        .doc = "Selected components: {mesh: {\"vertices\": [...], \"edges\": [...], \"faces\": [...], \"uvs\": [...]}}. The uvs (face-vertex rows, as in "
               "Node.uvs_array) are there only when the vertices were picked as uvs in the UV Editor. ordered=True gives a flat list "
               "[[mesh, kind, id], ...] in pick order instead (kind is vertex, edge or face).",
        .flags = {{"ordered", "", T::Bool, false, "True returns a flat list [[mesh, kind, id], ...] in the order the components were picked. False groups per mesh and kind, with "
                                                    "ids sorted ascending and pick order lost."}},
        .undoable = false,
        .run = [](const Args& a) -> json {
            Graph& g = Graph::current();
            if (a.get<bool>("ordered"))
            {
                json out = json::array();
                for (auto [name, kind] : {std::pair{"vertex", ComponentMode::Vertex}, {"edge", ComponentMode::Edge}, {"face", ComponentMode::Face}})
                    for (auto [node, id] : ordered(kind))
                        if (Node* n = g.node(node))
                            out.push_back({n->path(), name, id});
                return out;
            }
            json out = json::object();
            for (auto [key, kind] : {std::pair{"vertices", ComponentMode::Vertex}, {"edges", ComponentMode::Edge}, {"faces", ComponentMode::Face}})
                for (auto& [node, ids] : selected(kind))
                    if (Node* n = g.node(node))
                        out[n->path()][key] = ids;
            for (const auto& [node, corners] : st().uvCorners)
                if (Node* n = g.node(node))
                    out[n->path()]["uvs"] = uvRows(node);
            return out;
        },
    });

    ops::registerCommand({
        .name = "convertSelection",
        .doc = "Convert the component selection to another kind and switch to that mode. In object mode the selected meshes "
               "convert as a whole: every component of that kind.",
        .positionalDoc = "to",
        .run = [](const Args& a) -> json {
            if (a.positional.empty())
                throw CommandError("convertSelection: give vertex, edge or face");
            ComponentMode to = modeFromName(a.positional[0].get<std::string>());
            ComponentMode from = mode();
            if (to == ComponentMode::Object)
                throw CommandError("convertSelection: give vertex, edge or face");
            std::map<NodeId, Ids> sets[3];
            if (from == ComponentMode::Object)
            {
                // A whole object stands for all of its components.
                for (NodeId node : hilitedMeshes())
                    if (MeshPtr m = meshOf(node))
                        sets[slot(to)][node] = isolation::visibleOnly(isolation::activeVisibility(node, *m), to, allIds(*m, to));
                if (sets[slot(to)].empty())
                    throw CommandError("convertSelection: select a mesh or some components");
            }
            else
                for (auto& [node, ids] : selected(from))
                    if (MeshPtr m = meshOf(node))
                        sets[slot(to)][node] = isolation::visibleOnly(isolation::activeVisibility(node, *m), to, convert(*m, from, ids, to, true));
            setAll(sets[0], sets[1], sets[2]);
            if (from != to)
                UndoStack::get().record(std::make_unique<ModeAction>(from, to));
            setMode(to);
            return nullptr;
        },
    });

    ops::registerCommand({
        .name = "growSelection",
        .doc = "Grow the component selection by one ring of neighbours: points to the points of their faces, edges and "
               "faces to those sharing a point with the selection.",
        .run = [](const Args&) -> json {
            ComponentMode k = mode();
            if (k == ComponentMode::Object)
                return nullptr;
            UndoChunk chunk("Grow Selection");
            for (auto [node, ids] : selected(k))
            {
                MeshPtr m = meshOf(node);
                if (!m)
                    continue;
                Ids pts = convert(*m, k, ids, ComponentMode::Vertex);
                Ids grown;
                for (uint32_t p : pts)
                {
                    if (!m->pointValid(p))
                        continue;
                    if (k == ComponentMode::Edge)
                        m->forEachPointEdge(p, [&](geo::Index e) { grown.push_back(e); });
                    else
                        for (geo::Index f : m->pointFaces(p))
                        {
                            if (k == ComponentMode::Face)
                                grown.push_back(f);
                            else
                                m->forEachFaceCorner(f, [&](geo::Index c) { grown.push_back(m->cornerPoint(c)); });
                        }
                }
                select(node, k, isolation::visibleOnly(isolation::activeVisibility(node, *m), k, std::move(grown)), Op::Add);
            }
            return nullptr;
        },
    });

    ops::registerCommand({
        .name = "selectLoop",
        .doc = "Extend the selection to full loops (or rings with ring=True): edges along their own loops, vertices along "
               "the loops of the edges joining them, faces along the face loops crossing the edges they share.",
        .flags = {{"ring", "", T::Bool, false, "Select rings instead of loops. A ring that spirals stops after one trip round the mesh. Faces have no ring and take their loops."}},
        .run = [](const Args& a) -> json {
            ComponentMode k = mode();
            if (k == ComponentMode::Object)
                return nullptr;
            UndoChunk chunk("Select Loop");
            bool ring = a.get<bool>("ring") && k != ComponentMode::Face;
            for (auto [node, ids] : selected(k))
            {
                MeshPtr m = meshOf(node);
                if (!m)
                    continue;
                const isolation::Visibility vis = isolation::activeVisibility(node, *m);
                Ids out;
                if (k == ComponentMode::Face)
                {
                    std::vector<uint8_t> in = geo::makeMask(m->faceCapacity(), ids);
                    for (geo::Index e : convert(*m, ComponentMode::Face, ids, ComponentMode::Edge))
                    {
                        int faces = 0;
                        m->forEachEdgeCorner(e, [&](geo::Index c) { faces += in[m->cornerFace(c)]; });
                        if (faces >= 2)
                            for (geo::Index f : isolation::clipLoop(*m, vis, geo::faceLoop(*m, e), e, ComponentMode::Face, false))
                                out.push_back(f);
                    }
                }
                else
                {
                    Ids edges = k == ComponentMode::Vertex ? convert(*m, ComponentMode::Vertex, ids, ComponentMode::Edge) : ids;
                    for (uint32_t e : edges)
                        for (geo::Index x : isolation::clipLoop(*m, vis, ring ? geo::edgeRingTurn(*m, e) : geo::edgeLoop(*m, e), e, ComponentMode::Edge, ring))
                            out.push_back(x);
                    if (k == ComponentMode::Vertex)
                        out = convert(*m, ComponentMode::Edge, sortedUnique(out), ComponentMode::Vertex);
                }
                select(node, k, out, Op::Add);
            }
            return nullptr;
        },
    });

    ops::registerCommand({
        .name = "shrinkSelection",
        .doc = "Shrink the component selection by dropping what lies on its border.",
        .run = [](const Args&) -> json {
            ComponentMode k = mode();
            if (k == ComponentMode::Object)
                return nullptr;
            UndoChunk chunk("Shrink Selection");
            // A copy: removing a mesh's last component erases its entry from the live selection.
            const std::map<NodeId, Ids> sel = selected(k);
            for (const auto& [node, ids] : sel)
            {
                MeshPtr m = meshOf(node);
                if (!m)
                    continue;
                Ids drop;
                if (k == ComponentMode::Face)
                {
                    std::vector<uint8_t> in = geo::makeMask(m->faceCapacity(), ids);
                    // The mesh's own boundary counts as unselected surroundings too.
                    for (uint32_t f : ids)
                        for (geo::Index p : m->facePoints(f))
                            if (m->isBoundaryPoint(p) || std::ranges::any_of(m->pointFaces(p), [&](geo::Index g) { return !in[g]; }))
                            {
                                drop.push_back(f);
                                break;
                            }
                }
                else if (k == ComponentMode::Edge)
                {
                    // The inverse of grow: an edge stays only if every edge at both its ends is selected.
                    std::vector<uint8_t> in = geo::makeMask(m->edgeCapacity(), ids);
                    auto border = [&](geo::Index p) {
                        bool out = m->isBoundaryPoint(p);
                        m->forEachPointEdge(p, [&](geo::Index e) { out = out || !in[e]; });
                        return out;
                    };
                    for (uint32_t e : ids)
                        if (m->edgeValid(e) && (border(m->edgePoint(e, 0)) || border(m->edgePoint(e, 1))))
                            drop.push_back(e);
                }
                else
                {
                    Ids pts = convert(*m, k, ids, ComponentMode::Vertex);
                    std::vector<uint8_t> in = geo::makeMask(m->pointCapacity(), pts);
                    std::vector<uint8_t> border(m->pointCapacity(), 0);
                    for (uint32_t p : pts)
                    {
                        if (m->isBoundaryPoint(p))
                            border[p] = 1;
                        for (geo::Index f : m->pointFaces(p))
                            for (geo::Index q : m->facePoints(f))
                                if (!in[q])
                                    border[p] = 1;
                    }
                    for (uint32_t id : ids)
                        if (border[id])
                            drop.push_back(id);
                }
                if (!drop.empty())
                    select(node, k, drop, Op::Remove);
            }
            return nullptr;
        },
    });

    ops::registerCommand({
        .name = "selectBorder",
        .doc = "Select border edges: the perimeter of selected faces, or the whole open boundary through selected edges or vertices.",
        .run = [](const Args&) -> json {
            ComponentMode k = mode();
            if (k == ComponentMode::Object)
                return nullptr;
            std::map<NodeId, Ids> out;
            for (auto& [node, ids] : selected(k))
            {
                MeshPtr m = meshOf(node);
                if (!m)
                    continue;
                Ids edges;
                if (k == ComponentMode::Face)
                    edges = geo::regionBoundaryEdges(*m, ids);
                else
                {
                    std::vector<uint8_t> touched = geo::makeMask(m->pointCapacity(), convert(*m, k, ids, ComponentMode::Vertex));
                    if (k == ComponentMode::Edge)
                        touched.assign(m->pointCapacity(), 0);
                    std::vector<uint8_t> edgeIn = k == ComponentMode::Edge ? geo::makeMask(m->edgeCapacity(), ids) : std::vector<uint8_t>();
                    for (const geo::EdgePath& loop : geo::boundaryLoops(*m))
                    {
                        bool hit = false;
                        for (size_t i = 0; i < loop.edges.size() && !hit; ++i)
                            hit = k == ComponentMode::Edge ? bool(edgeIn[loop.edges[i]]) : bool(touched[loop.points[i]]);
                        if (hit)
                            edges.insert(edges.end(), loop.edges.begin(), loop.edges.end());
                    }
                }
                if (!edges.empty())
                    out[node] = sortedUnique(edges);
            }
            setAll(selected(ComponentMode::Vertex), out, selected(ComponentMode::Face));
            setMode(ComponentMode::Edge);
            return nullptr;
        },
    });

    ops::registerCommand({
        .name = "selectByAngle",
        .doc = "Grow the face selection across edges where neighbouring faces bend less than an angle.",
        .flags = {{"angle", "", T::Float, 30.0, "Largest bend between neighbouring faces, degrees.", {}, {}, 0.0, 180.0}},
        .run = [](const Args& a) -> json {
            if (mode() != ComponentMode::Face)
                throw CommandError("selectByAngle: no faces selected");
            double cosLimit = std::cos(a.get<double>("angle") * 3.14159265358979323846 / 180.0);
            UndoChunk chunk("Select by Angle");
            for (auto [node, ids] : selected(ComponentMode::Face))
            {
                MeshPtr m = meshOf(node);
                if (!m)
                    continue;
                std::vector<uint8_t> in = geo::makeMask(m->faceCapacity(), ids);
                const isolation::Visibility vis = isolation::activeVisibility(node, *m);
                std::vector<geo::Index> work(ids.begin(), ids.end());
                Ids grown;
                while (!work.empty())
                {
                    geo::Index f = work.back();
                    work.pop_back();
                    if (!m->faceValid(f))
                        continue;
                    glm::dvec3 nf = m->faceNormal(f);
                    for (geo::Index c : m->faceCorners(f))
                    {
                        geo::Index e = m->cornerEdge(c);
                        if (!m->isManifoldEdge(e))
                            continue;
                        geo::Index g = m->oppositeFace(e, f);
                        if (g == geo::kInvalid || in[g] || !vis.face(g) || glm::dot(nf, m->faceNormal(g)) < cosLimit)
                            continue;
                        in[g] = 1;
                        grown.push_back(g);
                        work.push_back(g);
                    }
                }
                if (!grown.empty())
                    select(node, ComponentMode::Face, grown, Op::Add);
            }
            return nullptr;
        },
    });
    ops::setAdjustable("selectByAngle");

    ops::registerCommand({
        .name = "selectAllComponents",
        .doc = "Select every component of the current kind on the hilited meshes.",
        .run = [](const Args&) -> json {
            ComponentMode k = mode();
            if (k == ComponentMode::Object)
                return nullptr;
            UndoChunk chunk("Select All Components");
            bool first = true;
            for (NodeId node : hilitedMeshes())
            {
                MeshPtr m = meshOf(node);
                if (!m)
                    continue;
                select(node, k, isolation::visibleOnly(isolation::activeVisibility(node, *m), k, allIds(*m, k)), first ? Op::Replace : Op::Add);
                first = false;
            }
            return nullptr;
        },
    });

    ops::registerCommand({
        .name = "invertSelection",
        .doc = "Invert the selection: the unselected components of the current kind on the hilited meshes, or in object mode "
               "every unselected object. An isolated view inverts only what it shows.",
        .run = [](const Args&) -> json {
            ComponentMode k = mode();
            if (k == ComponentMode::Object)
            {
                Graph& g = Graph::current();
                const isolation::Set* iso = isolation::active();
                std::vector<NodeId> shown;
                for (NodeId id : g.nodes())
                    if (const Node* n = g.node(id); n && n->type().dag && (!iso || iso->shows(id)))
                        shown.push_back(id);
                g.select(shown, SelectMode::Toggle);
                return nullptr;
            }
            UndoChunk chunk("Invert Selection");
            for (NodeId node : hilitedMeshes())
                if (MeshPtr m = meshOf(node))
                    select(node, k, isolation::visibleOnly(isolation::activeVisibility(node, *m), k, allIds(*m, k)), Op::Toggle);
            return nullptr;
        },
    });
}
} // namespace lila::scene::components
