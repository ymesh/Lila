#include <doctest/doctest.h>

#include "core/Events.h"
#include "core/MainQueue.h"
#include "core/Paths.h"
#include "learn/Authoring.h"
#include "learn/Ghosts.h"
#include "learn/Library.h"
#include "learn/Progress.h"
#include "learn/Recorder.h"
#include "learn/Replay.h"
#include "learn/Runner.h"
#include "learn/Verify.h"
#include "ops/Command.h"
#include "scene/Graph.h"
#include "scene/LastOp.h"

#include <chrono>
#include <filesystem>
#include <thread>
#include <fstream>

using namespace lila;
namespace paths = lila::paths;
using namespace lila::learn;
namespace fs = std::filesystem;

namespace
{
json ui(const char* name, json call = json::object())
{
    return ops::execute(name, call, CallSource::UI);
}

/** A cube, an extrude and an unwrap, with a marker after each: the take the pipeline tests cut into a lesson. */
fs::path recordTake(const fs::path& dir)
{
    fs::remove_all(dir);
    ops::execute("newScene", json::object());
    std::string err;
    REQUIRE(recorder::start({dir, 0.0, false}, &err));
    const std::string cube = ui("polyCube", {{"name", "box"}})[0];
    recorder::marker("Make a cube");
    ui("selectComponents", {{"args", {cube}}, {"faces", {0}}});
    ui("polyExtrude", {{"thickness", 0.5}});
    // An undo straight after a mistake, which the lesson should not keep.
    ui("polyExtrude", {{"thickness", 0.5}});
    ui("undo");
    recorder::marker("Extrude the top");
    ui("select", {{"args", {cube}}});
    ui("uvAutoSeams");
    ui("uvUnwrap");
    recorder::marker("Unwrap it");
    const fs::path out = recorder::stop();
    CHECK(out == dir);
    return dir;
}

void acceptAll(Lesson& l)
{
    for (Chapter& c : l.chapters)
        for (Step& s : c.steps)
        {
            for (Check& ch : s.checks)
                ch.state = "accepted";
            for (Target& t : s.targets)
                t.accepted = true;
        }
}
} // namespace

