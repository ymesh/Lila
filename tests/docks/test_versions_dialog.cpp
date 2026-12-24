#include <chrono>
#include <format>
#include <doctest/doctest.h>

#include "core/MainQueue.h"
#include "io/SceneFile.h"
#include "io/SceneHistory.h"
#include "ops/Command.h"
#include "scene/Graph.h"
#include "scene/Node.h"
#include "scene/SceneCommands.h"
#include "ui/SceneDialogs.h"

#include <QApplication>
#include <QPointer>
#include <QPushButton>
#include <QTreeWidget>

using namespace lila;
using json = nlohmann::json;
namespace fs = std::filesystem;
namespace history = io::history;

namespace
{
struct VersionsFixture
{
    fs::path scene;
    QPointer<ui::VersionsDialog> dialog;
    int opened = 0;

    /** hero.lila saved three times, with one more node each time: two backups behind the file. */
    VersionsFixture()
    {
        mainq::init();
        ops::registerBuiltins();
        scene::types::registerBuiltins();
        scene::registerCommands();
        if (!ops::find("saveScene"))
            io::registerCommands();
        // A folder per case: a scanner holding a file open would carry one case's versions into the next.
        static int cases = 0;
        const auto run = std::chrono::system_clock::now().time_since_epoch().count();
        const fs::path dir = fs::temp_directory_path() / "lila_tests" / "versions_dialog" / std::format("{}-{}", run, ++cases);
        fs::create_directories(dir);
        scene = dir / "hero.lila";

        ops::execute("newScene", json::object());
        for (const char* name : {"one", "two", "three"})
        {
            add(name);
            ops::execute("saveScene", {{"args", {scene.generic_string()}}});
        }
    }

    ~VersionsFixture()
    {
        delete dialog.data();
        ops::execute("newScene", json::object());
        std::error_code ec;
        fs::remove_all(history::autosaveFolder(scene), ec);
        fs::remove_all(history::backupFolder(scene), ec);
        fs::remove_all(scene.parent_path(), ec);
    }

    static void add(const std::string& name) { ops::execute("createNode", {{"args", {"transform"}}, {"name", name}}); }
    static bool has(const std::string& name) { return scene::Graph::current().find(name) != nullptr; }

    void show()
    {
        dialog = new ui::VersionsDialog(scene, {.opened = [this] { ++opened; }, .restored = {}}, nullptr);
        dialog->show();
        pump();
    }

    static void pump()
    {
        for (int i = 0; i < 5; ++i)
            QApplication::processEvents();
    }

    bool shown() const { return dialog && dialog->isVisible(); }
    QTreeWidget* list() const { return dialog->findChild<QTreeWidget*>(); }

    QTreeWidgetItem* row(const QString& kind, int nth = 0) const
    {
        for (int i = 0; i < list()->topLevelItemCount(); ++i)
            if (list()->topLevelItem(i)->text(0) == kind && nth-- == 0)
                return list()->topLevelItem(i);
        return nullptr;
    }

    QPushButton* button(const QString& text) const
    {
        for (QPushButton* b : dialog->findChildren<QPushButton*>())
            if (b->text() == text)
                return b;
        return nullptr;
    }

    void click(const QString& text)
    {
        button(text)->click();
        pump();
    }

    void open(QTreeWidgetItem* item)
    {
        REQUIRE(item);
        list()->setCurrentItem(item);
        click("Open");
        REQUIRE(shown());
    }
};
} // namespace

