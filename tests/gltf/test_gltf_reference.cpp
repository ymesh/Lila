#include "Helpers.h"

#include "scene/Materials.h"

using namespace gltftest;

namespace
{
std::string slotOf(const std::string& mesh)
{
    graph().evaluate();
    const MeshPtr m = node(mesh).as<MeshPtr>(MeshNode::kOutMesh);
    REQUIRE(m);
    REQUIRE(!m->materialNames().empty());
    return m->materialNames().front();
}

std::string exported(const std::string& ext, const char* command, const std::string& name = "Crate")
{
    run("newScene");
    run("polyCube", {{"name", name}});
    run("createMaterial", {{"args", {"Paint"}}, {"baseColor", {1.0, 0.0, 0.0}}});
    run("assignMaterial", {{"args", {"Paint", name}}});
    const std::string path = (tempDir("reference") / ("asset" + ext)).generic_string();
    run("select", {{"args", {name}}});
    run(command, {{"args", {path}}});
    return path;
}
} // namespace

TEST_CASE("a glb references, keeps its path and edits, and reloads")
{
    const std::string glb = exported(".glb", "exportGltf");
    const std::string scene = (tempDir("reference") / "shot.lila").generic_string();
    run("newScene");
    run("polyCube", {{"name", "Crate"}});
    const json playback = run("playbackOptions", {{"query", true}});
    REQUIRE(run("createReference", {{"args", {glb}}, {"namespace", "prop"}}) == "prop");
    CHECK(graph().find("Crate"));
    CHECK(node("prop:Crate").referenceId() != 0);
    CHECK(slotOf("prop:Crate") == "prop:Paint");
    CHECK(materials::find(graph(), "prop:Paint"));
    CHECK(run("playbackOptions", {{"query", true}}) == playback);
    run("setAttr", {{"args", {"prop:Crate.tx", 3}}});
    run("saveScene", {{"args", {scene}}});
    exported(".glb", "exportGltf");
    run("openScene", {{"args", {scene}}});
    CHECK(run("getAttr", {{"args", {"prop:Crate.tx"}}}).get<double>() == doctest::Approx(3));
    CHECK(fs::path(run("references")[0]["path"].get<std::string>()).extension() == ".glb");
    run("reloadReference", {{"args", {"prop"}}});
    CHECK(run("getAttr", {{"args", {"prop:Crate.tx"}}}).get<double>() == doctest::Approx(3));
    run("removeReference", {{"args", {"prop"}}});
    CHECK(!graph().find("prop:Crate"));
}

TEST_CASE("other formats reference")
{
    for (auto [ext, command] : {std::pair{".fbx", "exportFbx"}, {".obj", "exportObj"}, {".stl", "exportStl"}, {".ply", "exportPly"}, {".lilaa", "saveScene"}})
    {
        CAPTURE(ext);
        const std::string path = exported(ext, command);
        run("newScene");
        REQUIRE(run("createReference", {{"args", {path}}, {"namespace", "prop"}}) == "prop");
        int meshes = 0;
        for (NodeId id : graph().nodes())
            if (graph().node(id)->type().isA("mesh") && graph().node(id)->referenceId())
                ++meshes;
        CHECK(meshes == 1);
        if (std::string(ext) == ".lilaa")
            CHECK(slotOf("prop:Crate") == "prop:Paint");
        run("removeReference", {{"args", {"prop"}}});
    }
}

TEST_CASE("a file that can't be referenced says so")
{
    run("newScene");
    const fs::path bad = tempDir("reference") / "cloud.las";
    writeAll(bad, "x");
    CHECK_THROWS_WITH_AS(run("createReference", {{"args", {bad.generic_string()}}}), doctest::Contains("can't be referenced"), CommandError);
    CHECK(run("references").empty());
}

TEST_CASE("an embedded image with an escaped mimeType is written by what its bytes are")
{
    const std::string png = "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mNk+M9QDwADhgGAWjR9awAAAABJRU5ErkJggg==";
    const fs::path file = tempDir("reference") / "escaped.gltf";
    fs::remove_all(tempDir("reference") / "escaped_textures");
    writeAll(file, R"({"asset":{"version":"2.0"},"images":[{"mimeType":"image\/png","uri":"data:image/png;base64,)" + png +
                       R"("}],"textures":[{"source":0}],"materials":[{"name":"Skin","pbrMetallicRoughness":{"baseColorTexture":{"index":0}}}]})");
    run("newScene");
    const json r = run("importGltf", {{"args", {file.generic_string()}}, {"report", true}});
    REQUIRE(r["images"].size() == 1);
    CHECK(fs::path(r["images"][0].get<std::string>()).extension() == ".png");
    CHECK(r["warnings"].empty());
}