TEST_CASE("a recording becomes a lesson that verifies and can be followed")
{
    const fs::path root = fs::temp_directory_path() / "lila_learn_pipeline";
    const fs::path rec = recordTake(root / "take");

    replay::Recording r = replay::load(rec);
    CHECK(r.checkpoints.size() == 5); // start, three markers, end
    CHECK(r.commandsBetween(0, 1e9).size() >= 6);

    authoring::FromRecordingOptions o;
    o.title = "Test Cube";
    Lesson l = authoring::fromRecording(rec, o);
    CHECK(l.id == "test-cube");
    REQUIRE(l.stepCount() == 3);
    const Step* extrude = l.findStep("s2");
    REQUIRE(extrude);
    CHECK(extrude->title == "Extrude the top");
    // selectComponents, one polyExtrude: the undone extrude and its undo are gone.
    CHECK(extrude->solution.size() == 2);
    CHECK(std::ranges::count_if(extrude->solution, [](const Call& c) { return c.command == "polyExtrude"; }) == 1);
    CHECK(std::ranges::any_of(extrude->checks, [](const Check& c) { return c.type == "faceCount"; }));
    const Step* unwrap = l.findStep("s3");
    CHECK(std::ranges::any_of(unwrap->checks, [](const Check& c) { return c.type == "uvOverlap"; }));
    // Auto-chaptering put the unwrap in its own UV chapter.
    CHECK(l.chapters.size() == 2);
    CHECK(l.chapters.back().title == "UVs");

    acceptAll(l);
    const fs::path saved = authoring::save(l, root / "lessons", rec);
    CHECK(fs::exists(saved / "checkpoints"));
    CHECK(fs::exists(saved / "recording" / "journal.jsonl"));
    const Lesson back = loadPackage(saved);
    CHECK(back.findStep("s1")->startCheckpoint.starts_with("checkpoints/"));
    // Ghosts: each step's changed meshes, as wireframes beside its end checkpoint.
    CHECK(fs::exists(saved / "ghosts"));
    const std::vector<ghosts::Mesh>& cubeGhost = ghosts::forStep(back, *back.findStep("s1"));
    REQUIRE(cubeGhost.size() == 1);
    CHECK(cubeGhost[0].name == "box");
    CHECK(cubeGhost[0].edges.size() == 24); // a cube's 12 edges as point pairs
    CHECK(ghosts::forStep(back, *back.findStep("s2")).size() == 1);

    const verify::Report report = verify::run(back);
    INFO(report.toJson().dump(2));
    CHECK(report.ok());
    CHECK(report.passed == 3);

    // Follow it as a learner.
    library::addSource({"user", root / "lessons", "test"});
    progress::reload();
    std::vector<std::string> events;
    const int listener = runner::addListener([&](const std::string& e, const json&) { events.push_back(e); });
    std::string err;
    REQUIRE(runner::start("test-cube", false, &err));
    CHECK(scene::Graph::current().find("box") == nullptr); // the first step starts from the empty start checkpoint
    CHECK_FALSE(runner::state().passed);
    CHECK_FALSE(runner::next());
    REQUIRE(runner::doItForMe(&err));
    CHECK(runner::state().passed);
    CHECK(runner::next());
    CHECK(runner::step()->id == "s2");
    CHECK(runner::closeEnough());
    CHECK(runner::step()->id == "s3");
    CHECK(progress::step(back, *back.findStep("s2")).closeEnough);
    REQUIRE(runner::skipToChapter(0, &err));
    CHECK(runner::step()->id == "s1");
    REQUIRE(runner::goToStep("s3", true, &err));
    REQUIRE(runner::doItForMe(&err));
    CHECK(runner::state().passed);
    CHECK(std::ranges::count(events, std::string("finished")) == 1);

    // Make It Yours: only structural checks, so the extrude step's face count no longer applies.
    REQUIRE(runner::goToStep("s2", true, &err));
    CHECK_FALSE(runner::state().passed);
    REQUIRE(runner::setMakeItYours(true));
    CHECK(runner::state().passed);
    CHECK(progress::mode("test-cube") == "makeItYours");
    REQUIRE(runner::setMakeItYours(false));
    CHECK_FALSE(runner::state().passed);
    CHECK(std::ranges::count(events, std::string("chapterDone")) == 2);

    // Resume lands in the learner's own scene at the saved step.
    runner::pause();
    runner::stop();
    CHECK(fs::exists(progress::scenePath("test-cube")));
    REQUIRE(runner::start("test-cube", true, &err));
    CHECK(runner::step()->id == "s2");
    CHECK(scene::Graph::current().find("box") != nullptr);
    runner::stop();
    runner::removeListener(listener);
    library::removeSourcesOwned("test");
}

TEST_CASE("steps merge into the one before and can be deleted")
{
    const fs::path root = fs::temp_directory_path() / "lila_learn_merge";
    const fs::path rec = recordTake(root / "take");
    Lesson l = authoring::fromRecording(rec, {"merge-test", "Merge", false, false});
    const std::string s2End = l.findStep("s2")->endCheckpoint;
    std::string err;
    REQUIRE(authoring::mergeIntoPrevious(l, "s2", &err));
    CHECK(l.stepCount() == 2);
    CHECK(l.findStep("s1")->endCheckpoint == s2End);
    CHECK(std::ranges::any_of(l.findStep("s1")->solution, [](const Call& c) { return c.command == "polyExtrude"; }));
    CHECK_FALSE(authoring::mergeIntoPrevious(l, "s1", &err));

    Lesson d = authoring::fromRecording(rec, {"delete-test", "Delete", false, false});
    REQUIRE(authoring::removeStep(d, "s2", root / "work", &err));
    CHECK(d.stepCount() == 2);
    CHECK(d.findStep("s3")->startCheckpoint == d.findStep("s1")->endCheckpoint);
    replay::openCheckpoint(d.resolve(d.findStep("s3")->endCheckpoint));
    CHECK(ops::execute("meshInfo", {{"args", {"box"}}})["faces"] == 6); // no extrude any more
}

