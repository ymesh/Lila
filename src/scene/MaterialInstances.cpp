#include "scene/MaterialInstances.h"

#include "core/Log.h"
#include "core/MainQueue.h"
#include "core/Profile.h"
#include "ops/Command.h"
#include "ops/Undo.h"
#include "scene/Duplicate.h"
#include "scene/Graph.h"
#include "scene/Materials.h"

#include <algorithm>
#include <format>
#include <optional>
#include <random>
#include <set>
#include <utility>

namespace lila::scene
{
namespace
{
using namespace material;

/** A material's inputs, by attribute, as its instances read them. */
struct MaterialValues final : Data
{
    std::vector<PlugValue> values;
    const char* kind() const override { return "materialValues"; }
    json toJson() const override { return {{"kind", "materialValues"}}; }
    size_t bytes() const override { return sizeof(*this) + values.capacity() * sizeof(PlugValue); }
};

std::set<std::string> overrideList(const std::string& stored)
{
    std::set<std::string> out;
    if (stored.empty())
        return out;
    const json list = json::parse(stored, nullptr, false);
    if (list.is_array())
        for (const json& name : list)
            if (name.is_string())
                out.insert(name.get<std::string>());
    return out;
}

std::set<std::string> overrideList(const Node& n) { return overrideList(n.as<std::string>(kOverrides)); }

void storeOverrides(Graph& g, NodeId id, const std::set<std::string>& names)
{
    g.setValue({id, kOverrides, -1}, names.empty() ? std::string() : json(names).dump());
}

bool drivenInput(const Graph& g, const Node& n, int attr)
{
    if (g.source({n.id(), attr, -1}))
        return true;
    if (n.type().attrs[size_t(attr)].type == PlugType::Vec3)
        for (int c = 0; c < 3; ++c)
            if (g.source({n.id(), attr, c}))
                return true;
    return false;
}

struct UndoOff
{
    bool was = UndoStack::get().enabled();
    UndoOff() { UndoStack::get().setEnabled(false); }
    ~UndoOff() { UndoStack::get().setEnabled(was); }
};

class MaterialNode final : public Node
{
public:
    void compute(const EvalContext&) override
    {
        const Graph* g = graph();
        // A deleted parent leaves its last values on the plug, so the connection decides.
        if (g && g->source({id(), kParentMaterial, -1}))
            if (const auto* from = dynamic_cast<const MaterialValues*>(as<DataPtr>(kParentMaterial).get()))
                inheritFrom(*g, *from);
        if (as<std::string>(kMaterialId).empty() && referenceId() == 0)
            setOutput(kMaterialId, mNewId);
        auto out = std::make_shared<MaterialValues>();
        out->values.resize(kCount);
        for (int i = 0; i < kCount; ++i)
            if (materials::inheritable(i))
                out->values[size_t(i)] = value(i);
        setOutput(kInstanceOut, DataPtr(std::move(out)));
    }

    PlaybackExtra playbackExtra(const EvalContext&) const override
    {
        const DataPtr& out = as<DataPtr>(kInstanceOut);
        return {.data = out, .bytes = out ? out->bytes() : 0};
    }

    void restorePlaybackExtra(const std::shared_ptr<const void>& data) override
    {
        const auto* values = static_cast<const MaterialValues*>(static_cast<const Data*>(data.get()));
        if (!values)
            return;
        for (int i = 0; i < kCount; ++i)
            if (materials::inheritable(i))
                setOutput(i, values->values[size_t(i)]);
    }

