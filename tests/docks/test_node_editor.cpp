#include <doctest/doctest.h>

#include "TestUtil.h"

#include "ops/Command.h"
#include "core/MainQueue.h"
#include "gn/Clipboard.h"
#include "gn/Gn.h"
#include "gn/Routing.h"
#include "scene/Graph.h"
#include "scene/Node.h"
#include "scene/SceneCommands.h"
#include "ui/Actions.h"
#include "ui/Animation.h"
#include "ui/GraphEditor.h"
#include "ui/Hotkeys.h"
#include "ui/NodeCanvas.h"
#include "ui/NodeEditor.h"
#include "ui/ThemeModel.h"
#include "core/PrefStore.h"

#include <QApplication>
#include <QClipboard>
#include <QCursor>
#include <QElapsedTimer>
#include <QGraphicsItem>
#include <QGraphicsPathItem>
#include <QGraphicsView>
#include <QKeyEvent>
#include <QLineEdit>
#include <QListWidget>
#include <QMainWindow>
#include <QMouseEvent>
#include <QPlainTextEdit>
#include <QToolButton>

#include <cmath>

using namespace lila;
using json = nlohmann::json;
using namespace dockstest;

namespace
{
/** A key press as a user types it: to the focus widget, through the app-wide hotkey filter. */
void press(QWidget* w, Qt::Key key, Qt::KeyboardModifiers mods = Qt::NoModifier)
{
    QKeyEvent down(QEvent::KeyPress, key, mods);
    QApplication::sendEvent(w, &down);
    QKeyEvent up(QEvent::KeyRelease, key, mods);
    QApplication::sendEvent(w, &up);
    pump();
}

size_t nodeCount(const char* group) { return gn::readGroup(*gn::findGroupNode(scene::Graph::current(), group)).nodes.size(); }

void selectNode(QGraphicsView* view, const std::string& name)
{
    view->scene()->clearSelection();
    // Items keep their node name internally, so match by position.
    gn::Group g = gn::readGroup(*gn::findGroupNode(scene::Graph::current(), "G"));
    const gn::GNode* n = g.node(name);
    REQUIRE(n);
    for (QGraphicsItem* i : view->scene()->items())
        if ((i->flags() & QGraphicsItem::ItemIsSelectable) && QLineF(i->pos(), QPointF(n->position.x, n->position.y)).length() < 0.5)
            i->setSelected(true);
}
} // namespace

TEST_CASE("node editor keys act on the graph, not the scene selection")
{
    mainq::init();
    ops::registerBuiltins();
    scene::types::registerBuiltins();
    scene::registerCommands();
    gn::registerTypes();
    gn::registerCommands();
    ui::actions::registerBuiltins();
    ui::registerNodeEditorActions();
    ui::Hotkeys::get().install();

    run("newScene");
    run("spaceLocator", {{"name", "keepMe"}});
    run("select", {{"args", {"keepMe"}}});
    run("gnCreateGroup", {{"args", {"G"}}});
    run("gnAddNode", {{"args", {"G", "Value"}}, {"position", {0, 300}}});

    QMainWindow win;
    auto* editor = new ui::NodeEditor(&win);
    win.setCentralWidget(editor);
    win.resize(900, 600);
    win.show();
    win.activateWindow();
    editor->setGroup("G");
    pump();
    auto* view = editor->findChild<QGraphicsView*>();
    REQUIRE(view);
    view->setFocus();
    pump();
    REQUIRE(QApplication::focusWidget() == view);
    REQUIRE(nodeCount("G") == 3);

    selectNode(view, "Value");
    press(view, Qt::Key_Delete);
    CHECK(nodeCount("G") == 2);
    CHECK(scene::Graph::current().find("keepMe")); // edit.delete didn't run
    run("undo");
    pump();
    CHECK(nodeCount("G") == 3);

    // Copy as text, paste it back as a new node.
    selectNode(view, "Value");
    press(view, Qt::Key_C, Qt::ControlModifier);
    QString text = QApplication::clipboard()->text();
    CHECK(text.contains(gn::kClipboardFormat));
    press(view, Qt::Key_V, Qt::ControlModifier);
    CHECK(nodeCount("G") == 4);

    // Text that isn't node data changes nothing.
    QApplication::clipboard()->setText("just some words");
    press(view, Qt::Key_V, Qt::ControlModifier);
    CHECK(nodeCount("G") == 4);

    selectNode(view, "Value");
    press(view, Qt::Key_D, Qt::ControlModifier);
    CHECK(nodeCount("G") == 5);

    // Tab opens the add-node search rather than moving focus.
    press(view, Qt::Key_Tab);
    QWidget* popup = QApplication::activePopupWidget();
    CHECK(popup);
    if (popup)
        popup->close();
    pump();
}

namespace
{
/** Geometry nodes under another id, as an extension's backend would sit beside it. */
class AliasBackend final : public ui::GraphBackend
{
public:
    std::string id() const override { return "tstAlias"; }
    QString title() const override { return "Alias"; }
    std::string commandPrefix() const override { return "gn"; }
    std::vector<std::string> groupNames(scene::Graph& g) const override { return gn::groupNames(g); }
    bool isGroupNode(const scene::Node& n) const override { return n.type().name == gn::kGroupNodeType; }
};
} // namespace

TEST_CASE("a node editor opens on a registered backend and falls back when it goes")
{
    run("newScene");
    run("gnCreateGroup", {{"args", {"G"}}});
    run("gnAddNode", {{"args", {"G", "Value"}}, {"position", {0, 300}}});
    ui::graphBackends::add(std::make_shared<AliasBackend>(), "tstOwner");

    QMainWindow win;
    auto* editor = new ui::NodeEditor(&win, "tstAlias");
    win.setCentralWidget(editor);
    win.resize(900, 600);
    win.show();
    editor->setGroup("G");
    pump();
    CHECK(editor->backend().id() == "tstAlias");
    auto* view = editor->findChild<QGraphicsView*>();
    REQUIRE(view);
    view->setFocus();
    pump();
    selectNode(view, "Value");
    press(view, Qt::Key_Delete);
    CHECK(nodeCount("G") == 2);

    ui::graphBackends::remove("tstAlias");
    pump();
    CHECK(editor->backend().id() == ui::kGeometryNodesBackend);
    CHECK_FALSE(editor->setBackend("tstAlias"));
}

namespace
{
void key(QWidget* w, QEvent::Type type, Qt::Key k)
{
    QKeyEvent e(type, k, Qt::NoModifier);
    QApplication::sendEvent(w, &e);
    pump();
}

void sceneMouse(QGraphicsView* view, QEvent::Type type, QPointF scenePos, Qt::MouseButtons buttons, Qt::KeyboardModifiers mods = Qt::NoModifier)
{
    QPoint p = view->mapFromScene(scenePos);
    QMouseEvent e(type, QPointF(p), QPointF(view->viewport()->mapToGlobal(p)), type == QEvent::MouseMove ? Qt::NoButton : Qt::LeftButton, buttons, mods);
    QApplication::sendEvent(view->viewport(), &e);
    pump();
}

void dragInView(QGraphicsView* view, QPointF from, QPointF to, Qt::KeyboardModifiers mods = Qt::NoModifier)
{
    sceneMouse(view, QEvent::MouseButtonPress, from, Qt::LeftButton, mods);
    for (int i = 1; i <= 4; ++i)
        sceneMouse(view, QEvent::MouseMove, from + (to - from) * (i / 4.0), Qt::LeftButton, mods);
    sceneMouse(view, QEvent::MouseButtonRelease, to, Qt::NoButton, mods);
}
} // namespace

