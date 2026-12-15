#include <doctest/doctest.h>

#include "core/Aliases.h"
#include "core/PrefStore.h"
#include "learn/Compat.h"
#include "learn/Replay.h"
#include "ops/Command.h"
#include "scene/Graph.h"

using namespace lila;
using json = nlohmann::json;

TEST_CASE("an old command name runs the renamed command")
{
    aliases::add("command", "polyCubeOld", "polyCube", "0.28.0");
    ops::execute("newScene", json::object());
    const json made = ops::execute("polyCubeOld", json::object());
    CHECK(made.is_array());
    CHECK(ops::find("polyCubeOld") == ops::find("polyCube"));
    CHECK(aliases::peek("command", "polyCubeOld") == std::optional<std::string>("polyCube"));
    aliases::remove("command", "polyCubeOld");
    CHECK(ops::find("polyCubeOld") == nullptr);
}

TEST_CASE("an old flag name reaches the renamed flag")
{
    aliases::add("flag", "polyCube.edgeLength", "width", "0.28.0");
    ops::execute("newScene", json::object());
    const std::string cube = ops::execute("polyCube", {{"edgeLength", 3.0}})[0];
    CHECK(ops::execute("meshInfo", {{"args", {cube}}})["boundsMax"][0].get<double>() == doctest::Approx(1.5));
    aliases::remove("flag", "polyCube.edgeLength");
    CHECK_THROWS(ops::execute("polyCube", {{"edgeLength", 3.0}}));
}

TEST_CASE("an old attr name resolves on getAttr and setAttr")
{
    ops::execute("newScene", json::object());
    const std::string cube = ops::execute("polyCube", json::object())[0];
    aliases::add("attr", "*.moveX", "translateX", "0.28.0");
    ops::execute("setAttr", {{"args", {cube + ".moveX", 2.5}}});
    CHECK(ops::execute("getAttr", {{"args", {cube + ".translateX"}}}).get<double>() == doctest::Approx(2.5));
    CHECK(ops::execute("getAttr", {{"args", {cube + ".moveX"}}}).get<double>() == doctest::Approx(2.5));
    aliases::remove("attr", "*.moveX");
}

TEST_CASE("alias chains resolve to the newest name, and files load")
{
    std::vector<std::string> errors;
    aliases::load({{"aliases", {{{"kind", "action"}, {"old", "a.one"}, {"new", "a.two"}, {"since", "0.1"}},
                                {{"kind", "action"}, {"old", "a.two"}, {"new", "a.three"}, {"since", "0.2"}},
                                {{"kind", "action"}, {"old", "bad"}}}}},
                  &errors);
    CHECK(errors.size() == 1);
    CHECK(aliases::peek("action", "a.one") == std::optional<std::string>("a.three"));
    CHECK(ops::execute("aliases", {{"resolve", {"action", "a.one"}}}) == "a.three");
    aliases::remove("action", "a.one");
    aliases::remove("action", "a.two");
}

TEST_CASE("a saved call from an older command version is upgraded before it runs")
{
    ops::registerCommand({
        .name = "testVersioned",
        .doc = "Returns its size.",
        .flags = {{"size", "", ArgType::Float, 1.0, "Size."}},
        .undoable = false,
        .run = [](const Args& a) -> json { return a.get<double>("size"); },
        .version = 2,
        .upgraders = {[](json call) {
            if (call.contains("edge"))
            {
                call["size"] = call["edge"];
                call.erase("edge");
            }
            return call;
        }},
    });
    std::string name = "testVersioned";
    const json up = ops::upgradeCall(name, {{"edge", 4.0}}, 1);
    CHECK(up["size"] == 4.0);
    CHECK(ops::execute(name, up).get<double>() == 4.0);
    CHECK_THROWS(ops::upgradeCall(name, json::object(), 3));
    learn::Call saved{"testVersioned", {{"edge", 5.0}}, 0, "ui"};
    saved.version = 1;
    CHECK(learn::replay::run({saved}));
    ops::unregisterCommand("testVersioned");
}

TEST_CASE("a renamed pref reads the value stored under its old key")
{
    PrefStore::get().set("general", "/apprenticeTest/oldKey", 7);
    CHECK(PrefStore::get().value<int>("general", "/apprenticeTest/newKey", 0) == 0);
    aliases::add("pref", "general:/apprenticeTest/oldKey", "general:/apprenticeTest/newKey", "0.28.0");
    PrefStore::get().set("general", "/apprenticeTest/unrelated", 1); // any set clears the memo
    CHECK(PrefStore::get().value<int>("general", "/apprenticeTest/newKey2", 0) == 0);
    CHECK(PrefStore::get().value<int>("general", "/apprenticeTest/newKey", 0) == 7);
    aliases::remove("pref", "general:/apprenticeTest/oldKey");
}

TEST_CASE("the registry check fails a name that went without an alias")
{
    const json release = {{"lila", "0.1.0"},
                          {"commands", {{"polyCube", {"width", "oldFlag"}}, {"goneCommand", json::array()}}},
                          {"nodeTypes", {{"mesh", {"oldAttr"}}}}};
    const json now = compat::dump();
    std::vector<std::string> problems = compat::check(release, now);
    CHECK(problems.size() == 3);
    aliases::add("command", "goneCommand", "polyCube", "0.2.0");
    aliases::add("flag", "polyCube.oldFlag", "width", "0.2.0");
    aliases::add("attr", "mesh.oldAttr", "translate", "0.2.0");
    problems = compat::check(release, now);
    CHECK(problems.empty());
    aliases::remove("command", "goneCommand");
    aliases::remove("flag", "polyCube.oldFlag");
    aliases::remove("attr", "mesh.oldAttr");
}