    void beforeSet(Graph& g, const PlugRef& p, const PlugValue& v) override
    {
        const int attr = p.attr;
        if (!materials::inheritable(attr) || !g.source({id(), kParentMaterial, -1}))
            return;
        std::set<std::string> list = overrideList(*this);
        const std::string& name = type().attrs[size_t(attr)].name;
        const bool recording = UndoStack::get().enabled();
        if (!list.contains(name))
        {
            list.insert(name);
            storeOverrides(g, id(), list);
            if (!recording && !g.batching())
                mPreviewed.insert(attr);
            return;
        }
        if (!mPreviewed.contains(attr))
            return;
        // An override an unrecorded drag added comes off when the drag puts the inherited value back, and is recorded when it commits.
        if (recording)
        {
            std::set<std::string> before = list;
            before.erase(name);
            {
                UndoOff off;
                storeOverrides(g, id(), before);
            }
            storeOverrides(g, id(), list);
            mPreviewed.erase(attr);
            return;
        }
        PlugValue now = value(attr);
        if (p.component >= 0)
            std::get<glm::dvec3>(now)[p.component] = std::get<double>(v);
        else
            now = v;
        if (const Node* parent = materials::parentOf(g, *this); parent && parent->value(attr) == now)
        {
            list.erase(name);
            storeOverrides(g, id(), list);
            mPreviewed.erase(attr);
        }
    }

private:
    void inheritFrom(const Graph& g, const MaterialValues& from)
    {
        if (as<std::string>(kOverrides) != mListFor)
        {
            mListFor = as<std::string>(kOverrides);
            mList = overrideList(mListFor);
        }
        for (int i = 0; i < kCount && i < int(from.values.size()); ++i)
            if (materials::inheritable(i) && !mList.contains(type().attrs[size_t(i)].name) && !drivenInput(g, *this, i))
                setOutput(i, from.values[size_t(i)]);
    }

