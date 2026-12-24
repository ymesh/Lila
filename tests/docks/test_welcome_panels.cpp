#include <doctest/doctest.h>

#include "TestUtil.h"

#include "core/MainQueue.h"
#include "core/PrefStore.h"
#include "ops/Command.h"
#include "scene/Graph.h"
#include "scene/Node.h"
#include "scene/SceneCommands.h"
#include "ui/DisplayLayersPanel.h"
#include "ui/SetsUi.h"
#include "ui/MaterialEditor.h"
#include "ui/SceneDialogs.h"

#include <QAction>
#include <QApplication>
#include <QContextMenuEvent>
#include <QFile>
#include <QKeyEvent>
#include <QHelpEvent>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMenu>
#include <QMouseEvent>
#include <QPointer>
#include <QPushButton>
#include <QScrollBar>
#include <QSplitter>
#include <QTemporaryDir>
#include <QTimer>
#include <QToolButton>
#include <QToolTip>
#include <QTreeWidget>

#include <map>

using namespace lila;
using json = nlohmann::json;
using namespace dockstest;

namespace
{
void registerWelcomeUi()
{
    mainq::init();
    ops::registerBuiltins();
    scene::types::registerBuiltins();
    scene::registerCommands();
    ui::registerMaterialUi();
}

void pressOutside(QWidget* dialog)
{
    QWidget other;
    other.setGeometry(dialog->geometry().right() + 40, dialog->geometry().bottom() + 40, 50, 50);
    other.show();
    const QPointF global = QPointF(other.geometry().center());
    QMouseEvent press(QEvent::MouseButtonPress, QPointF(10, 10), global, Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(&other, &press);
    pump();
}
} // namespace

TEST_CASE("welcome dialog groups example cards under headers that remember being collapsed, and ignores clicks outside")
{
    PrefStore::get().set("general", "/welcomeCollapsedGroups", json::array({"scenes"}));
    QPointer<ui::StartupDialog> welcome = new ui::StartupDialog({}, true, nullptr);
    welcome->present();
    pump();
    const QList<QListWidget*> groups = welcome->findChildren<QListWidget*>("welcomeExamples");
    REQUIRE(groups.size() >= 2);
    std::map<QString, QToolButton*> headers;
    for (QToolButton* b : welcome->findChildren<QToolButton*>())
        if (b->property("role").toString() == "sectionHeader")
            headers[b->text()] = b;
    REQUIRE(headers.contains("Scenes"));
    REQUIRE(headers.contains("Features"));
    CHECK_FALSE(headers["Scenes"]->isChecked());
    CHECK(headers["Features"]->isChecked());
    for (QListWidget* examples : groups)
    {
        // Each group is one column of whole cards, as tall as its cards: the column scrolls, never a group.
        CHECK_FALSE(examples->horizontalScrollBar()->isVisible());
        CHECK_FALSE(examples->verticalScrollBar()->isVisible());
        if (!examples->isVisible() || examples->count() < 2)
            continue;
        const QRect first = examples->visualItemRect(examples->item(0));
        CHECK(examples->visualItemRect(examples->item(1)).left() == first.left());
        CHECK(examples->visualItemRect(examples->item(1)).top() > first.top());
        for (int i = 0; i < examples->count(); ++i)
            CHECK(examples->viewport()->rect().contains(examples->visualItemRect(examples->item(i))));
    }
    // Collapsing a group hides its cards and is kept for the next showing.
    headers["Features"]->click();
    pump();
    const json collapsed = PrefStore::get().value("general", "/welcomeCollapsedGroups", json::array());
    CHECK(std::ranges::find(collapsed, json("features")) != collapsed.end());
    CHECK(std::ranges::find(collapsed, json("scenes")) != collapsed.end());
    headers["Scenes"]->click();
    pump();
    const json after = PrefStore::get().value("general", "/welcomeCollapsedGroups", json::array());
    CHECK(std::ranges::find(after, json("scenes")) == after.end());
    PrefStore::get().set("general", "/welcomeCollapsedGroups", json::array());

    pressOutside(welcome);
    REQUIRE(welcome);
    CHECK(welcome->isVisible());
    welcome->reject();
    pump();

    QPointer<ui::StartupDialog> recent = new ui::StartupDialog({}, false, nullptr);
    recent->present();
    pump();
    pressOutside(recent);
    CHECK((!recent || !recent->isVisible()));
    delete welcome.data();
    delete recent.data();
}

TEST_CASE("recent scenes: right-click removes a scene from the list and the pref, and keeps the file")
{
    QTemporaryDir dir;
    json files = json::array();
    for (const char* name : {"first.lila", "second.lila"})
    {
        QFile f(dir.filePath(name));
        REQUIRE(f.open(QIODevice::WriteOnly));
        files.push_back(f.fileName().toStdString());
    }
    for (const bool full : {true, false})
    {
        CAPTURE(full);
        int opened = 0;
        PrefStore::get().set("general", "/recentFiles", files);
        QPointer<ui::StartupDialog> dialog = new ui::StartupDialog({.open = [&opened](const std::filesystem::path&) { ++opened; }}, full, nullptr);
        dialog->present();
        pump();
        auto* list = dialog->findChild<QTreeWidget*>("startupRecent");
        REQUIRE(list);
        REQUIRE(list->topLevelItemCount() == 2);

        const QPoint at = list->visualItemRect(list->topLevelItem(1)).center();
        const QPointF global = list->viewport()->mapToGlobal(QPointF(at));
        const auto click = [&](Qt::MouseButton button) {
            QMouseEvent press(QEvent::MouseButtonPress, at, global, button, button, Qt::NoModifier);
            QApplication::sendEvent(list->viewport(), &press);
            QMouseEvent release(QEvent::MouseButtonRelease, at, global, button, Qt::NoButton, Qt::NoModifier);
            QApplication::sendEvent(list->viewport(), &release);
        };
        click(Qt::RightButton);
        pump();
        REQUIRE(dialog);
        REQUIRE(dialog->isVisible());
        REQUIRE(opened == 0);

        bool found = false;
        QTimer::singleShot(0, [&found] {
            auto* menu = qobject_cast<QMenu*>(QApplication::activePopupWidget());
            if (!menu)
                return;
            for (QAction* a : menu->actions())
                if (a->text() == "Remove from Recents")
                {
                    found = true;
                    menu->setActiveAction(a);
                    QKeyEvent enter(QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier);
                    QApplication::sendEvent(menu, &enter);
                    return;
                }
            menu->close();
        });
        QContextMenuEvent rightClick(QContextMenuEvent::Mouse, at, global.toPoint());
        QApplication::sendEvent(list->viewport(), &rightClick);
        pump();

        CHECK(found);
        REQUIRE(dialog);
        CHECK(dialog->isVisible());
        CHECK(list->topLevelItemCount() == 1);
        CHECK(PrefStore::get().value("general", "/recentFiles", json::array()) == json::array({files[0]}));
        CHECK(QFile::exists(dir.filePath("second.lila")));

        // A left click still opens.
        PrefStore::get().set("general", "/recentFiles", files);
        delete dialog;
        dialog = new ui::StartupDialog({.open = [&opened](const std::filesystem::path&) { ++opened; }}, full, nullptr);
        dialog->present();
        pump();
        list = dialog->findChild<QTreeWidget*>("startupRecent");
        REQUIRE(list);
        click(Qt::LeftButton);
        pump();
        CHECK(opened == 1);
        delete dialog;
    }
    PrefStore::get().set("general", "/recentFiles", json::array());
}

TEST_CASE("recent scenes: a scene opening while the right-click menu is up deletes the dialog and its menu safely")
{
    QTemporaryDir dir;
    QFile f(dir.filePath("scene.lila"));
    REQUIRE(f.open(QIODevice::WriteOnly));
    PrefStore::get().set("general", "/recentFiles", json::array({f.fileName().toStdString()}));

    int opened = 0;
    ui::StartupDialog::Hooks hooks;
    // Loading a scene pumps events, which is when the closed dialog is deleted.
    hooks.open = [&opened](const std::filesystem::path&) {
        ++opened;
        pump();
    };
    QPointer<ui::StartupDialog> dialog = new ui::StartupDialog(std::move(hooks), true, nullptr);
    dialog->present();
    pump();
    auto* list = dialog->findChild<QTreeWidget*>("startupRecent");
    REQUIRE(list);
    REQUIRE(list->topLevelItemCount() == 1);
    list->setCurrentItem(list->topLevelItem(0));

    Q_EMIT list->itemActivated(list->topLevelItem(0), 0);
    const QPoint at = list->visualItemRect(list->topLevelItem(0)).center();
    QContextMenuEvent rightClick(QContextMenuEvent::Mouse, at, list->viewport()->mapToGlobal(at));
    QApplication::sendEvent(list->viewport(), &rightClick);
    QPointer<QMenu> menu = qobject_cast<QMenu*>(QApplication::activePopupWidget());
    CHECK(menu);
    pump();
    pump();

    CHECK(opened == 1);
    CHECK_FALSE(dialog);
    CHECK_FALSE(menu);
    PrefStore::get().set("general", "/recentFiles", json::array());
}

TEST_CASE("welcome dialog closes on Esc from the main window and from its close button")
{
    QWidget main;
    auto* field = new QLineEdit(&main);
    main.show();
    auto escTo = [](QWidget* w) {
        QKeyEvent press(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier);
        QApplication::sendEvent(w, &press);
        pump();
    };
    auto open = [&] {
        QPointer<ui::StartupDialog> welcome = new ui::StartupDialog({}, true, &main);
        welcome->present();
        pump();
        REQUIRE(welcome->isVisible());
        return welcome;
    };

    // The key goes to a widget of the main window, as when it holds the keyboard focus.
    QPointer<ui::StartupDialog> welcome = open();
    field->setFocus();
    escTo(field);
    CHECK((!welcome || !welcome->isVisible()));

    // A menu open over it takes Esc for itself.
    welcome = open();
    QMenu menu;
    menu.addAction("Item");
    menu.popup(main.geometry().center());
    pump();
    REQUIRE(QApplication::activePopupWidget() == &menu);
    escTo(&menu);
    REQUIRE(welcome);
    CHECK(welcome->isVisible());
    menu.close();
    pump();

    auto* close = welcome->findChild<QToolButton*>("welcomeClose");
    REQUIRE(close);
    CHECK(close->isVisible());
    CHECK(close->toolTip() == "Close (Esc)");
    // In the top right corner, inside the page margins.
    const QPoint corner = close->mapTo(welcome.data(), close->rect().topRight());
    CHECK(welcome->width() - corner.x() <= 24);
    CHECK(corner.y() <= 24);
    close->click();
    pump();
    CHECK((!welcome || !welcome->isVisible()));
    delete welcome.data();
}

TEST_CASE("material editor filters by name and shows icon-only buttons in order")
{
    registerWelcomeUi();
    ops::execute("newScene", json::object());
    for (const char* name : {"M_Brick", "M_Wood", "M_RedBRICK"})
        ops::execute("createMaterial", {{"args", {name}}});
    ui::MaterialEditor editor;
    editor.show();
    pump();
    auto* list = editor.findChild<QListWidget*>();
    QLineEdit* filter = nullptr;
    for (QLineEdit* e : editor.findChildren<QLineEdit*>())
        if (e->placeholderText() == "Filter")
            filter = e;
    REQUIRE(list);
    REQUIRE(filter);
    auto shown = [&] {
        QStringList out;
        for (int i = 0; i < list->count(); ++i)
            if (!list->item(i)->isHidden())
                out << list->item(i)->text();
        return out;
    };
    const qsizetype all = shown().size();
    filter->setText("brick");
    CHECK(shown() == QStringList{"M_Brick", "M_RedBRICK"});
    ops::execute("createMaterial", {{"args", {"M_Stone"}}});
    pump();
    CHECK(shown() == QStringList{"M_Brick", "M_RedBRICK"});
    filter->setText("m_*brick");
    CHECK(shown() == QStringList{"M_Brick", "M_RedBRICK"});
    filter->setText("*_b?ick wood");
    CHECK(shown() == QStringList{"M_Brick", "M_Wood"});
    filter->clear();
    CHECK(shown().size() == all + 1);

    const QRect row = list->visualItemRect(list->findItems("M_RedBRICK", Qt::MatchExactly).value(0));
    QHelpEvent hover(QEvent::ToolTip, row.center(), list->viewport()->mapToGlobal(row.center()));
    QApplication::sendEvent(list->viewport(), &hover);
    CHECK(QToolTip::text().contains("M_RedBRICK"));
    QToolTip::hideText();

    QStringList tips;
    for (QPushButton* b : editor.findChild<QWidget*>("materialEditorTop")->findChildren<QPushButton*>(Qt::FindDirectChildrenOnly))
        if (b->text().isEmpty() && !b->icon().isNull())
            tips << b->toolTip().section(' ', 0, 0).remove(':');
    CHECK(tips == QStringList{"Assign", "New", "Create", "Delete", "Show", "Select"});
}

TEST_CASE("material editor lists the read-only Default and filters unused and selection")
{
    registerWelcomeUi();
    ops::execute("newScene", json::object());
    PrefStore& prefs = PrefStore::get();
    for (const char* key : {"/materialEditor/hideReferenced", "/materialEditor/hideUnused", "/materialEditor/selectionOnly"})
        prefs.set("general", key, false);
    const std::string a = ops::execute("polyCube", json::object())[0], b = ops::execute("polyCube", json::object())[0];
    for (const char* name : {"M_Used", "M_Spare"})
        ops::execute("createMaterial", {{"args", {name}}});
    ops::execute("assignMaterial", {{"args", {"M_Used", a}}});
    ui::MaterialEditor editor;
    editor.show();
    pump();
    auto* list = editor.findChild<QListWidget*>();
    REQUIRE(list);
    auto shown = [&] {
        QStringList out;
        for (int i = 0; i < list->count(); ++i)
            if (!list->item(i)->isHidden())
                out << list->item(i)->text();
        return out;
    };
    CHECK(shown() == QStringList{"Default", "M_Spare", "M_Used"});
    CHECK(!(list->item(0)->flags() & Qt::ItemIsEditable));
    CHECK(list->currentItem()->text() == "M_Spare");

    QPushButton *assign = nullptr, *del = nullptr, *select = nullptr;
    for (QPushButton* p : editor.findChild<QWidget*>("materialEditorTop")->findChildren<QPushButton*>(Qt::FindDirectChildrenOnly))
    {
        const QString word = p->toolTip().section(' ', 0, 0).remove(':');
        (word == "Assign" ? assign : word == "Delete" ? del : word == "Select" ? select : p) = p;
    }
    REQUIRE((assign && del && select));
    list->setCurrentRow(0);
    pump();
    CHECK(assign->isEnabled());
    CHECK(select->isEnabled());
    CHECK(!del->isEnabled());
    select->click();
    pump();
    CHECK(ops::execute("ls", {{"selection", true}}) == json::array({b}));
    ops::execute("select", {{"args", {a}}});
    pump();
    CHECK(list->currentItem()->text() == "M_Used");
    list->setCurrentRow(0);
    assign->click();
    pump();
    CHECK(ops::execute("selectByMaterial", {{"args", {"M_Used"}}}).empty());

    ops::execute("assignMaterial", {{"args", {"M_Used", a}}});
    QAction *unused = nullptr, *selectionOnly = nullptr;
    for (QAction* act : editor.findChildren<QAction*>())
        (act->text() == "Hide Unused" ? unused : act->text() == "Selection Only" ? selectionOnly : act) = act;
    REQUIRE((unused && selectionOnly));
    unused->setChecked(true);
    CHECK(shown() == QStringList{"Default", "M_Used"});
    unused->setChecked(false);
    ops::execute("select", {{"args", {a}}});
    selectionOnly->setChecked(true);
    pump();
    CHECK(shown() == QStringList{"M_Used"});
    selectionOnly->setChecked(false);
    CHECK(shown().size() == 3);

    ops::execute("createMaterial", {{"args", {"M_Toon"}}, {"shadingModel", "toon"}, {"blendMode", "masked"}});
    pump();
    QAction *toon = nullptr, *opaque = nullptr;
    for (QAction* act : editor.findChildren<QAction*>())
        (act->text() == "Toon" ? toon : act->text() == "Opaque" ? opaque : act) = act;
    REQUIRE((toon && opaque));
    toon->setChecked(true);
    CHECK(shown() == QStringList{"M_Toon"});
    toon->setChecked(false);
    opaque->setChecked(true);
    CHECK(shown() == QStringList{"Default", "M_Spare", "M_Used"});
    opaque->setChecked(false);
    CHECK(shown().size() == 4);
}

TEST_CASE("material editor shows the read-only note only while Default is current")
{
    registerWelcomeUi();
    ops::execute("newScene", json::object());
    ops::execute("createMaterial", {{"args", {"Crate"}}});
    ui::MaterialEditor editor;
    editor.show();
    pump();
    auto notes = [&] {
        int visible = 0;
        for (QLabel* l : editor.findChildren<QLabel*>())
            if (l->text().startsWith("Built-in neutral") && l->isVisible())
                ++visible;
        return visible;
    };
    editor.showMaterial("Default");
    pump();
    CHECK(notes() == 1);
    // Checked before the event loop runs, as a script that switches and grabs in one call sees it.
    editor.showMaterial("Crate");
    CHECK(editor.findChild<QListWidget*>()->currentItem()->text() == "Crate");
    CHECK(notes() == 0);
    pump();
    CHECK(notes() == 0);
    editor.showMaterial("Default");
    pump();
    CHECK(notes() == 1);
}

TEST_CASE("material editor rows are wide enough for an indented instance's whole name")
{
    registerWelcomeUi();
    ops::execute("newScene", json::object());
    ops::execute("createMaterial", {{"args", {"M_Base"}}});
    const std::string name = "MI_House_Wall_Plaster_With_A_Name_Much_Wider_Than_The_List_It_Is_Shown_In";
    ops::execute("createMaterialInstance", {{"args", json::array({"M_Base", name})}});
    ui::MaterialEditor editor;
    editor.show();
    pump();
    auto* list = editor.findChild<QListWidget*>();
    REQUIRE(list);
    const auto found = list->findItems(QString::fromStdString(name), Qt::MatchExactly);
    REQUIRE(found.size() == 1);
    const QRect row = list->visualItemRect(found[0]);
    CHECK(row.width() >= list->fontMetrics().horizontalAdvance(found[0]->text()) + 18 + 4);
    CHECK(list->horizontalScrollBar()->maximum() >= row.width() - list->viewport()->width());
}

TEST_CASE("material editor's list grows by dragging the bar under it, and keeps its height")
{
    registerWelcomeUi();
    ops::execute("newScene", json::object());
    int dragged = 0;
    {
        ui::MaterialEditor editor;
        editor.resize(480, 900);
        editor.show();
        pump();
        auto* split = editor.findChild<QSplitter*>("materialEditorSplit");
        auto* list = editor.findChild<QListWidget*>();
        REQUIRE(split);
        const int before = list->height();
        QWidget* bar = split->handle(1);
        const QPointF at = QRectF(bar->rect()).center(), to = at + QPointF(0, 200);
        const QPointF from = bar->mapToGlobal(at), end = bar->mapToGlobal(to);
        QMouseEvent press(QEvent::MouseButtonPress, at, from, Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(bar, &press);
        QMouseEvent move(QEvent::MouseMove, to, end, Qt::NoButton, Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(bar, &move);
        QMouseEvent release(QEvent::MouseButtonRelease, bar->mapFromGlobal(end), end, Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
        QApplication::sendEvent(bar, &release);
        pump();
        dragged = list->height();
        CHECK(dragged == before + 200);
        editor.resize(480, 1000);
        pump();
        CHECK(list->height() == dragged);
        if (const QString out = qEnvironmentVariable("LILA_TEST_GRAB"); !out.isEmpty())
            editor.grab().save(out);
    }
    ui::MaterialEditor again;
    again.resize(480, 900);
    again.show();
    pump();
    CHECK(again.findChild<QListWidget*>()->height() == dragged);
    PrefStore::get().set("general", "/materialEditor/listHeight", 0);
}

TEST_CASE("display layers panel marks empty layers")
{
    registerWelcomeUi();
    ops::execute("newScene", json::object());
    ops::execute("createDisplayLayer", {{"empty", true}});
    ui::DisplayLayersPanel panel;
    panel.show();
    pump();
    auto* tree = panel.findChild<QTreeWidget*>();
    REQUIRE(tree);
    REQUIRE(tree->topLevelItemCount() == 1);
    const int last = tree->columnCount() - 1;
    CHECK_FALSE(tree->topLevelItem(0)->icon(last).isNull());
    CHECK(tree->topLevelItem(0)->text(1).isEmpty());
}

TEST_CASE("display layers: the panel narrows past its toolbar, whose labels drop to their icons")
{
    registerWelcomeUi();
    ops::execute("newScene", json::object());
    ui::DisplayLayersPanel panel;
    panel.resize(900, 300);
    panel.show();
    pump();
    QToolButton* add = nullptr;
    for (QToolButton* b : panel.findChildren<QToolButton*>())
        if (b->text() == "Add")
            add = b;
    REQUIRE(add);
    CHECK(add->toolButtonStyle() == Qt::ToolButtonTextBesideIcon);
    const int labelled = panel.sizeHint().width();
    CHECK(panel.minimumSizeHint().width() < labelled - 100);
    panel.resize(panel.minimumSizeHint().width(), 300);
    pump();
    CHECK(add->toolButtonStyle() == Qt::ToolButtonIconOnly);
}

TEST_CASE("quick select sets: the panel narrows past its toolbar, whose labels drop to their icons")
{
    registerWelcomeUi();
    ops::execute("newScene", json::object());
    ui::QuickSelectSetsPanel panel;
    panel.resize(900, 300);
    panel.show();
    pump();
    QToolButton* add = nullptr;
    for (QToolButton* b : panel.findChildren<QToolButton*>())
        if (b->text() == "Add")
            add = b;
    REQUIRE(add);
    CHECK(add->toolButtonStyle() == Qt::ToolButtonTextBesideIcon);
    const int labelled = panel.sizeHint().width();
    CHECK(panel.minimumSizeHint().width() < labelled - 100);
    panel.resize(panel.minimumSizeHint().width(), 300);
    pump();
    CHECK(add->toolButtonStyle() == Qt::ToolButtonIconOnly);
}
