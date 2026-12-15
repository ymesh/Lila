#include <doctest/doctest.h>

#include "TestUtil.h"

#include "ops/Command.h"
#include "core/MainQueue.h"
#include "scene/Node.h"
#include "scene/SceneCommands.h"
#include "ui/Actions.h"
#include "ui/Outliner.h"
#include "ui/OutlinerStates.h"
#include "core/PrefStore.h"
#include "scene/ObjectDisplay.h"
#include "ui/Theme.h"

#include <QApplication>
#include <QMenu>
#include <QMouseEvent>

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
