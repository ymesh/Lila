#include <doctest/doctest.h>

#include "TestUtil.h"

#include "ops/Command.h"
#include "core/MainQueue.h"
#include "scene/Isolation.h"
#include "scene/Node.h"
#include "scene/SceneCommands.h"
#include "scene/StandIns.h"
#include "ui/Actions.h"
#include "ui/Outliner.h"
#include "ui/OutlinerStates.h"
#include "core/PrefStore.h"
#include "scene/ObjectDisplay.h"
#include "ui/Theme.h"

#include <QAction>
#include <QApplication>
#include <QDrag>
#include <QDragEnterEvent>
#include <QKeyEvent>
#include <QLineEdit>
#include <QMenu>
#include <QMimeData>
#include <QMouseEvent>
#include <QScrollBar>

using namespace lila;
using json = nlohmann::json;
using namespace dockstest;

namespace
{
QTreeWidgetItem* outlinerRow(ui::Outliner& o, const char* name)
{
    auto found = o.findItems(name, Qt::MatchExactly | Qt::MatchRecursive);
    return found.isEmpty() ? nullptr : found.front();
}

QString style(QTreeWidgetItem* item) { return item->data(0, Qt::UserRole + 2).toString(); }
} // namespace

TEST_CASE("outliner rows: icons, hidden dimming, reveal and kept collapse state")
{
    mainq::init();
    ops::registerBuiltins();
    scene::types::registerBuiltins();
    scene::registerCommands();

    run("newScene");
    run("group", {{"empty", true}, {"name", "grp"}});
    run("spaceLocator", {{"name", "loc"}});
    run("parent", {{"args", {"loc", "grp"}}});

    ui::Outliner o;
    QApplication::processEvents();
    // Rows are styled once they can be seen.
    o.expandEverything();
    QApplication::processEvents();
    REQUIRE(ui::actions::find("outliner.revealSelected"));
    QTreeWidgetItem* loc = outlinerRow(o, "loc");
    REQUIRE(loc);
    CHECK(style(loc) == "crosshair");
    CHECK(style(outlinerRow(o, "grp")) == "box-multiple");

    run("toggleVisibility", {{"args", {"grp"}}});
    QApplication::processEvents();
    loc = outlinerRow(o, "loc");
    CHECK(style(loc) == "crosshair/h");
    CHECK(loc->foreground(0).color() == ui::themeShade(100));
    run("undo");
    QApplication::processEvents();
    CHECK(style(outlinerRow(o, "loc")) == "crosshair");

    o.collapseEverything();
    CHECK_FALSE(outlinerRow(o, "grp")->isExpanded());
    run("spaceLocator", {{"name", "other"}});
    QApplication::processEvents();
    CHECK_FALSE(outlinerRow(o, "grp")->isExpanded());

    run("select", {{"args", {"loc"}}});
    QApplication::processEvents();
    o.revealSelected();
    CHECK(outlinerRow(o, "grp")->isExpanded());
    CHECK(outlinerRow(o, "loc")->isSelected());
    // The selection's ancestor chain is shaded, the selected row and unrelated rows are not.
    CHECK(outlinerRow(o, "grp")->data(0, Qt::BackgroundRole).isValid());
    CHECK_FALSE(outlinerRow(o, "loc")->data(0, Qt::BackgroundRole).isValid());
    CHECK_FALSE(outlinerRow(o, "other")->data(0, Qt::BackgroundRole).isValid());
    run("select", {{"args", {"other"}}});
    QApplication::processEvents();
    CHECK_FALSE(outlinerRow(o, "grp")->data(0, Qt::BackgroundRole).isValid());
}

