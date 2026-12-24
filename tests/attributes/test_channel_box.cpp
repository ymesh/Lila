#include <doctest/doctest.h>

#include "ops/Command.h"
#include "scene/Graph.h"
#include "geo/Mesh.h"
#include "scene/MeshNodes.h"
#include "scene/Morphs.h"
#include "scene/Skin.h"
#include "ui/AttrView.h"
#include "ui/ChannelBox.h"

#include <QApplication>
#include <QDoubleSpinBox>
#include <QDrag>
#include <QDragEnterEvent>
#include <QKeyEvent>
#include <QLabel>
#include <QLayout>
#include <QLineEdit>
#include <QListWidget>
#include <QMenu>
#include <QScrollBar>
#include <QTableWidget>
#include <QToolButton>
#include <QWheelEvent>
#include <QWindow>
#include <private/qdnd_p.h>
#include <qpa/qwindowsysteminterface.h>

using namespace lila;
using namespace lila::scene;
namespace av = lila::ui::attrView;
using CB = lila::ui::ChannelBox;

namespace channelBoxTests
{
json cbCmd(const char* name, json call = json::object()) { return ops::execute(name, call); }
void cbSettle()
{
    for (int i = 0; i < 5; ++i)
        QApplication::processEvents();
}
QStringList names(QTableWidget* t)
{
    QStringList out;
    for (int r = 0; r < t->rowCount(); ++r)
        if (t->item(r, 0))
            out << t->item(r, 0)->text();
    return out;
}
int rowOf(QTableWidget* t, const QString& name)
{
    for (int r = 0; r < t->rowCount(); ++r)
        if (t->item(r, 0) && t->item(r, 0)->text() == name)
            return r;
    return -1;
}
void typeValue(QTableWidget* t, const QString& name, const QString& text)
{
    const int r = rowOf(t, name);
    REQUIRE(r >= 0);
    t->clearSelection();
    t->item(r, 1)->setText(text);
    cbSettle();
}

/** Reaches the drag manager's current drag: the offscreen platform runs no drags, and a drop reads its source from it. */
struct HeldDrag
{
    friend QPointer<QDrag> QDragManager::*heldDrag(HeldDrag);
};
template <QPointer<QDrag> QDragManager::*Member>
struct HeldDragAccess
{
    friend QPointer<QDrag> QDragManager::*heldDrag(HeldDrag) { return Member; }
};
template struct HeldDragAccess<&QDragManager::m_object>;
} // namespace channelBoxTests
using namespace channelBoxTests;

