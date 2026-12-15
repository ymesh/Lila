#include <doctest/doctest.h>

#include "learn/Checks.h"
#include "learn/Lesson.h"
#include "learn/Progress.h"
#include "learn/Tokens.h"
#include "ops/Command.h"

#include <filesystem>

using namespace lila;
using namespace lila::learn;
namespace fs = std::filesystem;

namespace
{
Lesson sample()
{
    Lesson l;
    l.id = "sample-lesson";
    l.title = "Sample";
    Chapter c{"ch1", "Model", {}, json::object()};
    Step a;
    a.id = "s1";
    a.title = "Make a cube";
    a.text = "Press {action:mesh.cube} to make a cube.";
    a.checks.push_back({"c1", "meshExists", json::object(), "accepted"});
    a.solution.push_back({"polyCube", json::object(), 1.0, "ui"});
    Step b;
    b.id = "s2";
    b.title = "Widen it";
    b.checks.push_back({"c1", "attribute", {{"plug", "cube1.width"}, {"value", 2.0}}, "suggested"});
    c.steps = {a, b};
    l.chapters.push_back(c);
    l.extra["futureKey"] = 42;
    return l;
}
} // namespace

TEST_CASE("a lesson survives a package round trip, text and unknown keys included")
{
    const fs::path dir = fs::temp_directory_path() / "lila_learn_roundtrip" / "sample-lesson";
    fs::remove_all(dir);
    writePackage(sample(), dir);
    CHECK(fs::exists(dir / "lesson.json"));
    CHECK(fs::exists(dir / "strings" / "en.json"));
    const Lesson back = loadPackage(dir);
    CHECK(back.id == "sample-lesson");
    CHECK(back.extra.value("futureKey", 0) == 42);
    REQUIRE(back.stepCount() == 2);
    const Step* s = back.findStep("s1");
    REQUIRE(s);
    CHECK(s->text == "Press {action:mesh.cube} to make a cube.");
    CHECK(s->solution.at(0).command == "polyCube");
    CHECK(back.findStep("s2")->checks.at(0).state == "suggested");
    // The text lives in strings/en.json, not lesson.json.
    CHECK(toJson(back)["chapters"][0]["steps"][0].contains("text") == false);
}

TEST_CASE("format 0 lessons upgrade into one chapter, newer formats are refused")
{
    json v0 = {{"id", "old-one"}, {"title", "Old"}, {"steps", {{{"id", "a"}, {"text", "hi"}}}}};
    std::vector<std::string> notes;
    const json up = upgrade(v0, &notes);
    CHECK(up["format"] == 1);
    CHECK(up["chapters"].size() == 1);
    CHECK(notes.size() == 1);
    CHECK(parse(v0).findStep("a")->text == "hi");
    CHECK_THROWS(upgrade({{"format", kFormatVersion + 1}, {"id", "x"}}));
    CHECK_THROWS(parse({{"format", 1}, {"id", "Bad Id"}}));
}

TEST_CASE("ids come from titles")
{
    CHECK(idFromTitle("Teddy Bear!") == "teddy-bear");
    CHECK(idFromTitle("3D basics") == "d-basics");
    CHECK(validId("teddy-bear"));
    CHECK_FALSE(validId("Teddy"));
}

TEST_CASE("tokens render through the resolver and ignore plain braces")
{
    const auto toks = tokens::parse("Press {action:mesh.extrude}, set {attr:cube1.width} {not a token} {x:y}");
    REQUIRE(toks.size() == 2);
    CHECK(toks[0].kind == "action");
    CHECK(toks[0].arg == "mesh.extrude");
    CHECK(toks[1].kind == "attr");
    CHECK(tokens::render("Press {action:mesh.extrude}.", [](const tokens::Token& t) { return "<" + t.arg + ">"; }) == "Press <mesh.extrude>.");
    CHECK(tokens::render("{action:a.b}") == "a.b");
}