TEST_CASE("timeline notes keep one layer per author")
{
    const fs::path rec = fs::temp_directory_path() / "lila_learn_notes";
    fs::remove_all(rec);
    replay::addNote(rec, 12.5, "Too fast here", "jared");
    replay::addNote(rec, 3.0, "Nice seam choice", "mentor");
    const std::vector<replay::Note> all = replay::notes(rec);
    REQUIRE(all.size() == 2);
    CHECK(all[0].author == "mentor"); // by time
    CHECK(all[1].text == "Too fast here");
    CHECK_FALSE(replay::removeNote(rec, 12.5, "mentor"));
    CHECK(replay::removeNote(rec, 12.5, "jared"));
    CHECK(replay::notes(rec).size() == 1);
}

TEST_CASE("trimming a step replays the steps after it")
{
    const fs::path root = fs::temp_directory_path() / "lila_learn_trim";
    const fs::path rec = recordTake(root / "take");
    Lesson l = authoring::fromRecording(rec, {"trim-test", "Trim", false, false});
    const std::string before = l.findStep("s3")->startCheckpoint;
    std::string err;
    // Dropping the face selection makes polyExtrude extrude nothing selected; it either fails loudly or the replay goes on.
    const bool ok = authoring::trim(l, "s2", {1}, root / "work", &err);
    if (ok)
        CHECK(l.findStep("s3")->startCheckpoint != before);
    else
        CHECK_FALSE(err.empty());
}

TEST_CASE("health finds missing commands and flags, and aliases make them yellow")
{
    Lesson l;
    l.id = "health-test";
    Chapter c{"ch1", "Model", {}, json::object()};
    Step s;
    s.id = "s1";
    s.solution = {{"noSuchCommand", json::object(), 0, "ui"}, {"polyCube", {{"noSuchFlag", 1}}, 0, "ui"}};
    c.steps.push_back(s);
    l.chapters.push_back(c);
    verify::Report r = verify::health(l);
    CHECK(r.health == "red");
    CHECK(r.problems.size() == 2);

    ops::execute("aliases", {{"add", {"command", "noSuchCommand", "polyCube", "0.28.0"}}});
    l.chapters[0].steps[0].solution.pop_back();
    r = verify::health(l);
    CHECK(r.health == "yellow");
}

