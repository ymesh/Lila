#include <doctest/doctest.h>

#include "core/ImageIO.h"
#include "extensions/ExtensionManager.h"
#include "ops/Command.h"
#include "scene/Anim.h"
#include "scene/Graph.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <glm/glm.hpp>

using namespace lila;
using json = nlohmann::json;

namespace
{
json run(const char* name, json call = json::object()) { return ops::execute(name, call); }
json args(std::initializer_list<json> a) { return {{"args", json(a)}}; }

void load()
{
    if (!ops::find("plumeCreate"))
        REQUIRE(extensions::ExtensionManager::get().load(LILA_TEST_PLUME_PACKAGE) == "Plume");
}

/** A small, quick domain: 24 x 36 x 24 voxels. */
std::string smallSmoke()
{
    run("newScene");
    json made = run("plumeCreate", {{"preset", "smoke"}, {"voxelSize", 8.0}, {"name", "Plume"}});
    const std::string d = made["domain"];
    run("setAttr", args({d + ".size", json::array({192, 288, 192})}));
    run("setAttr", args({d + ".startFrame", 1}));
    run("setAttr", args({d + ".device", "cpu"}));
    return d;
}

} // namespace

TEST_CASE("plume: a preset makes a domain with connected emitters")
{
    load();
    run("newScene");
    json made = run("plumeCreate", {{"preset", "campfire"}});
    REQUIRE(made["emitters"].size() == 1);
    const std::string d = made["domain"];
    CHECK(run("getAttr", args({d + ".voxelSize"})).get<double>() == doctest::Approx(2.5));
    const std::string e = made["emitters"][0];
    CHECK(run("getAttr", args({e + ".fuel"})).get<double>() > 0.0);
    // Every preset applies.
    for (const json& p : run("plumePresets"))
    {
        run("newScene");
        CHECK_NOTHROW(run("plumeCreate", {{"preset", p["id"]}}));
    }
}

TEST_CASE("plume: simulating fills the cache on the CPU in batch")
{
    load();
    const std::string d = smallSmoke();
    json info = run("plumeSimulate", {{"args", {d}}, {"frame", 6}});
    CHECK(info["device"] == "CPU");
    CHECK(info["cachedFrom"] == 1);
    CHECK(info["cachedTo"] == 6);
    CHECK(info["error"] == "");
    // Without a renderer the GPU can't run, and the info says so.
    run("setAttr", args({d + ".device", "gpu"}));
    run("plumeClearCache", args({d}));
    info = run("plumeSimulate", {{"args", {d}}, {"frame", 2}});
    CHECK(info["device"] == "CPU");
    CHECK(info["deviceNote"] != "");
}

TEST_CASE("plume: an edit drops the frames it changes")
{
    load();
    const std::string d = smallSmoke();
    run("plumeSimulate", {{"args", {d}}, {"frame", 5}});
    // Moving an unrelated object keeps the cache.
    const std::string cube = run("polyCube")[0];
    run("setAttr", args({cube + ".translate", json::array({500, 0, 0})}));
    run("plumeSimulate", {{"args", {d}}, {"frame", 5}});
    CHECK(run("plumeInfo", args({d}))["cachedTo"] == 5);
    // A solver setting changes every frame.
    run("setAttr", args({d + ".buoyancy", 400.0}));
    json info = run("plumeSimulate", {{"args", {d}}, {"frame", 3}});
    CHECK(info["cachedTo"] == 3);
}

TEST_CASE("plume: a VDB sequence goes out, bakes, and plays back from disk")
{
    load();
    const std::string d = smallSmoke();
    const auto dir = std::filesystem::temp_directory_path() / "lila_plume_test_vdb";
    std::filesystem::remove_all(dir);
    json out = run("plumeBake", {{"args", {d}}, {"path", (dir / "smoke.####.vdb").string()}, {"start", 1}, {"end", 4}});
    REQUIRE(out["files"].size() == 4);
    for (const json& f : out["files"])
        CHECK(std::filesystem::exists(f.get<std::string>()));
    CHECK(std::filesystem::exists(dir / "smoke.0004.vdb"));
    CHECK(run("getAttr", args({d + ".source"})).get<int>() == 1);
    // Re-exporting from the files source reads them back.
    json again = run("plumeExportVDB", {{"args", {d}}, {"path", (dir / "copy.####.vdb").string()}, {"start", 2}, {"end", 3}});
    CHECK(again["files"].size() == 2);
    CHECK(std::filesystem::file_size(dir / "copy.0003.vdb") > 0);
    std::filesystem::remove_all(dir);
}

TEST_CASE("plume: sources plug into the domain and show in its arrays")
{
    load();
    const std::string d = smallSmoke();
    json c = run("plumeAddCollider", {{"args", {d}}, {"shape", "box"}});
    json f = run("plumeAddForce", {{"args", {d}}, {"kind", "vortex"}, {"strength", 300.0}});
    REQUIRE(c.size() == 1);
    REQUIRE(f.size() == 1);
    json conns = run("listConnections", args({d}));
    CHECK(conns.dump().find(c[0].get<std::string>()) != std::string::npos);
    json info = run("plumeSimulate", {{"args", {d}}, {"frame", 3}});
    CHECK(info["error"] == "");
}

