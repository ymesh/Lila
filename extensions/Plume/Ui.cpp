// Plume's UI: Create > Plume, and the Simulation section of a domain in the Attribute Editor.

#include "Plume.h"

#include <lila/Command.h>
#include <lila/Graph.h>
#include <lila/Log.h>
#include <lila/OptionBox.h>
#include <lila/UI.h>

#include <QHBoxLayout>
#include <QLabel>
#include <QTimer>
#include <QToolButton>
#include <QVBoxLayout>

using namespace lila;
using namespace lila::scene;
using namespace lila::ui;

namespace plume
{
namespace
{
void runFromMenu(const char* name, const json& call)
{
    try
    {
        ops::execute(name, call, CallSource::UI);
    }
    catch (const std::exception& e)
    {
        log::error("{}", e.what());
    }
}

QString statusText(NodeId id)
{
    const Node* n = Graph::current().node(id);
    if (!n)
        return {};
    if (Source(whole(*n, "source")) == Source::Files)
        return "Playing files";
    const Status s = status(Graph::current(), id);
    if (!s.error.empty())
        return QString::fromStdString(s.error);
    const Box b = domainBox(*n);
    QString t = QString("%1 x %2 x %3 voxels").arg(b.dims.x).arg(b.dims.y).arg(b.dims.z);
    if (!s.device.empty())
        t += QString("\n%1, %2 ms per step").arg(QString::fromStdString(s.device)).arg(s.msPerStep, 0, 'f', 1);
    if (!s.deviceNote.empty())
        t += " (" + QString::fromStdString(s.deviceNote) + ")";
    t += s.cachedTo >= s.cachedFrom
             ? QString("\nFrames %1 to %2, %3 MB").arg(s.cachedFrom).arg(s.cachedTo).arg(double(s.cacheBytes) / 1048576.0, 0, 'f', 0)
             : QString("\nNothing cached");
    return t;
}

QWidget* controlsFor(NodeId id)
{
    auto* w = new QWidget;
    auto* v = new QVBoxLayout(w);
    v->setContentsMargins(0, 0, 0, 0);
    v->setSpacing(4);
    auto* label = new QLabel(w);
    label->setWordWrap(true);
    label->setForegroundRole(QPalette::PlaceholderText);
    auto* row = new QHBoxLayout;
    row->setSpacing(4);
    auto button = [&](const char* text, const char* tip, const char* command) {
        auto* b = new QToolButton(w);
        b->setText(text);
        b->setToolTip(tip);
        b->setProperty("role", "push");
        b->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
        QObject::connect(b, &QToolButton::clicked, w, [id, command] {
            if (Graph::current().node(id))
                runFromMenu(command, {{"args", {Graph::current().path(id)}}});
        });
        row->addWidget(b);
    };
    button("Simulate", "Simulate to the current frame", "plumeSimulate");
    button("Bake", "Write a VDB sequence and play it from disk", "plumeBake");
    button("Clear Cache", "Simulate again from the start frame", "plumeClearCache");
    v->addWidget(label);
    v->addLayout(row);
    auto refresh = [label, id] { label->setText(statusText(id)); };
    refresh();
    auto* timer = new QTimer(w);
    QObject::connect(timer, &QTimer::timeout, w, refresh);
    timer->start(250);
    return w;
}
} // namespace

void registerUi(ext::Context& ctx)
{
    const std::vector<std::string> words = {"fluid", "gas", "pyro", "smoke", "fire", "explosion", "vfx", "flipbook", "vdb"};
    menus::addItem(ctx, {.id = "plume.menu", .menu = "Create", .kind = menus::Kind::Submenu, .label = "Plume"});
    auto item = [&ctx](const std::string& id) { menus::addItem(ctx, {.id = "menu." + id, .menu = "Create/Plume", .action = id}); };
    auto gap = [&ctx](const char* id) { menus::addItem(ctx, {.id = id, .menu = "Create/Plume", .kind = menus::Kind::Separator}); };
    for (const Preset& p : presets())
    {
        const std::string id = "plume.create." + p.id;
        actions::add(ctx, {.id = id, .label = p.label, .category = "Create", .run = [preset = p.id] { addEffect({{"preset", preset}}); },
                           .doc = p.doc, .python = "plumeCreate(preset='" + p.id + "')", .keywords = words});
        item(id);
    }
    actions::add(ctx, {.id = "plume.fromSelection", .label = "From Selected Meshes", .category = "Create", .run = [] { addEffect({{"fromSelection", true}}); },
                       .doc = "A Plume domain emitting from the selected meshes.", .python = "plumeCreate(fromSelection=True)", .icon = "flame", .keywords = words});
    item("plume.fromSelection");
    gap("plume.menu.sep1");
    struct Entry
    {
        const char *id, *label, *doc, *command;
    };
    for (const Entry& e : {Entry{"plume.addEmitter", "Add Emitter", "An emitter for the selected domain, shaped like the selected meshes if any.", "plumeAddEmitter"},
                           Entry{"plume.addCollider", "Add Collider", "A collider for the selected domain, shaped like the selected meshes if any.", "plumeAddCollider"},
                           Entry{"plume.addForce", "Add Force", "A force in the selected domain.", "plumeAddForce"},
                           Entry{nullptr, nullptr, nullptr, nullptr},
                           Entry{"plume.exportFlipbook", "Export Flipbook", "Sprite sheets of the selected domain.", "plumeExportFlipbook"},
                           Entry{"plume.exportVdb", "Export VDB Sequence", "The selected domain's frames as .vdb files.", "plumeExportVDB"},
                           Entry{"plume.send", "Send to Unreal", "The selected domain as an animated volume: a Heterogeneous Volume, or a ray-marched box with forward shading.", "unrealSendPlume"},
                           Entry{"plume.sendFlipbook", "Send Flipbook to Unreal", "The selected domain as a flipbook material.", "unrealSendPlumeFlipbook"}})
    {
        if (!e.id)
        {
            gap("plume.menu.sep2");
            continue;
        }
        actions::add(ctx, {.id = e.id, .label = e.label, .category = "Create", .doc = e.doc, .command = e.command, .keywords = words});
        item(e.id);
    }
    gap("plume.menu.sep3");
    item("window.plumeToolkit");
    attributeEditor::addSection(ctx, kDomainType, "Simulation", [](NodeId id) { return controlsFor(id); });
}
} // namespace plume