TEST_CASE("the lesson commands drive recording, editing and running")
{
    const fs::path root = fs::temp_directory_path() / "lila_learn_commands";
    fs::remove_all(root);
    ops::execute("newScene", json::object());
    ops::execute("lessonRecord", {{"start", true}, {"dir", paths::toUtf8(root / "take")}, {"interval", 0.0}});
    const std::string cube = ui("polyCube")[0];
    ops::execute("lessonRecord", {{"marker", "Cube"}});
    ui("setAttr", {{"args", {cube + ".translateX", 2.0}}});
    ops::execute("lessonRecord", {{"marker", "Wider"}});
    const json status = ops::execute("lessonRecord", {{"stop", true}});
    CHECK(status["recording"] == false);

    json draft = ops::execute("lessonFromRecording", {{"title", "Cmd Lesson"}});
    CHECK(draft["id"] == "cmd-lesson");
    const json step2 = draft["chapters"][0]["steps"][1];
    std::string attrCheck;
    for (const json& c : step2["checks"])
        if (c["type"] == "attribute")
            attrCheck = c["id"];
    REQUIRE_FALSE(attrCheck.empty());
    ops::execute("lessonEdit", {{"step", "s2"}, {"text", "Set {attr:" + cube + ".translateX} to 2."}, {"check", attrCheck}, {"checkState", "accepted"}});
    ops::execute("lessonEdit", {{"step", "s1"}, {"addCheck", {{"type", "meshExists"}, {"params", json::object()}}}});
    ops::execute("lessonEdit", {{"step", "s2"}, {"splitChapter", true}, {"chapterTitle", "Shape"}});
    draft = ops::execute("lessonDraft", json::object());
    CHECK(draft["chapters"].size() == 2);
    CHECK(draft["chapters"][1]["title"] == "Shape");

    const fs::path thumb = root / "thumb.png";
    std::ofstream(thumb, std::ios::binary) << "png";
    ops::execute("lessonEdit", {{"thumbnail", paths::toUtf8(thumb)}});
    const json saved = ops::execute("lessonSave", json::object());
    const fs::path savedDir = paths::fromUtf8(saved["dir"].get<std::string>());
    CHECK(fs::exists(savedDir / "lesson.json"));
    CHECK(fs::exists(savedDir / "thumbnail.png"));
    CHECK(loadPackage(savedDir).thumbnail == "thumbnail.png");
    // Opening the saved package and saving it again writes over itself.
    ops::execute("lessonDraft", {{"open", paths::toUtf8(savedDir)}});
    CHECK_NOTHROW(ops::execute("lessonSave", json::object()));
    CHECK(fs::exists(savedDir / "recording" / "journal.jsonl"));
    CHECK(loadPackage(savedDir).stepCount() == 2);
    const json listed = ops::execute("lessons", json::object());
    CHECK(std::ranges::any_of(listed, [](const json& l) { return l["id"] == "cmd-lesson"; }));
    CHECK(ops::execute("lessonVerify", {{"args", {"cmd-lesson"}}})["ok"] == true);

    json run = ops::execute("lessonRun", {{"start", "cmd-lesson"}, {"fresh", true}});
    CHECK(run["step"] == "s1");
    CHECK(run["passed"] == false);
    run = ops::execute("lessonRun", {{"doIt", true}});
    CHECK(run["passed"] == true);
    run = ops::execute("lessonRun", {{"next", true}});
    CHECK(run["step"] == "s2");
    run = ops::execute("lessonRun", {{"stop", true}});
    CHECK(run["active"] == false);

    // Auto-advance: a passing step moves on by itself.
    ops::execute("lessonDraft", {{"open", "cmd-lesson"}});
    ops::execute("lessonEdit", {{"presenter", {{"autoAdvance", true}}}});
    ops::execute("lessonSave", json::object());
    ops::execute("lessonRun", {{"start", "cmd-lesson"}, {"fresh", true}});
    ops::execute("lessonRun", {{"doIt", true}});
    mainq::drain();
    CHECK(ops::execute("lessonRun", json::object())["step"] == "s2");
    ops::execute("lessonRun", {{"stop", true}});
    CHECK(ops::execute("lessonProgress", {{"args", {"cmd-lesson"}}})["steps"].contains("s1"));
}

TEST_CASE("re-recording a step replaces its solution and replays the steps after it")
{
    const fs::path root = fs::temp_directory_path() / "lila_learn_rerecord";
    const fs::path rec = recordTake(root / "take");
    learn::authoring::Draft& d = learn::authoring::setCurrent({authoring::fromRecording(rec, {"rerecord-test", "Rerecord", false, false}), rec, root / "work"});
    const std::string oldEnd = d.lesson.findStep("s2")->endCheckpoint;

    ops::execute("lessonRerecord", {{"start", true}, {"step", "s2"}});
    // The re-take starts from step 2's start: the cube, before any extrude.
    CHECK(ops::execute("meshInfo", {{"args", {"box"}}})["faces"] == 6);
    ui("selectComponents", {{"args", {"box"}}, {"faces", {0, 1}}});
    ui("polyExtrude", {{"thickness", 0.25}});
    const json kept = ops::execute("lessonRerecord", {{"stop", true}});
    CHECK(kept["kept"] == true);

    learn::Lesson& l = learn::authoring::current()->lesson;
    const Step* s2 = l.findStep("s2");
    CHECK(s2->endCheckpoint != oldEnd);
    CHECK(std::ranges::count_if(s2->solution, [](const Call& c) { return c.command == "polyExtrude"; }) == 1);
    CHECK(l.findStep("s3")->startCheckpoint == s2->endCheckpoint);
    // Step 3 was replayed on the new take, so its end has the wider extrude's faces.
    replay::openCheckpoint(l.resolve(l.findStep("s3")->endCheckpoint));
    CHECK(ops::execute("meshInfo", {{"args", {"box"}}})["faces"].get<int>() > 10);
    authoring::clearCurrent();
}