TEST_CASE("versions: opening one after another keeps the list on the same scene")
{
    VersionsFixture f;
    f.show();
    REQUIRE(f.row("Saved"));
    CHECK(f.row("Saved")->text(3) == "Open now");
    CHECK_FALSE(f.button("Go Back")->isEnabled());

    for (int i = 0; i < 2; ++i)
    {
        CAPTURE(i);
        f.open(f.row("Backup", i));
        CHECK(f.row("Backup", i)->text(3) == "Open now");
        CHECK(f.list()->currentItem() == f.row("Backup", i));
        CHECK(io::versionSource().scene == f.scene);
        // Only looked at, so there is nothing to save and nothing to keep.
        CHECK_FALSE(io::modified());
        CHECK(f.row("Unsaved") == nullptr);
    }
    CHECK(f.row("Backup", 0)->text(3) == "Viewed");
    CHECK(f.opened == 2);
    CHECK_FALSE(f.has("three"));

    f.click("Go Back");
    CHECK(io::currentPath() == f.scene);
    CHECK_FALSE(io::modified());
    CHECK(f.has("three"));
    CHECK_FALSE(f.button("Go Back")->isEnabled());
}

TEST_CASE("versions: unsaved work comes back with Go Back")
{
    VersionsFixture f;
    f.add("wip");
    f.show();
    REQUIRE(f.row("Current"));
    f.open(f.row("Backup"));
    CHECK_FALSE(f.has("wip"));
    CHECK(f.row("Current") == nullptr);
    CHECK(f.row("Unsaved"));

    f.click("Go Back");
    CHECK(f.has("wip"));
    CHECK(io::currentPath() == f.scene);
    CHECK(io::modified());

    // Going back and forth doesn't write the same work again; new edits do get kept.
    f.open(f.row("Backup"));
    CHECK(f.row("Unsaved", 1) == nullptr);
    f.click("Go Back");
    CHECK(f.has("wip"));
    f.add("more");
    f.open(f.row("Backup"));
    CHECK(f.row("Unsaved", 1));
    f.click("Go Back");
    CHECK(f.has("more"));
    CHECK(io::modified());
}

TEST_CASE("versions: edits to an opened version are kept when another opens")
{
    VersionsFixture f;
    f.show();
    f.open(f.row("Backup", 0));
    f.add("tweak");
    f.open(f.row("Backup", 1));
    CHECK_FALSE(f.has("tweak"));
    f.open(f.row("Unsaved"));
    CHECK(f.has("tweak"));
    CHECK(io::currentPath().empty());
    f.click("Go Back");
    CHECK(io::currentPath() == f.scene);
    CHECK_FALSE(f.has("tweak"));
}

TEST_CASE("versions: an untitled scene's unsaved work comes back too")
{
    VersionsFixture f;
    std::error_code ec;
    fs::remove_all(history::autosaveFolder({}), ec);
    ops::execute("newScene", json::object());
    f.scene.clear();
    f.add("wip");
    f.show();
    io::keepUnsaved({});
    delete f.dialog.data();
    f.add("later");
    f.show();
    f.open(f.row("Unsaved"));
    CHECK_FALSE(f.has("later"));
    f.click("Go Back");
    CHECK(f.has("later"));
    CHECK(io::modified());
}

TEST_CASE("versions: Restore makes a version the scene without writing it")
{
    VersionsFixture f;
    f.show();
    const auto written = fs::last_write_time(f.scene);
    SUBCASE("the open one, with the edits made to it")
    {
        f.open(f.row("Backup"));
        f.add("tweak");
        f.click("Restore");
        CHECK(f.has("tweak"));
    }
    SUBCASE("one that is not open, keeping the unsaved work it replaces")
    {
        f.add("wip");
        f.list()->setCurrentItem(f.row("Backup"));
        f.click("Restore");
        CHECK_FALSE(f.has("wip"));
        CHECK(history::entries(history::autosaveFolder(f.scene), "hero", "unsaved").size() == 1);
    }
    CHECK_FALSE(f.shown());
    CHECK(io::currentPath() == f.scene);
    CHECK(io::modified());
    CHECK_FALSE(f.has("three"));
    CHECK(fs::last_write_time(f.scene) == written);
    CHECK(io::versionSource().file.empty());
}

TEST_CASE("versions: the dialog closes when another scene opens")
{
    VersionsFixture f;
    f.show();
    f.open(f.row("Backup"));
    ops::execute("newScene", json::object());
    f.pump();
    CHECK_FALSE(f.shown());
}
