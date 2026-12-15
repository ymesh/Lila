#include <doctest/doctest.h>

#include "TestUtil.h"

#include "io/SceneFile.h"
#include "io/UndoRecord.h"
#include "ops/Undo.h"
#include "scene/MeshData.h"
#include "scene/RenderSettings.h"

#include <algorithm>
#include <filesystem>

using namespace lila;
using json = nlohmann::json;
using namespace testutil;
namespace fs = std::filesystem;
namespace ur = io::undoRecord;

namespace
{
void installOnce()
{
    static bool done = false;
    if (!std::exchange(done, true))
    {
        ur::registerCommands();
        ur::install();
    }
}

fs::path freshUndoDir(const char* name)
{
    const fs::path dir = fs::temp_directory_path() / "lila_tests" / "undo_record" / name;
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir);
    return dir;
}

/** The scene as it would save, without what undo doesn't cover. */
json sceneDoc()
{
    g().evaluate();
    json d = io::serialize();
    for (const char* k : {"time", "ui", "selection", "renderSettings"})
        d.erase(k);
    // Loading a mesh numbers its edges afresh, so meshes compare as they load.
    for (json& n : d["nodes"])
        if (n.contains("attrs") && n["attrs"].contains("inMesh"))
            n["attrs"]["inMesh"] = scene::meshToJson(*scene::meshFromJson(n["attrs"]["inMesh"]));
    // Node and connection order follow creation, not content.
    for (const char* k : {"nodes", "connections"})
    {
        std::vector<json> items = d[k].get<std::vector<json>>();
        std::sort(items.begin(), items.end(), [](const json& a, const json& b) { return a.dump() < b.dump(); });
        d[k] = items;
    }
    return d;
}

/** A sphere whose generator is baked into an edited mesh part way, then lit: edits every kind of replay has to undo. */
std::string modelSomething()
{
    const std::string s = run("polyQuadSphere", {{"name", "Ball"}})[0];
    run("setAttr", {{"args", {s + ".ty", 15.0}}});
    run("setAttr", {{"args", {"PolyQuadSphere.subdivisions", 4}}});
    // Selections would be steps of their own, which a reopened scene doesn't bring back.
    const auto pick = [&](const json& faces) {
        UndoStack::get().setEnabled(false);
        run("selectComponents", {{"args", {s}}, {"faces", faces}});
        UndoStack::get().setEnabled(true);
    };
    pick({0, 1, 2, 3});
    run("polyExtrude", {{"thickness", 2.0}});
    pick({8});
    run("polyExtrude", {{"thickness", 3.0}});
    run("lightRig");
    return s;
}

bool exists(const std::string& name) { return run("objExists", {{"args", {name}}}).get<bool>(); }
} // namespace

TEST_CASE("undo history: recorded steps come back after reopening and undo through them")
{
    installOnce();
    const fs::path scene = freshUndoDir("reopen") / "shot.lila";
    std::error_code ec;
    fs::remove(ur::storeFor(scene), ec);

    run("newScene");
    run("undoHistoryRecord");
    REQUIRE(ur::recording());
    const std::string c = run("polyCube", {{"name", "Crate"}})[0];
    run("setAttr", {{"args", {c + ".tx", 2.0}}});
    run("setAttr", {{"args", {c + ".ty", 3.0}}});
    run("saveScene", {{"args", {scene.generic_string()}}});
    ur::flush();
    CHECK(fs::exists(ur::storeFor(scene)));
    CHECK(ur::timeline().size() >= 4);

    run("newScene");
    CHECK_FALSE(ur::recording());
    run("openScene", {{"args", {scene.generic_string()}}});
    REQUIRE(ur::recording());
    CHECK_FALSE(io::modified());
    UndoStack& u = UndoStack::get();
    REQUIRE(u.undoCount() == 3);
    const scene::NodeId crate = id(c);

    // A live edit on top of the restored steps, then undo all the way down and redo back up.
    run("setAttr", {{"args", {c + ".tz", 5.0}}});
    run("undo");
    CHECK(get(c + ".tz") == doctest::Approx(0.0));
    run("undo");
    CHECK(get(c + ".ty") == doctest::Approx(0.0));
    CHECK(get(c + ".tx") == doctest::Approx(2.0));
    run("undo");
    CHECK(get(c + ".tx") == doctest::Approx(0.0));
    run("undo");
    CHECK_FALSE(exists(c));
    run("redo");
    run("redo");
    run("redo");
    REQUIRE(exists(c));
    CHECK(get(c + ".tx") == doctest::Approx(2.0));
    CHECK(get(c + ".ty") == doctest::Approx(3.0));
    run("redo");
    CHECK(get(c + ".tz") == doctest::Approx(5.0));
    // The cube came back as the node the live edit was made on.
    CHECK(id(c) == crate);
    CHECK(faces(c) == 6);
}