TEST_CASE("plume: a baked domain plays back where it was, moved or not")
{
    load();
    const std::string d = smallSmoke();
    run("setAttr", args({d + ".translate", json::array({300, 50, 0})}));
    const std::string e = run("plumeAddEmitter", {{"args", {d}}})[0];
    run("setAttr", args({e + ".translate", json::array({300, 80, 0})}));
    const json live = run("plumeInfo", {{"args", {d}}, {"frame", 4}})["frame"];
    const auto dir = std::filesystem::temp_directory_path() / "lila_plume_test_moved";
    run("plumeBake", {{"args", {d}}, {"path", (dir / "m.####.vdb").string()}, {"start", 1}, {"end", 4}});
    const json disk = run("plumeInfo", {{"args", {d}}, {"frame", 4}})["frame"];
    REQUIRE(live["totalDensity"].get<double>() > 0.0);
    CHECK(disk["totalDensity"].get<double>() == doctest::Approx(live["totalDensity"].get<double>()).epsilon(0.01));
    for (int a = 0; a < 3; ++a)
        CHECK(disk["centre"][a].get<double>() == doctest::Approx(live["centre"][a].get<double>()).epsilon(0.01));
    std::filesystem::remove_all(dir);
}

TEST_CASE("plume: an empty frame still writes every grid, and reads back empty")
{
    load();
    run("newScene");
    json made = run("plumeCreate", {{"preset", "smoke"}, {"voxelSize", 16.0}});
    const std::string d = made["domain"];
    run("setAttr", args({made["emitters"][0].get<std::string>() + ".enabled", false}));
    const auto dir = std::filesystem::temp_directory_path() / "lila_plume_test_empty";
    json out = run("plumeBake", {{"args", {d}}, {"path", (dir / "e.####.vdb").string()}, {"start", 1}, {"end", 1}});
    CHECK(std::filesystem::exists(out["files"][0].get<std::string>()));
    CHECK(run("plumeInfo", {{"args", {d}}, {"frame", 1}})["frame"]["totalDensity"] == 0.0);
    std::filesystem::remove_all(dir);
}

TEST_CASE("plume: a flipbook has every sheet, and its motion points up with the rising smoke")
{
    load();
    const std::string d = smallSmoke();
    const auto dir = std::filesystem::temp_directory_path() / "lila_plume_test_flipbook";
    json out = run("plumeExportFlipbook", {{"args", {d}}, {"path", (dir / "fb").string()}, {"start", 5}, {"end", 16}, {"cellSize", 32}, {"loop", 3}, {"format", "exr"}});
    CHECK(out["frames"] == 9);
    CHECK(out["columns"] == 3);
    REQUIRE(out["textures"].size() == 6);
    for (const json& t : out["textures"])
        CHECK(std::filesystem::exists(t.get<std::string>()));
    const image::Image color = image::read(out["textures"]["color"].get<std::string>()), motion = image::read(out["textures"]["motion"].get<std::string>());
    REQUIRE(color.width == 96);
    double alpha = 0.0, upward = 0.0, peak = 0.0;
    for (size_t p = 0; p < size_t(96 * 96); ++p)
    {
        const double a = color.rgba[p * 4 + 3];
        alpha += a;
        peak = std::max(peak, a);
        upward += a * (0.5 - motion.rgba[p * 4 + 1]);
    }
    CHECK(peak > 0.1);
    CHECK(peak <= 1.0);
    CHECK(alpha < 96 * 96 * 0.9);
    CHECK(upward > 0.0);
    // Six-way light is premultiplied, and smoke seen from the front is brighter lit from the front than from behind.
    const image::Image lightA = image::read(out["textures"]["lightA"].get<std::string>()), lightB = image::read(out["textures"]["lightB"].get<std::string>());
    double front = 0.0, behind = 0.0, over = 0.0;
    for (size_t p = 0; p < size_t(96 * 96); ++p)
    {
        front += lightA.rgba[p * 4 + 2];
        behind += lightB.rgba[p * 4 + 2];
        for (int c = 0; c < 3; ++c)
            over = std::max({over, double(lightA.rgba[p * 4 + c]) - color.rgba[p * 4 + 3], double(lightB.rgba[p * 4 + c]) - color.rgba[p * 4 + 3]});
    }
    CHECK(front > behind);
    CHECK(behind > 0.0);
    CHECK(over < 1e-3);
    CHECK_THROWS(run("plumeExportFlipbook", {{"args", {d}}, {"start", 1}, {"end", 4}, {"loop", 3}}));
    std::filesystem::remove_all(dir);
}

