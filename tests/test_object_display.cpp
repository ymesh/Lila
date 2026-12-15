#include <doctest/doctest.h>

#include "TestUtil.h"

#include "ops/Command.h"
#include "scene/DisplayLayers.h"
#include "scene/Graph.h"
#include "scene/Isolation.h"
#include "scene/ObjectDisplay.h"
#include "scene/Transform.h"

#include <filesystem>

using namespace lila;
using namespace lila::scene;
using namespace testutil;
namespace od = lila::scene::objectDisplay;
namespace dl = lila::scene::displayLayers;

TEST_CASE("object display: locking a group locks what is under it, an object lock only itself")
{
    run("newScene");
    const std::string cube = made(run("polyCube"));
    const std::string grp = made(run("group", {{"args", {cube}}}));
    Graph& g = Graph::current();
    CHECK(dl::pickable(g, idOf(cube)));

    run("objectDisplay", {{"args", {grp}}, {"lock", "hierarchy"}});
    CHECK_FALSE(dl::pickable(g, idOf(cube)));
    CHECK(od::source(g, idOf(cube), od::State::Lock) == idOf(grp));
    CHECK_FALSE(od::self(g, idOf(cube), od::State::Lock));
    run("undo");
    CHECK(dl::pickable(g, idOf(cube)));

    run("objectDisplay", {{"args", {grp}}, {"lock", "object"}});
    CHECK_FALSE(dl::pickable(g, idOf(grp)));
    CHECK(dl::pickable(g, idOf(cube)));
    // Locked objects can still be selected by name.
    run("select", {{"args", {grp}}});
    CHECK(g.isSelected(idOf(grp)));

    run("objectDisplay", {{"args", {cube}}, {"lock", "hierarchy"}});
    CHECK(run("unlockAll").size() == 2);
    CHECK(dl::pickable(g, idOf(grp)));
    CHECK(dl::pickable(g, idOf(cube)));
}

TEST_CASE("object display: toggle makes a mixed selection the same and keeps object locks")
{
    run("newScene");
    const std::string a = made(run("polyCube")), b = made(run("polyCube"));
    Graph& g = Graph::current();
    run("objectDisplay", {{"args", {a}}, {"lock", "object"}});
    run("objectDisplay", {{"args", {a, b}}, {"toggle", "lock"}});
    CHECK(g.find(a)->as<int64_t>(Transform::kSelectLock) == int64_t(od::Lock::Object));
    CHECK(g.find(b)->as<int64_t>(Transform::kSelectLock) == int64_t(od::Lock::Hierarchy));
    run("objectDisplay", {{"args", {a, b}}, {"toggle", "lock"}});
    CHECK(dl::pickable(g, idOf(a)));
    CHECK(dl::pickable(g, idOf(b)));

    run("objectDisplay", {{"args", {a}}, {"castsShadows", false}});
    run("objectDisplay", {{"args", {a, b}}, {"toggle", "castsShadows"}});
    CHECK_FALSE(g.find(b)->as<bool>(Transform::kCastsShadows));
    run("objectDisplay", {{"args", {a, b}}, {"toggle", "castsShadows"}});
    CHECK(g.find(a)->as<bool>(Transform::kCastsShadows));
    CHECK_THROWS(run("objectDisplay", {{"args", {a}}, {"lock", "sideways"}}));
    CHECK_THROWS(run("objectDisplay", {{"args", {a}}, {"toggle", "colour"}}));
}

TEST_CASE("object display: template, locks and display layers merge, the strongest first")
{
    run("newScene");
    const std::string cube = made(run("polyCube"));
    Graph& g = Graph::current();
    const std::string layer = run("createDisplayLayer", {{"args", {cube}}}).get<std::string>();
    run("objectDisplay", {{"args", {cube}}, {"lock", "hierarchy"}});
    CHECK(dl::display(g, idOf(cube)).type == dl::DisplayType::Reference);
    run("displayLayer", {{"args", {layer}}, {"displayType", "template"}});
    CHECK(dl::display(g, idOf(cube)).type == dl::DisplayType::Template);
    run("displayLayer", {{"args", {layer}}, {"displayType", "reference"}});
    run("objectDisplay", {{"args", {cube}}, {"lock", "off"}, {"template", true}});
    CHECK(dl::display(g, idOf(cube)).type == dl::DisplayType::Template);
    run("objectDisplay", {{"args", {cube}}, {"template", false}});
    CHECK(dl::display(g, idOf(cube)).type == dl::DisplayType::Reference);
}

TEST_CASE("object display: states save with the scene")
{
    run("newScene");
    const std::string cube = made(run("polyCube", {{"name", "kept"}}));
    run("objectDisplay", {{"args", {cube}}, {"lock", "object"}, {"template", true}, {"boundingBox", true}, {"castsShadows", false},
                          {"receiveShadows", false}, {"renderable", false}, {"alwaysInTimelapse", true}});
    const std::string file = (std::filesystem::temp_directory_path() / "lila_object_display.lila").string();
    run("saveScene", {{"args", {file}}});
    run("newScene");
    run("openScene", {{"args", {file}}});
    const Graph& g = Graph::current();
    REQUIRE(g.find("kept"));
    CHECK(g.find("kept")->as<int64_t>(Transform::kSelectLock) == int64_t(od::Lock::Object));
    for (od::State s : od::kStates)
        CHECK(od::self(g, idOf("kept"), s));
    std::filesystem::remove(file);
    run("newScene");
}

TEST_CASE("isolation: objects are added and removed with their children, never leaving everything shown")
{
    run("newScene");
    const std::string cube = made(run("polyCube")), other = made(run("polyCube"));
    const std::string grp = made(run("group", {{"args", {cube}}}));
    const Graph& g = Graph::current();
    isolation::Set set;
    isolation::showNodes(set, g, {idOf(grp)}, false);
    CHECK_FALSE(set.active());
    isolation::showNodes(set, g, {idOf(grp)}, true);
    CHECK(set.shows(idOf(cube)));
    CHECK_FALSE(set.shows(idOf(other)));
    isolation::showNodes(set, g, {idOf(grp)}, false);
    CHECK(set.active());
    CHECK_FALSE(set.shows(idOf(cube)));
}
