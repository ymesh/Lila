#include "ui/OutlinerStates.h"

#include "core/PrefStore.h"
#include "scene/DisplayLayers.h"
#include "scene/Isolation.h"
#include "scene/MeshNodes.h"
#include "scene/ObjectDisplay.h"
#include "scene/Transform.h"
#include "ui/Actions.h"
#include "ui/Icons.h"
#include "ui/OutlinerLogic.h"
#include "ui/UiCommands.h"

#include <QMenu>

#include <algorithm>

namespace lila::ui::outlinerStates
{
namespace
{
namespace od = scene::objectDisplay;
namespace dl = scene::displayLayers;

constexpr Def kDefs[kCount] = {
    {Id::Visibility, "visibility", "Visible", "eye", "eye-off", true, true},
    {Id::Lock, "lock", "Locked", "lock-open", "lock", true, false},
    {Id::Template, "template", "Template", "square-dashed", "square-dashed", true, false},
    {Id::Isolate, "isolate", "Isolated", "focus-2", "focus-2", false, false},
    {Id::BoundingBox, "boundingBox", "Bounding Box", "box-margin", "box-margin", false, false},
    {Id::Smooth, "smooth", "Smooth Preview", "circle", "circle", false, false},
    {Id::CastShadows, "castShadows", "Cast Shadows", "shadow", "shadow-off", false, true},
    {Id::ReceiveShadows, "receiveShadows", "Receive Shadows", "sun", "sun-off", false, true},
    {Id::Renderable, "renderable", "Renderable", "camera", "camera-off", false, true},
    {Id::Timelapse, "alwaysInTimelapse", "Always in Timelapse", "movie", "movie", false, false},
};

od::State displayState(Id id)
{
    switch (id)
    {
    case Id::Lock: return od::State::Lock;
    case Id::Template: return od::State::Template;
    case Id::BoundingBox: return od::State::BoundingBox;
    case Id::CastShadows: return od::State::NoCast;
    case Id::ReceiveShadows: return od::State::NoReceive;
    case Id::Timelapse: return od::State::InTimelapse;
    default: return od::State::NoRender;
    }
}

json pathsOf(const std::vector<scene::NodeId>& ids)
{
    json out = json::array();
    for (scene::NodeId id : ids)
        if (const scene::Node* n = scene::Graph::current().node(id))
            out.push_back(n->path());
    return out;
}

/** The display layer that governs a node. */
const scene::Node* governingLayer(const scene::Graph& g, scene::NodeId id)
{
    for (scene::NodeId p = id; p != scene::kNoNode; p = g.parent(p))
        if (const scene::Node* l = dl::layerOf(g, p))
            return l;
    return nullptr;
}

/** What an inherited state comes from: an ancestor, else the display layer. */
const scene::Node* inheritedFrom(scene::Graph& g, scene::NodeId id, Id state)
{
    if (state == Id::Visibility)
    {
        for (scene::NodeId p = g.parent(id); p != scene::kNoNode; p = g.parent(p))
            if (!outliner::visibleSelf(g, p))
                return g.node(p);
        return nullptr;
    }
    const scene::NodeId from = od::source(g, id, displayState(state));
    return from != scene::kNoNode ? g.node(from) : governingLayer(g, id);
}

/** Every target that has the state changes to its opposite value together: on unless all were already. */
void toggle(Id state, const std::vector<scene::NodeId>& targets)
{
    scene::Graph& g = scene::Graph::current();
    const bool all = std::ranges::all_of(targets, [&](scene::NodeId id) {
        const Value v = valueOf(g, id, state);
        return v == Value::None || v == Value::On;
    });
    set(state, targets, !all);
}

void addStateItem(QMenu* menu, Id state, const std::vector<scene::NodeId>& targets)
{
    scene::Graph& g = scene::Graph::current();
    const Def& d = def(state);
    int on = 0, off = 0;
    for (scene::NodeId id : targets)
        if (const Value v = valueOf(g, id, state); v == Value::On)
            ++on;
        else if (v != Value::None)
            ++off;
    if (on + off == 0)
        return;
    const bool all = off == 0;
    QAction* a = menu->addAction(d.label, menu, [state, targets] { toggle(state, targets); });
    a->setCheckable(true);
    a->setChecked(d.checkedWhenOff ? !all : all);
    if (targets.size() == 1)
        a->setToolTip(tooltip(g, targets.front(), state));
}

void addLayerMenu(QMenu* menu, const std::vector<scene::NodeId>& targets)
{
    scene::Graph& g = scene::Graph::current();
    QMenu* sub = menu->addMenu(icon("stack-2"), "Display Layer");
    const json paths = pathsOf(targets);
    auto put = [paths](const std::string& layer) {
        json args = paths;
        args.insert(args.begin(), layer);
        runUi("editDisplayLayerMembers", {{"args", args}});
    };
    auto in = [&](const scene::Node* layer) {
        return std::ranges::all_of(targets, [&](scene::NodeId id) { return dl::layerOf(g, id) == layer; });
    };
    auto add = [&](const QString& label, const std::string& layer, bool checked) {
        QAction* a = sub->addAction(label, sub, [put, layer] { put(layer); });
        a->setCheckable(true);
        a->setChecked(checked);
    };
    add("None", dl::kDefaultLayer, in(nullptr));
    for (const scene::Node* l : dl::all(g))
        add(QString::fromStdString(l->name()), l->path(), in(l));
    sub->addSeparator();
    sub->addAction(icon("plus"), "New Layer", sub, [paths] { runUi("createDisplayLayer", {{"args", paths}}); });
}
} // namespace

const Def& def(Id id) { return kDefs[size_t(id)]; }

std::string prefKey(Id id) { return std::string("/outliner/icons/") + def(id).key; }

bool shownAsIcon(Id id) { return PrefStore::get().value<bool>("general", prefKey(id), def(id).icon); }

constexpr const char* kShowOffPref = "/outliner/showOffIcons";

bool showOffIcons() { return PrefStore::get().value<bool>("general", kShowOffPref, false); }

Value valueOf(scene::Graph& g, scene::NodeId id, Id state)
{
    const scene::Node* n = g.node(id);
    if (!n || !n->type().dag || !n->type().isA("transform"))
        return Value::None;
    switch (state)
    {
    case Id::Visibility:
        return !outliner::visibleSelf(g, id) ? Value::On : outliner::hiddenInHierarchy(g, id) ? Value::Inherited : Value::Off;
    case Id::Isolate:
    {
        const scene::isolation::Set* iso = scene::isolation::active();
        return iso && iso->active() && iso->shows(id) ? Value::On : Value::Off;
    }
    case Id::Smooth:
        if (!n->type().isA("mesh"))
            return Value::None;
        return n->as<int64_t>(scene::MeshNode::kSmoothPreview) != 0 ? Value::On : Value::Off;
    default: break;
    }
    const od::State s = displayState(state);
    if (od::self(g, id, s))
        return Value::On;
    if (od::source(g, id, s) != scene::kNoNode)
        return Value::Inherited;
    if (state == Id::Lock || state == Id::Template)
        if (const scene::Node* layer = governingLayer(g, id))
        {
            const auto type = dl::DisplayType(layer->as<int64_t>(scene::DisplayLayer::kDisplayType));
            if (type == (state == Id::Lock ? dl::DisplayType::Reference : dl::DisplayType::Template))
                return Value::Inherited;
        }
    return Value::Off;
}

uint32_t packed(scene::Graph& g, scene::NodeId id)
{
    uint32_t bits = 0;
    for (int i = 0; i < kCount; ++i)
        bits |= uint32_t(valueOf(g, id, Id(i))) << (2 * i);
    return bits;
}

void set(Id state, const std::vector<scene::NodeId>& ids, bool on)
{
    scene::Graph& g = scene::Graph::current();
    std::vector<scene::NodeId> change;
    for (scene::NodeId id : ids)
        if (const Value v = valueOf(g, id, state); v != Value::None && (v == Value::On) != on)
            change.push_back(id);
    if (change.empty())
        return;
    const json paths = pathsOf(change);
    switch (state)
    {
    case Id::Visibility: runUi(on ? "hide" : "show", {{"args", paths}}); return;
    case Id::Isolate: scene::isolation::showInActive(g, change, on); return;
    case Id::Smooth: runUi("smoothPreview", {{"args", paths}, {"level", on ? 2 : 0}}); return;
    case Id::Lock: runUi("objectDisplay", {{"args", paths}, {"lock", on ? "hierarchy" : "off"}}); return;
    default: runUi("objectDisplay", {{"args", paths}, {od::flagName(displayState(state)), on != def(state).checkedWhenOff}}); return;
    }
}

std::vector<int> slots(uint32_t bits)
{
    std::vector<int> out;
    for (int i = 0; i < kCount; ++i)
        if (shownAsIcon(Id(i)))
            out.push_back(unpack(bits, Id(i)) == Value::None ? -1 : i);
    for (int i = 0; i < kCount; ++i)
        if (!shownAsIcon(Id(i)) && unpack(bits, Id(i)) == Value::On)
            out.push_back(i);
    return out;
}

QString tooltip(scene::Graph& g, scene::NodeId id, Id state)
{
    const Value v = valueOf(g, id, state);
    if (v == Value::Inherited)
    {
        const scene::Node* from = inheritedFrom(g, id, state);
        const QString name = from ? QString::fromStdString(from->name()).toHtmlEscaped() : QString("a parent");
        const char* what = state == Id::Visibility ? "Hidden" : state == Id::Lock ? "Locked" : state == Id::Template ? "Template"
                           : state == Id::BoundingBox ? "Bounding Box" : state == Id::CastShadows ? "Casts No Shadows"
                           : state == Id::ReceiveShadows ? "Receives No Shadows" : state == Id::Timelapse ? "Always in Timelapse" : "Not Rendered";
        return QString("<b>%1</b><br>Set by %2. Change it there.").arg(what, name);
    }
    const bool on = v == Value::On;
    switch (state)
    {
    case Id::Visibility:
        if (on)
            return "<b>Hidden</b><br>Click to show.";
        if (const scene::isolation::Set* iso = scene::isolation::active(); iso && iso->active() && !iso->shows(id))
            return "<b>Left Out of Isolation</b><br>Visible, but the active view isolates other objects. Click Isolated above "
                   "the list to show everything, or click here to hide it.";
        return "<b>Visible</b><br>Click to hide.";
    case Id::Lock:
        if (!on)
            return "<b>Unlocked</b><br>Click to stop the viewport picking it and its children.";
        return od::Lock(g.node(id)->as<int64_t>(scene::Transform::kSelectLock)) == od::Lock::Object
                   ? "<b>Locked</b><br>The viewport doesn't pick this object. Its children aren't locked. Click to unlock."
                   : "<b>Locked</b><br>The viewport doesn't pick this object or its children. Click to unlock.";
    case Id::Template:
        return on ? "<b>Template</b><br>Grey wireframe the viewport doesn't pick. Click to draw it as usual."
                  : "<b>Template</b><br>Click to draw it and its children as a grey wireframe the viewport doesn't pick.";
    case Id::Isolate:
        return on ? "<b>Isolated</b><br>Click to hide it in the active view." : "<b>Isolate</b><br>Click to add it to what the active view isolates.";
    case Id::BoundingBox: return on ? "<b>Bounding Box</b><br>Click to draw the whole mesh." : "<b>Bounding Box</b><br>Click to draw only its box.";
    case Id::Smooth: return on ? "<b>Smooth Preview</b><br>Click to turn off." : "<b>Smooth Preview</b><br>Click to turn on.";
    case Id::CastShadows: return on ? "<b>Casts No Shadows</b><br>Click to cast them." : "<b>Cast Shadows</b><br>Click to turn off.";
    case Id::ReceiveShadows: return on ? "<b>Receives No Shadows</b><br>Click to receive them." : "<b>Receive Shadows</b><br>Click to turn off.";
    case Id::Timelapse:
        return on ? "<b>Always in Timelapse</b><br>Every frame shows it as it is now. Click to have it follow the recorded steps."
                  : "<b>Always in Timelapse</b><br>Click to show it in every frame as it is now, such as a backdrop.";
    default: return on ? "<b>Not Rendered</b><br>Click to include it in renders." : "<b>Renderable</b><br>Click to leave it out of renders.";
    }
}

void fillMenu(QMenu* menu, const std::vector<scene::NodeId>& targets)
{
    menu->addSection("Display");
    addStateItem(menu, Id::Visibility, targets);
    addStateItem(menu, Id::Lock, targets);
    scene::Graph& g = scene::Graph::current();
    const bool objectOnly = !targets.empty() && std::ranges::all_of(targets, [&](scene::NodeId id) {
        const scene::Node* n = g.node(id);
        return n && n->type().isA("transform") && od::Lock(n->as<int64_t>(scene::Transform::kSelectLock)) == od::Lock::Object;
    });
    if (std::ranges::any_of(targets, [&](scene::NodeId id) { return valueOf(g, id, Id::Lock) != Value::None; }))
    {
        const json paths = pathsOf(targets);
        QAction* a = menu->addAction("Lock Without Children", menu, [paths, objectOnly] {
            runUi("objectDisplay", {{"args", paths}, {"lock", objectOnly ? "off" : "object"}});
        });
        a->setCheckable(true);
        a->setChecked(objectOnly);
    }
    for (Id id : {Id::Template, Id::Isolate, Id::BoundingBox, Id::Smooth})
        addStateItem(menu, id, targets);
    QMenu* render = menu->addMenu(icon("camera"), "Rendering");
    render->setToolTipsVisible(true);
    for (Id id : {Id::CastShadows, Id::ReceiveShadows, Id::Renderable, Id::Timelapse})
        addStateItem(render, id, targets);
    render->menuAction()->setVisible(!render->isEmpty());
    if (!targets.empty())
        addLayerMenu(menu, targets);
}

std::vector<std::string> iconActions()
{
    std::vector<std::string> out;
    for (const Def& d : kDefs)
        out.push_back(std::string("outliner.icon.") + d.key);
    out.push_back("");
    out.push_back("outliner.showOffIcons");
    return out;
}

void registerActions()
{
    for (const Def& d : kDefs)
    {
        const Id id = d.id;
        actions::add({.id = std::string("outliner.icon.") + d.key, .label = d.label, .category = "Outliner Icons",
                      .run = [id] { PrefStore::get().set("general", prefKey(id), !shownAsIcon(id)); },
                      .doc = std::string("Shows the ") + d.label + " state as an icon on outliner rows. Off leaves it in the right-click menu.",
                      .python = "lila.prefs.set(\"general\", \"" + prefKey(id) + "\", " + (d.icon ? "False" : "True") + ")",
                      .checked = [id] { return shownAsIcon(id); },
                      .icon = d.iconOff});
    }
    actions::add({.id = "outliner.showOffIcons", .label = "Always Show Icons", .category = "Outliner Icons",
                  .run = [] { PrefStore::get().set("general", kShowOffPref, !showOffIcons()); },
                  .doc = "Shows every state icon on outliner rows while the state is off, not only under the cursor.",
                  .python = "lila.prefs.set(\"general\", \"/outliner/showOffIcons\", True)",
                  .checked = [] { return showOffIcons(); }});
}
} // namespace lila::ui::outlinerStates
