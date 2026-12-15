#include <doctest/doctest.h>

#include "core/Paths.h"
#include "core/PrefStore.h"
#include "ui/Actions.h"
#include "ui/Controls.h"
#include "ui/Docs.h"
#include "ui/Guide.h"
#include "ui/GuideDrawer.h"

#include <QApplication>
#include <QElapsedTimer>
#include <QLabel>
#include <QLineEdit>
#include <QMainWindow>
#include <QToolBar>
#include <QToolButton>

#include <filesystem>
#include <set>

using namespace lila;
using namespace lila::ui;
namespace fs = std::filesystem;

namespace
{
using json = nlohmann::json;

guide::Goal goal(std::string id, std::string title, std::vector<std::string> keywords, std::string summary = {})
{
    return {.id = std::move(id),
            .area = "level",
            .title = std::move(title),
            .summary = std::move(summary),
            .keywords = std::move(keywords),
            .steps = {{.action = "test.guide.a", .label = "Terrain Tool", .why = "Sculpt the height"}}};
}

void pump()
{
    for (int i = 0; i < 5; ++i)
        QApplication::processEvents();
}
} // namespace

TEST_CASE("guide search matches word starts, weighs titles over keywords over text, and finds plurals")
{
    const guide::Goal terrain = goal("t", "Terrain", {"landscape", "heightfield"}, "Hills and valleys you can erode.");
    const guide::Goal ruins = goal("r", "Ruined walls", {"rubble"});
    CHECK(guide::score(terrain, "terr") > guide::score(terrain, "landscape"));
    CHECK(guide::score(terrain, "landscape") > guide::score(terrain, "valleys"));
    CHECK(guide::score(terrain, "erode") > 0);
    CHECK(guide::score(terrain, "sculpt") > 0); // a step's why
    CHECK(guide::score(terrain, "rain") == 0);  // not a word start
    CHECK(guide::score(terrain, "terrain cloth") == 0);
    CHECK(guide::score(ruins, "ruins") > 0);
    CHECK(guide::score(ruins, "walls") > 0);
    CHECK(guide::score(ruins, "") == 0);

    const guide::Area level{.id = "level", .title = "Levels", .keywords = {"environment"}};
    CHECK(guide::score(ruins, "environment") == 0);
    CHECK(guide::score(ruins, "environment", &level) > 0);
    CHECK(guide::score(ruins, "level ruins", &level) > guide::score(ruins, "ruins", &level));
}

TEST_CASE("guide files parse; bad entries are reported and skipped")
{
    std::vector<std::string> errors;
    const json doc = json::parse(R"({
        "areas": [{"id": "level", "title": "Level", "layouts": ["Level"], "order": 3}, {"title": "no id"}],
        "goals": [
            {"id": "level.a", "area": "level", "title": "A", "steps": [{"action": "x"}, {"why": "no action"}]},
            {"id": "level.b", "area": "level", "title": "B", "steps": []}
        ]})");
    const auto areas = guide::parseAreas(doc, errors);
    const auto goals = guide::parseGoals(doc, errors);
    REQUIRE(areas.size() == 1);
    CHECK(areas[0].layouts == std::vector<std::string>{"Level"});
    REQUIRE(goals.size() == 1);
    CHECK(goals[0].steps.size() == 1);
    CHECK(errors.size() == 3);
}

TEST_CASE("Lila's guide files load cleanly and every docs page they name exists")
{
    const fs::path dir = paths::resourcesDir() / "guide";
    REQUIRE(fs::is_directory(dir));
    const std::vector<std::string> errors = guide::loadDir(dir, "guideTest");
    for (const std::string& e : errors)
        MESSAGE(e);
    CHECK(errors.empty());

    std::set<std::string> areaIds;
    for (const guide::Area* a : guide::sortedAreas())
        areaIds.insert(a->id);
    std::set<std::string> pages;
    for (const guide::Goal* g : guide::goals().all())
    {
        INFO(g->id);
        CHECK(areaIds.contains(g->area));
        CHECK(!g->summary.empty());
        CHECK(g->steps.size() >= 2);
        CHECK(g->steps.size() <= 7);
        if (!g->docs.empty())
            pages.insert(g->docs);
        for (const guide::Step& s : g->steps)
        {
            CHECK(!s.why.empty());
            if (!s.docs.empty())
                pages.insert(s.docs);
        }
    }

    // The docs live in their own repo, beside this one; without a checkout the page check is skipped.
    const fs::path site = fs::path(LILA_TEST_SOURCE_DIR).parent_path() / "Lila-3D";
    if (!docs::isSiteRoot(site))
        return;
    for (const std::string& page : pages)
    {
        INFO(page);
        const docs::Page p = docs::resolvePage(site / "docs", page);
        CHECK(p.found);
    }
    guide::goals().removeOwned("guideTest");
    guide::areas().removeOwned("guideTest");
}

TEST_CASE("the guide button sweeps until the drawer is first opened, and Show finds a tool's button")
{
    PrefStore::get().set("general", guide::kOpenedPref, false);
    actions::add({.id = "test.guide.a", .label = "Terrain Tool", .category = "Test", .run = [] {}, .doc = "test"});
    guide::addArea({.id = "level", .title = "Level", .layouts = {"Level"}}, "guideWidgetTest");
    guide::addGoal(goal("level.testTerrain", "Test terrain", {"landscape"}, "Hills."), "guideWidgetTest");

    QMainWindow window;
    auto* box = new QToolBar("Tool Box", &window);
    box->setObjectName("toolBox");
    window.addToolBar(Qt::LeftToolBarArea, box);
    auto* tile = new QToolButton(&window);
    tile->setProperty(controls::kActionProperty, "test.guide.a");
    window.setCentralWidget(tile);
    window.resize(1000, 700);
    guideDrawer::install(&window);
    window.show();
    pump();

    auto* button = window.findChild<QToolButton*>("guideButton");
    REQUIRE(button);
    CHECK(button->findChildren<QWidget*>().size() >= 1); // the sweep

    guideDrawer::open();
    pump();
    CHECK(guideDrawer::isOpen());
    CHECK(button->isChecked());
    CHECK(PrefStore::get().value<bool>("general", guide::kOpenedPref, false));

    auto* search = window.findChild<QLineEdit*>();
    REQUIRE(search);
    search->setText("landscape");
    pump();
    CHECK(guideDrawer::openGoal("level.testTerrain"));
    pump();
    bool titled = false;
    for (QLabel* l : window.findChildren<QLabel*>())
        titled = titled || l->text() == "Test terrain";
    CHECK(titled);

    // The ring is a new child of the window, over the tile.
    const auto before = window.findChildren<QWidget*>(Qt::FindDirectChildrenOnly).size();
    guideDrawer::showAction("test.guide.a");
    QElapsedTimer clock;
    clock.start();
    bool ringed = false;
    while (!ringed && clock.elapsed() < 2000)
    {
        QApplication::processEvents(QEventLoop::AllEvents, 20);
        ringed = window.findChildren<QWidget*>(Qt::FindDirectChildrenOnly).size() > before;
    }
    CHECK(ringed);
    guideDrawer::close();
    CHECK_FALSE(guideDrawer::isOpen());
    guide::goals().removeOwned("guideWidgetTest");
    guide::areas().removeOwned("guideWidgetTest");
    actions::remove("test.guide.a");
}
