// Importing part of a file: usdFilePrims and the prims flag of usdStageOpen and importUsd.

#include "UsdTestUtil.h"

using namespace lila;
using namespace lila::scene;
using namespace lila::usdtest;

namespace
{
const char* kTri = "int[] faceVertexCounts = [3]\nint[] faceVertexIndices = [0, 1, 2]\npoint3f[] points = [(0, 0, 0), (1, 0, 0), (0, 1, 0)]\n";

/** Two props sharing nothing, a copy referencing one of them, a mesh bound to a material inside another prop, and nested variants. */
std::string pickStage()
{
    const std::string tri = kTri;
    return "#usda 1.0\n(\n    defaultPrim = \"World\"\n    metersPerUnit = 0.01\n    upAxis = \"Z\"\n)\n"
           "def Xform \"World\"\n{\n"
           "def Xform \"Chair\"\n{\ndef Mesh \"Seat\"\n{\n" + tri + "}\ndef Mesh \"Leg\"\n{\n" + tri + "}\n}\n"
           "def \"Copy\" (\n    prepend references = </World/Chair>\n)\n{\n}\n"
           "def Xform \"Lamp\"\n{\ndef Mesh \"Shade\"\n{\n" + tri + "rel material:binding = </World/Shop/Looks/Red>\n}\n}\n"
           "def Xform \"Shop\"\n{\ndef Mesh \"Counter\"\n{\n" + tri + "}\ndef Scope \"Looks\"\n{\n"
           "def Material \"Red\"\n{\ntoken outputs:surface.connect = </World/Shop/Looks/Red/S.outputs:surface>\n"
           "def Shader \"S\"\n{\nuniform token info:id = \"UsdPreviewSurface\"\ncolor3f inputs:diffuseColor = (1, 0, 0)\ntoken outputs:surface\n}\n}\n}\n}\n"
           "def Xform \"Skull\" (\n    variants = {\n        string style = \"real\"\n    }\n    prepend variantSets = \"style\"\n)\n{\n"
           "variantSet \"style\" = {\n"
           "\"real\" {\ndef Xform \"Real\" (\n    variants = {\n        string detail = \"high\"\n    }\n    prepend variantSets = \"detail\"\n)\n{\n"
           "variantSet \"detail\" = {\n\"high\" {\ndef Mesh \"High\"\n{\n" + tri + "}\n}\n\"low\" {\ndef Mesh \"Low\"\n{\n" + tri + "}\n}\n}\n}\n}\n"
           "\"toon\" {\ndef Mesh \"Toon\"\n{\n" + tri + "}\n}\n}\n}\n"
           "}\n";
}

std::string writeStage(const char* folder)
{
    const fs::path dir = tempDir() / "pick" / folder;
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir);
    std::ofstream(dir / "set.usda", std::ios::binary) << pickStage();
    return (dir / "set.usda").generic_string();
}

const json* primAt(const json& prims, const std::string& path)
{
    for (const json& p : prims)
    {
        if (p["path"] == path)
            return &p;
        if (p.contains("children"))
            if (const json* found = primAt(p["children"], path))
                return found;
    }
    return nullptr;
}

bool inScene(const char* name) { return graph().find(name) != nullptr; }
} // namespace

TEST_CASE("usd pick: usdFilePrims lists what an import makes, for the variants given")
{
    fresh();
    const std::string file = writeStage("list");
    json r = run("usdFilePrims", {{"args", {file}}});
    CHECK(r["defaultPrim"] == "/World");
    CHECK(primAt(r["prims"], "/World/Chair/Seat"));
    CHECK(primAt(r["prims"], "/World/Copy/Seat"));
    CHECK_FALSE(primAt(r["prims"], "/World/Shop/Looks"));
    CHECK(primAt(r["prims"], "/World/Skull/Real/High"));
    CHECK((*primAt(r["prims"], "/World/Skull"))["variants"][0]["selection"] == "real");

    r = run("usdFilePrims", {{"args", {file}}, {"variants", {{"/World/Skull/Real", {{"detail", "low"}}}}}});
    CHECK(primAt(r["prims"], "/World/Skull/Real/Low"));
    CHECK_FALSE(primAt(r["prims"], "/World/Skull/Real/High"));
    CHECK(graph().roots().empty());
}

TEST_CASE("usd pick: a stage opened with prims keeps to them through a reload and a save")
{
    UpAxisScope axis(math::UpAxis::Z);
    fresh();
    const std::string file = writeStage("stage");
    const std::string stage = run("usdStageOpen", {{"args", {file}}, {"prims", {"/World/Chair/Seat", "/World/Lamp"}}});
    auto picked = [&] {
        CHECK(inScene("Chair|Seat"));
        CHECK_FALSE(inScene("Chair|Leg"));
        CHECK(inScene("Lamp|Shade"));
        CHECK_FALSE(inScene("Counter"));
        CHECK_FALSE(inScene("Copy"));
        CHECK_FALSE(inScene("Skull"));
    };
    picked();
    // The lamp's material is inside the shop.
    CHECK(materials::find(graph(), "Red"));
    CHECK(listed(run("usdStageInfo", {{"args", {stage}}})["leftOut"], "/World/Skull"));

    run("usdStageReload");
    picked();
    // An edit and a new object are still written, and nothing left out is mentioned in the edit layer.
    graph().setValue({node("Lamp").id(), Transform::kTranslate, -1}, glm::dvec3(1, 2, 3));
    addMesh("Pebble", geo::makeCube({}), node("World").id());
    const std::string scene = (fs::path(file).parent_path() / "scene.lila").generic_string();
    run("saveScene", {{"args", {scene}}});
    const std::string edits = run("usdStageInfo", {{"args", {stage}}, {"edits", true}})["edits"];
    CHECK(has(edits, "Pebble"));
    CHECK(has(edits, "Lamp"));
    CHECK_FALSE(has(edits, "active"));
    CHECK_FALSE(has(edits, "Skull"));

    run("openScene", {{"args", {scene}}, {"force", true}});
    run("usdStageReload");
    picked();
    CHECK(inScene("Pebble"));
}

TEST_CASE("usd pick: a prim others in the file reference stays active for them")
{
    fresh();
    const std::string file = writeStage("reference");
    run("usdStageOpen", {{"args", {file}}, {"prims", {"/World/Copy"}}});
    CHECK(inScene("Copy|Seat"));
    CHECK(inScene("Copy|Leg"));
    CHECK_FALSE(inScene("Lamp"));
}

TEST_CASE("usd pick: prims and variants together, and paths that don't exist")
{
    fresh();
    const std::string file = writeStage("both");
    json r = run("importUsd", {{"args", {file}}, {"prims", {"/World/Skull", "/World/Nope"}}, {"variants", {{"/World/Skull", {{"style", "toon"}}}}}, {"report", true}});
    CHECK(inScene("Skull|Toon"));
    CHECK_FALSE(inScene("Chair"));
    CHECK(listed(r["warnings"], "/World/Nope"));
    fresh();
    CHECK_THROWS(run("importUsd", {{"args", {file}}, {"prims", {"/World/Nope"}}}));
    CHECK_THROWS(run("usdStageOpen", {{"args", {file}}, {"prims", {"/World/Nope"}}}));
    CHECK(graph().roots().empty());
}