TEST_CASE("undo history: a replay shows earlier states and puts the scene back")
{
    installOnce();
    run("newScene");
    run("undoHistoryRecord");
    const std::string c = run("polyCube", {{"name", "Box"}})[0];
    run("setAttr", {{"args", {c + ".tx", 4.0}}});
    const scene::NodeId box = id(c);
    io::markClean();
    {
        ur::Replay replay(true);
        replay.show(0);
        CHECK_FALSE(exists(c));
        replay.show(1);
        REQUIRE(exists(c));
        CHECK(get(c + ".tx") == doctest::Approx(0.0));
    }
    REQUIRE(exists(c));
    CHECK(id(c) == box);
    CHECK(get(c + ".tx") == doctest::Approx(4.0));
    CHECK_FALSE(io::modified());
    CHECK(UndoStack::get().canUndo());
    run("undoHistoryDelete");
}

TEST_CASE("undo history: recording by default leaves a scene's own setting alone")
{
    installOnce();
    const fs::path dir = freshUndoDir("default");
    const fs::path plain = dir / "plain.lila", off = dir / "off.lila";
    std::error_code ec;
    for (const fs::path& p : {plain, off})
        fs::remove(ur::storeFor(p), ec);
    struct Reset
    {
        ~Reset() { ur::setRecordByDefault(false); }
    } reset;

    run("newScene");
    run("polyCube", {{"name", "Crate"}});
    run("saveScene", {{"args", {plain.generic_string()}}});
    CHECK_FALSE(ur::recording());

    ur::setRecordByDefault(true);
    CHECK(ur::recording());
    CHECK_FALSE(io::modified());
    run("newScene");
    CHECK(ur::recording());
    CHECK_FALSE(io::modified());
    // Only looked at, so no history file is left behind.
    CHECK_FALSE(fs::exists(ur::storeFor(plain)));

    run("openScene", {{"args", {plain.generic_string()}}});
    CHECK(ur::recording());
    CHECK_FALSE(io::modified());
    run("setAttr", {{"args", {"Crate.tx", 2.0}}});
    run("saveScene");
    run("newScene");
    run("openScene", {{"args", {plain.generic_string()}}});
    CHECK(UndoStack::get().undoCount() == 1);

    // Recovered work stays unsaved.
    io::loadVersion(plain, plain, true);
    CHECK(ur::recording());
    CHECK(io::modified());

    run("newScene");
    run("undoHistoryRecord", {{"on", false}});
    run("saveScene", {{"args", {off.generic_string()}}});
    run("newScene");
    CHECK(ur::recording());
    run("openScene", {{"args", {off.generic_string()}}});
    CHECK_FALSE(ur::recording());

    // A scene that only followed the default stops with it.
    ur::setRecordByDefault(false);
    run("openScene", {{"args", {plain.generic_string()}}});
    CHECK_FALSE(ur::recording());
    run("newScene");
}

TEST_CASE("undo history: a replay with the recorded look gives back today's render settings and keeps cameras")
{
    installOnce();
    run("newScene");
    run("undoHistoryRecord");
    const std::string c = run("polyCube", {{"name", "Box"}})[0];
    run("createNode", {{"args", {"camera"}}, {"name", "ShotCam"}});
    ur::flush();
    // Changed after the last undo step, so no recorded state has it.
    const int was = scene::renderSettings().width;
    scene::renderSettings().width = was + 123;
    scene::renderSettingsChanged();
    {
        ur::Replay replay(false);
        replay.show(0);
        CHECK_FALSE(exists(c));
        CHECK(exists("ShotCam"));
        CHECK(scene::renderSettings().width == was);
    }
    CHECK(exists(c));
    CHECK(scene::renderSettings().width == was + 123);
    scene::renderSettings().width = was;
    run("undoHistoryDelete");
}

TEST_CASE("undo history: render settings changed after the last step don't add one when the scene reopens")
{
    installOnce();
    const fs::path scene = freshUndoDir("settings") / "shot.lila";
    std::error_code ec;
    fs::remove(ur::storeFor(scene), ec);
    run("newScene");
    run("undoHistoryRecord");
    run("polyCube", {{"name", "Box"}});
    scene::renderSettings().output["shot"] = "timelapse";
    scene::renderSettingsChanged();
    run("saveScene", {{"args", {scene.generic_string()}}});
    run("newScene");
    run("openScene", {{"args", {scene.generic_string()}}});
    CHECK(UndoStack::get().undoCount() == 1);
    CHECK(scene::renderSettings().output["shot"] == "timelapse");
    run("undoHistoryDelete");
    run("newScene");
}