TEST_CASE("holding T and dragging across wires ties them, and the tie drags")
{
    run("newScene");
    run("gnCreateGroup", {{"args", {"G"}}});
    run("gnAddNode", {{"args", {"G", "MeshGrid"}}, {"position", {0, 0}}});
    run("gnAddNode", {{"args", {"G", "CombineXYZ"}}, {"position", {0, 200}}});
    run("gnAddNode", {{"args", {"G", "SetPosition"}}, {"position", {300, 60}}});
    run("gnMoveNodes", {{"args", {"G"}}, {"positions", {{"GroupOutput", {650, 0}}, {"GroupInput", {-400, 0}}}}});
    run("gnConnect", {{"args", {"G", "MeshGrid.mesh", "SetPosition.geometry"}}});
    run("gnConnect", {{"args", {"G", "CombineXYZ.vector", "SetPosition.offset"}}});
    run("gnConnect", {{"args", {"G", "SetPosition.geometry", "GroupOutput.geometry"}}});

    QMainWindow win;
    auto* editor = new ui::NodeEditor(&win);
    win.setCentralWidget(editor);
    win.resize(1000, 700);
    win.show();
    win.activateWindow();
    editor->setGroup("G");
    pump();
    auto* view = editor->findChild<QGraphicsView*>();
    REQUIRE(view);
    view->setFocus();
    pump();

    // Without the key, the same drag is a rubber band and ties nothing.
    dragInView(view, {235, -30}, {235, 330});
    CHECK(editor->shownTies().empty());

    key(view, QEvent::KeyPress, Qt::Key_T);
    dragInView(view, {235, -30}, {235, 330});
    key(view, QEvent::KeyRelease, Qt::Key_T);
    pump();
    REQUIRE(editor->shownTies().size() == 1);
    CHECK(editor->shownTies()[0].size() == 2);
    gn::Group g = gn::readGroup(*gn::findGroupNode(scene::Graph::current(), "G"));
    REQUIRE(g.ties.size() == 1);
    CHECK(g.ties[0].position.x == doctest::Approx(235.0).epsilon(0.02));
    CHECK(g.ties[0].angle == doctest::Approx(0.0));

    // E turns the tie under the cursor in 15 degree steps; Esc puts it back, a click places it.
    QPointF at(g.ties[0].position.x, g.ties[0].position.y);
    const double px = 1.0 / view->transform().m11(); // scene units per screen pixel
    const QPointF down = at + QPointF(3, 100) * px;
    auto turn = [&] {
        sceneMouse(view, QEvent::MouseMove, at, Qt::NoButton);
        press(view, Qt::Key_E);
        sceneMouse(view, QEvent::MouseMove, at + QPointF(100, 0) * px, Qt::NoButton);
        sceneMouse(view, QEvent::MouseMove, down, Qt::NoButton);
    };
    turn();
    CHECK(editor->shownTies().size() == 1);
    press(view, Qt::Key_Escape);
    CHECK(gn::readGroup(*gn::findGroupNode(scene::Graph::current(), "G")).ties[0].angle == doctest::Approx(0.0));
    turn();
    sceneMouse(view, QEvent::MouseButtonPress, down, Qt::LeftButton);
    sceneMouse(view, QEvent::MouseButtonRelease, down, Qt::NoButton);
    g = gn::readGroup(*gn::findGroupNode(scene::Graph::current(), "G"));
    CHECK(std::fmod(g.ties[0].angle, 15.0) == doctest::Approx(0.0));
    REQUIRE(g.ties[0].angle != doctest::Approx(0.0));
    run("undo");
    pump();
    CHECK(gn::readGroup(*gn::findGroupNode(scene::Graph::current(), "G")).ties[0].angle == doctest::Approx(0.0));

    // E away from any tie waits: pressing a tie then turns it while dragged, and letting go places it.
    sceneMouse(view, QEvent::MouseMove, at + QPointF(0, -400) * px, Qt::NoButton);
    press(view, Qt::Key_E);
    sceneMouse(view, QEvent::MouseButtonPress, at, Qt::LeftButton);
    sceneMouse(view, QEvent::MouseMove, at + QPointF(100, 0) * px, Qt::LeftButton);
    sceneMouse(view, QEvent::MouseMove, down, Qt::LeftButton);
    sceneMouse(view, QEvent::MouseButtonRelease, down, Qt::NoButton);
    REQUIRE(gn::readGroup(*gn::findGroupNode(scene::Graph::current(), "G")).ties.size() == 1);
    CHECK(gn::readGroup(*gn::findGroupNode(scene::Graph::current(), "G")).ties[0].angle != doctest::Approx(0.0));
    run("undo");
    pump();
    CHECK(gn::readGroup(*gn::findGroupNode(scene::Graph::current(), "G")).ties[0].angle == doctest::Approx(0.0));

    // Dragging the band moves the tie, undoably.
    dragInView(view, at, at + QPointF(30, 20));
    g = gn::readGroup(*gn::findGroupNode(scene::Graph::current(), "G"));
    CHECK(g.ties[0].position.x == doctest::Approx(at.x() + 30).epsilon(0.02));
    run("undo");
    pump();
    g = gn::readGroup(*gn::findGroupNode(scene::Graph::current(), "G"));
    CHECK(g.ties[0].position.x == doctest::Approx(at.x()).epsilon(0.02));
    run("undo");
    pump();
    CHECK(editor->shownTies().empty());
}

namespace
{
/** The wires on the canvas: path items behind the nodes. */
std::vector<QGraphicsPathItem*> wires(QGraphicsView* view)
{
    std::vector<QGraphicsPathItem*> out;
    for (QGraphicsItem* i : view->scene()->items())
        if (auto* p = dynamic_cast<QGraphicsPathItem*>(i); p && p->zValue() < -0.5 && p->isVisible())
            out.push_back(p);
    return out;
}

ui::NodeEditor* openOn(QMainWindow& win, const char* group)
{
    auto* editor = new ui::NodeEditor(&win);
    win.setCentralWidget(editor);
    win.resize(1000, 700);
    win.show();
    win.activateWindow();
    editor->setGroup(group);
    pump();
    editor->findChild<QGraphicsView*>()->setFocus();
    pump();
    return editor;
}
} // namespace

TEST_CASE("double-clicking a wire adds a reroute, and selecting it lights its wires")
{
    run("newScene");
    run("gnCreateGroup", {{"args", {"G"}}});
    run("gnMoveNodes", {{"args", {"G"}}, {"positions", {{"GroupOutput", {400, 0}}, {"GroupInput", {-300, 0}}}}});
    QMainWindow win;
    ui::NodeEditor* editor = openOn(win, "G");
    auto* view = editor->findChild<QGraphicsView*>();
    std::vector<QGraphicsPathItem*> before = wires(view);
    REQUIRE(before.size() == 1);
    QPointF mid = before[0]->path().pointAtPercent(0.5);
    sceneMouse(view, QEvent::MouseButtonPress, mid, Qt::LeftButton);
    sceneMouse(view, QEvent::MouseButtonRelease, mid, Qt::NoButton);
    sceneMouse(view, QEvent::MouseButtonDblClick, mid, Qt::LeftButton);
    sceneMouse(view, QEvent::MouseButtonRelease, mid, Qt::NoButton);
    pump();
    gn::Group g = gn::readGroup(*gn::findGroupNode(scene::Graph::current(), "G"));
    REQUIRE(g.nodes.size() == 3);
    const gn::GNode* r = g.firstOfType(gn::kRerouteType);
    REQUIRE(r);
    CHECK(QLineF(QPointF(r->position.x, r->position.y), mid).length() < 3.0);
    CHECK(g.links.size() == 2);
    std::vector<QGraphicsPathItem*> after = wires(view);
    REQUIRE(after.size() == 2);

    // Selecting the reroute draws both of its wires as selected.
    for (QGraphicsItem* i : view->scene()->items())
        if ((i->flags() & QGraphicsItem::ItemIsSelectable) && QLineF(i->pos(), mid).length() < 3.0)
            i->setSelected(true);
    pump();
    for (QGraphicsPathItem* w : wires(view))
        CHECK(w->pen().widthF() > 2.5);

    run("undo");
    pump();
    CHECK(gn::readGroup(*gn::findGroupNode(scene::Graph::current(), "G")).nodes.size() == 2);
}

TEST_CASE("dropping an unlinked node on a wire wires it in and slides the rest aside")
{
    run("newScene");
    run("gnCreateGroup", {{"args", {"G"}}});
    run("gnMoveNodes", {{"args", {"G"}}, {"positions", {{"GroupOutput", {200, 0}}, {"GroupInput", {-300, 0}}}}});
    run("gnAddNode", {{"args", {"G", "SetPosition"}}, {"position", {0, 300}}});
    QMainWindow win;
    ui::NodeEditor* editor = openOn(win, "G");
    auto* view = editor->findChild<QGraphicsView*>();
    dragInView(view, {85, 312}, {85 - 60, 12});
    pump();
    gn::Group g = gn::readGroup(*gn::findGroupNode(scene::Graph::current(), "G"));
    auto has = [&](gn::GLink l) { return std::find(g.links.begin(), g.links.end(), l) != g.links.end(); };
    CHECK(has({"GroupInput", "geometry", "SetPosition", "geometry"}));
    CHECK(has({"SetPosition", "geometry", "GroupOutput", "geometry"}));
    CHECK(g.links.size() == 2);
    // The output sat under the dropped node, so it moved clear of it.
    CHECK(g.node("GroupOutput")->position.x >= g.node("SetPosition")->position.x + 170.0);

    // One undo takes back the move, the wiring and the slide.
    run("undo");
    g = gn::readGroup(*gn::findGroupNode(scene::Graph::current(), "G"));
    CHECK(g.links.size() == 1);
    CHECK(g.node("SetPosition")->position.y == doctest::Approx(300.0));
    CHECK(g.node("GroupOutput")->position.x == doctest::Approx(200.0));
}

TEST_CASE("a wire let go on empty canvas offers only nodes that fit, and wires the pick")
{
    run("newScene");
    run("gnCreateGroup", {{"args", {"G"}}});
    run("gnMoveNodes", {{"args", {"G"}}, {"positions", {{"GroupOutput", {500, 0}}, {"GroupInput", {-300, 0}}}}});
    run("gnDisconnect", {{"args", {"G", "GroupOutput.geometry"}}});
    QMainWindow win;
    ui::NodeEditor* editor = openOn(win, "G");
    auto* view = editor->findChild<QGraphicsView*>();
    // From Group Input's geometry socket out into empty canvas.
    dragInView(view, {-130, 34}, {100, 150});
    QWidget* popup = QApplication::activePopupWidget();
    REQUIRE(popup);
    auto* search = popup->findChild<QLineEdit*>();
    REQUIRE(search);
    search->setText("Set Position");
    QKeyEvent enter(QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier);
    QApplication::sendEvent(search, &enter);
    pump();
    gn::Group g = gn::readGroup(*gn::findGroupNode(scene::Graph::current(), "G"));
    REQUIRE(g.node("SetPosition"));
    CHECK(std::find(g.links.begin(), g.links.end(), gn::GLink{"GroupInput", "geometry", "SetPosition", "geometry"}) != g.links.end());
}