TEST_CASE("Channel Box: filter text and chips, state stripes, edits all selected, lead-only pref with Alt for all")
{
    cbCmd("newScene");
    cbCmd("spaceLocator", {{"name", "A"}});
    cbCmd("spaceLocator", {{"name", "B"}});
    cbCmd("spaceLocator", {{"name", "Src"}});
    cbCmd("setKeyframe", {{"args", {"B.tx"}}, {"time", 0.0}, {"value", 1.0}});
    cbCmd("connectAttr", {{"args", {"Src.tx", "B.ty"}}});
    cbCmd("setAttr", {{"args", {"B.tz"}}, {"lock", true}});
    cbCmd("addAttr", {{"args", {"B"}}, {"longName", "power"}, {"keyable", true}});
    cbCmd("select", {{"args", {"A", "B"}}});
    av::setNameMode(av::NameMode::Nice);
    av::setLead(kNoNode);
    av::setHintEnabled(true);
    av::setChannelBoxEditsAll(true);
    ui::ChannelBox box;
    box.resize(300, 700);
    box.show();
    cbSettle();
    auto* table = box.findChild<QTableWidget*>();
    REQUIRE(table);
    CHECK(rowOf(table, "Translate X") >= 0);
    CHECK(rowOf(table, "Power") >= 0);

    // Name mode cycles nice, long, short and back to nice.
    auto* mode = box.findChild<QToolButton*>("cbNameMode");
    for (const char* expect : {"translateX", "tx", "Translate X"})
    {
        mode->click();
        cbSettle();
        CHECK(rowOf(table, expect) >= 0);
    }
    CHECK(av::nameMode() == av::NameMode::Nice);

    // States: keyed, connected, locked.
    const NodeId b = Graph::current().find("B")->id();
    NodeId source = kNoNode;
    CHECK((CB::stateOf(Graph::current().plug("B.tx")) & CB::kKeyed));
    CHECK((CB::stateOf(Graph::current().plug("B.ty"), &source) & CB::kConnected));
    CHECK(source == Graph::current().find("Src")->id());
    CHECK((CB::stateOf(Graph::current().plug("B.tz")) & CB::kLocked));
    CHECK_FALSE(table->item(rowOf(table, "Translate X"), 0)->icon().isNull());
    CHECK(table->item(rowOf(table, "Translate Y"), 0)->toolTip().startsWith("Connected from Src"));
    const QString txTip = table->item(rowOf(table, "Translate X"), 0)->toolTip();
    CHECK(txTip.indexOf("Middle-click to reset") > txTip.indexOf("font-style:italic"));
    CHECK(txTip.indexOf("font-style:italic") > txTip.indexOf("tx"));
    CHECK(table->item(rowOf(table, "Rotate X"), 0)->icon().isNull());

    // Filter text, then chips: once for only, twice for all but.
    box.findChild<QLineEdit*>("cbFilter")->setText("rot");
    cbSettle();
    CHECK(names(table) == QStringList({"Rotate X", "Rotate Y", "Rotate Z"}));
    box.findChild<QLineEdit*>("cbFilter")->clear();
    auto* keyed = box.findChild<QToolButton*>("cbChip_Keyed");
    CHECK(keyed->text().isEmpty());
    CHECK_FALSE(keyed->icon().isNull());
    CHECK_FALSE(keyed->isChecked());
    // Chips wrap instead of setting the panel's width.
    QWidget* chipRow = keyed->parentWidget();
    CHECK(chipRow->minimumSizeHint().width() <= keyed->sizeHint().width() + 4);
    CHECK(chipRow->layout()->heightForWidth(keyed->sizeHint().width() * 3) > chipRow->layout()->heightForWidth(1000));
    keyed->click();
    cbSettle();
    CHECK(keyed->isChecked());
    CHECK(keyed->toolTip().contains("Showing only keyed"));
    CHECK(names(table) == QStringList({"Translate X"}));
    keyed->click();
    cbSettle();
    CHECK(keyed->isChecked());
    CHECK(keyed->toolTip().contains("Hiding keyed"));
    auto* trs = box.findChild<QToolButton*>("cbChip_TRS");
    trs->click();
    trs->click();
    CHECK_FALSE(trs->icon().isNull());
    trs->click();
    CHECK(rowOf(table, "Translate X") < 0);
    CHECK(rowOf(table, "Translate Y") >= 0);
    keyed->click();
    box.findChild<QToolButton*>("cbChip_User")->click();
    cbSettle();
    CHECK(names(table) == QStringList({"Power"}));
    box.findChild<QToolButton*>("cbChip_User")->click();
    box.findChild<QToolButton*>("cbChip_User")->click();
    cbSettle();
    CHECK(rowOf(table, "Translate X") >= 0);

    // Every selected holder by default, as in Maya.
    typeValue(table, "Rotate Y", "20");
    CHECK(cbCmd("getAttr", {{"args", {"A.ry"}}}).get<double>() == doctest::Approx(20.0));
    CHECK(cbCmd("getAttr", {{"args", {"B.ry"}}}).get<double>() == doctest::Approx(20.0));
    CHECK(box.findChild<QWidget*>("cbHint")->isHidden());

    // Lead only with the pref off, with the hint; Alt edits every holder.
    av::setChannelBoxEditsAll(false);
    typeValue(table, "Rotate X", "30");
    CHECK(cbCmd("getAttr", {{"args", {"B.rx"}}}).get<double>() == doctest::Approx(30.0));
    CHECK(cbCmd("getAttr", {{"args", {"A.rx"}}}).get<double>() == doctest::Approx(0.0));
    CHECK_FALSE(box.findChild<QWidget*>("cbHint")->isHidden());
    CHECK(box.findChild<QLabel*>("cbHintText")->text() == "Changed B only. Hold Alt to change all 2.");
    av::setMultiEditForced(true);
    typeValue(table, "Rotate X", "45");
    av::setMultiEditForced(false);
    CHECK(cbCmd("getAttr", {{"args", {"A.rx"}}}).get<double>() == doctest::Approx(45.0));
    CHECK(cbCmd("getAttr", {{"args", {"B.rx"}}}).get<double>() == doctest::Approx(45.0));
    av::setChannelBoxEditsAll(true);

    // The object strip: selection order, click for the lead.
    auto* strip = box.findChild<QListWidget*>("cbObjects");
    REQUIRE(strip->count() == 2);
    CHECK(strip->item(0)->text() == "A");
    CHECK(strip->item(1)->font().bold());
    Q_EMIT strip->itemClicked(strip->item(0));
    cbSettle();
    CHECK(av::lead() == Graph::current().find("A")->id());
    CHECK(box.findChild<QLineEdit*>()->text() == "A");
    av::setLead(b);

    // The shared name mode relabels.
    av::setNameMode(av::NameMode::Long);
    cbSettle();
    CHECK(rowOf(table, "translateX") >= 0);
    av::setNameMode(av::NameMode::Nice);
    cbSettle();
    av::setLead(kNoNode);
}