TEST_CASE("outliner lists object sets after the hierarchy, members under them, click selects the members")
{
    run("newScene");
    run("spaceLocator", {{"name", "a"}});
    run("spaceLocator", {{"name", "b"}});
    run("createSet", {{"args", {"a"}}, {"name", "Props"}});

    ui::Outliner o;
    QApplication::processEvents();
    REQUIRE(o.topLevelItemCount() == 3);
    QTreeWidgetItem* set = o.topLevelItem(2);
    CHECK(set->text(0) == "Props");
    CHECK_FALSE(set->isExpanded());
    REQUIRE(set->childCount() == 1);
    CHECK(set->child(0)->text(0) == "a");

    run("addToSet", {{"args", {"Props", "b"}}});
    QApplication::processEvents();
    set = outlinerRow(o, "Props");
    REQUIRE(set);
    CHECK(set->childCount() == 2);

    run("select", {{"clear", true}});
    Q_EMIT o.itemClicked(set, 0);
    QApplication::processEvents();
    CHECK(run("ls", {{"selection", true}}) == json({"a", "b"}));
    CHECK_FALSE(set->isSelected());
}

TEST_CASE("outliner: selection changes inside a command show once the command finishes")
{
    run("newScene");
    run("spaceLocator", {{"name", "a"}});
    run("spaceLocator", {{"name", "b"}});
    ui::Outliner o;
    QApplication::processEvents();
    static ui::Outliner* probe = nullptr;
    static bool shownInside = true;
    probe = &o;
    if (!ops::find("outlinerSelectProbe"))
        ops::registerCommand({.name = "outlinerSelectProbe",
                              .doc = "Probe.",
                              .undoable = false,
                              .run = [](const Args&) -> json {
                                  scene::Graph& g = scene::Graph::current();
                                  for (int i = 0; i < 50; ++i)
                                      g.select({g.find(i % 2 ? "a" : "b")->id()});
                                  shownInside = outlinerRow(*probe, "a")->isSelected();
                                  return nullptr;
                              }});
    run("select", {{"clear", true}});
    run("outlinerSelectProbe");
    CHECK_FALSE(shownInside);
    CHECK(outlinerRow(o, "a")->isSelected());
    CHECK_FALSE(outlinerRow(o, "b")->isSelected());
    // Outside a command it follows at once.
    scene::Graph::current().select({scene::Graph::current().find("b")->id()});
    CHECK(outlinerRow(o, "b")->isSelected());
}