TEST_CASE("undo history: every step comes back as it was, however often it is walked or replayed")
{
    installOnce();
    const fs::path scene = freshUndoDir("walk") / "shot.lila";
    std::error_code ec;
    fs::remove(ur::storeFor(scene), ec);
    run("newScene");
    run("undoHistoryRecord");
    const std::string s = modelSomething();
    UndoStack& u = UndoStack::get();
    const size_t top = u.undoCount();
    REQUIRE(top == 6);

    // What each step leaves, from the live undo stack.
    std::vector<json> want(top + 1);
    for (size_t i = top + 1; i-- > 0;)
    {
        u.jumpTo(i);
        want[i] = sceneDoc();
    }
    u.jumpTo(top);
    REQUIRE(sceneDoc() == want[top]);
    CHECK(want[4] != want[3]);
    CHECK(want[5] != want[4]);

    const auto replay = [&] {
        {
            ur::Replay r(false);
            const std::vector<size_t> states = ur::progression(false);
            REQUIRE(states.size() == top + 1);
            for (size_t i = 0; i <= top; ++i)
            {
                r.show(states[i]);
                CHECK_MESSAGE(sceneDoc() == want[i], "replayed step ", i);
            }
            r.show(states[2]);
        }
        CHECK_MESSAGE(sceneDoc() == want[u.undoCount()], "after the replay");
    };
    const auto walk = [&] {
        for (int round = 0; round < 2; ++round)
        {
            for (size_t i = top + 1; i-- > 0;)
            {
                u.jumpTo(i);
                CHECK_MESSAGE(sceneDoc() == want[i], "down to ", i);
            }
            for (size_t i = 0; i <= top; ++i)
            {
                u.jumpTo(i);
                CHECK_MESSAGE(sceneDoc() == want[i], "up to ", i);
            }
        }
        u.jumpTo(1);
        u.jumpTo(top);
        CHECK(sceneDoc() == want[top]);
    };
    replay();
    walk();
    // Stepped back, a render still gets all of it.
    u.jumpTo(2);
    {
        const ur::Latest latest;
        CHECK(sceneDoc() == want[top]);
        CHECK(ur::progression(false).size() == top + 1);
    }
    CHECK(u.undoCount() == 2);
    CHECK(sceneDoc() == want[2]);
    u.jumpTo(top);
    run("saveScene", {{"args", {scene.generic_string()}}});

    for (int session = 0; session < 2; ++session)
    {
        run("newScene");
        run("openScene", {{"args", {scene.generic_string()}}});
        REQUIRE(u.undoCount() == top);
        CHECK(sceneDoc() == want[top]);
        if (session == 0)
            replay();
        walk();
        replay();
    }
    run("undoHistoryDelete");
    run("newScene");
}

TEST_CASE("undo history: an object always in the timelapse holds still, under any name it had before")
{
    installOnce();
    run("newScene");
    run("undoHistoryRecord");
    const std::string model = run("polyCube", {{"name", "Model"}})[0];
    std::string floor = run("polyPlane", {{"name", "Plane"}})[0];
    run("setAttr", {{"args", {model + ".ty", 5.0}}});
    run("rename", {{"args", {floor, "Floor"}}});
    run("group", {{"args", {"Floor"}}, {"name", "Set"}});
    run("setAttr", {{"args", {"Floor.tx", 7.0}}});
    run("setAttr", {{"args", {model + ".ty", 9.0}}});
    run("objectDisplay", {{"args", {"Floor"}}, {"alwaysInTimelapse", true}});
    const json before = sceneDoc();
    const scene::NodeId floorId = id("Floor");
    {
        ur::Replay replay(true);
        const std::vector<size_t> states = ur::progression(false);
        REQUIRE(states.size() == 9);
        for (size_t i = 0; i < states.size(); ++i)
        {
            replay.show(states[i]);
            CAPTURE(i);
            REQUIRE(exists("Floor"));
            CHECK(id("Floor") == floorId);
            CHECK(get("Floor.tx") == doctest::Approx(7.0));
            CHECK(faces("Floor") > 0);
            // Not beside a second one under its old name.
            CHECK_FALSE(exists("Plane"));
            CHECK(count("mesh") == (i == 0 ? 1 : 2));
            if (i > 0)
                CHECK(get("Model.ty") == doctest::Approx(i < 3 ? 0.0 : i < 7 ? 5.0 : 9.0));
        }
    }
    CHECK(sceneDoc() == before);
    {
        // Making and moving the floor changes nothing the replay shows, and moving the model does.
        ur::Replay replay(true);
        const std::vector<size_t> states = ur::progression(false);
        CHECK(replay.picture(states[1]) == replay.picture(states[2]));
        CHECK(replay.picture(states[2]) != replay.picture(states[3]));
        CHECK(replay.picture(states[3]) == replay.picture(states[4]));
        CHECK(replay.picture(states[6]) != replay.picture(states[7]));
        CHECK(replay.picture(states[7]) == replay.picture(states[8]));
    }
    run("undoHistoryDelete");
}

