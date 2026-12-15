#include "FakeServer.h"
#include "TestUtil.h"

#include "core/Log.h"
#include "core/MainQueue.h"
#include "core/PrefStore.h"
#include "link/TextureSend.h"
#include "link/TextureSetSend.h"
#include "link/UnrealLink.h"
#include "ops/Command.h"
#include "scene/Graph.h"
#include "scene/MaterialInstances.h"
#include "scene/Materials.h"

#include <doctest/doctest.h>

namespace material_parents
{
using namespace lila;
using namespace lila::link;
namespace sm = lila::scene::materials;

json run(const char* name, json call = json::object()) { return ops::execute(name, call); }

void chain()
{
    run("newScene");
    run("createMaterial", {{"args", {"M_Wall"}}, {"baseColor", {0.8, 0.1, 0.1}}, {"roughness", 0.3}});
    run("createMaterialInstance", {{"args", {"M_Wall", "MI_A"}}});
    run("createMaterialInstance", {{"args", {"MI_A", "MI_Deep"}}});
    run("setAttr", {{"args", {"MI_A.roughness", 0.9}}});
}

TEST_CASE("material parents: an instance's entry carries its chain, its overrides and the values it ends up with")
{
    chain();
    scene::Graph& g = scene::Graph::current();
    const json deep = materialInputs(g, "MI_Deep");
    CHECK(deep["roughness"].get<double>() == doctest::Approx(0.9));
    CHECK(deep["overrides"] == json::array());
    CHECK(deep["parent"]["name"] == "MI_A");
    CHECK(deep["parent"]["overrides"] == json::array({"roughness"}));
    CHECK(deep["parent"]["parent"]["name"] == "M_Wall");
    CHECK(deep["parent"]["parent"]["roughness"].get<double>() == doctest::Approx(0.3));
    CHECK_FALSE(deep["parent"]["parent"].contains("parent"));
    CHECK(deep["parent"]["parent"]["hasInstances"] == true);
    CHECK_FALSE(deep.contains("hasInstances"));
    CHECK(deep["id"].get<std::string>().size() == 16);
    CHECK(deep["id"] != deep["parent"]["id"]);
    CHECK_FALSE(deep.contains("materialId"));
    CHECK_FALSE(deep.contains("instanceOut"));

    // The parent's edit is in the child's entry straight away.
    run("setAttr", {{"args", {"M_Wall.metallic", 0.5}}});
    CHECK(materialInputs(g, "MI_Deep")["metallic"].get<double>() == doctest::Approx(0.5));

    // An id two materials share (a file referenced twice) names neither.
    g.setValue({g.find("MI_A")->id(), scene::material::kMaterialId, -1}, g.find("M_Wall")->as<std::string>(scene::material::kMaterialId));
    CHECK_FALSE(materialInputs(g, "MI_A").contains("id"));
}

TEST_CASE("material parents: the parent pref goes with roots that have instances only")
{
    chain();
    scene::Graph& g = scene::Graph::current();
    run("createMaterial", {{"args", {"M_Alone"}}});
    PrefStore::get().set(kUnrealPrefFile, "/materialParent", "/Game/M_Master");
    CHECK(materialInputs(g, "M_Wall")["unrealParent"] == "/Game/M_Master");
    CHECK_FALSE(materialInputs(g, "MI_A").contains("unrealParent"));
    CHECK_FALSE(materialInputs(g, "M_Alone").contains("unrealParent"));
    PrefStore::get().set(kUnrealPrefFile, "/materialParent", "");
    CHECK_FALSE(materialInputs(g, "M_Wall").contains("unrealParent"));
}

TEST_CASE("material parents: maps a texture set draws are named, so a mesh send leaves them alone")
{
    chain();
    scene::Graph& g = scene::Graph::current();
    run("setAttr", {{"args", {"MI_A.textureSetMaps", R"({"normal":"Moss"})"}}});
    CHECK(materialInputs(g, "MI_A")["setMaps"] == json::array({"normalMap"}));
    run("setAttr", {{"args", {"M_Wall.textureSet", "Rock"}}});
    const json deep = materialInputs(g, "MI_Deep");
    CHECK(deep["setMaps"].size() == sm::textureChannels().size() - 1);
    CHECK(materialInputs(g, "M_Wall")["parent"].is_null());
}

TEST_CASE("material parents: texture sends hand related materials their entries, and the rest their MI_ instances")
{
    chain();
    scene::Graph& g = scene::Graph::current();
    run("createMaterial", {{"args", {"M_Alone"}}});
    const json related = relatedMaterials(g, {"M_Wall", "MI_A", "M_Alone"});
    CHECK(related.size() == 2);
    const json result = {{"outputs", {{{"file", "C:/t/T_Wall_BaseColor.png"}, {"udim", 1001}, {"map", "baseColor"}}}}};
    json options = {{"folder", "/Game/T"}, {"related", related}, {"materials", {{"M_Wall", nullptr}, {"M_Alone", nullptr}}}};

    // With no parent material only the related one has an asset to take the texture.
    json params = textureSetParams(result, materialInputs(g, "M_Wall"), options, true);
    CHECK(params["materialMode"] == "instance");
    REQUIRE(params["materials"].size() == 1);
    CHECK(params["materials"][0]["slot"] == "M_Wall");
    CHECK(params["materials"][0]["material"]["hasInstances"] == true);
    CHECK(params["materials"][0]["parameters"]["BaseColorMap"] == "T_Wall_BaseColor");

    options["materialParent"] = "/Game/M_Base";
    params = textureSetParams(result, materialInputs(g, "M_Wall"), options, true);
    REQUIRE(params["materials"].size() == 2);
    for (const json& m : params["materials"])
        CHECK(m.contains("material") == (m["slot"] == "M_Wall"));

    // A stylised set leaves the related material's entry whole.
    run("setAttr", {{"args", {"M_Wall.shadingModel", "toon"}}});
    options["related"] = relatedMaterials(g, {"M_Wall"});
    params = textureSetParams(result, materialInputs(g, "M_Wall"), options, true);
    for (const json& m : params["materials"])
        CHECK(m.contains("stylised") == (m["slot"] == "M_Alone"));
}

TEST_CASE("material parents: an older plugin is named once, with the materials it would flatten")
{
    chain();
    scene::Graph& g = scene::Graph::current();
    FakeServer server([](const json& req) -> std::optional<json> {
        if (req["method"] == "hello")
            return FakeServer::reply(req, {{"project", "Old"}, {"pluginVersion", "0.6.0"}, {"pid", 4711}, {"features", {"progress", "materials"}}});
        return std::nullopt;
    });
    Link::ConnectOptions o;
    o.port = server.port();
    Link::get().connect(o);
    mainq::drain();
    std::vector<std::string> warnings;
    const int sink = log::addSink([&](const LogEntry& e) {
        if (e.level == LogLevel::Warning)
            warnings.push_back(e.text);
    });
    const json entries = {materialInputs(g, "M_Wall"), materialInputs(g, "MI_A")};
    noteMaterialParents(entries);
    noteMaterialParents(entries);
    mainq::drain();
    log::removeSink(sink);
    Link::get().disconnect();
    REQUIRE(warnings.size() == 1);
    CHECK(warnings[0].find("0.6.0") != std::string::npos);
    CHECK(warnings[0].find("MI_A") != std::string::npos);
    CHECK(warnings[0].find("M_Wall") == std::string::npos);
}
} // namespace material_parents