namespace
{
namespace states = ui::outlinerStates;
namespace od = scene::objectDisplay;

/** The centre of a row's slot-th icon from the right, as the delegate lays them out. */
QPoint iconAt(ui::Outliner& o, const char* name, int slot)
{
    const QRect r = o.visualItemRect(outlinerRow(o, name));
    return QPoint(r.right() - 14 - slot * 20, r.center().y());
}

void mouse(ui::Outliner& o, QEvent::Type type, const QPoint& at)
{
    const Qt::MouseButton button = type == QEvent::MouseMove ? Qt::NoButton : Qt::LeftButton;
    QMouseEvent e(type, at, o.viewport()->mapToGlobal(at), button, type == QEvent::MouseButtonRelease ? Qt::NoButton : Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(o.viewport(), &e);
}

bool locked(const char* name)
{
    scene::Graph& g = scene::Graph::current();
    return od::self(g, g.find(name)->id(), od::State::Lock);
}
} // namespace

TEST_CASE("outliner state icons: a click flips one state, on the whole selection when the row is selected")
{
    run("newScene");
    for (const char* n : {"a", "b", "c"})
        run("spaceLocator", {{"name", n}});
    run("select", {{"clear", true}});
    ui::Outliner o;
    o.resize(300, 200);
    o.show();
    QApplication::processEvents();

    mouse(o, QEvent::MouseButtonPress, iconAt(o, "a", 1));
    mouse(o, QEvent::MouseButtonRelease, iconAt(o, "a", 1));
    CHECK(locked("a"));
    CHECK_FALSE(locked("b"));
    CHECK(run("ls", {{"selection", true}}).empty());
    QApplication::processEvents();
    CHECK(style(outlinerRow(o, "a")) == "crosshair/lock");

    run("select", {{"args", {"b", "c"}}});
    QApplication::processEvents();
    mouse(o, QEvent::MouseButtonPress, iconAt(o, "b", 0));
    mouse(o, QEvent::MouseButtonRelease, iconAt(o, "b", 0));
    QApplication::processEvents();
    CHECK(style(outlinerRow(o, "b")) == "crosshair/h/o");
    CHECK(style(outlinerRow(o, "c")) == "crosshair/h/o");
    run("undo");
    QApplication::processEvents();
    CHECK(style(outlinerRow(o, "c")) == "crosshair");
}

TEST_CASE("outliner notes: a note draws beside the name and shows in the tooltip")
{
    run("newScene");
    run("spaceLocator", {{"name", "a"}});
    run("select", {{"clear", true}});
    ui::Outliner o;
    o.resize(300, 200);
    o.show();
    QApplication::processEvents();
    const auto rowImage = [&] { return o.viewport()->grab(o.visualItemRect(outlinerRow(o, "a"))).toImage(); };

    run("note", {{"args", {"a"}}, {"text", "weapon"}});
    QApplication::processEvents();
    CHECK(outlinerRow(o, "a")->toolTip(0).contains("weapon"));
    const QImage noted = rowImage();
    if (const QByteArray dir = qgetenv("LILA_TEST_SHOTS"); !dir.isEmpty())
        noted.save(QString::fromLocal8Bit(dir) + "/note.png");

    run("note", {{"args", {"a"}}, {"text", ""}});
    QApplication::processEvents();
    CHECK_FALSE(outlinerRow(o, "a")->toolTip(0).contains("weapon"));
    CHECK(rowImage() != noted);
}

TEST_CASE("outliner state icons: Always Show Icons draws off icons on rows the cursor isn't over")
{
    run("newScene");
    run("spaceLocator", {{"name", "a"}});
    run("select", {{"clear", true}});
    ui::Outliner o;
    o.resize(300, 200);
    o.show();
    QApplication::processEvents();

    const auto lockIcon = [&] {
        const QPoint at = iconAt(o, "a", 1);
        const QImage img = o.viewport()->grab(QRect(at - QPoint(8, 8), QSize(16, 16))).toImage();
        int lit = 0;
        for (int y = 0; y < img.height(); ++y)
            for (int x = 0; x < img.width(); ++x)
                lit += std::abs(qGray(img.pixel(x, y)) - qGray(img.pixel(0, 0))) > 40;
        return lit;
    };
    CHECK_FALSE(states::showOffIcons());
    CHECK(lockIcon() == 0);
    ui::actions::find("outliner.showOffIcons")->run();
    QApplication::processEvents();
    CHECK(states::showOffIcons());
    CHECK(lockIcon() > 0);
    PrefStore::get().set("general", "/outliner/showOffIcons", false);
}

TEST_CASE("outliner state icons: a drag gives every row it crosses the same value in one undo step")
{
    run("newScene");
    for (const char* n : {"a", "b", "c"})
        run("spaceLocator", {{"name", n}});
    run("objectDisplay", {{"args", {"b"}}, {"lock", "hierarchy"}});
    run("select", {{"clear", true}});
    ui::Outliner o;
    o.resize(300, 200);
    o.show();
    QApplication::processEvents();

    mouse(o, QEvent::MouseButtonPress, iconAt(o, "a", 1));
    mouse(o, QEvent::MouseMove, iconAt(o, "b", 1));
    mouse(o, QEvent::MouseMove, iconAt(o, "c", 1));
    mouse(o, QEvent::MouseButtonRelease, iconAt(o, "c", 1));
    CHECK(locked("a"));
    CHECK(locked("b"));
    CHECK(locked("c"));
    run("undo");
    CHECK_FALSE(locked("a"));
    CHECK(locked("b"));
    CHECK_FALSE(locked("c"));
}

TEST_CASE("outliner states: a menu-only state shows its icon on rows where it is on, and a parent's reads inherited")
{
    run("newScene");
    run("group", {{"empty", true}, {"name", "grp"}});
    run("spaceLocator", {{"name", "loc"}});
    run("parent", {{"args", {"loc", "grp"}}});
    run("objectDisplay", {{"args", {"grp"}}, {"lock", "hierarchy"}, {"castsShadows", false}});
    scene::Graph& g = scene::Graph::current();
    const scene::NodeId grp = g.find("grp")->id(), loc = g.find("loc")->id();
    CHECK(states::valueOf(g, grp, states::Id::Lock) == states::Value::On);
    CHECK(states::valueOf(g, loc, states::Id::Lock) == states::Value::Inherited);
    CHECK(states::tooltip(g, loc, states::Id::Lock).contains("grp"));
    CHECK(states::valueOf(g, loc, states::Id::Smooth) == states::Value::None);

    const auto has = [&](scene::NodeId id, states::Id s) { return std::ranges::count(states::slots(states::packed(g, id)), int(s)) == 1; };
    CHECK(has(grp, states::Id::CastShadows));
    CHECK_FALSE(has(loc, states::Id::CastShadows));
    PrefStore::get().set("general", states::prefKey(states::Id::Lock), false);
    CHECK(has(grp, states::Id::Lock));
    CHECK_FALSE(has(loc, states::Id::Lock));
    PrefStore::get().set("general", states::prefKey(states::Id::Lock), true);
    CHECK(has(loc, states::Id::Lock));

    // Layers give theirs too.
    run("objectDisplay", {{"args", {"grp"}}, {"lock", "off"}});
    const json layer = run("createDisplayLayer", {{"args", {"grp"}}});
    run("displayLayer", {{"args", {layer}}, {"displayType", "reference"}});
    CHECK(states::valueOf(g, loc, states::Id::Lock) == states::Value::Inherited);
    CHECK(states::tooltip(g, loc, states::Id::Lock).contains(QString::fromStdString(layer.get<std::string>())));

    QMenu menu;
    states::fillMenu(&menu, {loc});
    QStringList labels;
    for (const QAction* a : menu.actions())
        if (a->isVisible())
            labels << a->text();
    for (const char* want : {"Visible", "Locked", "Lock Without Children", "Template", "Isolated", "Bounding Box", "Rendering", "Display Layer"})
        CHECK_MESSAGE(labels.contains(want), want);
    CHECK_FALSE(labels.contains("Smooth Preview"));
}

TEST_CASE("outliner: a row dragged into a second outliner is parented there")
{
    mainq::init();
    ops::registerBuiltins();
    scene::types::registerBuiltins();
    scene::registerCommands();

    run("newScene");
    run("group", {{"empty", true}, {"name", "grp"}});
    run("spaceLocator", {{"name", "inside"}});
    run("parent", {{"args", {"inside", "grp"}}});
    run("spaceLocator", {{"name", "loc"}});
    run("spaceLocator", {{"name", "filler0"}});

    ui::Outliner from, to;
    for (ui::Outliner* o : {&from, &to})
    {
        o->resize(300, 300);
        o->show();
    }
    QApplication::processEvents();
    REQUIRE(outlinerRow(from, "loc"));
    REQUIRE(outlinerRow(to, "grp"));
    from.collapseEverything();
    to.collapseEverything();

    const QPoint press = from.visualItemRect(outlinerRow(from, "loc")).center();
    const QPoint drop = to.visualItemRect(outlinerRow(to, "grp")).center();
    std::unique_ptr<QMimeData> mime(from.model()->mimeData({from.model()->index(0, 0)}));

    // Nothing is being moved yet, so a foreign drag is turned away.
    QDragEnterEvent foreign(drop, Qt::MoveAction, mime.get(), Qt::MiddleButton, Qt::NoModifier);
    QApplication::sendEvent(to.viewport(), &foreign);
    CHECK_FALSE(foreign.isAccepted());

    QMouseEvent down(QEvent::MouseButtonPress, QPointF(press), from.viewport()->mapToGlobal(QPointF(press)), Qt::MiddleButton, Qt::MiddleButton, Qt::NoModifier);
    QApplication::sendEvent(from.viewport(), &down);
    QDragEnterEvent enter(drop, Qt::MoveAction, mime.get(), Qt::MiddleButton, Qt::NoModifier);
    QApplication::sendEvent(to.viewport(), &enter);
    CHECK(enter.isAccepted());
    QDragMoveEvent move(drop, Qt::MoveAction, mime.get(), Qt::MiddleButton, Qt::NoModifier);
    QApplication::sendEvent(to.viewport(), &move);
    CHECK(move.isAccepted());
    QDropEvent dropped(QPointF(drop), Qt::MoveAction, mime.get(), Qt::MiddleButton, Qt::NoModifier);
    QApplication::sendEvent(to.viewport(), &dropped);
    QMouseEvent up(QEvent::MouseButtonRelease, QPointF(press), from.viewport()->mapToGlobal(QPointF(press)), Qt::MiddleButton, Qt::NoButton, Qt::NoModifier);
    QApplication::sendEvent(from.viewport(), &up);
    QApplication::processEvents();

    for (ui::Outliner* o : {&from, &to})
    {
        QTreeWidgetItem* loc = outlinerRow(*o, "loc");
        REQUIRE(loc);
        REQUIRE(loc->parent());
        CHECK(loc->parent()->text(0) == "grp");
        CHECK_FALSE(loc->parent()->isExpanded());
    }

    // Parenting any other way still opens the new parent.
    run("parent", {{"args", {"filler0", "grp"}}});
    QApplication::processEvents();
    CHECK(outlinerRow(to, "grp")->isExpanded());
}

TEST_CASE("outliner: the wheel scrolls while rows are moved, and the drop lands on the row scrolled under the cursor")
{
    mainq::init();
    ops::registerBuiltins();
    scene::types::registerBuiltins();
    scene::registerCommands();

    run("newScene");
    for (int i = 0; i < 80; ++i)
        run("group", {{"empty", true}, {"name", "row" + std::to_string(i)}});

    ui::Outliner o;
    o.resize(300, 300);
    o.show();
    QApplication::processEvents();

    const QPoint press = o.visualItemRect(outlinerRow(o, "row1")).center();
    const QPoint hover = o.visualItemRect(outlinerRow(o, "row4")).center();
    QDrag drag(&o);
    drag.setMimeData(o.model()->mimeData({o.model()->index(0, 0)}));
    QMouseEvent down(QEvent::MouseButtonPress, QPointF(press), o.viewport()->mapToGlobal(QPointF(press)), Qt::MiddleButton, Qt::MiddleButton, Qt::NoModifier);
    QApplication::sendEvent(o.viewport(), &down);
    QDragEnterEvent enter(hover, Qt::MoveAction, drag.mimeData(), Qt::MiddleButton, Qt::NoModifier);
    QApplication::sendEvent(o.viewport(), &enter);
    QDragMoveEvent move(hover, Qt::MoveAction, drag.mimeData(), Qt::MiddleButton, Qt::NoModifier);
    QApplication::sendEvent(o.viewport(), &move);

    PrefStore::get().set("general", ui::kWheelWhileMovingPref, false);
    CHECK_FALSE(o.wheelWhileMoving(hover, -120, drag));
    CHECK(o.verticalScrollBar()->value() == 0);
    PrefStore::get().set("general", ui::kWheelWhileMovingPref, true);
    CHECK(o.wheelWhileMoving(hover, -120, drag));
    CHECK(o.verticalScrollBar()->value() > 0);

    // Aim at the middle of a row, where a drop parents.
    QTreeWidgetItem* under = o.itemAt(hover);
    REQUIRE(under);
    const QString target = under->text(0);
    CHECK(target != "row4");
    const QPoint aim = o.visualItemRect(under).center();
    CHECK(o.wheelWhileMoving(aim, 0, drag));
    QDropEvent dropped(QPointF(aim), Qt::MoveAction, drag.mimeData(), Qt::MiddleButton, Qt::NoModifier);
    QApplication::sendEvent(o.viewport(), &dropped);
    QMouseEvent up(QEvent::MouseButtonRelease, QPointF(aim), o.viewport()->mapToGlobal(QPointF(aim)), Qt::MiddleButton, Qt::NoButton, Qt::NoModifier);
    QApplication::sendEvent(o.viewport(), &up);
    QApplication::processEvents();

    QTreeWidgetItem* moved = outlinerRow(o, "row1");
    REQUIRE(moved);
    REQUIRE(moved->parent());
    CHECK(moved->parent()->text(0) == target);
}

TEST_CASE("outliner: dropping rows one by one on a group in a second outliner leaves both views in place")
{
    mainq::init();
    ops::registerBuiltins();
    scene::types::registerBuiltins();
    scene::registerCommands();

    run("newScene");
    for (int i = 0; i < 60; ++i)
        run("spaceLocator", {{"name", "row" + std::to_string(i)}});
    run("group", {{"empty", true}, {"name", "grp"}});
    for (int i = 0; i < 40; ++i)
        run("spaceLocator", {{"name", "after" + std::to_string(i)}});

    ui::Outliner from, to;
    for (ui::Outliner* o : {&from, &to})
    {
        o->resize(300, 300);
        o->show();
    }
    QApplication::processEvents();
    from.scrollToItem(outlinerRow(from, "row10"), QAbstractItemView::PositionAtTop);
    to.scrollToItem(outlinerRow(to, "grp"), QAbstractItemView::PositionAtCenter);

    auto top = [](ui::Outliner& o, const char* name) { return o.visualItemRect(outlinerRow(o, name)).top(); };
    const int fromTop = top(from, "row10"), toTop = top(to, "grp");
    for (const char* name : {"row12", "row13", "row2", "row14"})
    {
        CAPTURE(name);
        const QPoint press = from.visualItemRect(outlinerRow(from, name)).center();
        const QPoint drop = to.visualItemRect(outlinerRow(to, "grp")).center();
        std::unique_ptr<QMimeData> mime(from.model()->mimeData({from.model()->index(0, 0)}));
        QMouseEvent down(QEvent::MouseButtonPress, QPointF(press), from.viewport()->mapToGlobal(QPointF(press)), Qt::MiddleButton, Qt::MiddleButton, Qt::NoModifier);
        QApplication::sendEvent(from.viewport(), &down);
        QDragEnterEvent enter(drop, Qt::MoveAction, mime.get(), Qt::MiddleButton, Qt::NoModifier);
        QApplication::sendEvent(to.viewport(), &enter);
        QDragMoveEvent move(drop, Qt::MoveAction, mime.get(), Qt::MiddleButton, Qt::NoModifier);
        QApplication::sendEvent(to.viewport(), &move);
        QDropEvent dropped(QPointF(drop), Qt::MoveAction, mime.get(), Qt::MiddleButton, Qt::NoModifier);
        QApplication::sendEvent(to.viewport(), &dropped);
        QMouseEvent up(QEvent::MouseButtonRelease, QPointF(press), from.viewport()->mapToGlobal(QPointF(press)), Qt::MiddleButton, Qt::NoButton, Qt::NoModifier);
        QApplication::sendEvent(from.viewport(), &up);
        QApplication::processEvents();

        REQUIRE(outlinerRow(to, name)->parent());
        CHECK(outlinerRow(to, name)->parent()->text(0) == "grp");
        CHECK_FALSE(outlinerRow(from, "grp")->isExpanded());
        CHECK_FALSE(outlinerRow(to, "grp")->isExpanded());
        CHECK(top(from, "row10") == fromTop);
        CHECK(top(to, "grp") == toTop);
    }
}

TEST_CASE("outliner filter: Enter selects the matches, Shift adds, Ctrl toggles")
{
    run("newScene");
    run("group", {{"empty", true}, {"name", "Roof"}});
    for (const char* n : {"UCX_A", "UCX_B", "Wall"})
        run("spaceLocator", {{"name", n}});
    run("parent", {{"args", {"UCX_A", "UCX_B", "Roof"}}});
    run("select", {{"args", {"Wall"}}});

    ui::OutlinerPanel panel;
    panel.resize(300, 400);
    panel.show();
    pump();
    auto* edit = panel.findChild<QLineEdit*>("outlinerFilter");
    REQUIRE(edit);
    auto enter = [&](Qt::KeyboardModifiers mods) {
        QKeyEvent press(QEvent::KeyPress, Qt::Key_Return, mods);
        QApplication::sendEvent(edit, &press);
        pump();
    };
    auto selected = [] { return run("ls", {{"selection", true}}); };

    enter(Qt::NoModifier);
    CHECK(selected() == json::array({"Wall"}));

    // Straight after typing, before the filter's debounce has run.
    edit->setText("UCX_*");
    enter(Qt::ShiftModifier);
    CHECK(selected() == json::array({"Wall", "UCX_A", "UCX_B"}));
    enter(Qt::ControlModifier);
    CHECK(selected() == json::array({"Wall"}));
    enter(Qt::NoModifier);
    CHECK(selected() == json::array({"UCX_A", "UCX_B"}));

    edit->setText("nothing*");
    enter(Qt::NoModifier);
    CHECK(selected().size() == 2);

    // An isolated view selects only what it shows.
    edit->setText("UCX_*");
    scene::isolation::Set shown;
    shown.nodes.insert(scene::Graph::current().find("UCX_B")->id());
    scene::isolation::setActiveProvider([&shown] { return &shown; });
    enter(Qt::NoModifier);
    scene::isolation::setActiveProvider(nullptr);
    CHECK(selected() == json::array({"UCX_B"}));

    auto* item = panel.findChild<QAction*>("outlinerSelectMatches");
    REQUIRE(item);
    item->trigger();
    CHECK(selected() == json::array({"UCX_A", "UCX_B"}));
}

TEST_CASE("outliner rows: what isn't loaded in full says so, and a collapsed row counts it")
{
    mainq::init();
    ops::registerBuiltins();
    scene::types::registerBuiltins();
    scene::registerCommands();
    run("newScene");
    for (const char* name : {"props", "chair", "table"})
        run("group", {{"empty", true}, {"name", name}});
    run("parent", {{"args", {"chair", "table", "props"}}});

    scene::Graph& g = scene::Graph::current();
    auto standIn = [&](const char* under) { return g.createNode(*scene::types::find(scene::standIns::kType), "shown", g.find(under)->id())->id(); };
    const scene::NodeId chair = standIn("chair");
    standIn("table");
    const auto mesh = [&](scene::NodeId id, scene::MeshPtr m) { g.setValue({id, g.node(id)->type().attrIndex(scene::standIns::kMesh), -1}, std::move(m)); };
    mesh(chair, std::make_shared<const geo::Mesh>());

    ui::Outliner o;
    QApplication::processEvents();
    const auto load = [&](const char* name) { return outlinerRow(o, name)->data(0, Qt::UserRole + 13).toString(); };
    CHECK(!outlinerRow(o, "shown"));
    CHECK(load("props") == "1 proxy, 1 unloaded");
    o.expandEverything();
    QApplication::processEvents();
    CHECK(load("props").isEmpty());
    CHECK(load("chair") == "Proxy");
    CHECK(load("table") == "Unloaded");

    mesh(chair, nullptr);
    QApplication::processEvents();
    CHECK(load("chair") == "Unloaded");
    g.deleteNode(chair);
    QApplication::processEvents();
    CHECK(load("chair").isEmpty());
    CHECK(load("table") == "Unloaded");
}