    /** The identity this node takes when nothing gave it one: duplicates and nodes made without materials::create. */
    std::string mNewId = materials::newMaterialId();
    std::string mListFor;
    std::set<std::string> mList;
    std::set<int> mPreviewed;
};

Node& instanceArg(Graph& g, const Args& a, size_t i, const char* cmd)
{
    if (a.positional.size() <= i || !a.positional[i].is_string())
        throw CommandError(std::string(cmd) + ": give a material name");
    const std::string name = a.positional[i].get<std::string>();
    Node* n = g.find(name);
    if (!n || !n->type().isA("material"))
        throw CommandError(std::string(cmd) + ": " + name + " is not a material");
    return *n;
}

/** The input an attribute name means, -1 for none an instance can override. */
int inputNamed(const Node& n, const std::string& name)
{
    const int attr = n.type().attrIndex(name);
    return materials::inheritable(attr) ? attr : -1;
}

/** Instances get a Change::Value for their parent's, so listeners that filter by node hear of it. */
void relayToInstances()
{
    static bool listening = false;
    if (std::exchange(listening, true))
        return;
    Graph::current().addListener([](Change c, NodeId id) {
        if (c != Change::Value && c != Change::Connection)
            return;
        Graph& g = Graph::current();
        const Node* n = g.node(id);
        if (!n || n->type().registered().name != "material")
            return;
        for (const Node* i : materials::instancesOf(g, *n))
            g.notifyValue(i->id());
    });
}
} // namespace

namespace materials
{
bool inheritable(int attr) { return attr >= 0 && attr < kCount && attr != kListOrder && (attr < kInstanceOut || attr > kMaterialId); }

Node* parentOf(const Graph& g, const Node& material)
{
    if (!material.type().isA("material"))
        return nullptr;
    const auto src = g.source({material.id(), kParentMaterial, -1});
    return src ? g.node(src->node) : nullptr;
}

std::vector<Node*> instancesOf(const Graph& g, const Node& material, bool deep)
{
    std::vector<Node*> out;
    for (const PlugRef& dst : g.destinations({material.id(), kInstanceOut, -1}))
        if (Node* n = g.node(dst.node); n && dst.attr == kParentMaterial && n->type().isA("material"))
            out.push_back(n);
    std::ranges::sort(out, {}, [](const Node* n) { return n->name(); });
    if (deep)
        for (size_t i = 0; i < out.size(); ++i)
            for (Node* n : instancesOf(g, *out[i]))
                out.push_back(n);
    return out;
}

bool inherits(const Graph& g, const Node& material, int attr)
{
    return inheritable(attr) && parentOf(g, material) && !overrideList(material).contains(material.type().attrs[size_t(attr)].name) &&
           !drivenInput(g, material, attr);
}

std::vector<std::string> overrides(const Graph& g, const Node& material)
{
    std::vector<std::string> out;
    if (!parentOf(g, material))
        return out;
    const std::set<std::string> list = overrideList(material);
    for (int i = 0; i < kCount; ++i)
        if (const std::string& name = material.type().attrs[size_t(i)].name;
            inheritable(i) && (list.contains(name) || drivenInput(g, material, i)))
            out.push_back(name);
    return out;
}

std::string parentProblem(const Graph& g, NodeId id, NodeId parent)
{
    const Node* n = g.node(id);
    const Node* p = g.node(parent);
    if (!n || !p)
        return "no such material";
    if (id == parent)
        return n->name() + " can't be its own parent";
    for (const Node* up = p; up; up = parentOf(g, *up))
        if (up->id() == id)
            return p->name() + " is an instance of " + n->name() + ", so it can't be its parent";
    return {};
}

void setParent(Graph& g, NodeId id, NodeId parent, Look look)
{
    LILA_ZONE();

    if (const std::string why = parentProblem(g, id, parent); !why.empty())
        throw CommandError(why);
    UndoChunk chunk("Set Material Parent");
    g.evaluateUpstream({id, parent});
    const Node& n = *g.node(id);
    const Node& p = *g.node(parent);
    const bool instance = parentOf(g, n) != nullptr;
    std::set<std::string> list = instance ? overrideList(n) : std::set<std::string>();
    if (look == Look::Inherit)
        list.clear();
    else if (look == Look::Keep || !instance)
        for (int i = 0; i < kCount; ++i)
            if (inheritable(i) && !(n.value(i) == p.value(i)))
                list.insert(n.type().attrs[size_t(i)].name);
    // Before connecting, so nothing that evaluates on the connection inherits over them.
    storeOverrides(g, id, list);
    try
    {
        g.connect({parent, kInstanceOut, -1}, {id, kParentMaterial, -1}, true);
    }
    catch (const std::invalid_argument&)
    {
        throw CommandError(p.name() + " already depends on " + n.name() + ", so it can't be its parent");
    }
    g.evaluateUpstream({id});
}

void clearParent(Graph& g, NodeId id)
{
    UndoChunk chunk("Clear Material Parent");
    g.disconnect({id, kParentMaterial, -1});
    storeOverrides(g, id, {});
}

void setOverride(Graph& g, NodeId id, int attr, bool on)
{
    Node* n = g.node(id);
    if (!n || !inheritable(attr) || !parentOf(g, *n))
        return;
    std::set<std::string> list = overrideList(*n);
    const std::string& name = n->type().attrs[size_t(attr)].name;
    if (list.contains(name) == on)
        return;
    UndoChunk chunk(on ? "Override Material Input" : "Reset Material Input");
    g.evaluateUpstream({id});
    g.recordInputs(id);
    if (on)
        list.insert(name);
    else
        list.erase(name);
    storeOverrides(g, id, list);
    g.evaluateUpstream({id});
}

Node* createInstance(Graph& g, NodeId parent, std::string_view name)
{
    const Node* p = g.node(parent);
    if (!p || !p->type().isA("material"))
        throw CommandError("no such material");
    std::string wanted(name);
    if (wanted.empty())
    {
        std::string_view base = p->name();
        if (const size_t colon = base.rfind(':'); colon != std::string_view::npos)
            base.remove_prefix(colon + 1);
        for (std::string_view prefix : {"MI_", "M_"})
            if (base.size() > prefix.size() && base.starts_with(prefix))
            {
                base.remove_prefix(prefix.size());
                break;
            }
        wanted = "MI_" + std::string(base);
    }
    UndoChunk chunk("Create Material Instance");
    Node* n = create(g, wanted);
    setParent(g, n->id(), parent, Look::Inherit);
    return n;
}

void beforeDelete(Graph& g, const std::vector<NodeId>& doomed)
{
    const std::set<NodeId> gone(doomed.begin(), doomed.end());
    for (NodeId id : doomed)
    {
        const Node* n = g.node(id);
        if (!n || n->referenceId() || !n->type().isA("material"))
            continue;
        std::string names;
        for (const Node* i : instancesOf(g, *n))
            if (!gone.contains(i->id()))
                names += (names.empty() ? "" : ", ") + i->name();
        if (!names.empty())
            log::warn("{} was the parent of {}. They keep their look and no longer follow it", n->name(), names);
    }
}

void refreshInherited(Graph& g, const Node& material)
{
    if (g.source({material.id(), kParentMaterial, -1}) && mainq::isMainThread())
        g.evaluateUpstream({material.id()});
}

std::string newMaterialId()
{
    static thread_local std::mt19937_64 random = [] {
        std::random_device d;
        std::seed_seq seed{d(), d(), d(), d()};
        return std::mt19937_64(seed);
    }();
    return std::format("{:016x}", random());
}

void instanceAttrs(std::vector<AttrDef>& a)
{
    a[kInstanceOut] = {.name = "instanceOut", .type = PlugType::Data, .defaultValue = DataPtr(), .flags = AttrOutput | AttrHidden,
                       .doc = "This material's inputs, for its instances."};
    a[kParentMaterial] = {.name = "parentMaterial", .type = PlugType::Data, .defaultValue = DataPtr(),
                          .flags = AttrInput | AttrHidden | AttrInherits,
                          .doc = "The material this one is an instance of (setMaterialParent)."};
    a[kOverrides] = {.name = "overrides", .type = PlugType::String, .defaultValue = std::string(),
                     .flags = AttrInput | AttrStorable | AttrHidden,
                     .doc = "The inputs that don't follow the parent: names, JSON. Set with setMaterialOverride."};
    a[kMaterialId] = {.name = "materialId", .type = PlugType::String, .defaultValue = std::string(),
                      .flags = AttrInput | AttrStorable | AttrHidden | AttrUnique,
                      .doc = "Names this material across renames, so Unreal finds the asset it made of it."};
}

std::unique_ptr<Node> createMaterialNode() { return std::make_unique<MaterialNode>(); }

void registerInstanceCommands()
{
    using T = ArgType;

    relayToInstances();

    ops::registerCommand({
        .name = "createMaterialInstance",
        .doc = "Create a material that follows another one in every input it doesn't override, like Unreal's Material Instances. "
               "Instances of instances work. Returns its name.",
        .positionalDoc = "parent [name]",
        .run = [](const Args& a) -> json {
            Graph& g = Graph::current();
            const Node& parent = instanceArg(g, a, 0, "createMaterialInstance");
            const std::string name = a.positional.size() > 1 && a.positional[1].is_string() ? a.positional[1].get<std::string>() : "";
            if (!name.empty() && !Graph::validName(name))
                throw CommandError("createMaterialInstance: invalid name '" + name + "'");
            return createInstance(g, parent.id(), name)->path();
        },
    });

    ops::registerCommand({
        .name = "duplicateMaterial",
        .doc = "Copy a material with everything set on it. An instance's copy has the same parent and overrides. Returns the new name.",
        .positionalDoc = "material [name]",
        .run = [](const Args& a) -> json {
            Graph& g = Graph::current();
            const Node& from = instanceArg(g, a, 0, "duplicateMaterial");
            const std::string name = a.positional.size() > 1 && a.positional[1].is_string() ? a.positional[1].get<std::string>() : "";
            if (!name.empty() && !Graph::validName(name))
                throw CommandError("duplicateMaterial: invalid name '" + name + "'");
            // A referenced material's copy is the scene's own, so it has no namespace.
            const size_t colon = from.name().rfind(':');
            UndoChunk chunk("Duplicate Material");
            g.evaluateUpstream({from.id()});
            Node* n = create(g, !name.empty() ? name : colon == std::string::npos ? from.name() : from.name().substr(colon + 1));
            duplicate::copyValues(g, from, *n);
            g.setValue({n->id(), kListOrder, -1}, int64_t(0));
            return n->path();
        },
    });

    ops::registerCommand({
        .name = "setMaterialParent",
        .doc = "Make a material an instance of another one. With no parent given, stop following the one it has and keep the "
               "values. Unless keepLook says otherwise, a material that had no parent overrides every input that differs from "
               "the new one, and an instance keeps its overrides.",
        .positionalDoc = "material [parent]",
        .flags = {{"keepLook", "kl", T::Bool, nullptr, "True overrides every input that differs from the parent. False overrides none."}},
        .run = [](const Args& a) -> json {
            Graph& g = Graph::current();
            const Node& n = instanceArg(g, a, 0, "setMaterialParent");
            if (a.positional.size() < 2 || a.positional[1].is_null() || a.positional[1] == "")
                clearParent(g, n.id());
            else
                setParent(g, n.id(), instanceArg(g, a, 1, "setMaterialParent").id(),
                          !a.has("keepLook") ? Look::Default : a.get<bool>("keepLook") ? Look::Keep : Look::Inherit);
            return n.path();
        },
    });

    ops::registerCommand({
        .name = "setMaterialOverride",
        .doc = "Override inputs of a material instance with the values they have, or with on=False let them follow the parent "
               "again. Inputs are attribute names (roughness, normalMap). Setting an inherited input to a new value already "
               "overrides it. Returns the inputs it overrides now.",
        .positionalDoc = "material [input...]",
        .flags = {{"on", "", T::Bool, true, "Override, or follow the parent."}, {"all", "a", T::Bool, false, "Every input."}},
        .run = [](const Args& a) -> json {
            Graph& g = Graph::current();
            const Node& n = instanceArg(g, a, 0, "setMaterialOverride");
            if (!parentOf(g, n))
                throw CommandError("setMaterialOverride: " + n.name() + " has no parent material");
            std::vector<int> inputs;
            for (size_t i = 1; i < a.positional.size(); ++i)
            {
                const std::string name = a.positional[i].is_string() ? a.positional[i].get<std::string>() : a.positional[i].dump();
                inputs.push_back(inputNamed(n, name));
                if (inputs.back() < 0)
                    throw CommandError("setMaterialOverride: " + name + " is not an input an instance can override");
            }
            if (a.get<bool>("all", false))
                for (int i = 0; i < kCount; ++i)
                    if (inheritable(i))
                        inputs.push_back(i);
            if (inputs.empty())
                throw CommandError("setMaterialOverride: give inputs, or all=True");
            UndoChunk chunk("Set Material Override");
            for (int i : inputs)
                setOverride(g, n.id(), i, a.get<bool>("on", true));
            return overrides(g, n);
        },
    });

    ops::registerCommand({
        .name = "listMaterialInstances",
        .doc = "Names of the materials that are instances of a material. With deep=True also their instances, parents first.",
        .positionalDoc = "material",
        .flags = {{"deep", "d", T::Bool, false, "Instances of instances too."}},
        .undoable = false,
        .run = [](const Args& a) -> json {
            Graph& g = Graph::current();
            json out = json::array();
            for (const Node* n : instancesOf(g, instanceArg(g, a, 0, "listMaterialInstances"), a.get<bool>("deep", false)))
                out.push_back(n->path());
            return out;
        },
    });

    ops::registerCommand({
        .name = "makeMaterialUnique",
        .doc = "Turn material instances into materials of their own, with the values they have and no parent.",
        .positionalDoc = "material...",
        .run = [](const Args& a) -> json {
            Graph& g = Graph::current();
            json out = json::array();
            for (size_t i = 0; i < std::max<size_t>(a.positional.size(), 1); ++i)
            {
                const Node& n = instanceArg(g, a, i, "makeMaterialUnique");
                clearParent(g, n.id());
                out.push_back(n.path());
            }
            return out;
        },
    });
}
} // namespace materials
} // namespace lila::scene