TEST_CASE("jumping from a Receive selects its Send, and back to every reader")
{
    run("newScene");
    run("gnCreateGroup", {{"args", {"G"}}});
    run("gnAddNode", {{"args", {"G", gn::kSendType}}, {"position", {0, 300}}, {"name", "S"}});
    run("gnAddNode", {{"args", {"G", gn::kReceiveType}}, {"position", {400, 300}}, {"name", "R1"}});
    run("gnAddNode", {{"args", {"G", gn::kReceiveType}}, {"position", {400, 500}}, {"name", "R2"}});
    for (const char* n : {"S", "R1", "R2"})
        run("gnSetValue", {{"args", {"G", std::string(n) + ".name", "shared"}}});
    QMainWindow win;
    ui::NodeEditor* editor = openOn(win, "G");
    auto* view = editor->findChild<QGraphicsView*>();
    auto selected = [&] {
        std::vector<QPointF> out;
        for (QGraphicsItem* i : view->scene()->selectedItems())
            out.push_back(i->pos());
        return out;
    };
    selectNode(view, "R1");
    editor->jumpToPortalSource();
    REQUIRE(selected().size() == 1);
    CHECK(selected()[0] == QPointF(0, 300));
    editor->jumpToPortalReaders();
    CHECK(selected().size() == 2);
}

namespace
{
QGraphicsItem* itemAt(QGraphicsView* view, QPointF pos)
{
    for (QGraphicsItem* i : view->scene()->items())
        if ((i->flags() & QGraphicsItem::ItemIsSelectable) && QLineF(i->pos(), pos).length() < 0.5)
            return i;
    return nullptr;
}
} // namespace

TEST_CASE("the flow highlight dims what the selection doesn't touch; double-clicking a wire end jumps to the other")
{
    run("newScene");
    run("gnCreateGroup", {{"args", {"G"}}});
    run("gnMoveNodes", {{"args", {"G"}}, {"positions", {{"GroupOutput", {800, 0}}, {"GroupInput", {-300, 0}}}}});
    run("gnAddNode", {{"args", {"G", "SetPosition"}}, {"position", {0, 0}}, {"name", "A"}});
    run("gnAddNode", {{"args", {"G", "SetPosition"}}, {"position", {300, 0}}, {"name", "B"}});
    run("gnAddNode", {{"args", {"G", "MeshCube"}}, {"position", {0, 400}}, {"name", "Lone"}});
    run("gnConnect", {{"args", {"G", "GroupInput.geometry", "A.geometry"}}});
    run("gnConnect", {{"args", {"G", "A.geometry", "B.geometry"}}});
    run("gnConnect", {{"args", {"G", "B.geometry", "GroupOutput.geometry"}}});
    QMainWindow win;
    ui::NodeEditor* editor = openOn(win, "G");
    auto* view = editor->findChild<QGraphicsView*>();
    selectNode(view, "A");
    editor->setFlowHighlight(true, false);
    pump();
    CHECK(itemAt(view, {0, 400})->opacity() < 0.5);
    CHECK(itemAt(view, {800, 0})->opacity() == 1.0);
    CHECK(itemAt(view, {-300, 0})->opacity() == 1.0);
    editor->setFlowHighlight(false, false);
    CHECK(itemAt(view, {0, 400})->opacity() == 1.0);

    // A double-click by the start of A -> B lands on B.
    view->scene()->clearSelection();
    QPointF nearA(170 + 12, 34);
    sceneMouse(view, QEvent::MouseButtonPress, nearA, Qt::LeftButton);
    sceneMouse(view, QEvent::MouseButtonRelease, nearA, Qt::NoButton);
    sceneMouse(view, QEvent::MouseButtonDblClick, nearA, Qt::LeftButton);
    sceneMouse(view, QEvent::MouseButtonRelease, nearA, Qt::NoButton);
    QList<QGraphicsItem*> sel = view->scene()->selectedItems();
    REQUIRE(sel.size() == 1);
    CHECK(sel[0]->pos() == QPointF(300, 0));
    CHECK(gn::readGroup(*gn::findGroupNode(scene::Graph::current(), "G")).nodes.size() == 5);
}

TEST_CASE("frames gather the selection, carry their nodes, take dropped ones in and collapse")
{
    run("newScene");
    run("gnCreateGroup", {{"args", {"G"}}});
    run("gnMoveNodes", {{"args", {"G"}}, {"positions", {{"GroupOutput", {900, 0}}, {"GroupInput", {-300, 0}}}}});
    run("gnAddNode", {{"args", {"G", "SetPosition"}}, {"position", {0, 0}}, {"name", "A"}});
    run("gnAddNode", {{"args", {"G", "SetPosition"}}, {"position", {250, 0}}, {"name", "B"}});
    run("gnAddNode", {{"args", {"G", "MeshCube"}}, {"position", {0, 500}}, {"name", "C"}});
    run("gnConnect", {{"args", {"G", "GroupInput.geometry", "A.geometry"}}});
    run("gnConnect", {{"args", {"G", "A.geometry", "B.geometry"}}});
    run("gnConnect", {{"args", {"G", "B.geometry", "GroupOutput.geometry"}}});
    QMainWindow win;
    ui::NodeEditor* editor = openOn(win, "G");
    auto* view = editor->findChild<QGraphicsView*>();
    auto read = [] { return gn::readGroup(*gn::findGroupNode(scene::Graph::current(), "G")); };
    selectNode(view, "A");
    itemAt(view, {250, 0})->setSelected(true);
    press(view, Qt::Key_J, Qt::ControlModifier);
    gn::Group g = read();
    REQUIRE(g.frames.size() == 1);
    CHECK(g.frames[0].nodes.size() == 2);
    glm::dvec2 at = g.frames[0].position;

    // Dragging the title moves the frame and both nodes, as one undo step.
    QPointF title(at.x + 100, at.y + 10);
    view->scene()->clearSelection();
    dragInView(view, title, title + QPointF(0, -200));
    g = read();
    // Within a pixel: the drag goes through view coordinates.
    CHECK(g.frames[0].position.y == doctest::Approx(at.y - 200).epsilon(0.01));
    CHECK(g.node("A")->position.y == doctest::Approx(-200).epsilon(0.01));
    CHECK(g.node("B")->position.y == doctest::Approx(-200).epsilon(0.01));
    run("undo");
    pump();
    g = read();
    CHECK(g.node("A")->position.y == doctest::Approx(0));
    CHECK(g.frames[0].position.y == doctest::Approx(at.y));

    // A node dropped inside joins; dragged out, it leaves.
    dragInView(view, {85, 512}, {85 + 120, 12 + 60});
    CHECK(read().frames[0].nodes.size() == 3);
    run("undo");
    pump();
    CHECK(read().frames[0].nodes.size() == 2);

    // Collapsing hides the members; wires to the outside still show.
    QPointF arrow(at.x + 10, at.y + 10);
    sceneMouse(view, QEvent::MouseButtonPress, arrow, Qt::LeftButton);
    sceneMouse(view, QEvent::MouseButtonRelease, arrow, Qt::NoButton);
    pump();
    CHECK(read().frames[0].collapsed);
    CHECK_FALSE(itemAt(view, {0, 0})->isVisible());
    CHECK(wires(view).size() == 2);
}

TEST_CASE("align, distribute and straighten move the selection undoably")
{
    run("newScene");
    run("gnCreateGroup", {{"args", {"G"}}});
    run("gnMoveNodes", {{"args", {"G"}}, {"positions", {{"GroupOutput", {900, 0}}, {"GroupInput", {-300, 0}}}}});
    run("gnAddNode", {{"args", {"G", "SetPosition"}}, {"position", {0, 0}}, {"name", "A"}});
    run("gnAddNode", {{"args", {"G", "SetPosition"}}, {"position", {40, 300}}, {"name", "B"}});
    run("gnAddNode", {{"args", {"G", "SetPosition"}}, {"position", {-30, 420}}, {"name", "C"}});
    run("gnAddNode", {{"args", {"G", "SetPosition"}}, {"position", {400, 137}}, {"name", "D"}});
    run("gnConnect", {{"args", {"G", "A.geometry", "D.geometry"}}});
    QMainWindow win;
    ui::NodeEditor* editor = openOn(win, "G");
    auto* view = editor->findChild<QGraphicsView*>();
    auto read = [] { return gn::readGroup(*gn::findGroupNode(scene::Graph::current(), "G")); };
    selectNode(view, "A");
    itemAt(view, {40, 300})->setSelected(true);
    itemAt(view, {-30, 420})->setSelected(true);
    editor->alignSelected(0);
    gn::Group g = read();
    CHECK(g.node("A")->position.x == doctest::Approx(-30));
    CHECK(g.node("B")->position.x == doctest::Approx(-30));
    pump();

    // Even gaps between A (top) and C (bottom): B sits midway between their facing edges.
    editor->distributeSelected(false);
    g = read();
    double nodeHeight = 0.0;
    for (QGraphicsItem* i : view->scene()->items())
        if (QLineF(i->pos(), QPointF(-30, 0)).length() < 0.5)
            nodeHeight = i->boundingRect().height() - 4.0;
    double gapAbove = g.node("B")->position.y - (g.node("A")->position.y + nodeHeight);
    double gapBelow = g.node("C")->position.y - (g.node("B")->position.y + nodeHeight);
    CHECK(gapAbove == doctest::Approx(gapBelow));
    run("undo");
    run("undo");
    pump();
    CHECK(read().node("A")->position.x == doctest::Approx(0));

    // D alone: its input lines up with A's output.
    view->scene()->clearSelection();
    itemAt(view, {400, 137})->setSelected(true);
    editor->straightenSelected();
    // A's output is its first row; D's geometry input sits one row lower, under its own output.
    CHECK(read().node("D")->position.y == doctest::Approx(read().node("A")->position.y - 20.0));
}