TEST_CASE("plume: a box volume holds every frame in the smoke's bounds, densest where the smoke is")
{
    load();
    const std::string d = smallSmoke();
    const auto file = std::filesystem::temp_directory_path() / "lila_plume_test_box" / "smoke.box";
    json out = run("plumeExportBox", {{"args", {d}}, {"path", file.string()}, {"start", 4}, {"end", 9}, {"resolution", 8}});
    const glm::ivec3 dims(out["dims"][0].get<int>(), out["dims"][1].get<int>(), out["dims"][2].get<int>());
    CHECK(std::max({dims.x, dims.y, dims.z}) == 8);
    CHECK(out["frames"] == 6);
    const int w = out["width"], h = out["height"], columns = out["columns"];
    CHECK(w == columns * dims.x);
    CHECK(h == (dims.z + columns - 1) / columns * dims.y);
    CHECK(out["peakDensity"].get<double>() > 0.0);
    REQUIRE(std::filesystem::file_size(file) == size_t(w) * h * 4 * 6);
    // The box sits inside the domain (192 x 288 x 192 cm, from y 0) and spans what the smoke filled.
    const glm::dvec3 corner(out["corner"][0], out["corner"][1], out["corner"][2]);
    const glm::dvec3 size(out["axes"][0][0], out["axes"][1][1], out["axes"][2][2]);
    CHECK(corner.y >= -1.0);
    CHECK(size.x > 0.0);
    CHECK(size.y <= 289.0);
    CHECK(corner.x + size.x <= 97.0);
    std::vector<unsigned char> bytes;
    {
        std::ifstream in(file, std::ios::binary);
        bytes.assign(std::istreambuf_iterator<char>(in), {});
    }
    const size_t layer = size_t(w) * h * 4;
    int peak = 0, firstPeak = 0;
    for (size_t p = 0; p < layer; p += 4)
    {
        CHECK(bytes[layer * 5 + p + 3] == 255);
        peak = std::max(peak, int(bytes[layer * 5 + p + 2]));
        firstPeak = std::max(firstPeak, int(bytes[p + 2]));
    }
    CHECK(peak > 64);
    CHECK(firstPeak > 0);
    CHECK(std::filesystem::exists(out["json"].get<std::string>()));
    std::filesystem::remove_all(file.parent_path());
}

TEST_CASE("plume: Plume Volume brings a simulated frame into geometry nodes")
{
    load();
    const std::string d = smallSmoke();
    run("plumeSimulate", {{"args", {d}}, {"frame", 6}});
    const std::string box = run("polyCube", {{"name", "Reader"}})[0];
    run("gnCreateGroup", args({"P"}));
    const std::string v = run("gnAddNode", args({"P", "PlumeVolume"}));
    run("gnSetValue", args({"P", v + ".domain", d}));
    run("gnSetValue", args({"P", v + ".frame", 6}));
    run("gnDisconnect", args({"P", "GroupOutput.geometry"}));
    run("gnConnect", args({"P", v + ".volume", "GroupOutput.geometry"}));
    run("gnApply", args({box, "P"}));
    json sheet = run("gnSpreadsheet", {{"args", {box}}, {"component", "volume"}, {"domain", "grid"}});
    CHECK(sheet["rows"] == 1);
}

TEST_CASE("plume: an export uses a transform set the moment before")
{
    load();
    const std::string d = smallSmoke();
    const auto dir = std::filesystem::temp_directory_path() / "lila_plume_test_world";
    auto centreOf = [&](const char* name) {
        run("plumeExportVDB", {{"args", {d}}, {"path", (dir / (std::string(name) + ".####.vdb")).string()}, {"start", 4}, {"end", 4}});
        run("setAttr", args({d + ".translate", json::array({0, 0, 0})}));
        run("setAttr", args({d + ".cacheFiles", (dir / (std::string(name) + ".####.vdb")).string()}));
        run("setAttr", args({d + ".source", 1}));
        json c = run("plumeInfo", {{"args", {d}}, {"frame", 4}})["frame"]["centre"];
        run("setAttr", args({d + ".source", 0}));
        return c;
    };
    // The grid moves under a still emitter, by whole voxels: the smoke stays where it is in the world.
    const json still = centreOf("still");
    run("setAttr", args({d + ".translate", json::array({16, 0, 24})}));
    const json moved = centreOf("moved");
    for (int a = 0; a < 3; ++a)
        CHECK(std::abs(moved[a].get<double>() - still[a].get<double>()) < 2.0); // the voxels differ, so not exactly
    std::filesystem::remove_all(dir);
}

TEST_CASE("plume: a selected mesh emits only when asked")
{
    load();
    run("newScene");
    const std::string cube = run("polyCube")[0];
    run("select", args({cube}));
    json made = run("plumeCreate", {{"preset", "smoke"}});
    CHECK(run("getAttr", args({made["emitters"][0].get<std::string>() + ".mesh"})) == "");
    run("select", args({cube}));
    made = run("plumeCreate", {{"preset", "smoke"}, {"fromSelection", true}});
    CHECK(run("getAttr", args({made["emitters"][0].get<std::string>() + ".mesh"})) != "");
    run("select", {{"clear", true}});
    CHECK_THROWS(run("plumeCreate", {{"preset", "smoke"}, {"fromSelection", true}}));
}
