#include "scene/Modifiers.h"
#include "scene/Pieces.h"

#include "ops/Command.h"
#include "core/Log.h"
#include "core/Profile.h"
#include "geo/Mesh.h"
#include "geo/Ops.h"
#include "scene/DeformEval.h"
#include "scene/Deformers.h"
#include "scene/ExtrudeModifier.h"
#include "scene/Graph.h"
#include "scene/Instancing.h"
#include "scene/MeshNodes.h"

#include <algorithm>
#include <iterator>
#include <unordered_map>
#include <unordered_set>

namespace lila::scene::modifiers
{
namespace
{
constexpr std::string_view kSuffix = "Modifier";

Graph& graph() { return Graph::current(); }

ModifierNode& modifierNamed(const std::string& name, const char* cmd)
{
    auto* n = asModifier(graph().find(name));
    if (!n)
        throw CommandError(std::string(cmd) + ": " + name + " is not a modifier");
    return *n;
}

Node& meshNamed(const std::string& name, const char* cmd)
{
    Node* n = graph().find(name);
    if (!n || !n->type().isA("mesh"))
        throw CommandError(std::string(cmd) + ": " + name + " is not a mesh");
    return *n;
}

int outAttrOf(const Node& n)
{
    if (auto* m = asModifier(&n))
        return m->outAttr;
    if (auto* gen = dynamic_cast<const GeneratorNode*>(&n))
        return gen->outAttr;
    return n.type().attrIndex("outMesh");
}

/** Deletes a node nothing reads any more, unless it lives in the hierarchy. */
void dropIfOrphan(Graph& g, NodeId id)
{
    Node* n = g.node(id);
    if (!n || n->type().dag)
        return;
    int out = outAttrOf(*n);
    if (out < 0 || g.destinations({id, out, -1}).empty())
        g.deleteNode(id);
}

/**
 * A shape fed through a "create" data plug (a curve with history): stores what the history makes and drops the nodes
 * that fed only it.
 */
void bakeCreateHistory(Graph& g, Node& n)
{
    int create = n.type().attrIndex("create");
    if (create < 0 || n.type().attrs[size_t(create)].type != PlugType::Data)
        return;
    PlugRef in{n.id(), create, -1};
    std::optional<PlugRef> src = g.source(in);
    if (!src)
        return;
    g.evaluate();
    PlugValue baked = g.value(in);
    g.disconnect(in);
    g.setValue(in, baked);
    // Upstream history nodes nothing else reads go too.
    std::vector<NodeId> stackIds{src->node};
    while (!stackIds.empty())
    {
        NodeId id = stackIds.back();
        stackIds.pop_back();
        Node* up = g.node(id);
        if (!up || up->type().dag)
            continue;
        bool used = false;
        for (size_t a = 0; a < up->type().attrs.size(); ++a)
            if (!g.destinations({id, int(a), -1}).empty())
                used = true;
        if (used)
            continue;
        for (const auto& [dst, from] : g.connections())
            if (dst.node == id)
                stackIds.push_back(from.node);
        g.deleteNode(id);
    }
}

json describe(Graph& g, NodeId id)
{
    Node* n = g.node(id);
    json j = {{"name", n->path()}, {"type", n->type().name}};
    if (auto* m = asModifier(n))
    {
        j["enabled"] = n->as<bool>(m->enabledAttr);
        j["exportEnabled"] = exportEnabled(*n);
        j["error"] = m->error();
    }
    return j;
}
json& modifierClipboard()
{
    static json clipboard;
    return clipboard;
}

/** {kind, params} for addModifier, or null for a modifier it can't recreate. */
json modifierSettings(const ModifierNode& mod)
{
    const NodeType& type = mod.type();
    const std::string& name = type.name;
    if (!name.ends_with(kSuffix) || type.attrIndex("groupDefinition") >= 0)
    {
        log::warn("copyModifiers: {} can't be pasted, so it was left out", mod.path());
        return nullptr;
    }
    json params = json::object();
    for (int i = 0; i < int(type.attrs.size()); ++i)
    {
        const AttrDef& def = type.attrs[i];
        // Components and data belong to this mesh; arrays hold driver links rather than settings.
        if (i == mod.inAttr || !(def.flags & AttrInput) || (def.flags & AttrArray) || def.type == PlugType::Mesh || def.type == PlugType::Data)
            continue;
        params[def.name] = toJson(mod.value(i));
    }
    return {{"kind", name.substr(0, name.size() - kSuffix.size())}, {"params", params}};
}
} // namespace

std::vector<std::string> kinds()
{
    std::vector<std::string> out;
    for (const NodeType* t : types::all())
    {
        const std::string& name = t->name;
        if (!t->create || name.size() <= kSuffix.size() || !name.ends_with(kSuffix))
            continue;
        // Geometry-node modifiers need their group wired in, so they are added from the node editor instead.
        if (t->attrIndex("groupDefinition") >= 0)
            continue;
        if (!asModifier(t->create().get()))
            continue;
        out.push_back(name.substr(0, name.size() - kSuffix.size()));
    }
    std::sort(out.begin(), out.end());
    return out;
}

std::string kindDoc(std::string_view kind)
{
    const NodeType* t = types::find(std::string(kind) + std::string(kSuffix));
    return t ? t->doc : std::string();
}

NodeId stackSource(Graph& g, NodeId mesh)
{
    std::vector<NodeId> mods = stack(g, mesh);
    PlugRef bottom{mesh, MeshNode::kInMesh, -1};
    if (!mods.empty())
        bottom = {mods.front(), static_cast<ModifierNode*>(g.node(mods.front()))->inAttr, -1};
    auto src = g.source(bottom);
    return src ? src->node : kNoNode;
}

NodeId meshOf(Graph& g, NodeId modifier)
{
    NodeId cur = modifier;
    // A chain can't loop, but a malformed graph shouldn't hang the UI either.
    for (int guard = 0; guard < 4096; ++guard)
    {
        Node* n = g.node(cur);
        if (!n)
            return kNoNode;
        if (n->type().isA("mesh"))
            return cur;
        int out = outAttrOf(*n);
        if (out < 0)
            return kNoNode;
        auto dsts = g.destinations({cur, out, -1});
        if (dsts.empty())
            return kNoNode;
        cur = dsts.front().node;
    }
    return kNoNode;
}

bool exportEnabled(const Node& modifier)
{
    int a = modifier.type().attrIndex("exportEnabled");
    return a < 0 || modifier.as<bool>(a);
}

std::vector<NodeId> shownUnlikeExport(Graph& g, NodeId mesh)
{
    std::vector<NodeId> out;
    for (NodeId id : stack(g, mesh))
        if (const auto* mod = static_cast<const ModifierNode*>(g.node(id));
            !pieces::isPieces(*mod) && mod->as<bool>(mod->enabledAttr) != exportEnabled(*mod))
            out.push_back(id);
    return out;
}

namespace
{
/** One mesh's export as last re-run: valid while the re-run starts from the same mesh, through the same modifiers. */
struct ExportEntry
{
    MeshPtr input;
    std::vector<NodeId> rerun;
    MeshPtr result;
};

/**
 * Re-running a stack for export makes a new mesh each time, which nothing downstream can tell from a changed one: a bake
 * would snapshot and subdivide every such mesh again. Kept per mesh until one of its re-run modifiers changes.
 */
struct ExportCache
{
    Graph* graph = nullptr;
    std::unordered_map<NodeId, ExportEntry> entries;
};

ExportCache& exportCache(Graph& g)
{
    static ExportCache cache;
    if (cache.graph != &g)
    {
        cache.entries.clear();
        cache.graph = &g;
        g.addListener([](Change c, NodeId id) {
            if (c == Change::Selection || c == Change::Renamed)
                return;
            if (c != Change::Value)
            {
                cache.entries.clear();
                return;
            }
            std::erase_if(cache.entries, [id](const auto& e) {
                return e.first == id || std::find(e.second.rerun.begin(), e.second.rerun.end(), id) != e.second.rerun.end();
            });
        });
    }
    return cache;
}

/** Modifiers that are a function of their input mesh and own settings alone, so their re-run can be kept. */
bool keepsExport(const ModifierNode& mod)
{
    static const std::unordered_set<std::string> kinds = {"mirrorModifier",      "subdivisionModifier",     "bevelModifier",    "arrayModifier",
                                                         "triangulateModifier", "weightedNormalsModifier", "solidifyModifier", "decimateModifier",
                                                         "autoBevelModifier", "piecesModifier", "extrudeModifier"};
    return mod.apply && kinds.contains(mod.type().name);
}
} // namespace

MeshPtr exportMesh(Graph& g, NodeId mesh)
{
    LILA_ZONE();

    g.evaluate();
    Node* m = g.node(mesh);
    if (!m)
        return nullptr;
    if (NodeId root = instancing::root(g, mesh); root != mesh)
        return exportMesh(g, root);
    std::vector<NodeId> mods = stack(g, mesh);
    auto ranInViewport = [](const ModifierNode& mod) { return mod.as<bool>(mod.enabledAttr) && !bypassed(mod.as<MeshPtr>(mod.inAttr)); };
    auto ranOnGpu = [](const ModifierNode& mod) { return (mod.traits() & Node::kDeformer) && static_cast<const DeformerNode&>(mod).ranOnGpu(); };
    // Pieces exports split when modifiers above it work on its pieces or it caps one; otherwise exporters split it themselves.
    auto exported = [&](const ModifierNode& mod) {
        // Caps made on the base run through the stack under Pieces, which only Pieces can do: exports take its result then.
        if (pieces::isPieces(mod))
            return mod.as<bool>(mod.enabledAttr) && (mod.id() != mods.back() || pieces::capsAny(mod));
        return exportEnabled(mod);
    };
    // Evaluated results stay valid up to the first modifier whose export state differs from what the viewport ran, or
    // that ran on the GPU in float, or (Pieces) left hidden pieces out: exports get the CPU reference with every piece.
    auto split = std::find_if(mods.begin(), mods.end(), [&](NodeId id) {
        auto* mod = static_cast<ModifierNode*>(g.node(id));
        return ranInViewport(*mod) != exported(*mod) || ranOnGpu(*mod) || (pieces::isPieces(*mod) && exported(*mod) && pieces::hidesAny(*mod));
    });
    if (split == mods.end())
        return m->as<MeshPtr>(MeshNode::kOutMesh);

    auto* first = static_cast<ModifierNode*>(g.node(*split));
    MeshPtr cur = first->as<MeshPtr>(first->inAttr);
    const MeshPtr input = cur;
    const std::vector<NodeId> rerun(split, mods.end());
    bool keep = true;
    for (NodeId id : rerun)
        if (const auto* mod = static_cast<const ModifierNode*>(g.node(id)); exported(*mod) && !keepsExport(*mod))
            keep = false;
    ExportCache& cache = exportCache(g);
    if (keep)
        if (const auto it = cache.entries.find(mesh); it != cache.entries.end() && it->second.input == input && it->second.rerun == rerun)
            return it->second.result;
    deformEval::CpuOnly cpu;
    for (auto it = split; it != mods.end(); ++it)
    {
        auto* mod = static_cast<ModifierNode*>(g.node(*it));
        if (!exported(*mod) || !cur)
            continue;
        if (!mod->apply)
        {
            log::warn("{}: can't re-run for export after an earlier modifier changed, so it was exported without it", mod->path());
            continue;
        }
        try
        {
            cur = std::make_shared<geo::Mesh>(pieces::scoped(*stackInput(*mod, cur), *mod, [&](const geo::Mesh& m) { return mod->apply(m, *mod); }));
        }
        catch (const std::exception& e)
        {
            log::warn("{}: {}", mod->path(), e.what());
            keep = false;
        }
    }
    if (cur && (geo::hasFitSpacing(*cur) || extrudeModifier::hasMarks(*cur)))
    {
        auto bare = std::make_shared<geo::Mesh>(*cur);
        geo::removeFitSpacing(*bare);
        extrudeModifier::removeMarks(*bare);
        cur = bare;
    }
    if (keep && cur)
        cache.entries[mesh] = {input, rerun, cur};
    return cur;
}

void registerStackCommands()
{
    ops::registerCommand({
        .name = "modifierStack",
        .doc = "A mesh's stack as data. Returns its source (generator, meshSource or null) and the modifiers in applied order. Each has "
               "name, type, enabled, exportEnabled and its last evaluation error.",
        .positionalDoc = "mesh",
        .undoable = false,
        .run = [](const Args& a) -> json {
            auto objs = a.objects();
            if (objs.empty())
                throw CommandError("modifierStack: no mesh");
            Graph& g = graph();
            NodeId mesh = meshNamed(objs.back(), "modifierStack").id();
            g.evaluate();
            json mods = json::array();
            for (NodeId id : stack(g, mesh))
                mods.push_back(describe(g, id));
            NodeId src = stackSource(g, mesh);
            return {{"mesh", g.node(mesh)->path()}, {"source", src ? describe(g, src) : json(nullptr)}, {"modifiers", mods}};
        },
    });

    ops::registerCommand({
        .name = "modifierKinds",
        .doc = "Every modifier kind addModifier accepts, including ones extensions registered. docs=True returns {kind: description} "
               "instead.",
        .flags = {{"docs", "", ArgType::Bool, false, "Return each kind's description too."}},
        .undoable = false,
        .run = [](const Args& a) -> json {
            if (!a.get<bool>("docs"))
                return kinds();
            json out = json::object();
            for (const std::string& kind : kinds())
                out[kind] = kindDoc(kind);
            return out;
        },
    });

    ops::registerCommand({
        .name = "duplicateModifier",
        .doc = "Copy a modifier with its settings and insert the copy right after it in the stack. Returns the copy's name.",
        .positionalDoc = "modifier",
        .run = [](const Args& a) -> json {
            auto objs = a.objects();
            if (objs.empty())
                throw CommandError("duplicateModifier: no modifier");
            Graph& g = graph();
            ModifierNode& orig = modifierNamed(objs.back(), "duplicateModifier");
            const NodeType& type = orig.type();
            auto* copy = static_cast<ModifierNode*>(g.createNode(type, {}, kNoNode, true));
            for (int i = 0; i < int(type.attrs.size()); ++i)
            {
                const AttrDef& def = type.attrs[i];
                if (i == orig.inAttr || !(def.flags & AttrInput))
                    continue;
                // Driven inputs (keys, geometry-node groups, object info) share the same driver.
                if (def.flags & AttrArray)
                    g.copyElements(orig.id(), copy->id(), i, true);
                else if (auto src = g.source({orig.id(), i, -1}))
                    g.connect(*src, {copy->id(), i, -1});
                else if (def.type != PlugType::Mesh)
                    g.setValue({copy->id(), i, -1}, orig.value(i));
            }
            PlugRef out{orig.id(), orig.outAttr, -1};
            std::vector<PlugRef> dsts = g.destinations(out);
            for (const PlugRef& d : dsts)
                g.disconnect(d);
            g.connect(out, {copy->id(), copy->inAttr, -1});
            for (const PlugRef& d : dsts)
                g.connect({copy->id(), copy->outAttr, -1}, d);
            return copy->path();
        },
    });

    ops::registerCommand({
        .name = "copyModifiers",
        .doc = "Copy modifiers with their settings, for pasteModifiers. Give a mesh to copy its whole stack, or modifiers to copy just "
               "those. Keyed or driven settings copy their current value. Settings holding components of this mesh, "
               "and geometry-node modifiers, are left out. Returns the copied stack as data.",
        .positionalDoc = "mesh or modifiers",
        .undoable = false,
        .run = [](const Args& a) -> json {
            if (a.objects().empty())
                throw CommandError("copyModifiers: give a mesh or modifiers");
            Graph& g = graph();
            std::vector<NodeId> mods;
            for (const std::string& name : a.objects())
            {
                Node* n = g.find(name);
                if (n && n->type().isA("mesh"))
                    std::ranges::copy(stack(g, n->id()), std::back_inserter(mods));
                else
                    mods.push_back(modifierNamed(name, "copyModifiers").id());
            }
            g.evaluate();
            json out = json::array();
            for (NodeId id : mods)
                if (json entry = modifierSettings(*static_cast<ModifierNode*>(g.node(id))); !entry.is_null())
                    out.push_back(std::move(entry));
            modifierClipboard() = {{"lilaModifiers", 1}, {"modifiers", out}};
            return modifierClipboard();
        },
    });

    ops::registerCommand({
        .name = "pasteModifiers",
        .doc = "Add the modifiers copyModifiers copied to the top of each mesh's stack, in their copied order. Returns the new modifiers.",
        .positionalDoc = "meshes",
        .flags = {{"data", "", ArgType::Any, nullptr, "A copyModifiers result to paste instead of the last copy."},
                  {"replace", "", ArgType::Bool, false, "Delete each mesh's modifiers first."}},
        .run = [](const Args& a) -> json {
            const json data = a.has("data") ? a.flags["data"] : modifierClipboard();
            if (!data.is_object() || !data.contains("modifiers") || data["modifiers"].empty())
                throw CommandError("pasteModifiers: nothing copied");
            if (a.objects().empty())
                throw CommandError("pasteModifiers: no mesh");
            Graph& g = graph();
            json created = json::array();
            for (const std::string& name : withGroupMeshes(a.objects()))
            {
                const NodeId mesh = meshNamed(name, "pasteModifiers").id();
                if (a.get<bool>("replace"))
                    ops::execute("removeAllModifiers", {{"args", {name}}});
                for (const json& entry : data["modifiers"])
                    created.push_back(g.node(add(g, mesh, entry.at("kind").get<std::string>(), entry.value("params", json::object())))->path());
            }
            return created;
        },
    });

    ops::registerCommand({
        .name = "clearLostPicks",
        .doc = "Drop the hand-picked edges and faces modifiers (auto bevel, extrude, split rings, debevel) no longer find on their "
               "input mesh. Picks that still match stay. Returns how many were dropped.",
        .positionalDoc = "modifiers or meshes",
        .run = [](const Args& a) -> json {
            Graph& g = graph();
            int dropped = 0;
            for (const std::string& name : withGroupMeshes(a.objects()))
            {
                Node* n = g.find(name);
                const std::vector<NodeId> mods = n && n->type().isA("mesh") ? stack(g, n->id()) : std::vector<NodeId>{modifierNamed(name, "clearLostPicks").id()};
                for (NodeId id : mods)
                    dropped += dropLostPicks(g, id);
            }
            return dropped;
        },
    });

    ops::registerCommand({
        .name = "showExportMesh",
        .doc = "Show meshes as they export: every modifier's viewport state takes its export state, so a Subdivision left off in the "
               "viewport but on for export runs in both, and baked maps preview on the mesh they were baked for. Returns the "
               "modifiers changed.",
        .positionalDoc = "meshes",
        .run = [](const Args& a) -> json {
            Graph& g = graph();
            json changed = json::array();
            for (const std::string& name : withGroupMeshes(a.objects()))
            {
                const NodeId mesh = meshNamed(name, "showExportMesh").id();
                for (NodeId id : shownUnlikeExport(g, mesh))
                {
                    const auto* mod = static_cast<const ModifierNode*>(g.node(id));
                    g.setValue({id, mod->enabledAttr, -1}, exportEnabled(*mod));
                    changed.push_back(mod->path());
                }
            }
            return changed;
        },
    });

    ops::registerCommand({
        .name = "applyAllModifiers",
        .doc = "Bake every modifier of a mesh into its base mesh, leaving an empty stack over an editable source.",
        .positionalDoc = "meshes",
        .run = [](const Args& a) -> json {
            Graph& g = graph();
            for (const std::string& name : withGroupMeshes(a.objects()))
            {
                NodeId mesh = meshNamed(name, "applyAllModifiers").id();
                std::vector<NodeId> mods = stack(g, mesh);
                if (mods.empty())
                    continue;
                NodeId src = stackSource(g, mesh);
                ops::execute("applyModifier", {{"args", {g.node(mods.back())->path()}}});
                if (src && !dynamic_cast<MeshSourceNode*>(g.node(src)))
                    dropIfOrphan(g, src);
            }
            return nullptr;
        },
    });

    ops::registerCommand({
        .name = "removeAllModifiers",
        .doc = "Delete every modifier of a mesh, keeping its source (generator or base mesh) as it is.",
        .positionalDoc = "meshes",
        .run = [](const Args& a) -> json {
            Graph& g = graph();
            json removed = json::array();
            for (const std::string& name : withGroupMeshes(a.objects()))
                for (NodeId id : stack(g, meshNamed(name, "removeAllModifiers").id()))
                    removed.push_back(g.node(id)->path());
            if (!removed.empty())
                ops::execute("removeModifier", {{"args", removed}});
            return removed;
        },
    });

    ops::registerCommand({
        .name = "bakeModifierStack",
        .doc = "Bake meshes to their current result, deleting the generator and modifiers feeding them. Curves likewise keep what their history makes and lose the history. Other objects are skipped.",
        .positionalDoc = "objects",
        .run = [](const Args& a) -> json {
            Graph& g = graph();
            for (const std::string& name : withGroupMeshes(a.objects()))
            {
                if (Node* n = g.find(name); n && !n->type().isA("mesh"))
                {
                    bakeCreateHistory(g, *n);
                    continue;
                }
                Node& mesh = meshNamed(name, "bakeModifierStack");
                std::vector<NodeId> mods = stack(g, mesh.id());
                // Pieces stays with its names and settings: the stack and the split bake into the base.
                if (!mods.empty() && pieces::isPieces(*g.node(mods.back())))
                {
                    pieces::commit(g, mods.back());
                    continue;
                }
                for (NodeId id : mods)
                    if (static_cast<ModifierNode*>(g.node(id))->editingInput())
                        throw CommandError("bakeModifierStack: " + g.node(id)->path() + " is editing its edges: apply or cancel that first");
                PlugRef in{mesh.id(), MeshNode::kInMesh, -1};
                if (!g.source(in))
                    continue;
                g.evaluate();
                MeshPtr baked = mesh.as<MeshPtr>(MeshNode::kOutMesh);
                NodeId src = stackSource(g, mesh.id());
                g.disconnect(in);
                g.setValue(in, baked);
                for (auto it = mods.rbegin(); it != mods.rend(); ++it)
                    g.deleteNode(*it);
                if (src)
                    dropIfOrphan(g, src);
            }
            return nullptr;
        },
    });
}
} // namespace lila::scene::modifiers