TEST_CASE("H collapses the selection and Ctrl+H hides its unused sockets")
{
    run("newScene");
    run("gnCreateGroup", {{"args", {"G"}}});
    run("gnMoveNodes", {{"args", {"G"}}, {"positions", {{"GroupOutput", {600, 0}}, {"GroupInput", {-300, 0}}}}});
    run("gnAddNode", {{"args", {"G", "SetPosition"}}, {"position", {150, 0}}, {"name", "A"}});
    run("gnConnect", {{"args", {"G", "GroupInput.geometry", "A.geometry"}}});
    run("gnConnect", {{"args", {"G", "A.geometry", "GroupOutput.geometry"}}});
    QMainWindow win;
    ui::NodeEditor* editor = openOn(win, "G");
    auto* view = editor->findChild<QGraphicsView*>();
    double open = itemAt(view, {150, 0})->boundingRect().height();
    selectNode(view, "A");
    press(view, Qt::Key_H, Qt::ControlModifier);
    double trimmed = itemAt(view, {150, 0})->boundingRect().height();
    CHECK(trimmed < open);
    press(view, Qt::Key_H);
    CHECK(itemAt(view, {150, 0})->boundingRect().height() < trimmed);
    gn::Group g = gn::readGroup(*gn::findGroupNode(scene::Graph::current(), "G"));
    CHECK(g.node("A")->collapsed);
    CHECK(g.node("A")->hideUnused);
    CHECK(wires(view).size() == 2);
    press(view, Qt::Key_H);
    CHECK(itemAt(view, {150, 0})->boundingRect().height() == doctest::Approx(trimmed));

    press(view, Qt::Key_M);
    CHECK(gn::readGroup(*gn::findGroupNode(scene::Graph::current(), "G")).node("A")->muted);
    press(view, Qt::Key_M);
    CHECK_FALSE(gn::readGroup(*gn::findGroupNode(scene::Graph::current(), "G")).node("A")->muted);
}

TEST_CASE("Alt+right-drag connects nodes; Ctrl moves and Shift copies a link; Alt+S swaps inputs")
{
    run("newScene");
    run("gnCreateGroup", {{"args", {"G"}}});
    run("gnMoveNodes", {{"args", {"G"}}, {"positions", {{"GroupOutput", {700, 0}}, {"GroupInput", {-300, 0}}}}});
    run("gnDisconnect", {{"args", {"G", "GroupOutput.geometry"}}});
    run("gnAddNode", {{"args", {"G", "SetPosition"}}, {"position", {100, 0}}, {"name", "A"}});
    run("gnAddNode", {{"args", {"G", "SetPosition"}}, {"position", {100, 250}}, {"name", "B"}});
    run("gnAddNode", {{"args", {"G", "Math"}}, {"position", {400, 300}}, {"name", "M"}});
    run("gnSetValue", {{"args", {"G", "M.a", 1.0}}});
    run("gnSetValue", {{"args", {"G", "M.b", 7.0}}});
    QMainWindow win;
    ui::NodeEditor* editor = openOn(win, "G");
    auto* view = editor->findChild<QGraphicsView*>();
    auto read = [] { return gn::readGroup(*gn::findGroupNode(scene::Graph::current(), "G")); };
    auto linked = [&](gn::GLink l) {
        gn::Group g = read();
        return std::find(g.links.begin(), g.links.end(), l) != g.links.end();
    };
    auto rdrag = [&](QPointF from, QPointF to) {
        auto send = [&](QEvent::Type t, QPointF at, Qt::MouseButtons buttons) {
            QPoint p = view->mapFromScene(at);
            QMouseEvent e(t, QPointF(p), QPointF(view->viewport()->mapToGlobal(p)), t == QEvent::MouseMove ? Qt::NoButton : Qt::RightButton, buttons,
                          Qt::AltModifier);
            QApplication::sendEvent(view->viewport(), &e);
            pump();
        };
        send(QEvent::MouseButtonPress, from, Qt::RightButton);
        send(QEvent::MouseMove, (from + to) * 0.5, Qt::RightButton);
        send(QEvent::MouseMove, to, Qt::RightButton);
        send(QEvent::MouseButtonRelease, to, Qt::NoButton);
    };
    rdrag({-200, 12}, {180, 12});
    CHECK(linked({"GroupInput", "geometry", "A", "geometry"}));

    // A's geometry input is its second row: header 24, one output row, then the input at 24 + 20 + 10.
    QPointF aIn(100, 54), bIn(100, 304);
    dragInView(view, aIn, bIn, Qt::ShiftModifier);
    CHECK(linked({"GroupInput", "geometry", "A", "geometry"}));
    CHECK(linked({"GroupInput", "geometry", "B", "geometry"}));
    dragInView(view, bIn, aIn + QPointF(0, 0), Qt::ControlModifier);
    CHECK_FALSE(linked({"GroupInput", "geometry", "B", "geometry"}));
    CHECK(linked({"GroupInput", "geometry", "A", "geometry"}));

    view->scene()->clearSelection();
    itemAt(view, {400, 300})->setSelected(true);
    press(view, Qt::Key_S, Qt::AltModifier);
    gn::Group g = read();
    CHECK(g.node("M")->values["a"] == 7.0);
    CHECK(g.node("M")->values["b"] == 1.0);
}

TEST_CASE("auto layout puts the graph in data-flow columns, undoably")
{
    run("newScene");
    run("gnCreateGroup", {{"args", {"G"}}});
    run("gnMoveNodes", {{"args", {"G"}}, {"positions", {{"GroupOutput", {-500, 300}}, {"GroupInput", {400, 200}}}}});
    run("gnDisconnect", {{"args", {"G", "GroupOutput.geometry"}}});
    run("gnAddNode", {{"args", {"G", "SetPosition"}}, {"position", {300, -200}}, {"name", "A"}});
    run("gnAddNode", {{"args", {"G", "SetPosition"}}, {"position", {-100, 0}}, {"name", "B"}});
    run("gnAddNode", {{"args", {"G", "MeshCube"}}, {"position", {0, 0}}, {"name", "C"}});
    run("gnConnect", {{"args", {"G", "GroupInput.geometry", "A.geometry"}}});
    run("gnConnect", {{"args", {"G", "A.geometry", "B.geometry"}}});
    run("gnConnect", {{"args", {"G", "B.geometry", "GroupOutput.geometry"}}});
    QMainWindow win;
    ui::NodeEditor* editor = openOn(win, "G");
    auto read = [] { return gn::readGroup(*gn::findGroupNode(scene::Graph::current(), "G")); };
    editor->autoLayout();
    gn::Group g = read();
    auto x = [&](const char* n) { return g.node(n)->position.x; };
    CHECK(x("GroupInput") < x("A"));
    CHECK(x("A") < x("B"));
    CHECK(x("B") < x("GroupOutput"));
    // The unlinked cube shares the first column and doesn't overlap Group Input.
    CHECK(x("C") == doctest::Approx(x("GroupInput")));
    CHECK(std::abs(g.node("C")->position.y - g.node("GroupInput")->position.y) >= 50.0);
    run("undo");
    CHECK(read().node("A")->position.x == doctest::Approx(300));
}

