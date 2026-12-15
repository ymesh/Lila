#include <doctest/doctest.h>

#include "core/MainQueue.h"
#include "core/PrefStore.h"
#include "ops/Command.h"
#include "ops/Undo.h"
#include "scene/Graph.h"
#include "scene/SceneCommands.h"
#include "ui/Actions.h"
#include "ui/MorphPanel.h"
#include "ui/Overlay.h"
#include "ui/ViewportHooks.h"

#include <QApplication>
#include <QDoubleSpinBox>
#include <QElapsedTimer>
#include <QMenu>
#include <QMouseEvent>
#include <QSlider>
#include <QToolButton>
#include <QTreeWidget>

#include <algorithm>

using namespace lila;
using json = nlohmann::json;

namespace
{
json runMorphCmd(const char* name, const json& call = json::object())
{
    return ops::execute(name, call);
}

void settleTimed()
{
    QElapsedTimer t;
    t.start();
    while (t.elapsed() < 120)
        QApplication::processEvents();
}

void middleClick(QWidget* w)
{
    const QPoint at = w->rect().center();
    QMouseEvent press(QEvent::MouseButtonPress, at, w->mapToGlobal(at), Qt::MiddleButton, Qt::MiddleButton, Qt::NoModifier);
    QApplication::sendEvent(w, &press);
    QMouseEvent release(QEvent::MouseButtonRelease, at, w->mapToGlobal(at), Qt::MiddleButton, Qt::NoButton, Qt::NoModifier);
    QApplication::sendEvent(w, &release);
}

QAction* find(QMenu* menu, const QString& text)
{
    for (QAction* a : menu->actions())
    {
        if (a->text() == text)
            return a;
        if (a->menu())
            if (QAction* sub = find(a->menu(), text))
                return sub;
    }
    return nullptr;
}

void registerOnce()
{
    static bool registered = false;
    if (!std::exchange(registered, true))
    {
        mainq::init();
        ops::registerBuiltins();
        scene::types::registerBuiltins();
        scene::registerCommands();
        ui::actions::registerBuiltins();
    }
}
} // namespace

TEST_CASE("morph panel: middle click resets a weight, and each target's slider range is its own, both undoable")
{
    registerOnce();
    runMorphCmd("newScene");
    std::string base = runMorphCmd("polyCube", {{"name", "Base"}})[0];
    std::string smile = runMorphCmd("polyCube", {{"name", "Smile"}})[0];
    std::string morph = runMorphCmd("morph", {{"args", {smile, base}}});
    std::string target = runMorphCmd("morphTargets", {{"args", {morph}}})[0]["node"];
    runMorphCmd("select", {{"args", {base}}});
    runMorphCmd("setAttr", {{"args", {target + ".weight", 0.6}}});
    UndoStack::get().clear();

    ui::MorphTargetsPanel panel;
    panel.resize(500, 300);
    panel.show();
    settleTimed();
    auto* tree = panel.findChild<QTreeWidget*>();
    REQUIRE(tree);
    REQUIRE(tree->topLevelItemCount() == 1);
    auto weight = [&] { return runMorphCmd("getAttr", {{"args", {target + ".weight"}}}).get<double>(); };
    auto slider = [&] { return panel.findChild<QSlider*>(); };
    REQUIRE(slider());
    CHECK(slider()->minimum() == 0);
    CHECK(slider()->maximum() == 1000);
    CHECK(slider()->value() == 600);

    middleClick(slider());
    CHECK(weight() == doctest::Approx(0.0));
    UndoStack::get().undo();
    CHECK(weight() == doctest::Approx(0.6));
    settleTimed();

    QMenu menu;
    panel.fillTargetMenu(&menu, tree->topLevelItem(0));
    REQUIRE(find(&menu, "0 to 1"));
    CHECK(find(&menu, "0 to 1")->isChecked());
    REQUIRE(find(&menu, "-1 to 1"));
    find(&menu, "-1 to 1")->trigger();
    settleTimed();
    CHECK(runMorphCmd("getAttr", {{"args", {target + ".sliderMin"}}}).get<double>() == -1.0);
    CHECK(slider()->minimum() == -1000);
    CHECK(slider()->maximum() == 1000);
    UndoStack::get().undo();
    settleTimed();
    CHECK(runMorphCmd("getAttr", {{"args", {target + ".sliderMin"}}}).get<double>() == 0.0);
    CHECK(slider()->minimum() == 0);

    QMenu again;
    panel.fillTargetMenu(&again, tree->topLevelItem(0));
    REQUIRE(find(&again, "Reset Weight"));
    find(&again, "Reset Weight")->trigger();
    CHECK(weight() == doctest::Approx(0.0));
    runMorphCmd("newScene");
    UndoStack::get().clear();
}

TEST_CASE("morph panel: paths are off until Show Morph Paths, and hide while a weight slider drags")
{
    registerOnce();
    static bool morphUi = false;
    if (!std::exchange(morphUi, true))
        ui::registerMorphUi();
    const char* action = "deform.showMorphPaths";
    REQUIRE(ui::actions::find(action));
    PrefStore::get().set("general", "/morphs/showPaths", false);

    runMorphCmd("newScene");
    std::string base = runMorphCmd("polyCube", {{"name", "Base"}})[0];
    std::string tall = runMorphCmd("polyCube", {{"name", "Tall"}, {"height", 3.0}})[0];
    std::string morph = runMorphCmd("morph", {{"args", {tall, base}}});
    std::string target = runMorphCmd("morphTargets", {{"args", {morph}}})[0]["node"];
    runMorphCmd("select", {{"args", {base}}});

    ui::MorphTargetsPanel panel;
    panel.resize(500, 300);
    panel.show();
    settleTimed();
    auto* tree = panel.findChild<QTreeWidget*>();
    REQUIRE(tree);
    REQUIRE(tree->topLevelItemCount() == 1);
    tree->setCurrentItem(tree->topLevelItem(0));
    auto* toggle = panel.findChild<QToolButton*>("morphShowPaths");
    REQUIRE(toggle);

    auto lines = [] {
        const std::vector<std::string> ids = ui::viewportHooks::drawerIds();
        const auto drawers = ui::viewportHooks::drawers();
        const auto it = std::find(ids.begin(), ids.end(), "lila.morphPaths");
        REQUIRE(it != ids.end());
        std::vector<render::OverlayVertex> overlay;
        ui::OverlayPainter painter(overlay, 1.0);
        render::FrameState frame;
        drawers[size_t(it - ids.begin())](frame, painter, ui::ViewInfo{});
        return frame.linesXray.size();
    };
    CHECK(lines() == 0);
    CHECK(!toggle->isChecked());

    toggle->click();
    CHECK(toggle->isChecked());
    CHECK(ui::actions::find(action)->checked());
    CHECK(lines() > 0);

    auto* slider = panel.findChild<QSlider*>();
    REQUIRE(slider);
    slider->setSliderDown(true);
    CHECK(lines() == 0);
    slider->setSliderDown(false);
    CHECK(lines() > 0);

    ui::actions::run(json(action));
    CHECK(!toggle->isChecked());
    CHECK(lines() == 0);

    QMenu menu;
    settleTimed();
    panel.fillTargetMenu(&menu, tree->topLevelItem(0));
    CHECK(!find(&menu, "Show Paths"));
    runMorphCmd("newScene");
    UndoStack::get().clear();
}
