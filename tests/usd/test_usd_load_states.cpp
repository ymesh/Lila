// Load states of a live stage: assets built in full, as proxies or as boxes, and what loads them again.

#include "UsdTestUtil.h"

#include "ops/Undo.h"
#include "scene/StandIns.h"

#include <format>

using namespace lila;
using namespace lila::scene;
using namespace lila::usdtest;

namespace
{
std::string quad(const char* name, double size, const char* purpose = "default")
{
    return std::format("def Mesh \"{0}\"\n{{\nuniform token purpose = \"{1}\"\nint[] faceVertexCounts = [4]\nint[] faceVertexIndices = [0, 1, 2, 3]\n"
                       "point3f[] points = [(0, 0, 0), ({2}, 0, 0), ({2}, {2}, 0), (0, {2}, {2})]\n}}\n",
                       name, purpose, size);
}

const char* kHead = "#usda 1.0\n(\n    defaultPrim = \"{}\"\n    metersPerUnit = 0.01\n    upAxis = \"Z\"\n)\n";

void write(const fs::path& p, const std::string& text) { std::ofstream(p, std::ios::binary) << text; }

/** A set with a table that has a proxy, two chairs that don't (one moved), and a floor mesh of its own. */
std::string writeSet(const char* folder)
{
    const fs::path dir = tempDir() / "loading" / folder;
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir);
    const auto head = [](const char* prim) { return std::vformat(kHead, std::make_format_args(prim)); };
    write(dir / "table.usda", head("Table") + "def Xform \"Table\" (\n    kind = \"component\"\n)\n{\n" + quad("Top", 10, "render") + quad("Legs", 8) +
                                  quad("Stand", 10, "proxy") + "}\n");
    write(dir / "chair.usda", head("Chair") + "def Xform \"Chair\" (\n    kind = \"component\"\n)\n{\n" + quad("Seat", 4) + quad("Back", 6) + "}\n");
    const auto asset = [](const char* name, const char* file, double x) {
        return std::format("def Xform \"{}\" (\n    prepend payload = @./{}@\n)\n{{\ndouble3 xformOp:translate = ({}, 0, 0)\n"
                           "uniform token[] xformOpOrder = [\"xformOp:translate\"]\n}}\n",
                           name, file, x);
    };
    write(dir / "set.usda", head("Set") + "def Xform \"Set\" (\n    kind = \"assembly\"\n)\n{\ndef Xform \"Props\" (\n    kind = \"group\"\n)\n{\n" +
                                asset("Table", "table.usda", 0) + asset("ChairA", "chair.usda", 20) + asset("ChairB", "chair.usda", 40) + "}\n" +
                                quad("Floor", 100) + "}\n");
    return (dir / "set.usda").generic_string();
}

std::string open(const char* folder, const char* state = "full")
{
    fresh();
    return run("usdStageOpen", {{"args", {writeSet(folder)}}, {"state", state}}).get<std::string>();
}

bool there(const std::string& name) { return graph().find(name) != nullptr; }

/** The stand-in under an asset, null when it is loaded in full. */
const Node* standIn(const std::string& asset)
{
    const std::vector<NodeId> found = standIns::under(graph(), {node(asset).id()});
    return found.size() == 1 ? graph().node(found[0]) : nullptr;
}

MeshPtr proxyOf(const std::string& asset)
{
    const Node* s = standIn(asset);
    return s ? s->as<MeshPtr>(s->type().attrIndex("standInMesh")) : nullptr;
}

glm::dvec3 boxSize(const std::string& asset)
{
    const Node* s = standIn(asset);
    return s ? s->as<glm::dvec3>(s->type().attrIndex("boundsMax")) - s->as<glm::dvec3>(s->type().attrIndex("boundsMin")) : glm::dvec3(0.0);
}

json counts(const std::string& stage) { return run("usdStageInfo", {{"args", {stage}}})["assets"]; }
} // namespace

TEST_CASE("usd loading: a stage opens in full by default and says how many assets it has")
{
    const std::string stage = open("full");
    CHECK(there("Table|Top"));
    CHECK(there("ChairB|Back"));
    CHECK(standIns::under(graph(), {}).empty());
    CHECK(counts(stage) == json{{"full", 4}, {"proxy", 0}, {"unloaded", 0}});
}

TEST_CASE("usd loading: proxies are the file's own where it has them, else a copy of the asset")
{
    const std::string stage = open("proxy", "proxy");
    CHECK(there("Table"));
    CHECK_FALSE(there("Table|Top"));
    REQUIRE(proxyOf("Table"));
    CHECK(proxyOf("Table")->numFaces() == 1);
    REQUIRE(proxyOf("ChairA"));
    CHECK(proxyOf("ChairA")->numFaces() >= 2);
    CHECK(proxyOf("ChairA") == proxyOf("ChairB"));
    CHECK(near(glm::dvec3(world("ChairB")[3]), glm::dvec3(world("Table")[3]) + (glm::dvec3(world("ChairA")[3]) - glm::dvec3(world("Table")[3])) * 2.0, 1e-6));
    CHECK(counts(stage) == json{{"full", 0}, {"proxy", 4}, {"unloaded", 0}});
}