TEST_CASE("bookmarks bring a view back; the minimap pans; find jumps to a node")
{
    run("newScene");
    run("gnCreateGroup", {{"args", {"G"}}});
    run("gnMoveNodes", {{"args", {"G"}}, {"positions", {{"GroupOutput", {2000, 1500}}, {"GroupInput", {-300, 0}}}}});
    QMainWindow win;
    ui::NodeEditor* editor = openOn(win, "G");
    auto* view = editor->findChild<QGraphicsView*>();
    auto centre = [&] { return view->mapToScene(view->viewport()->rect().center()); };
    view->centerOn(100, 100);
    QPointF saved = centre();
    press(view, Qt::Key_1, Qt::ControlModifier);
    CHECK(gn::readGroup(*gn::findGroupNode(scene::Graph::current(), "G")).bookmarks.contains("1"));
    view->centerOn(1500, 1200);
    press(view, Qt::Key_1);
    CHECK(QLineF(centre(), saved).length() < 8.0); // centerOn rounds to whole view pixels

    editor->setMinimap(true);
    pump();
    QRect v = view->viewport()->rect();
    QPoint corner(v.right() - 20, v.bottom() - 20);
    QPointF before = centre();
    QMouseEvent down(QEvent::MouseButtonPress, QPointF(corner), QPointF(view->viewport()->mapToGlobal(corner)), Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(view->viewport(), &down);
    QMouseEvent up(QEvent::MouseButtonRelease, QPointF(corner), QPointF(view->viewport()->mapToGlobal(corner)), Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
    QApplication::sendEvent(view->viewport(), &up);
    pump();
    CHECK(QLineF(centre(), before).length() > 50.0);
    editor->setMinimap(false);

    editor->focusNode("GroupOutput");
    QList<QGraphicsItem*> sel = view->scene()->selectedItems();
    REQUIRE(sel.size() == 1);
    CHECK(sel[0]->pos() == QPointF(2000, 1500));
    CHECK(QLineF(centre(), sel[0]->sceneBoundingRect().center()).length() < 8.0);
}

TEST_CASE("wire styles, dimming unrelated wires, and wire summaries")
{
    run("newScene");
    run("gnCreateGroup", {{"args", {"G"}}});
    run("gnMoveNodes", {{"args", {"G"}}, {"positions", {{"GroupOutput", {600, 100}}, {"GroupInput", {-300, 0}}}}});
    run("gnAddNode", {{"args", {"G", "CombineXYZ"}}, {"position", {0, 300}}, {"name", "XYZ"}});
    run("gnAddNode", {{"args", {"G", "SetPosition"}}, {"position", {300, 300}}, {"name", "S"}});
    run("gnSetValue", {{"args", {"G", "XYZ.z", 5.0}}});
    run("gnConnect", {{"args", {"G", "XYZ.vector", "S.offset"}}});
    QMainWindow win;
    ui::NodeEditor* editor = openOn(win, "G");
    auto* view = editor->findChild<QGraphicsView*>();
    auto straightAndLevel = [&](QGraphicsPathItem* w) {
        const QPainterPath& p = w->path();
        bool ok = true;
        for (int i = 1; i < p.elementCount(); ++i)
            ok = ok && p.elementAt(i).type == QPainterPath::LineToElement &&
                 (std::abs(p.elementAt(i).x - p.elementAt(i - 1).x) < 1e-6 || std::abs(p.elementAt(i).y - p.elementAt(i - 1).y) < 1e-6);
        return ok;
    };
    PrefStore::get().set("general", "/nodeEditor/wireStyle", "straight");
    pump();
    for (QGraphicsPathItem* w : wires(view))
        CHECK(w->path().elementCount() == 2);
    PrefStore::get().set("general", "/nodeEditor/wireStyle", "rightAngle");
    pump();
    for (QGraphicsPathItem* w : wires(view))
        CHECK(straightAndLevel(w));
    PrefStore::get().set("general", "/nodeEditor/wireStyle", "curved");

    PrefStore::get().set("general", "/nodeEditor/dimUnrelated", true);
    pump();
    selectNode(view, "S");
    pump();
    int dim = 0, full = 0;
    for (QGraphicsPathItem* w : wires(view))
        (w->opacity() < 0.5 ? dim : full)++;
    CHECK(dim == 1);  // Group Input to Group Output
    CHECK(full == 1); // into S
    PrefStore::get().set("general", "/nodeEditor/dimUnrelated", false);
    pump();

    // Only the selected node's wires: S has one, so the other hides; with nothing selected, none show.
    editor->setSelectedWiresOnly(true);
    CHECK(wires(view).size() == 1);
    view->scene()->clearSelection();
    pump();
    CHECK(wires(view).empty());
    editor->setSelectedWiresOnly(false);
    CHECK(wires(view).size() == 2);

    // Wires take their socket type's colour; the pref draws them one grey in a grey theme (the Monotone toggle).
    std::set<QRgb> colours;
    for (QGraphicsPathItem* w : wires(view))
        colours.insert(w->pen().color().rgb());
    CHECK(colours.contains(editor->backend().socketStyle("geometry").color.rgb()));
    CHECK(colours.contains(editor->backend().socketStyle("vector").color.rgb()));
    // Geometry wires draw thicker than value wires.
    std::set<double> widths;
    for (QGraphicsPathItem* w : wires(view))
        widths.insert(w->pen().widthF());
    CHECK(widths.size() == 2);
    CHECK(*widths.rbegin() > *widths.begin());
    auto wireColours = [&] {
        std::set<QRgb> out;
        for (QGraphicsPathItem* w : wires(view))
            out.insert(w->pen().color().rgb());
        return out;
    };
    // A hued theme keeps its wire colours with the pref on.
    PrefStore::get().set("general", "/nodeEditor/greyWiresInMonotone", true);
    pump();
    CHECK(wireColours().size() == 2);
    PrefStore::get().set("general", ui::themes::kMonotonePref, true);
    ui::themes::invalidate();
    PrefStore::get().set("general", "/nodeEditor/greyWiresInMonotone", false);
    pump();
    PrefStore::get().set("general", "/nodeEditor/greyWiresInMonotone", true);
    pump();
    CHECK(wireColours().size() == 1);
    PrefStore::get().set("general", "/nodeEditor/greyWiresInMonotone", false);
    PrefStore::get().set("general", ui::themes::kMonotonePref, false);
    ui::themes::invalidate();
    pump();

    json info = run("gnGroupInfo", {{"args", {"G"}}});
    QString summary = editor->backend().wireSummary(info, "XYZ", "vector");
    CHECK(summary.contains("z 5"));
    CHECK(editor->backend().wireSummary(info, "S", "geometry").isEmpty());
}

TEST_CASE("merging the selection adds Join Geometry or a chain of Math nodes, wired")
{
    run("newScene");
    run("gnCreateGroup", {{"args", {"G"}}});
    run("gnMoveNodes", {{"args", {"G"}}, {"positions", {{"GroupOutput", {900, 0}}, {"GroupInput", {-300, 0}}}}});
    run("gnAddNode", {{"args", {"G", "MeshCube"}}, {"position", {0, 0}}, {"name", "C1"}});
    run("gnAddNode", {{"args", {"G", "MeshCube"}}, {"position", {0, 250}}, {"name", "C2"}});
    run("gnAddNode", {{"args", {"G", "Value"}}, {"position", {0, 500}}, {"name", "V1"}});
    run("gnAddNode", {{"args", {"G", "Value"}}, {"position", {0, 600}}, {"name", "V2"}});
    run("gnAddNode", {{"args", {"G", "Value"}}, {"position", {0, 700}}, {"name", "V3"}});
    QMainWindow win;
    ui::NodeEditor* editor = openOn(win, "G");
    auto* view = editor->findChild<QGraphicsView*>();
    auto read = [] { return gn::readGroup(*gn::findGroupNode(scene::Graph::current(), "G")); };
    selectNode(view, "C1");
    itemAt(view, {0, 250})->setSelected(true);
    press(view, Qt::Key_Plus, Qt::ControlModifier | Qt::ShiftModifier);
    gn::Group g = read();
    const gn::GNode* join = g.firstOfType("JoinGeometry");
    REQUIRE(join);
    CHECK(g.linksInto(join->name, "geometry").size() == 2);

    view->scene()->clearSelection();
    for (QPointF p : {QPointF(0, 500), QPointF(0, 600), QPointF(0, 700)})
        itemAt(view, p)->setSelected(true);
    editor->mergeSelected("multiply");
    g = read();
    std::vector<const gn::GNode*> maths;
    for (const gn::GNode& n : g.nodes)
        if (n.type == "Math")
            maths.push_back(&n);
    REQUIRE(maths.size() == 2);
    CHECK(maths[0]->values.value("operation", "") == "multiply");
    CHECK(g.linksInto(maths[1]->name, "a").front().fromNode == maths[0]->name);
    run("undo");
    int left = 0;
    for (const gn::GNode& n : read().nodes)
        left += n.type == "Math" ? 1 : 0;
    CHECK(left == 0);

    ui::registerTexGraphBackend();
    std::optional<ui::GraphBackend::MergeNode> blend = ui::graphBackends::find(ui::kTextureGraphBackend)->mergeNode("color", "multiply");
    REQUIRE(blend);
    CHECK(blend->type == "blend");
    CHECK(blend->values["mode"] == "multiply");
}

TEST_CASE("graph editor Delete stays in the graph editor")
{
    ui::registerAnimationUi();
    run("newScene");
    run("spaceLocator", {{"name", "keepMe"}});
    run("select", {{"args", {"keepMe"}}});

    QMainWindow win;
    auto* editor = new ui::GraphEditor(&win);
    win.setCentralWidget(editor);
    win.resize(900, 600);
    win.show();
    win.activateWindow();
    pump();
    QWidget* curves = editor->findChild<QWidget*>("curveView");
    REQUIRE(curves);
    curves->setFocus();
    pump();
    REQUIRE(QApplication::focusWidget() == curves);
    press(curves, Qt::Key_Delete);
    press(curves, Qt::Key_Backspace);
    CHECK(scene::Graph::current().find("keepMe"));
}

TEST_CASE("W grabs the selection to the cursor and R scales its spacing; Esc puts it back, a click places it")
{
    run("newScene");
    run("gnCreateGroup", {{"args", {"G"}}});
    run("gnMoveNodes", {{"args", {"G"}}, {"positions", {{"GroupOutput", {900, 600}}, {"GroupInput", {-300, 600}}}}});
    run("gnAddNode", {{"args", {"G", "SetPosition"}}, {"position", {0, 0}}, {"name", "A"}});
    run("gnAddNode", {{"args", {"G", "SetPosition"}}, {"position", {400, 0}}, {"name", "B"}});
    QMainWindow win;
    ui::NodeEditor* editor = openOn(win, "G");
    auto* view = editor->findChild<QGraphicsView*>();
    view->setFocus();
    pump();
    auto read = [] { return gn::readGroup(*gn::findGroupNode(scene::Graph::current(), "G")); };
    auto live = [&](QPointF at) { return itemAt(view, at); };
    selectNode(view, "A");
    live({400, 0})->setSelected(true);
    QGraphicsItem* a = live({0, 0});
    QGraphicsItem* b = live({400, 0});

    // The selection follows the cursor's travel; X locks it to the horizontal and is not Delete.
    press(view, Qt::Key_W);
    sceneMouse(view, QEvent::MouseMove, {100, 100}, Qt::NoButton);
    const QPointF a1 = a->pos();
    sceneMouse(view, QEvent::MouseMove, {160, 130}, Qt::NoButton);
    CHECK(a->pos().x() - a1.x() == doctest::Approx(60).epsilon(0.02));
    CHECK(a->pos().y() - a1.y() == doctest::Approx(30).epsilon(0.02));
    CHECK(b->pos() - a->pos() == QPointF(400, 0));
    press(view, Qt::Key_X);
    CHECK(nodeCount("G") == 4);
    CHECK(a->pos().y() == doctest::Approx(0));
    press(view, Qt::Key_Escape);
    CHECK(a->pos() == QPointF(0, 0));
    CHECK(b->pos() == QPointF(400, 0));

    // A click places it as one undo step.
    press(view, Qt::Key_W);
    sceneMouse(view, QEvent::MouseMove, {100, 100}, Qt::NoButton);
    sceneMouse(view, QEvent::MouseMove, {150, 100}, Qt::NoButton);
    const double moved = a->pos().x();
    sceneMouse(view, QEvent::MouseButtonPress, {150, 100}, Qt::LeftButton);
    sceneMouse(view, QEvent::MouseButtonRelease, {150, 100}, Qt::NoButton);
    CHECK(read().node("A")->position.x == doctest::Approx(moved));
    CHECK(read().node("B")->position.x == doctest::Approx(moved + 400));
    run("undo");
    pump();
    CHECK(read().node("A")->position.x == doctest::Approx(0));

    // A tap of W toggles: W again places it. Held past a tap, its release places it.
    auto reselect = [&] {
        a = live({0, 0});
        b = live({400, 0});
        REQUIRE(a);
        REQUIRE(b);
        a->setSelected(true);
        b->setSelected(true);
    };
    reselect();
    press(view, Qt::Key_W);
    sceneMouse(view, QEvent::MouseMove, {100, 100}, Qt::NoButton);
    sceneMouse(view, QEvent::MouseMove, {130, 100}, Qt::NoButton);
    press(view, Qt::Key_W);
    CHECK(read().node("A")->position.x != doctest::Approx(0));
    CHECK(read().node("B")->position.x - read().node("A")->position.x == doctest::Approx(400));
    run("undo");
    pump();
    reselect();
    key(view, QEvent::KeyPress, Qt::Key_W);
    sceneMouse(view, QEvent::MouseMove, {100, 100}, Qt::NoButton);
    QElapsedTimer held;
    held.start();
    while (held.elapsed() < 300)
        pump();
    sceneMouse(view, QEvent::MouseMove, {120, 100}, Qt::NoButton);
    key(view, QEvent::KeyRelease, Qt::Key_W);
    CHECK(read().node("A")->position.x != doctest::Approx(0));
    run("undo");
    pump();
    reselect();

    // R: further from the centre spreads the pair apart, never pulls them into each other.
    press(view, Qt::Key_R);
    sceneMouse(view, QEvent::MouseMove, {700, 0}, Qt::NoButton);
    const double wide = b->pos().x() - a->pos().x();
    sceneMouse(view, QEvent::MouseMove, {1200, 0}, Qt::NoButton);
    CHECK(b->pos().x() - a->pos().x() > wide);
    sceneMouse(view, QEvent::MouseMove, {285, 0}, Qt::NoButton);
    CHECK(b->pos().x() - a->pos().x() >= 170.0 + 8.0 - 0.01);
    press(view, Qt::Key_Escape);
    CHECK(a->pos() == QPointF(0, 0));
    CHECK(b->pos() == QPointF(400, 0));
}

TEST_CASE("I opens a Group node's group, U and the path bar lead back out")
{
    run("newScene");
    run("gnCreateGroup", {{"args", {"Outer"}}});
    run("gnCreateGroup", {{"args", {"Mid"}}});
    run("gnCreateGroup", {{"args", {"Inner"}}});
    std::string midNode = run("gnAddNode", {{"args", {"Outer", "Group"}}}).get<std::string>();
    run("gnSetValue", {{"args", {"Outer", midNode + ".group", "Mid"}}});
    std::string innerNode = run("gnAddNode", {{"args", {"Mid", "Group"}}}).get<std::string>();
    run("gnSetValue", {{"args", {"Mid", innerNode + ".group", "Inner"}}});

    QMainWindow win;
    ui::NodeEditor* editor = openOn(win, "Outer");
    auto* view = editor->findChild<QGraphicsView*>();
    auto crumbs = [editor] {
        std::vector<QString> out;
        for (QToolButton* b : editor->findChildren<QToolButton*>())
            if (b->autoRaise() && b->isVisibleTo(editor))
                out.push_back(b->text());
        return out;
    };
    CHECK(crumbs().empty());

    editor->focusNode(midNode);
    press(view, Qt::Key_I);
    CHECK(editor->group() == "Mid");
    editor->focusNode(innerNode);
    press(view, Qt::Key_I);
    CHECK(editor->group() == "Inner");
    CHECK(crumbs() == std::vector<QString>{"Outer", "Mid"});

    press(view, Qt::Key_U);
    CHECK(editor->group() == "Mid");
    CHECK(crumbs() == std::vector<QString>{"Outer"});
    CHECK(view->scene()->selectedItems().size() == 1);

    for (QToolButton* b : editor->findChildren<QToolButton*>())
        if (b->autoRaise() && b->text() == "Outer")
            b->click();
    pump();
    CHECK(editor->group() == "Outer");
    CHECK(crumbs().empty());

    // Arriving without a path, U still finds the group that runs this one.
    editor->setGroup("Inner");
    pump();
    editor->openParentGroup();
    pump();
    CHECK(editor->group() == "Mid");
    editor->openParentGroup();
    pump();
    CHECK(editor->group() == "Outer");
    CHECK(editor->parentGroup().isEmpty());
}

TEST_CASE("a number on a node scrubs in one undo step, Ctrl scrubs finer, and a double-click types it")
{
    run("newScene");
    run("gnCreateGroup", {{"args", {"G"}}});
    run("gnMoveNodes", {{"args", {"G"}}, {"positions", {{"GroupOutput", {700, 0}}, {"GroupInput", {-300, 0}}}}});
    run("gnAddNode", {{"args", {"G", "Math"}}, {"position", {0, 0}}, {"name", "M"}});
    run("gnSetValue", {{"args", {"G", "M.a", 1.0}}});
    QMainWindow win;
    ui::NodeEditor* editor = openOn(win, "G");
    auto* view = editor->findChild<QGraphicsView*>();
    // The a row: under the header, the outputs, the props, then the inputs in order.
    QPointF a;
    json info = run("gnGroupInfo", {{"args", {"G"}}});
    for (const json& n : info["nodes"])
        if (n["name"] == "M")
            for (size_t i = 0; i < n["inputs"].size(); ++i)
                if (n["inputs"][i]["id"] == "a")
                    a = QPointF(85, 24 + 20.0 * double(n["outputs"].size() + n["props"].size() + i) + 10);
    REQUIRE(a != QPointF());
    auto value = [] { return gn::readGroup(*gn::findGroupNode(scene::Graph::current(), "G")).node("M")->values.value("a", 0.0); };
    const double px = 1.0 / view->transform().m11();

    dragInView(view, a, a + QPointF(100, 0) * px);
    const double scrubbed = value();
    CHECK(scrubbed > 1.5);
    CHECK(gn::readGroup(*gn::findGroupNode(scene::Graph::current(), "G")).node("M")->position.x == doctest::Approx(0.0));
    run("undo");
    pump();
    CHECK(value() == doctest::Approx(1.0));

    sceneMouse(view, QEvent::MouseButtonPress, a, Qt::LeftButton);
    for (int i = 1; i <= 4; ++i)
        sceneMouse(view, QEvent::MouseMove, a + QPointF(25.0 * i, 0) * px, Qt::LeftButton, Qt::ControlModifier);
    sceneMouse(view, QEvent::MouseButtonRelease, a + QPointF(100, 0) * px, Qt::NoButton, Qt::ControlModifier);
    CHECK(value() - 1.0 == doctest::Approx((scrubbed - 1.0) * 0.1).epsilon(0.05));
    run("undo");
    pump();

    sceneMouse(view, QEvent::MouseButtonPress, a, Qt::LeftButton);
    sceneMouse(view, QEvent::MouseButtonRelease, a, Qt::NoButton);
    sceneMouse(view, QEvent::MouseButtonDblClick, a, Qt::LeftButton);
    sceneMouse(view, QEvent::MouseButtonRelease, a, Qt::NoButton);
    auto* edit = view->viewport()->findChild<QLineEdit*>();
    REQUIRE(edit);
    edit->setText("3.5");
    press(edit, Qt::Key_Return);
    CHECK(value() == doctest::Approx(3.5));
    run("undo");
    pump();
    CHECK(value() == doctest::Approx(1.0));
}

TEST_CASE("a node with nothing linked shows its sockets even with unused ones hidden")
{
    run("newScene");
    run("gnCreateGroup", {{"args", {"G"}}});
    run("gnAddNode", {{"args", {"G", "Math"}}, {"position", {0, 400}}, {"name", "M"}});
    QMainWindow win;
    ui::NodeEditor* editor = openOn(win, "G");
    auto* view = editor->findChild<QGraphicsView*>();
    const double open = itemAt(view, {0, 400})->boundingRect().height();
    run("gnSetNodeFlags", {{"args", {"G", "M"}}, {"hideUnused", true}});
    pump();
    CHECK(itemAt(view, {0, 400})->boundingRect().height() == doctest::Approx(open));

    // The menu's flag items show their state for the selection.
    view->scene()->clearSelection();
    itemAt(view, {0, 400})->setSelected(true);
    pump();
    const ui::Action* hide = ui::actions::find("nodeEditor.toggleUnusedSockets");
    REQUIRE(hide);
    REQUIRE(hide->checked);
    CHECK(hide->checked());
    ui::actions::run(json("nodeEditor.toggleUnusedSockets"));
    pump();
    CHECK_FALSE(hide->checked());
}

TEST_CASE("F2 and a double-click on the title rename a node; Enter keeps, Esc cancels, an empty title shows the type's")
{
    run("newScene");
    run("gnCreateGroup", {{"args", {"G"}}});
    run("gnMoveNodes", {{"args", {"G"}}, {"positions", {{"GroupOutput", {700, 0}}, {"GroupInput", {-300, 0}}}}});
    run("gnAddNode", {{"args", {"G", "Math"}}, {"position", {0, 0}}, {"name", "M"}});
    QMainWindow win;
    ui::NodeEditor* editor = openOn(win, "G");
    auto* view = editor->findChild<QGraphicsView*>();
    auto label = [] { return gn::readGroup(*gn::findGroupNode(scene::Graph::current(), "G")).node("M")->label; };

    selectNode(view, "M");
    press(view, Qt::Key_F2);
    auto* edit = qobject_cast<QLineEdit*>(editor->inPlaceEditor());
    REQUIRE(edit);
    CHECK(edit->text() == "Math");
    edit->setText("Height Scale");
    press(edit, Qt::Key_Return);
    CHECK(label() == "Height Scale");
    CHECK(editor->inPlaceEditor() == nullptr);
    // The name stays for links and scripts.
    REQUIRE(gn::readGroup(*gn::findGroupNode(scene::Graph::current(), "G")).node("M"));

    QPointF title(60, 12);
    sceneMouse(view, QEvent::MouseButtonPress, title, Qt::LeftButton);
    sceneMouse(view, QEvent::MouseButtonRelease, title, Qt::NoButton);
    sceneMouse(view, QEvent::MouseButtonDblClick, title, Qt::LeftButton);
    sceneMouse(view, QEvent::MouseButtonRelease, title, Qt::NoButton);
    edit = qobject_cast<QLineEdit*>(editor->inPlaceEditor());
    REQUIRE(edit);
    CHECK(edit->text() == "Height Scale");
    edit->setText("Discarded");
    press(edit, Qt::Key_Escape);
    CHECK(label() == "Height Scale");
    CHECK(editor->inPlaceEditor() == nullptr);

    // Typing the type's own label, or nothing, drops the label.
    selectNode(view, "M");
    press(view, Qt::Key_F2);
    edit = qobject_cast<QLineEdit*>(editor->inPlaceEditor());
    REQUIRE(edit);
    edit->setText("");
    press(edit, Qt::Key_Return);
    CHECK(label().empty());
    run("undo");
    pump();
    CHECK(label() == "Height Scale");
    run("undo");
    pump();
    CHECK(label().empty());
}

TEST_CASE("notes: Add Note types one in place, the Add menu finds it as a sticky, and its text edits on double-click")
{
    run("newScene");
    run("gnCreateGroup", {{"args", {"G"}}});
    run("gnMoveNodes", {{"args", {"G"}}, {"positions", {{"GroupOutput", {700, 0}}, {"GroupInput", {-300, 0}}}}});
    QMainWindow win;
    ui::NodeEditor* editor = openOn(win, "G");
    auto* view = editor->findChild<QGraphicsView*>();
    auto frames = [] { return gn::readGroup(*gn::findGroupNode(scene::Graph::current(), "G")).frames; };

    ui::actions::run(json("nodeEditor.addNote"));
    pump();
    auto* text = qobject_cast<QPlainTextEdit*>(editor->inPlaceEditor());
    REQUIRE(text);
    // Esc adds nothing.
    text->setPlainText("Gone");
    press(text, Qt::Key_Escape);
    CHECK(frames().empty());

    ui::actions::run(json("nodeEditor.addNote"));
    pump();
    text = qobject_cast<QPlainTextEdit*>(editor->inPlaceEditor());
    REQUIRE(text);
    text->setPlainText("Seed drives the scatter.\nKeep it under 100.");
    press(text, Qt::Key_Return, Qt::ControlModifier);
    REQUIRE(frames().size() == 1);
    gn::GFrame note = frames()[0];
    CHECK(note.text == "Seed drives the scatter.\nKeep it under 100.");
    CHECK(note.label == "Note");
    CHECK(note.nodes.empty());
    CHECK(note.size.y > 22.0 + 2 * 14.0);

    // A double-click on its text opens it again; Ctrl+Enter keeps the edit, one undo step each.
    QPointF body(note.position.x + 40, note.position.y + 32);
    sceneMouse(view, QEvent::MouseButtonPress, body, Qt::LeftButton);
    sceneMouse(view, QEvent::MouseButtonRelease, body, Qt::NoButton);
    sceneMouse(view, QEvent::MouseButtonDblClick, body, Qt::LeftButton);
    sceneMouse(view, QEvent::MouseButtonRelease, body, Qt::NoButton);
    text = qobject_cast<QPlainTextEdit*>(editor->inPlaceEditor());
    REQUIRE(text);
    CHECK(text->toPlainText() == "Seed drives the scatter.\nKeep it under 100.");
    text->setPlainText("Edited");
    press(text, Qt::Key_Return, Qt::ControlModifier);
    CHECK(frames()[0].text == "Edited");
    run("undo");
    pump();
    CHECK(frames()[0].text == "Seed drives the scatter.\nKeep it under 100.");
    run("undo");
    pump();
    CHECK(frames().empty());

    // The Add menu lists the note under Layout, found by its other names.
    for (const char* word : {"note", "comment", "sticky", "annotation"})
    {
        CAPTURE(word);
        press(view, Qt::Key_Tab);
        QWidget* popup = QApplication::activePopupWidget();
        REQUIRE(popup);
        auto* search = popup->findChild<QLineEdit*>();
        REQUIRE(search);
        search->setText(word);
        auto* list = popup->findChild<QListWidget*>();
        REQUIRE(list);
        REQUIRE(list->count() > 0);
        CHECK(list->item(0)->text() == "Layout / Note");
        QKeyEvent enter(QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier);
        QApplication::sendEvent(search, &enter);
        pump();
        text = qobject_cast<QPlainTextEdit*>(editor->inPlaceEditor());
        REQUIRE(text);
        press(text, Qt::Key_Escape);
    }
    CHECK(frames().empty());
}

TEST_CASE("the scene backend renames scene nodes and keeps frames")
{
    run("newScene");
    run("polyCube", {{"name", "Box"}});
    run("select", {{"args", {"Box"}}});
    QMainWindow win;
    auto* editor = new ui::NodeEditor(&win, ui::kSceneGraphBackend);
    win.setCentralWidget(editor);
    win.resize(1000, 700);
    win.show();
    editor->setGroup("Selection");
    pump();
    auto* view = editor->findChild<QGraphicsView*>();
    REQUIRE(view);
    view->setFocus();
    pump();
    view->scene()->clearSelection();
    for (QGraphicsItem* i : view->scene()->items())
        if (i->flags() & QGraphicsItem::ItemIsSelectable)
        {
            i->setSelected(true);
            break;
        }
    ui::actions::run(json("nodeEditor.renameNode"));
    pump();
    auto* edit = qobject_cast<QLineEdit*>(editor->inPlaceEditor());
    REQUIRE(edit);
    const std::string before = edit->text().toStdString();
    edit->setText("Crate");
    press(edit, Qt::Key_Return);
    CHECK(scene::Graph::current().find("Crate"));
    CHECK_FALSE(scene::Graph::current().find(before));
    run("undo");
    pump();
    CHECK(scene::Graph::current().find(before));

    json frames = json::array({{{"label", "Note"}, {"position", {0, 0}}, {"size", {200, 100}}, {"text", "Scene note"}, {"nodes", {before}}}});
    run("sceneGraphSetFrames", {{"args", {"Selection", frames}}});
    json info = run("sceneGraphInfo", {{"args", {"Selection"}}});
    REQUIRE(info["definition"]["frames"].size() == 1);
    CHECK(info["definition"]["frames"][0]["text"] == "Scene note");
    CHECK(info["definition"]["frames"][0]["nodes"].size() == 1);
    run("sceneGraphRenameNode", {{"args", {"Selection", before, "Crate"}}});
    info = run("sceneGraphInfo", {{"args", {"Selection"}}});
    CHECK(info["definition"]["frames"][0]["nodes"][0].get<std::string>().find("Crate") != std::string::npos);
}

TEST_CASE("notes and empty frames select by their title, and copy, paste, duplicate and delete in every backend")
{
    registerTexGraphUi();
    struct Case
    {
        const char* backend;
        const char* group;
    };
    for (const Case& c : {Case{ui::kGeometryNodesBackend, "G"}, Case{ui::kTextureGraphBackend, "Rock"}, Case{ui::kSceneGraphBackend, "Selection"}})
    {
        CAPTURE(c.backend);
        run("newScene");
        run("gnCreateGroup", {{"args", {"G"}}});
        run("gnAddNode", {{"args", {"G", "Value"}}, {"position", {0, 300}}, {"name", "V"}});
        run("texCreateSet", {{"args", {"Rock"}}, {"resolution", 16}});
        run("polyCube", {{"name", "Box"}});
        run("select", {{"args", {"Box"}}});

        QMainWindow win;
        auto* editor = new ui::NodeEditor(&win, c.backend);
        win.setCentralWidget(editor);
        win.resize(1000, 700);
        win.show();
        win.activateWindow();
        const ui::GraphBackend& b = editor->backend();
        REQUIRE(b.id() == c.backend);
        // The hint names the zip tie key as bound, not a fixed letter.
        const QString zip = ui::Hotkeys::get().keyFor("nodeEditor.zipTieOn");
        if (std::string(c.backend) != ui::kSceneGraphBackend)
        {
            CHECK(b.canvasHint().contains("Hold " + (zip.isEmpty() ? QString("(unbound)") : zip) + " and drag"));
            CHECK_FALSE(b.canvasHint().contains("Hold Z"));
        }
        auto frames = [&] {
            json info = run(b.command("GroupInfo").c_str(), {{"args", {c.group}}});
            return info["definition"].value("frames", json::array());
        };
        const json note = {{"label", "Note"}, {"position", {-200, -600}}, {"size", {240, 90}}, {"text", "Keep it under 100."}, {"color", "light"}};
        run(b.command("SetFrames").c_str(), {{"args", {c.group, json::array({note})}}});
        editor->setGroup(c.group);
        pump();
        auto* view = editor->findChild<QGraphicsView*>();
        REQUIRE(view);
        view->setFocus();
        pump();
        REQUIRE(frames().size() == 1);

        // A click on the title selects the note (and only it); copy and paste give a second one.
        const QPointF title(-100, -590);
        sceneMouse(view, QEvent::MouseButtonPress, title, Qt::LeftButton);
        sceneMouse(view, QEvent::MouseButtonRelease, title, Qt::NoButton);
        ui::actions::run(json("nodeEditor.copy"));
        CHECK(QApplication::clipboard()->text().contains("Keep it under 100."));
        ui::actions::run(json("nodeEditor.paste"));
        pump();
        json now = frames();
        REQUIRE(now.size() == 2);
        CHECK(now[1]["text"] == "Keep it under 100.");
        CHECK(now[1].value("nodes", json::array()).empty());

        // The pasted note is selected: duplicate puts a copy beside it, delete takes the copy away, undo brings it back.
        ui::actions::run(json("nodeEditor.duplicate"));
        pump();
        now = frames();
        REQUIRE(now.size() == 3);
        CHECK(now[2]["position"][0].get<double>() == doctest::Approx(now[1]["position"][0].get<double>() + 40.0));
        ui::actions::run(json("nodeEditor.delete"));
        pump();
        CHECK(frames().size() == 2);
        run("undo");
        pump();
        CHECK(frames().size() == 3);
    }

    // With nodes: a node and a note copied together paste together.
    run("newScene");
    run("gnCreateGroup", {{"args", {"G"}}});
    run("gnAddNode", {{"args", {"G", "Value"}}, {"position", {0, 300}}, {"name", "V"}});
    run("gnSetFrames", {{"args", {"G", json::array({{{"label", "Note"}, {"position", {-200, -600}}, {"size", {240, 90}}, {"text", "Both"}}})}}});
    QMainWindow win;
    ui::NodeEditor* editor = openOn(win, "G");
    auto* view = editor->findChild<QGraphicsView*>();
    selectNode(view, "V");
    sceneMouse(view, QEvent::MouseButtonPress, {-100, -590}, Qt::LeftButton, Qt::ShiftModifier);
    sceneMouse(view, QEvent::MouseButtonRelease, {-100, -590}, Qt::NoButton, Qt::ShiftModifier);
    ui::actions::run(json("nodeEditor.copy"));
    const QString text = QApplication::clipboard()->text();
    CHECK(text.contains(gn::kClipboardFormat));
    CHECK(text.contains("Both"));
    ui::actions::run(json("nodeEditor.paste"));
    pump();
    gn::Group g = gn::readGroup(*gn::findGroupNode(scene::Graph::current(), "G"));
    CHECK(g.nodes.size() == 4);
    REQUIRE(g.frames.size() == 2);
    // The note keeps its place relative to the node it was copied with.
    const gn::GNode* pasted = nullptr;
    for (const gn::GNode& n : g.nodes)
        if (n.type == "Value" && n.name != "V")
            pasted = &n;
    REQUIRE(pasted);
    CHECK(g.frames[1].position.y - pasted->position.y == doctest::Approx(-600.0 - 300.0).epsilon(0.01));
}

TEST_CASE("Shift extends the selection, Shift+right-drag adds reroutes, and a node's choices edit on the node")
{
    run("newScene");
    run("gnCreateGroup", {{"args", {"G"}}});
    run("gnMoveNodes", {{"args", {"G"}}, {"positions", {{"GroupOutput", {700, 0}}, {"GroupInput", {-300, 0}}}}});
    run("gnAddNode", {{"args", {"G", "Math"}}, {"position", {0, 300}}, {"name", "M"}});
    run("gnAddNode", {{"args", {"G", "Math"}}, {"position", {300, 300}}, {"name", "N"}});
    QMainWindow win;
    ui::NodeEditor* editor = openOn(win, "G");
    auto* view = editor->findChild<QGraphicsView*>();
    auto selectedCount = [&] {
        size_t n = 0;
        for (QGraphicsItem* i : view->scene()->items())
            n += (i->flags() & QGraphicsItem::ItemIsSelectable) && i->isSelected() && i->boundingRect().width() > 100;
        return n;
    };
    auto click = [&](QPointF at, Qt::KeyboardModifiers mods) {
        sceneMouse(view, QEvent::MouseButtonPress, at, Qt::LeftButton, mods);
        sceneMouse(view, QEvent::MouseButtonRelease, at, Qt::NoButton, mods);
    };
    click(QPointF(85, 300 + 12), Qt::NoModifier);
    CHECK(selectedCount() == 1);
    click(QPointF(385, 300 + 12), Qt::ShiftModifier);
    CHECK(selectedCount() == 2);
    click(QPointF(385, 300 + 12), Qt::ShiftModifier);
    CHECK(selectedCount() == 1);
    dragInView(view, QPointF(280, 280), QPointF(500, 450), Qt::ShiftModifier);
    CHECK(selectedCount() == 2);

    // Shift+right-drag across the GroupInput-GroupOutput wire puts a reroute on it.
    std::vector<QGraphicsPathItem*> before = wires(view);
    REQUIRE(before.size() == 1);
    const QPointF mid = before[0]->path().pointAtPercent(0.5);
    auto right = [&](QEvent::Type type, QPointF at, Qt::MouseButtons buttons) {
        QPoint p = view->mapFromScene(at);
        QMouseEvent e(type, QPointF(p), QPointF(view->viewport()->mapToGlobal(p)), type == QEvent::MouseMove ? Qt::NoButton : Qt::RightButton,
                      buttons, Qt::ShiftModifier);
        QApplication::sendEvent(view->viewport(), &e);
        pump();
    };
    right(QEvent::MouseButtonPress, mid + QPointF(0, -40), Qt::RightButton);
    right(QEvent::MouseMove, mid + QPointF(0, 40), Qt::RightButton);
    right(QEvent::MouseButtonRelease, mid + QPointF(0, 40), Qt::NoButton);
    CHECK(gn::readGroup(*gn::findGroupNode(scene::Graph::current(), "G")).firstOfType(gn::kRerouteType) != nullptr);

    // M's props come after its one output: operation, then the clamp check.
    auto value = [](const char* prop) {
        return gn::readGroup(*gn::findGroupNode(scene::Graph::current(), "G")).node("M")->values.value(prop, json()).dump();
    };
    click(QPointF(85, 300 + 24 + 20.0 * 2 + 10), Qt::NoModifier);
    CHECK(value("clamp") == "\"true\"");
    run("undo");
    pump();
    CHECK(value("clamp") != "\"true\"");
}

TEST_CASE("geometry node groups rename with their users and delete only when unused")
{
    registerTexGraphUi();
    run("newScene");
    run("gnCreateGroup", {{"args", {"G"}}});
    run("gnAddNode", {{"args", {"G", "Math"}}, {"position", {0, 0}}, {"name", "M"}});
    run("gnGroupNodes", {{"args", {"G", "M"}}, {"name", "Inner"}});
    REQUIRE(gn::findGroupNode(scene::Graph::current(), "Inner"));
    auto runsIn = [](const char* group) {
        for (const gn::GNode& n : gn::readGroup(*gn::findGroupNode(scene::Graph::current(), "G")).nodes)
            if (gn::runsGroup(n.type))
                return n.values.value("group", std::string()) == group;
        return false;
    };
    CHECK(runsIn("Inner"));
    run("gnRenameGroup", {{"args", {"Inner", "Core"}}});
    CHECK(gn::findGroupNode(scene::Graph::current(), "Core"));
    CHECK_FALSE(gn::findGroupNode(scene::Graph::current(), "Inner"));
    CHECK(runsIn("Core"));
    CHECK_THROWS(run("gnDeleteGroup", {{"args", {"Core"}}}));
    run("undo");
    CHECK(gn::findGroupNode(scene::Graph::current(), "Inner"));
    CHECK(runsIn("Inner"));

    run("gnCreateGroup", {{"args", {"Spare"}}});
    run("gnDeleteGroup", {{"args", {"Spare"}}});
    CHECK_FALSE(gn::findGroupNode(scene::Graph::current(), "Spare"));
}

TEST_CASE("a graph image covers the graph at the picked scale and leaves the selection alone")
{
    run("newScene");
    run("gnCreateGroup", {{"args", {"G"}}});
    run("gnMoveNodes", {{"args", {"G"}}, {"positions", {{"GroupOutput", {400, 0}}, {"GroupInput", {-300, 0}}}}});
    QMainWindow win;
    ui::NodeEditor* editor = openOn(win, "G");
    auto* canvas = dynamic_cast<ui::NodeCanvas*>(editor->findChild<QGraphicsView*>());
    REQUIRE(canvas);
    using Area = ui::NodeCanvas::ImageArea;
    CHECK(canvas->imageRect(Area::Selection).isEmpty());
    const QRectF all = canvas->imageRect(Area::Graph);
    REQUIRE(all.width() > 700.0);

    QGraphicsItem* picked = nullptr;
    for (QGraphicsItem* i : canvas->scene()->items())
        if (!picked && (i->flags() & QGraphicsItem::ItemIsSelectable))
            picked = i;
    REQUIRE(picked);
    picked->setSelected(true);
    const QRectF part = canvas->imageRect(Area::Selection);
    CHECK(!part.isEmpty());
    CHECK(part.width() < all.width());

    const QImage canvasImage = canvas->renderImage(all, 2.0, false);
    CHECK(canvasImage.width() == int(std::ceil(all.width() * 2.0)));
    CHECK(canvasImage.height() == int(std::ceil(all.height() * 2.0)));
    CHECK(qAlpha(canvasImage.pixel(1, 1)) == 255);
    const QImage clear = canvas->renderImage(all, 1.0, true);
    CHECK(qAlpha(clear.pixel(1, 1)) == 0);
    int drawn = 0;
    for (int y = 0; y < clear.height(); y += 4)
        for (int x = 0; x < clear.width(); x += 4)
            drawn += qAlpha(clear.pixel(x, y)) > 0;
    CHECK(drawn > 100);
    CHECK(picked->isSelected());
}
