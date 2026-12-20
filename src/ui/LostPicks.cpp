#include "ui/LostPicks.h"

#include "ops/Command.h"
#include "scene/ExtrudeModifier.h"
#include "scene/Graph.h"
#include "ui/Actions.h"
#include "ui/AttributeEditor.h"
#include "ui/UiCommands.h"

#include <QHBoxLayout>
#include <QLabel>
#include <QPointer>
#include <QPushButton>
#include <QTimer>
#include <QVBoxLayout>

#include <memory>

namespace lila::ui
{
using scene::Graph;
using scene::NodeId;

PickStatus pickStatus(NodeId modifier)
{
    PickStatus s;
    s.row = new QHBoxLayout;
    s.text = new QLabel;
    s.text->setStyleSheet("color: #9a9a9a;");
    s.text->setWordWrap(true);
    s.clearLost = new QPushButton("Clear Lost");
    s.clearLost->setToolTip("Drop the picks that match nothing on the mesh. Changing a modifier below can bring them back, so keep them if you might.");
    QObject::connect(s.clearLost, &QPushButton::clicked, s.clearLost, [modifier] {
        if (scene::Node* n = Graph::current().node(modifier))
            runUi("clearLostPicks", {{"args", {n->path()}}});
    });
    s.clearLost->hide();
    s.row->addWidget(s.text, 1);
    s.row->addWidget(s.clearLost);
    return s;
}

void PickStatus::show(const QString& status, int lost, bool editing) const
{
    text->setText(status);
    clearLost->setVisible(lost > 0 && !editing);
}

namespace
{
/** What an extrude modifier extrudes, kept current by a graph listener. */
QWidget* extrudePanel(NodeId mod)
{
    auto* w = new QWidget;
    auto* v = new QVBoxLayout(w);
    v->setContentsMargins(8, 2, 4, 2);
    const PickStatus status = pickStatus(mod);
    v->addLayout(status.row);

    QPointer<QWidget> guard(w);
    auto refresh = [guard, status, mod] {
        if (!guard)
            return;
        Graph& g = Graph::current();
        const auto r = scene::extrudeModifier::resolve(g, mod);
        if (!r)
            return;
        QString text = scene::extrudeModifier::storedComponents(*g.node(mod))
                           ? QString("%1 %2").arg(r->ids.size()).arg(r->kind == scene::ComponentMode::Edge ? "edges" : "faces")
                           : QString("Whole mesh");
        if (r->lost > 0)
            text += QString(", %1 lost").arg(r->lost);
        status.show(text, r->lost, false);
    };
    refresh();
    // Deferred: listeners fire mid-edit, when the graph must not be evaluated.
    auto queued = std::make_shared<bool>(false);
    int listener = Graph::current().addListener([w, refresh, queued](scene::Change, NodeId) {
        if (*queued)
            return;
        *queued = true;
        QTimer::singleShot(0, w, [refresh, queued] {
            *queued = false;
            refresh();
        });
    });
    QObject::connect(w, &QObject::destroyed, [listener] { Graph::current().removeListener(listener); });
    return w;
}
} // namespace

void registerLostPicksUi()
{
    static bool done = false;
    if (done)
        return;
    done = true;
    actions::add({.id = "modifier.clearLostPicks",
                  .label = "Clear Lost Picks",
                  .category = "Modifiers",
                  .run = [] { runUi("clearLostPicks"); },
                  .doc = "Drop the hand-picked edges and faces the selected meshes' modifiers no longer find.",
                  .python = "clearLostPicks()"});
    attributeEditor::addSection("extrudeModifier", "Extrude Selection", [](NodeId id) { return extrudePanel(id); });
}
} // namespace lila::ui