TEST_CASE("usd loading: unloaded assets keep their node and bounds, and drop their payload")
{
    const std::string stage = open("unloaded", "unloaded");
    REQUIRE(standIn("ChairA"));
    CHECK_FALSE(proxyOf("ChairA"));
    glm::dvec3 size = boxSize("ChairA");
    CHECK(std::max({size.x, size.y, size.z}) == doctest::Approx(6.0));
    for (const json& p : run("usdStageInfo", {{"args", {stage}}})["payloads"])
        CHECK_FALSE(p["loaded"].get<bool>());

    run("usdLoadState", {{"args", {"ChairA"}}, {"state", "full"}});
    CHECK(there("ChairA|Seat"));
    CHECK_FALSE(standIn("ChairA"));
    CHECK(standIn("ChairB"));
    CHECK(counts(stage) == json{{"full", 1}, {"proxy", 0}, {"unloaded", 3}});
}

TEST_CASE("usd loading: moves made on a stand-in reach the edit layer, and edits survive unloading")
{
    const std::string stage = open("edits", "unloaded");
    run("setAttr", {{"args", {"ChairA.translate", {1, 2, 3}}}});
    const glm::dmat4 moved = world("ChairA");
    run("usdLoadState", {{"args", {"ChairA"}}, {"state", "full"}});
    CHECK(near(world("ChairA"), moved, 1e-6));

    run("setAttr", {{"args", {"Seat.translate", {0, 5, 0}}}});
    const glm::dmat4 seat = world("ChairA|Seat");
    run("usdLoadState", {{"args", {"ChairA|Seat"}}, {"state", "unloaded"}});
    CHECK_FALSE(there("ChairA|Seat"));
    run("usdLoadState", {{"args", {"ChairA"}}, {"state", "full"}});
    CHECK(near(world("ChairA|Seat"), seat, 1e-6));
}

TEST_CASE("usd loading: nothing of a stand-in is written to USD")
{
    const std::string stage = open("clean");
    const std::string before = run("usdStageInfo", {{"args", {stage}}})["dirty"].dump();
    run("usdLoadState", {{"args", {stage}}, {"state", "proxy"}});
    run("usdLoadState", {{"args", {stage}}, {"state", "unloaded"}});
    run("usdLoadState", {{"args", {stage}}, {"state", "full"}});
    CHECK(run("usdStageInfo", {{"args", {stage}}})["dirty"].dump() == before);
}

TEST_CASE("usd loading: undo and redo walk the states")
{
    const std::string stage = open("undo");
    run("usdLoadState", {{"args", {"ChairA"}}, {"state", "unloaded"}});
    CHECK(standIn("ChairA"));
    run("undo");
    CHECK(there("ChairA|Seat"));
    CHECK_FALSE(standIn("ChairA"));
    CHECK(counts(stage)["unloaded"] == 0);
    run("redo");
    CHECK_FALSE(there("ChairA|Seat"));
    CHECK(standIn("ChairA"));
    CHECK(counts(stage)["unloaded"] == 1);
}

TEST_CASE("usd loading: only takes the others down to what the file has for them")
{
    const std::string stage = open("only");
    run("select", {{"args", {"ChairA|Seat"}}});
    run("usdLoadState", {{"state", "full"}, {"only", true}});
    CHECK(there("ChairA|Seat"));
    CHECK(proxyOf("Table"));
    REQUIRE(standIn("ChairB"));
    CHECK_FALSE(proxyOf("ChairB"));
    CHECK(counts(stage) == json{{"full", 1}, {"proxy", 1}, {"unloaded", 2}});
}

TEST_CASE("usd loading: a group stands for its assets, and what was selected inside one selects it")
{
    const std::string stage = open("group");
    run("select", {{"args", {"ChairB|Back"}}});
    run("usdLoadState", {{"args", {"Props"}}, {"state", "proxy"}});
    CHECK(counts(stage) == json{{"full", 1}, {"proxy", 3}, {"unloaded", 0}});
    REQUIRE(graph().selection().size() == 1);
    CHECK(graph().selection()[0] == node("ChairB").id());
}

TEST_CASE("usd loading: states come back with the scene")
{
    const std::string stage = open("saved");
    run("usdLoadState", {{"args", {"ChairA"}}, {"state", "unloaded"}});
    run("usdLoadState", {{"args", {"Table"}}, {"state", "proxy"}});
    const glm::dvec3 size = boxSize("ChairA");
    const std::string file = (tempDir() / "loading" / "saved" / "scene.lila").generic_string();
    run("saveScene", {{"args", {file}}});
    fresh();
    run("openScene", {{"args", {file}}});
    CHECK(standIn("ChairA"));
    CHECK(near(boxSize("ChairA"), size, 1e-6));
    CHECK(proxyOf("Table"));
    CHECK(counts(stage) == json{{"full", 2}, {"proxy", 1}, {"unloaded", 1}});
    run("usdLoadState", {{"args", {stage}}, {"state", "full"}});
    CHECK(there("ChairA|Seat"));
    CHECK(there("Table|Top"));
}

TEST_CASE("usd loading: an export loads what it writes in full first")
{
    open("export", "unloaded");
    const std::string out = (tempDir() / "loading" / "export" / "chair.obj").generic_string();
    run("exportObj", {{"args", {out, "ChairA|Seat"}}});
    CHECK(has(readAll(out), "Seat"));
    CHECK(there("ChairA|Seat"));
    CHECK(standIn("ChairB"));
    run("exportUsd", {{"args", {(tempDir() / "loading" / "export" / "all.usda").generic_string()}}, {"selectionOnly", false}});
    CHECK(standIns::under(graph(), {}).empty());
}

TEST_CASE("usd loading: automatic keeps a small file full")
{
    const std::string stage = open("auto", "auto");
    CHECK(counts(stage)["full"] == 4);
    CHECK_THROWS(run("usdLoadState", {{"args", {stage}}, {"state", "half"}}));
}