TEST_CASE("progress is keyed by step id and reopens a changed step")
{
    progress::reload();
    Lesson l = sample();
    CHECK_FALSE(progress::started(l.id));
    progress::markStarted(l);
    progress::markStep(l, l.chapters[0].steps[0]);
    CHECK(progress::step(l, l.chapters[0].steps[0]).done);
    CHECK(progress::stepsDone(l) == 1);
    CHECK(progress::resumeStep(l) == "s2");

    // The lesson's next version changes s1's text: it reopens as updated, the rest stays.
    l.chapters[0].steps[0].text = "Make a cube with the shelf.";
    l.version = "1.1.0";
    const progress::StepState st = progress::step(l, l.chapters[0].steps[0]);
    CHECK_FALSE(st.done);
    CHECK(st.updated);

    progress::reload();
    CHECK(progress::started(l.id));
    progress::reset(l.id);
    CHECK_FALSE(progress::started(l.id));
}

TEST_CASE("checks measure the scene and tolerate other names")
{
    ops::execute("newScene", json::object());
    Check exists{"c1", "meshExists", {{"node", "notThere"}}, "accepted"};
    CHECK_FALSE(checks::evaluate(exists).pass);
    const std::string cube = ops::execute("polyCube", json::object())[0];
    CHECK(checks::evaluate(exists).pass);
    CHECK(checks::evaluate(Check{"c2", "faceCount", {{"min", 6}, {"max", 6}}, "accepted"}).pass);
    const checks::Result few = checks::evaluate(Check{"c3", "faceCount", {{"min", 20}, {"max", 30}}, "accepted"});
    CHECK_FALSE(few.pass);
    CHECK(few.score < 1.0);
    CHECK(checks::evaluate(Check{"c4", "attribute", {{"plug", cube + ".translateX"}, {"value", 0.0}}, "accepted"}).pass);
    CHECK(checks::evaluate(Check{"c5", "nope", json::object(), "accepted"}).error);
    CHECK(checks::evaluate(Check{"c6", "hasUVs", json::object(), "accepted"}).pass);
    CHECK(checks::evaluate(Check{"c7", "uvOverlap", {{"maxFaces", 0}}, "accepted"}).pass);
    CHECK_FALSE(checks::evaluate(Check{"c8", "materialAssigned", json::object(), "accepted"}).pass);
    CHECK(checks::evaluate(Check{"c11", "validation", json::object(), "accepted"}).pass);
    CHECK(checks::evaluate(Check{"c9", "texelDensity", {{"min", 0.0}, {"max", 1e9}}, "accepted"}).pass);
    CHECK_FALSE(checks::evaluate(Check{"c10", "texelDensity", {{"min", 1e8}, {"max", 1e9}}, "accepted"}).pass);

    const json summary = checks::summarize();
    CHECK(summary["meshes"][cube]["faces"] == 6);
}

TEST_CASE("suggested checks follow what a step changed")
{
    const json before = {{"meshes", json::object()}};
    const json after = {{"meshes", {{"cube1", {{"faces", 10}, {"uvs", true}, {"stretch", 0.05}, {"overlaps", 0}, {"materials", {"red"}}}}}}};
    const std::vector<Call> calls = {{"polyCube", json::object(), 0, "ui"}, {"uvUnwrap", json::object(), 1, "ui"},
                                     {"setAttr", {{"args", {"cube1.width", 2.0}}}, 2, "ui"}};
    const std::vector<Check> s = checks::suggest(before, after, calls);
    auto has = [&](const char* type) { return std::ranges::any_of(s, [&](const Check& c) { return c.type == type; }); };
    CHECK(has("meshExists"));
    CHECK(has("faceCount"));
    CHECK(has("hasUVs"));
    CHECK(has("uvStretch"));
    CHECK(has("uvOverlap"));
    CHECK(has("materialAssigned"));
    CHECK(has("attribute"));
    CHECK(std::ranges::all_of(s, [](const Check& c) { return c.state == "suggested"; }));

    // An extrude from 6 to 10 faces: the range starts above 6, so the untouched cube doesn't pass.
    const json grown = {{"meshes", {{"cube1", {{"faces", 10}}}}}};
    const json had = {{"meshes", {{"cube1", {{"faces", 6}}}}}};
    for (const Check& c : checks::suggest(had, grown, {}))
        if (c.type == "faceCount")
            CHECK(c.params["min"].get<int>() == 7);
}