TEST_CASE("an extension's lessons folder is read when it loads and dropped when it unloads")
{
    const fs::path ext = fs::temp_directory_path() / "lila_learn_ext" / "FakeExtension";
    fs::remove_all(ext);
    fs::create_directories(ext / "lessons");
    fs::copy(fs::path(LILA_SOURCE_DIR) / "tests" / "learn" / "fixtures" / "test-cube", ext / "lessons" / "test-cube", fs::copy_options::recursive);
    events::send({.type = events::Event::ExtensionLoaded, .path = ext, .name = "FakeExtension"});
    const Lesson* l = library::find("test-cube");
    REQUIRE(l);
    CHECK(l->source == "extension");
    CHECK(verify::health(*l).problems.empty());
    events::send({.type = events::Event::ExtensionUnloaded, .path = ext, .name = "FakeExtension"});
    CHECK(library::find("test-cube") == nullptr);
}

TEST_CASE("a step with edits no command made checks on its end scene and Do it for me opens it")
{
    // Stands in for a sculpt or paint stroke: it changes the scene without a recordable command.
    ops::registerCommand({.name = "testStroke",
                          .doc = "Moves a node without leaving a recordable call.",
                          .positionalDoc = "node",
                          .undoable = false,
                          .run = [](const Args& a) -> json {
                              ops::execute("setAttr", {{"args", {a.positional[0].get<std::string>() + ".translateX", 3.0}}});
                              return nullptr;
                          }});
    const fs::path root = fs::temp_directory_path() / "lila_learn_stroke";
    fs::remove_all(root);
    ops::execute("newScene", json::object());
    std::string err;
    REQUIRE(recorder::start({root / "take", 0.0}, &err));
    ui("polyCube", {{"name", "ball"}});
    recorder::marker("Cube");
    ui("testStroke", {{"args", {"ball"}}});
    recorder::marker("Stroke");
    recorder::stop();
    Lesson l = authoring::fromRecording(root / "take", {"stroke-test", "Stroke", false, false});
    CHECK(l.findStep("s1")->replayable());
    REQUIRE_FALSE(l.findStep("s2")->replayable());
    l.findStep("s2")->checks.push_back({"x", "attribute", {{"plug", "ball.translateX"}, {"value", 3.0}}, "accepted"});
    const fs::path saved = authoring::save(l, root / "lessons", root / "take");
    const Lesson back = loadPackage(saved);
    CHECK_FALSE(back.findStep("s2")->replayable());
    const verify::Report r = verify::run(back);
    INFO(r.toJson().dump(2));
    CHECK(r.ok());

    library::addSource({"user", root / "lessons", "stroke"});
    REQUIRE(runner::start("stroke-test", false, &err));
    REQUIRE(runner::goToStep("s2", true, &err));
    CHECK_FALSE(runner::state().passed);
    REQUIRE(runner::doItForMe(&err));
    CHECK(runner::state().passed);
    runner::stop();
    library::removeSourcesOwned("stroke");
    ops::unregisterCommand("testStroke");
}