TEST_CASE("undo history: a rig undone past comes back, with its lights, as an edit of its own")
{
    installOnce();
    run("newScene");
    run("undoHistoryRecord");
    const std::string s = modelSomething();
    const json lit = sceneDoc();
    {
        // With today's look, adding the rig is a step that shows nothing new.
        const std::vector<size_t> states = ur::progression(false);
        CHECK(ur::Replay(true).picture(states[5]) == ur::Replay(true).picture(states[6]));
        CHECK(ur::Replay(false).picture(states[5]) != ur::Replay(false).picture(states[6]));
    }
    UndoStack& u = UndoStack::get();
    u.jumpTo(5);
    CHECK_FALSE(exists("lightRig"));
    run("setAttr", {{"args", {s + ".tx", 3.0}}});
    CHECK(u.redoCount() == 0);

    json list = run("undoHistoryObjects");
    REQUIRE(list.size() == 1);
    CHECK(list[0]["path"] == "|lightRig");
    CHECK(list[0]["missing"] == true);
    const json without = sceneDoc();
    CHECK(run("undoHistoryBringBack", {{"args", {"|lightRig"}}}) == "lightRig");
    CHECK(count("light") == 3);
    CHECK(g().children(id("lightRig")).size() == 3);
    CHECK(get(s + ".tx") == doctest::Approx(3.0));
    for (const json& n : lit["nodes"])
        if (n.value("parent", "") == "|lightRig")
        {
            const json now = sceneDoc()["nodes"];
            CHECK(std::ranges::find(now, n) != now.end());
        }
    CHECK(run("undoHistoryObjects").empty());
    run("undo");
    CHECK(sceneDoc() == without);

    // An earlier version of an object still here comes in beside it.
    list = run("undoHistoryObjects", {{"all", true}});
    const auto ball = std::ranges::find_if(list, [&](const json& o) { return o["path"] == "|" + s; });
    REQUIRE(ball != list.end());
    REQUIRE((*ball)["versions"].size() >= 5);
    const std::string copy = run("undoHistoryBringBack", {{"args", {"|" + s}}, {"entry", (*ball)["versions"][2]["entry"]}});
    CHECK(copy != s);
    CHECK(faces(copy) != faces(s));
    CHECK(exists(s));
    CHECK_THROWS_AS(run("undoHistoryBringBack", {{"args", {"|nothing"}}}), CommandError);
    run("undoHistoryDelete");
    run("newScene");
}

TEST_CASE("undo history: progression leaves out undone work")
{
    installOnce();
    run("newScene");
    run("undoHistoryRecord");
    const std::string c = run("polyCube", {{"name", "Prog"}})[0];
    run("setAttr", {{"args", {c + ".tx", 1.0}}});
    run("setAttr", {{"args", {c + ".tx", 9.0}}});
    run("undo");
    run("setAttr", {{"args", {c + ".ty", 2.0}}});
    ur::flush();
    // Start, cube, tx=1, ty=2: the tx=9 state was undone and replaced.
    CHECK(ur::progression(false).size() == 4);
    CHECK(ur::progression(true).size() == 6);
    run("undoHistoryDelete");
}

TEST_CASE("undo history: an unchanged mesh is stored once")
{
    installOnce();
    run("newScene");
    run("undoHistoryRecord");
    const std::string c = run("polySphere", {{"name", "Big"}, {"subdivisionsAxis", 200}, {"subdivisionsHeight", 200}})[0];
    ur::flush();
    const uint64_t before = ur::storeBytes();
    for (int i = 0; i < 10; ++i)
        run("setAttr", {{"args", {c + ".tx", double(i)}}});
    ur::flush();
    CHECK(ur::storeBytes() - before < 20000);
    run("undoHistoryDelete");
}
