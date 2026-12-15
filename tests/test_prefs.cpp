#include <doctest/doctest.h>

#include "core/FileBytes.h"
#include "core/Events.h"
#include "core/MainQueue.h"
#include "core/PrefStore.h"
#include "core/Workspace.h"
#include "ops/Command.h"
#include "ops/StudioRestrictions.h"

#include <algorithm>
#include <chrono>
#include <fstream>
#include <thread>

using namespace lila;

TEST_CASE("prefs write through and pick up external edits")
{
    PrefStore& p = PrefStore::get();
    p.start();
    auto file = p.userDir() / "test_prefs.json";
    std::filesystem::remove(file);

    p.set("test_prefs", "/a/b", 42);
    p.flush();
    {
        std::ifstream in(file);
        json j = json::parse(in);
        CHECK(j["a"]["b"] == 42);
    }

    bool notified = false;
    int id = p.onChanged([&](const std::string& f) { notified |= f == "test_prefs"; });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    std::ofstream(file) << R"({"a": {"b": 7}})";

    for (int i = 0; i < 40 && p.value<int>("test_prefs", "/a/b", 0) != 7; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK(p.value<int>("test_prefs", "/a/b", 0) == 7);
    mainq::drain();
    CHECK(notified);

    p.removeOnChanged(id);
    std::filesystem::remove(file);
}

TEST_CASE("studio prefs are defaults, locked keys win, and an offline share uses the local copy")
{
    namespace fs = std::filesystem;
    PrefStore& p = PrefStore::get();
    const fs::path studio = fs::temp_directory_path() / "lila_test_studio_prefs";
    const fs::path moved = fs::temp_directory_path() / "lila_test_studio_prefs_offline";
    fs::remove_all(studio);
    fs::remove_all(moved);
    fs::create_directories(studio / "shelves");
    std::ofstream(studio / "test_studio.json") << R"({"a": 1, "b": {"c": 2}, "$locked": ["/b"]})";
    std::ofstream(studio / "shelves" / "Studio Tools.json") << R"({"items": [], "$locked": ["/"]})";
    p.remove("test_studio", "/a");
    p.setStudioDirs({studio});

    CHECK(p.value<int>("test_studio", "/a", 0) == 1);
    p.set("test_studio", "/a", 5);
    CHECK(p.value<int>("test_studio", "/a", 0) == 5);

    CHECK(p.isLocked("test_studio", "/b/c"));
    CHECK_FALSE(p.isLocked("test_studio", "/a"));
    p.set("test_studio", "/b/c", 9);
    CHECK(p.value<int>("test_studio", "/b/c", 0) == 2);
    json merged = p.merged("test_studio");
    CHECK(merged["a"] == 5);
    CHECK(merged["b"]["c"] == 2);
    CHECK_FALSE(merged.contains("$locked"));

    CHECK(p.isLocked("shelves/Studio Tools", "/items"));
    CHECK(p.studioFiles("shelves/") == std::vector<std::string>{"shelves/Studio Tools"});

    // The share goes offline: the cached copy keeps the values and the lock.
    REQUIRE_FALSE(renameRetrying(studio, moved));
    p.setStudioDirs({studio});
    CHECK(p.isLocked("test_studio", "/b/c"));
    CHECK(p.value<int>("test_studio", "/b/c", 0) == 2);
    CHECK(p.studioFiles("shelves/") == std::vector<std::string>{"shelves/Studio Tools"});

    p.setStudioDirs({});
    CHECK_FALSE(p.isLocked("test_studio", "/b/c"));
    p.remove("test_studio", "/a");
    fs::remove_all(moved);
}

TEST_CASE("studio restrictions: registered prefs list with their lock state, and go with their owner")
{
    namespace fs = std::filesystem;
    PrefStore& p = PrefStore::get();
    const fs::path studio = fs::temp_directory_path() / "lila_test_studio_restrictions";
    fs::remove_all(studio);
    fs::create_directories(studio);
    std::ofstream(studio / "test_restrict.json") << R"({"bake": {"cloud": false}, "$locked": ["/bake/cloud"]})";

    CHECK_THROWS_AS(restrictions::add("noKey", {"No key", "", "test_restrict", "bake"}), std::invalid_argument);
    {
        owners::OwnerScope scope("TestBaker");
        restrictions::add("testBaker.cloud", {"Cloud baking", "Keeps bakes on this machine.", "test_restrict", "/bake/cloud"});
    }
    CHECK(*restrictions::registry().ownerOf("testBaker.cloud") == "TestBaker");
    CHECK_FALSE(restrictions::locked("testBaker.cloud"));
    CHECK_FALSE(restrictions::locked("noSuchRestriction"));

    p.setStudioDirs({studio});
    CHECK(restrictions::locked("testBaker.cloud"));
    CHECK(restrictions::value("testBaker.cloud") == false);
    restrictions::registerBuiltins();
    const json one = ops::execute("studioRestrictions", {{"args", {"testBaker.cloud"}}});
    CHECK(one["label"] == "Cloud baking");
    CHECK(one["locked"] == true);
    const json locked = ops::execute("studioRestrictions", {{"lockedOnly", true}});
    REQUIRE(locked.size() == 1);
    CHECK(locked[0]["id"] == "testBaker.cloud");
    CHECK(ops::execute("studioRestrictions", json::object()).size() > 5);

    CHECK(owners::removeOwned("TestBaker") >= 1);
    CHECK_FALSE(restrictions::registry().contains("testBaker.cloud"));
    p.setStudioDirs({});
    fs::remove_all(studio);
}

TEST_CASE("prefChanged and workspaceChanged events name what changed")
{
    PrefStore& p = PrefStore::get();
    p.start();
    std::vector<std::pair<std::string, std::string>> prefs;
    const events::SubscriptionId ps = events::subscribe(events::Event::PrefChanged, [&](const events::EventData& e) { prefs.emplace_back(e.name, e.key); });
    p.set("test_prefs_event", "/x/y", 3);
    mainq::drain();
    CHECK(std::ranges::count(prefs, std::pair<std::string, std::string>{"test_prefs_event", "/x/y"}) == 1);
    events::unsubscribe(ps);
    p.remove("test_prefs_event", "/x/y");

    namespace fs = std::filesystem;
    const fs::path a = fs::temp_directory_path() / "lila_ws_event_a", b = fs::temp_directory_path() / "lila_ws_event_b";
    fs::create_directories(a);
    fs::create_directories(b);
    Workspace::get().close();
    std::vector<std::pair<fs::path, fs::path>> moves;
    const events::SubscriptionId ws = events::subscribe(events::Event::WorkspaceChanged, [&](const events::EventData& e) {
        moves.emplace_back(e.paths.empty() ? fs::path() : e.paths[0], e.path);
    });
    Workspace::get().open(a);
    Workspace::get().open(b);
    Workspace::get().close();
    events::unsubscribe(ws);
    REQUIRE(moves.size() == 3);
    CHECK(moves[0].first.empty());
    CHECK(moves[0].second == fs::weakly_canonical(a));
    CHECK(moves[1].first == fs::weakly_canonical(a));
    CHECK(moves[1].second == fs::weakly_canonical(b));
    CHECK(moves[2].first == fs::weakly_canonical(b));
    CHECK(moves[2].second.empty());
}

TEST_CASE("undoInfo reports its limit and memory budget")
{
    json info = ops::execute("undoInfo", {{"limit", 25}, {"memoryBudget", 64.0}});
    CHECK(info["limit"] == 25);
    CHECK(info["memoryBudget"].get<double>() == doctest::Approx(64.0));
    ops::execute("undoInfo", {{"limit", 0}, {"memoryBudget", 0.0}});
}