TEST_CASE("the shape check compares the learner's mesh with the step's ghost, wherever it stands")
{
    const fs::path root = fs::temp_directory_path() / "lila_learn_shape";
    const fs::path rec = recordTake(root / "take");
    Lesson l = authoring::fromRecording(rec, {"shape-test", "Shape", false, false});
    const fs::path saved = authoring::save(l, root / "lessons", rec);
    Lesson back = loadPackage(saved);
    Step& s1 = *back.findStep("s1");
    auto shape = std::ranges::find_if(s1.checks, [](const Check& c) { return c.type == "shape"; });
    REQUIRE(shape != s1.checks.end());
    shape->state = "accepted";
    std::erase_if(s1.checks, [](const Check& c) { return c.type != "shape"; });

    auto passes = [&] {
        const std::vector<checks::Result> r = checks::evaluate(s1, false, &back);
        REQUIRE(r.size() == 1);
        return r[0].pass;
    };
    ops::execute("newScene", json::object());
    const std::string cube = ops::execute("polyCube", {{"name", "box"}})[0];
    CHECK(passes());
    ops::execute("setAttr", {{"args", {cube + ".translate", json::array({50.0, 0.0, 20.0})}}});
    CHECK(passes()); // anywhere: centred before comparing
    ops::execute("setAttr", {{"args", {cube + ".scale", json::array({2.0, 0.5, 1.0})}}});
    CHECK_FALSE(passes());
    ops::execute("newScene", json::object());
    ops::execute("polySphere", {{"name", "box"}});
    CHECK_FALSE(passes());
    CHECK(checks::evaluate(*shape).error); // without its lesson it can't run

    // Off the main thread: the shape result lands with a "checked" event.
    authoring::save(back, root / "lessons", rec);
    library::addSource({"user", root / "lessons", "shape"});
    std::string err;
    REQUIRE(runner::start("shape-test", false, &err));
    int checked = 0;
    const int listener = runner::addListener([&](const std::string& e, const json&) { checked += e == "checked" ? 1 : 0; });
    ops::execute("polyCube", {{"name", "box"}});
    runner::refreshLater();
    for (int i = 0; i < 500 && checked == 0; ++i)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        mainq::drain();
    }
    CHECK(checked == 1);
    CHECK(runner::state().passed);
    runner::removeListener(listener);
    runner::stop();
    library::removeSourcesOwned("shape");
}

TEST_CASE("without markers each edit is a step, and repeats and adjust-last-op stay one")
{
    scene::lastOp::install();
    const fs::path root = fs::temp_directory_path() / "lila_learn_auto";
    fs::remove_all(root);
    ops::execute("newScene", json::object());
    std::string err;
    REQUIRE(recorder::start({root / "take", 0.0, true}, &err));
    const std::string cube = ui("polyCube", {{"name", "box"}})[0];
    scene::lastOp::rerun({{"width", 3.0}}); // adjust-last-op: the same step, with the new width
    ui("select", {{"args", {cube}}});
    ui("setAttr", {{"args", {cube + ".translateX", 1.0}}});
    ui("setAttr", {{"args", {cube + ".translateX", 2.0}}}); // a second nudge of the same thing
    ui("polySphere", {{"name", "ball"}});
    recorder::stop();

    Lesson l = authoring::fromRecording(root / "take", {"auto-test", "Auto", false, false});
    REQUIRE(l.stepCount() == 3);
    const Step& s1 = l.chapters[0].steps[0];
    REQUIRE(s1.solution.size() == 1);
    CHECK(s1.solution[0].command == "polyCube");
    CHECK(s1.solution[0].call.value("width", 0.0) == doctest::Approx(3.0));
    CHECK(s1.replayable());
    const Step& s2 = l.chapters[0].steps[1];
    CHECK(std::ranges::count_if(s2.solution, [](const Call& c) { return c.command == "setAttr"; }) == 2);
    CHECK(l.chapters[0].steps[2].solution.back().command == "polySphere");
    // Suggested checks start accepted, so the lesson works without picking each one.
    CHECK(std::ranges::any_of(s1.checks, [](const Check& c) { return c.type == "meshExists" && c.state == "accepted"; }));
    const fs::path saved = authoring::save(l, root / "lessons", root / "take");
    const verify::Report r = verify::run(loadPackage(saved));
    INFO(r.toJson().dump(2));
    CHECK(r.ok());
}