TEST_CASE("Channel Box object strip: reorders by double-click, menu and a drag the wheel scrolls")
{
    cbCmd("newScene");
    json all = json::array();
    for (int i = 0; i < 60; ++i)
    {
        const std::string name = "Stud_" + std::to_string(i);
        cbCmd("group", {{"empty", true}, {"name", name}});
        all.push_back(name);
    }
    cbCmd("select", {{"args", all}});
    CB box;
    box.resize(420, 700);
    box.show();
    cbSettle();
    auto* strip = box.findChild<QListWidget*>("cbObjects");
    REQUIRE(strip->count() == 60);
    auto selected = [](size_t i) { return Graph::current().node(Graph::current().selection()[i])->name(); };
    QScrollBar* bar = strip->verticalScrollBar();
    CHECK(bar->value() > 0);

    Q_EMIT strip->itemDoubleClicked(strip->item(59));
    cbSettle();
    CHECK(selected(0) == "Stud_59");
    CHECK(selected(1) == "Stud_0");
    CHECK(bar->value() == 0);

    auto pick = [&](int row, const char* text) {
        strip->scrollToItem(strip->item(row));
        Q_EMIT strip->customContextMenuRequested(strip->visualItemRect(strip->item(row)).center());
        auto* menu = box.findChild<QMenu*>("cbObjectsMenu");
        REQUIRE(menu);
        for (QAction* a : menu->actions())
            if (a->text() == text)
                a->trigger();
        delete menu;
        cbSettle();
    };
    pick(0, "Move to Last");
    CHECK(selected(59) == "Stud_59");
    CHECK(selected(0) == "Stud_0");
    pick(30, "Move to First");
    CHECK(selected(0) == "Stud_30");

    // A refresh leaves the strip where the user scrolled it.
    bar->setValue(bar->maximum());
    const int scrolled = bar->value();
    cbCmd("setAttr", {{"args", {"Stud_3.tx", 2.0}}});
    cbSettle();
    CHECK(bar->value() == scrolled);

    // Drag the last name, wheel to the top, and drop on the left half of the first name.
    const std::string dragged = selected(59);
    const QPoint from = strip->visualItemRect(strip->item(59)).center();
    strip->setCurrentItem(strip->item(59));
    auto* drag = new QDrag(strip);
    drag->setMimeData(strip->model()->mimeData({strip->model()->index(59, 0)}));
    QDragManager::self()->*heldDrag(HeldDrag()) = drag;
    QDragEnterEvent enter(from, Qt::MoveAction, drag->mimeData(), Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(strip->viewport(), &enter);
    QDragMoveEvent move(from, Qt::MoveAction, drag->mimeData(), Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(strip->viewport(), &move);
    bar->setValue(0);
    const QRect first = strip->visualItemRect(strip->item(0));
    const QPoint to(first.left() + first.width() / 4, first.center().y());
    bar->setValue(bar->maximum());
    for (int i = 0; i < 60; ++i)
    {
        QWheelEvent wheel(QPointF(to), strip->viewport()->mapToGlobal(QPointF(to)), {}, {0, 120}, Qt::LeftButton, Qt::NoModifier, Qt::NoScrollPhase, false);
        QApplication::sendEvent(strip->viewport(), &wheel);
    }
    CHECK(bar->value() == 0);
    QDropEvent drop(QPointF(to), Qt::MoveAction, drag->mimeData(), Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(strip->viewport(), &drop);
    QDragManager::self()->*heldDrag(HeldDrag()) = nullptr;
    delete drag;
    cbSettle();
    CHECK(selected(0) == dragged);
    CHECK(Graph::current().selection().size() == 60);
}

TEST_CASE("Channel Box settings: scrub speed presets set the speed and show which one is current")
{
    av::setScrubSpeed(1.0);
    ui::ChannelBox box;
    box.show();
    cbSettle();
    box.findChild<QToolButton*>("cbSettings")->click();
    cbSettle();
    auto* fast = box.findChild<QToolButton*>("cbScrubPreset_Fast");
    auto* normal = box.findChild<QToolButton*>("cbScrubPreset_Normal");
    REQUIRE(fast);
    REQUIRE(normal);
    CHECK(normal->isChecked());
    fast->click();
    CHECK(av::scrubSpeed() == doctest::Approx(4.0));
    CHECK(fast->isChecked());
    CHECK_FALSE(normal->isChecked());
    box.findChild<QDoubleSpinBox*>("cbScrubSpeed")->setValue(2.5);
    CHECK_FALSE(fast->isChecked());
    av::setScrubSpeed(1.0);
}

TEST_CASE("Channel Box states: mute, breakdown, driven key; highlighted channels for the Graph Editor")
{
    cbCmd("newScene");
    cbCmd("spaceLocator", {{"name", "M"}});
    cbCmd("spaceLocator", {{"name", "D"}});
    cbCmd("setKeyframe", {{"args", {"M.tx"}}, {"time", 0.0}, {"value", 1.0}, {"breakdown", true}});
    CHECK((CB::stateOf(Graph::current().plug("M.tx")) & CB::kBreakdown));
    cbCmd("mute", {{"args", {"M.tx"}}});
    CHECK((CB::stateOf(Graph::current().plug("M.tx")) & CB::kMuted));
    cbCmd("driveChannel", {{"args", {"M.ty"}}, {"driver", "D.tx"}, {"keys", json::array({json::array({0.0, 0.0}), json::array({1.0, 2.0})})}});
    CHECK((CB::stateOf(Graph::current().plug("M.ty")) & CB::kDrivenKey));

    cbCmd("select", {{"args", {"M"}}});
    ui::ChannelBox box;
    box.show();
    cbSettle();
    auto* table = box.findChild<QTableWidget*>();
    table->selectRow(rowOf(table, "Translate X"));
    cbSettle();
    REQUIRE(av::highlightedChannels().size() == 1);
    CHECK(av::highlightedChannels()[0] == Graph::current().plug("M.tx"));
}

TEST_CASE("Channel Box: a morph heading renames in place; weights scrub within the slider range and type past it")
{
    cbCmd("newScene");
    cbCmd("polyCube", {{"name", "base"}});
    cbCmd("polyCube", {{"name", "smile"}});
    const std::string morph = cbCmd("morph", {{"args", {"smile", "base"}}}).get<std::string>();
    const NodeId id = Graph::current().find(morph)->id();
    cbCmd("select", {{"args", {"base"}}});
    av::setLead(kNoNode);
    av::setScrubSpeed(1.0);
    ui::ChannelBox box;
    box.resize(300, 900);
    box.show();
    cbSettle();
    auto* table = box.findChild<QTableWidget*>();
    QWidget* view = table->viewport();

    // Through the window system, so the scrub sees the button held.
    QWindow* window = box.windowHandle();
    REQUIRE(window);
    auto mouse = [&](QEvent::Type type, QPoint inView, Qt::MouseButtons state, Qt::MouseButton button) {
        const QPoint p = view->mapTo(&box, inView);
        QWindowSystemInterface::handleMouseEvent<QWindowSystemInterface::SynchronousDelivery>(window, QPointF(p), QPointF(window->mapToGlobal(p)),
                                                                                               state, button, type);
    };
    const int head = rowOf(table, QString::fromStdString(Graph::current().node(id)->name()));
    REQUIRE(head >= 0);
    const QPoint at = table->visualItemRect(table->item(head, 0)).center();
    QMouseEvent twice(QEvent::MouseButtonDblClick, QPointF(at), QPointF(view->mapToGlobal(at)), Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(view, &twice);
    auto* edit = view->findChild<QLineEdit*>();
    REQUIRE(edit);
    edit->setText("faceShapes");
    QKeyEvent enter(QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier, "\r");
    QApplication::sendEvent(edit, &enter);
    cbSettle();
    CHECK(Graph::current().node(id)->name() == "faceShapes");
    CHECK(rowOf(table, "faceShapes") == head);
    CHECK_FALSE((table->item(head, 0)->flags() & Qt::ItemIsEditable));

    const NodeId target = morphs::targetNodes(Graph::current(), id).at(0);
    auto weight = [&] { return Graph::current().node(target)->as<double>(morphs::kWeight); };
    auto drag = [&](int dx) {
        const QPoint from = table->visualItemRect(table->item(rowOf(table, "smile"), 1)).center();
        mouse(QEvent::MouseButtonPress, from, Qt::MiddleButton, Qt::MiddleButton);
        for (int i = 1; i <= 10; ++i)
            mouse(QEvent::MouseMove, from + QPoint(dx * i / 10, 0), Qt::MiddleButton, Qt::NoButton);
        mouse(QEvent::MouseButtonRelease, from + QPoint(dx, 0), Qt::NoButton, Qt::MiddleButton);
        cbSettle();
    };
    drag(80);
    CHECK(weight() == doctest::Approx(1.0));
    drag(-80);
    CHECK(weight() == doctest::Approx(0.0));
    typeValue(table, "smile", "1.5");
    CHECK(weight() == doctest::Approx(1.5));
    drag(80);
    CHECK(weight() == doctest::Approx(1.5));
    Graph::current().setValue({target, morphs::kSliderMin, -1}, -1.0);
    drag(-80);
    CHECK(weight() == doctest::Approx(-1.0));
}

TEST_CASE("Channel Box: a joint lists the skinClusters it is bound to, and which it has no weight in")
{
    cbCmd("newScene");
    cbCmd("polyCube", {{"name", "body"}});
    cbCmd("select", {{"clear", true}});
    const std::string used = cbCmd("joint", {{"name", "used"}}).get<std::string>();
    cbCmd("select", {{"clear", true}});
    const std::string spare = cbCmd("joint", {{"name", "spare"}}).get<std::string>();
    cbCmd("select", {{"clear", true}});
    const std::string loose = cbCmd("joint", {{"name", "loose"}}).get<std::string>();
    cbCmd("skinCluster", {{"args", {used, "body"}}});
    Graph& g = Graph::current();
    const NodeId skin = skin::find(g, g.find("body")->id());
    REQUIRE(skin != kNoNode);
    skin::addInfluence(g, skin, g.find(spare)->id());
    const QString name = QString::fromStdString(g.node(skin)->name());

    av::setLead(kNoNode);
    ui::ChannelBox box;
    box.resize(300, 900);
    box.show();
    auto* table = box.findChild<QTableWidget*>();
    auto detail = [&](const std::string& joint) {
        cbCmd("select", {{"args", {joint}}});
        cbSettle();
        const int r = rowOf(table, name);
        return r < 0 ? QString("none") : table->item(r, 1)->text();
    };
    CHECK(detail(used) == "body");
    CHECK(detail(spare) == "No weights");
    CHECK(detail(loose) == "none");
}

TEST_CASE("Channel Box: a deformer's handle and a lattice list the deformers they control")
{
    cbCmd("newScene");
    cbCmd("polyCube", {{"name", "hat"}});
    cbCmd("polyCube", {{"name", "head"}});
    const json bend = cbCmd("nonlinear", {{"args", {"hat", "head"}}, {"type", "bend"}});
    av::setLead(kNoNode);
    ui::ChannelBox box;
    box.resize(300, 900);
    box.show();
    auto* table = box.findChild<QTableWidget*>();
    cbSettle();
    Graph& g = Graph::current();
    const int head = rowOf(table, QString::fromStdString(bend[1].get<std::string>()));
    REQUIRE(head >= 0);
    CHECK(table->item(head, 1)->text() == "2 meshes");
    typeValue(table, "Angle", "25");
    for (int i : {1, 2})
    {
        const Node* d = g.find(bend[size_t(i)].get<std::string>());
        CHECK(d->as<double>(d->type().attrIndex("angle")) == doctest::Approx(25.0));
    }

    const json lat = cbCmd("lattice", {{"args", {"hat"}}});
    cbSettle();
    CHECK(table->item(rowOf(table, "Divisions X"), 1)->text() == "1");
    typeValue(table, "Divisions X", "3");
    CHECK(g.find(lat[0].get<std::string>())->as<MeshPtr>(MeshNode::kOutMesh)->numPoints() == 16);
    const int ffd = rowOf(table, QString::fromStdString(lat[1].get<std::string>()));
    REQUIRE(ffd >= 0);
    CHECK(table->item(ffd, 1)->text() == "hat");
    CHECK(rowOf(table, "Interpolation") > ffd);
}

TEST_CASE("Channel Box: an input's channel edits the matching input of every selected object")
{
    cbCmd("newScene");
    Graph& g = Graph::current();
    const std::string root = cbCmd("joint", {{"name", "root"}}).get<std::string>();
    std::vector<NodeId> skins;
    for (const char* name : {"a", "b", "c"})
    {
        cbCmd("polyCube", {{"name", name}});
        cbCmd("skinCluster", {{"args", {root, name}}});
        skins.push_back(skin::find(g, g.find(name)->id()));
        REQUIRE(skins.back() != kNoNode);
    }
    cbCmd("polyCube", {{"name", "unskinned"}});
    av::setLead(kNoNode);
    av::setChannelBoxEditsAll(true);
    ui::ChannelBox box;
    box.resize(300, 900);
    box.show();
    auto* table = box.findChild<QTableWidget*>();
    auto method = [&](int i) { return cbCmd("getAttr", {{"args", {g.node(skins[size_t(i)])->path() + ".skinningMethod"}}}); };
    const json linear = method(0);

    cbCmd("select", {{"args", {"c", "unskinned", "b", "a"}}});
    cbSettle();
    typeValue(table, "Skinning Method", "1");
    CHECK(method(0) != linear);
    CHECK(method(1) == method(0));
    CHECK(method(2) == method(0));
    cbCmd("undo");
    for (int i = 0; i < 3; ++i)
        CHECK(method(i) == linear);

    av::setChannelBoxEditsAll(false);
    typeValue(table, "Skinning Method", "1");
    CHECK(method(0) != linear);
    CHECK(method(1) == linear);
    av::setMultiEditForced(true);
    typeValue(table, "Skinning Method", "1");
    av::setMultiEditForced(false);
    CHECK(method(1) != linear);
    CHECK(method(2) != linear);
    av::setChannelBoxEditsAll(true);
}
