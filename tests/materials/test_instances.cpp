#include <doctest/doctest.h>

#include "io/References.h"
#include "io/SceneFile.h"
#include "ops/Command.h"
#include "ops/Undo.h"
#include "scene/Graph.h"
#include "scene/MaterialInstances.h"
#include "scene/Materials.h"

#include <filesystem>
#include <set>

namespace material_instances
{
using namespace lila;
using namespace lila::scene;
using namespace lila::scene::material;
using json = nlohmann::json;

namespace
{
json run(const char* name, json call = json::object()) { return ops::execute(name, call); }
json args(json list) { return {{"args", std::move(list)}}; }

Graph& g() { return Graph::current(); }

/** What a reader sees: the stored value after an evaluate. */
double roughness(const std::string& m)
{
    g().evaluate();
    return g().find(m)->as<double>(kRoughness);
}

double red(const std::string& m)
{
    g().evaluate();
    return g().find(m)->as<glm::dvec3>(kBaseColor).x;
}

std::string text(const std::string& m, int attr)
{
    g().evaluate();
    return g().find(m)->as<std::string>(attr);
}

void set(const std::string& plug, json v) { run("setAttr", args({plug, std::move(v)})); }
json overridesOf(const std::string& m) { return run("materialInfo", args({m}))["overrides"]; }
json parentOf(const std::string& m) { return run("materialInfo", args({m}))["parent"]; }

/** M_Base (roughness 0.3, red), MI_Base on it, MI_Deep on that. */
void chain()
{
    run("newScene");
    run("createMaterial", {{"args", {"M_Base"}}, {"baseColor", {0.8, 0.1, 0.1}}, {"roughness", 0.3}});
    CHECK(run("createMaterialInstance", args({"M_Base"})) == "MI_Base");
    CHECK(run("createMaterialInstance", args({"MI_Base", "MI_Deep"})) == "MI_Deep");
}

std::filesystem::path tempFile(const char* name)
{
    auto dir = std::filesystem::temp_directory_path() / "lila_material_tests";
    std::filesystem::create_directories(dir);
    return dir / name;
}
} // namespace

TEST_CASE("instances follow their parent live, through any number of levels")
{
    chain();
    CHECK(roughness("MI_Deep") == doctest::Approx(0.3));
    CHECK(overridesOf("MI_Deep") == json::array());
    CHECK(parentOf("MI_Deep") == "MI_Base");
    CHECK(run("listMaterialInstances", args({"M_Base"})) == json::array({"MI_Base"}));
    CHECK(run("listMaterialInstances", {{"args", {"M_Base"}}, {"deep", true}}) == json::array({"MI_Base", "MI_Deep"}));

    set("M_Base.roughness", 0.7);
    CHECK(roughness("MI_Base") == doctest::Approx(0.7));
    CHECK(roughness("MI_Deep") == doctest::Approx(0.7));

    set("MI_Base.roughness", 0.2);
    CHECK(overridesOf("MI_Base") == json::array({"roughness"}));
    CHECK(roughness("MI_Deep") == doctest::Approx(0.2));
    set("M_Base.roughness", 0.9);
    CHECK(roughness("MI_Base") == doctest::Approx(0.2));
    CHECK(roughness("M_Base") == doctest::Approx(0.9));
}

TEST_CASE("find and all hand out instances that are up to date")
{
    chain();
    set("M_Base.roughness", 0.65);
    CHECK(materials::find(g(), "MI_Deep")->as<double>(kRoughness) == doctest::Approx(0.65));
    set("M_Base.roughness", 0.66);
    for (Node* n : materials::all(g()))
        CHECK(n->as<double>(kRoughness) == doctest::Approx(0.66));
}

TEST_CASE("setting an inherited input overrides it, in one undo step")
{
    chain();
    set("MI_Base.roughness", 0.9);
    CHECK(overridesOf("MI_Base") == json::array({"roughness"}));
    run("undo");
    CHECK(overridesOf("MI_Base") == json::array());
    CHECK(roughness("MI_Base") == doctest::Approx(0.3));
    set("M_Base.roughness", 0.5);
    CHECK(roughness("MI_Base") == doctest::Approx(0.5));
    run("undo");
    run("redo");
    CHECK(roughness("MI_Deep") == doctest::Approx(0.5));

    // One component overrides the colour.
    set("MI_Base.baseColorR", 0.25);
    CHECK(overridesOf("MI_Base") == json::array({"baseColor"}));
    CHECK(red("MI_Deep") == doctest::Approx(0.25));
    CHECK(g().find("MI_Base")->as<glm::dvec3>(kBaseColor).y == doctest::Approx(0.1));
}

TEST_CASE("an override can be set at the inherited value and cleared, with undo and redo")
{
    chain();
    CHECK(run("setMaterialOverride", args({"MI_Base", "roughness"})) == json::array({"roughness"}));
    set("M_Base.roughness", 0.9);
    CHECK(roughness("MI_Base") == doctest::Approx(0.3));
    run("undo");
    run("undo");
    CHECK(overridesOf("MI_Base") == json::array());
    run("redo");
    run("redo");
    CHECK(roughness("MI_Base") == doctest::Approx(0.3));

    CHECK(run("setMaterialOverride", {{"args", {"MI_Base", "roughness"}}, {"on", false}}) == json::array());
    CHECK(roughness("MI_Base") == doctest::Approx(0.9));
    run("undo");
    CHECK(roughness("MI_Base") == doctest::Approx(0.3));
    CHECK(overridesOf("MI_Base") == json::array({"roughness"}));
    CHECK_THROWS(run("setMaterialOverride", args({"MI_Base", "listOrder"})));
    CHECK_THROWS(run("setMaterialOverride", args({"M_Base", "roughness"})));
    CHECK(run("setMaterialOverride", args({"MI_Base", "normalMap"})) == json::array({"roughness", "normalMap"}));
}

TEST_CASE("undo and redo restore looks with no evaluation between the steps")
{
    chain();
    g().evaluate();
    set("M_Base.roughness", 0.8);
    run("delete", args({"M_Base"}));
    CHECK(g().find("MI_Base")->as<double>(kRoughness) == doctest::Approx(0.8));
    UndoStack::get().undo();
    UndoStack::get().undo();
    UndoStack::get().redo();
    UndoStack::get().redo();
    CHECK(roughness("MI_Base") == doctest::Approx(0.8));
    CHECK(roughness("MI_Deep") == doctest::Approx(0.8));
}

TEST_CASE("a drag that previews without undo leaves no override unless it commits")
{
    chain();
    Node* n = g().find("MI_Base");
    auto preview = [&](double v) {
        UndoStack::get().setEnabled(false);
        g().setValue({n->id(), kRoughness, -1}, v);
        UndoStack::get().setEnabled(true);
    };
    g().evaluate();
    preview(0.6);
    CHECK(roughness("MI_Base") == doctest::Approx(0.6));
    preview(0.5);
    preview(0.3);
    CHECK(overridesOf("MI_Base") == json::array());

    preview(0.6);
    preview(0.3);
    set("MI_Base.roughness", 0.6);
    CHECK(overridesOf("MI_Base") == json::array({"roughness"}));
    run("undo");
    CHECK(overridesOf("MI_Base") == json::array());
    CHECK(roughness("MI_Base") == doctest::Approx(0.3));
}

TEST_CASE("texture maps, sampling and texture sets inherit, and sets keep their rename rule")
{
    chain();
    run("setMaterialTexture", {{"args", {"M_Base"}}, {"channel", "baseColor"}, {"path", "C:/tex/T_Base.png"}, {"wrap", "mirror"}});
    CHECK(text("MI_Deep", kBaseColorMap).ends_with("T_Base.png"));
    CHECK(materials::sampling(*g().find("MI_Deep"), kBaseColorMap).wrapU == TextureWrap::Mirror);
    set("M_Base.textureSet", "Rock");
    CHECK(text("MI_Deep", kTextureSet) == "Rock");
    set("M_Base.textureSetMaps", R"({"normal":"Moss"})");
    CHECK(materials::textureSetFor(*materials::find(g(), "MI_Deep"), "normal") == "Moss");
    CHECK(overridesOf("MI_Deep") == json::array());

    run("setMaterialTexture", {{"args", {"MI_Base"}}, {"channel", "baseColor"}, {"path", ""}});
    CHECK(text("MI_Deep", kBaseColorMap).empty());
    CHECK(overridesOf("MI_Base") == json::array({"baseColorMap"}));
}

TEST_CASE("cycles are refused")
{
    chain();
    CHECK_THROWS_WITH_AS(run("setMaterialParent", args({"M_Base", "MI_Deep"})),
                         "MI_Deep is an instance of M_Base, so it can't be its parent", CommandError);
    CHECK_THROWS(run("setMaterialParent", args({"M_Base", "M_Base"})));
    CHECK(parentOf("M_Base").is_null());
    CHECK(overridesOf("MI_Base") == json::array());
}

TEST_CASE("setting a parent keeps the look, or inherits everything")
{
    chain();
    run("createMaterial", {{"args", {"M_Own"}}, {"baseColor", {0.8, 0.1, 0.1}}, {"roughness", 0.95}});
    run("setMaterialParent", args({"M_Own", "M_Base"}));
    CHECK(overridesOf("M_Own") == json::array({"roughness"}));
    CHECK(roughness("M_Own") == doctest::Approx(0.95));
    run("undo");
    CHECK(parentOf("M_Own").is_null());
    run("setMaterialParent", {{"args", {"M_Own", "M_Base"}}, {"keepLook", false}});
    CHECK(roughness("M_Own") == doctest::Approx(0.3));
    UndoStack::get().undo();
    CHECK(roughness("M_Own") == doctest::Approx(0.95));

    // Moving an instance keeps its overrides.
    set("MI_Deep.roughness", 0.11);
    run("createMaterial", {{"args", {"M_Blue"}}, {"baseColor", {0.1, 0.1, 0.9}}});
    run("setMaterialParent", args({"MI_Deep", "M_Blue"}));
    CHECK(overridesOf("MI_Deep") == json::array({"roughness"}));
    CHECK(red("MI_Deep") == doctest::Approx(0.1));
    run("undo");
    CHECK(red("MI_Deep") == doctest::Approx(0.8));
    CHECK(parentOf("MI_Deep") == "MI_Base");
}

TEST_CASE("make unique and clearing the parent bake the values")
{
    chain();
    run("makeMaterialUnique", args({"MI_Base"}));
    CHECK(parentOf("MI_Base").is_null());
    set("M_Base.roughness", 0.9);
    CHECK(roughness("MI_Base") == doctest::Approx(0.3));
    CHECK(roughness("MI_Deep") == doctest::Approx(0.3));
    run("undo");
    run("undo");
    CHECK(parentOf("MI_Base") == "M_Base");
    set("M_Base.roughness", 0.6);
    CHECK(roughness("MI_Deep") == doctest::Approx(0.6));
    run("setMaterialParent", args({"MI_Deep"}));
    CHECK(parentOf("MI_Deep").is_null());
    CHECK(roughness("MI_Deep") == doctest::Approx(0.6));
}

TEST_CASE("renaming keeps the links and the slots")
{
    chain();
    run("renameMaterial", args({"M_Base", "M_Stone"}));
    run("renameMaterial", args({"MI_Base", "MI_Stone"}));
    CHECK(parentOf("MI_Stone") == "M_Stone");
    CHECK(parentOf("MI_Deep") == "MI_Stone");
    set("M_Stone.roughness", 0.8);
    CHECK(roughness("MI_Deep") == doctest::Approx(0.8));
}

TEST_CASE("deleting a parent leaves its instances as they looked")
{
    chain();
    set("MI_Base.roughness", 0.15);
    run("delete", args({"MI_Base"}));
    CHECK(parentOf("MI_Deep").is_null());
    CHECK(roughness("MI_Deep") == doctest::Approx(0.15));
    set("M_Base.baseColorR", 0.01);
    CHECK(red("MI_Deep") == doctest::Approx(0.8));
    run("undo");
    run("undo");
    CHECK(parentOf("MI_Deep") == "MI_Base");
    set("M_Base.baseColorR", 0.4);
    CHECK(red("MI_Deep") == doctest::Approx(0.4));
}

TEST_CASE("a connected input counts as overridden and a keyed parent is followed")
{
    chain();
    run("createMaterial", args({"M_Driver"}));
    set("M_Driver.metallic", 0.77);
    run("connectAttr", args({"M_Driver.metallic", "MI_Base.roughness"}));
    CHECK(roughness("MI_Deep") == doctest::Approx(0.77));
    CHECK(overridesOf("MI_Base") == json::array({"roughness"}));
    run("disconnectAttr", args({"MI_Base.roughness"}));
    CHECK(roughness("MI_Deep") == doctest::Approx(0.3));

    run("connectAttr", args({"M_Driver.metallic", "M_Base.roughness"}));
    set("M_Driver.metallic", 0.12);
    CHECK(roughness("MI_Deep") == doctest::Approx(0.12));

    g().setCachedPlayback(true);
    g().evaluate();
    g().setTime(1.0);
    g().evaluate();
    g().setTime(0.0);
    CHECK(roughness("MI_Deep") == doctest::Approx(0.12));
    g().setCachedPlayback(false);
}

TEST_CASE("save and load, and a duplicate, keep the parent and the overrides")
{
    chain();
    set("MI_Base.roughness", 0.15);
    const std::string id = g().find("MI_Base")->as<std::string>(kMaterialId);
    CHECK(id.size() == 16);
    const auto file = tempFile("instances.lila");
    run("saveScene", args({file.string()}));
    run("newScene");
    run("openScene", args({file.string()}));
    CHECK(parentOf("MI_Deep") == "MI_Base");
    CHECK(overridesOf("MI_Base") == json::array({"roughness"}));
    CHECK(overridesOf("MI_Deep") == json::array());
    CHECK(g().find("MI_Base")->as<std::string>(kMaterialId) == id);
    set("M_Base.baseColorR", 0.33);
    CHECK(red("MI_Deep") == doctest::Approx(0.33));
    CHECK(roughness("MI_Deep") == doctest::Approx(0.15));

    const std::string copy = run("duplicateMaterial", args({"MI_Base"}));
    CHECK(parentOf(copy) == "M_Base");
    CHECK(overridesOf(copy) == json::array({"roughness"}));
    g().evaluate();
    CHECK(g().find(copy)->as<std::string>(kMaterialId) != id);
    CHECK(!g().find(copy)->as<std::string>(kMaterialId).empty());
    set("M_Base.baseColorR", 0.44);
    CHECK(red(copy) == doctest::Approx(0.44));
}

TEST_CASE("parents and instances across file references")
{
    chain();
    const auto lib = tempFile("instances_lib.lila"), scene = tempFile("instances_scene.lila");
    run("saveScene", args({lib.string()}));
    run("newScene");
    run("createReference", {{"args", {lib.string()}}, {"namespace", "lib"}});
    CHECK(parentOf("lib:MI_Deep") == "lib:MI_Base");

    // An instance in the scene of a referenced material, an override on a referenced one, and one reparented.
    const std::string local = run("createMaterialInstance", args({"lib:MI_Base"}));
    CHECK(local == "MI_Base");
    run("createMaterial", {{"args", {"M_Local"}}, {"roughness", 0.05}});
    set("lib:M_Base.roughness", 0.6);
    run("setMaterialParent", args({"lib:MI_Deep", "M_Local"}));
    CHECK(roughness(local) == doctest::Approx(0.6));
    CHECK(roughness("lib:MI_Deep") == doctest::Approx(0.05));

    // Only the edit on the parent is the scene's; what its instances take from it isn't.
    for (const json& e : io::refs::currentEdits(*io::refs::find("lib")))
    {
        INFO(e.dump());
        CHECK(((e["node"] == "M_Base" && e["attrs"].size() == 1) || !e.contains("attrs")));
    }

    run("saveScene", args({scene.string()}));
    run("openScene", args({scene.string()}));
    CHECK(parentOf(local) == "lib:MI_Base");
    CHECK(parentOf("lib:MI_Deep") == "M_Local");
    CHECK(roughness(local) == doctest::Approx(0.6));
    CHECK(roughness("lib:MI_Deep") == doctest::Approx(0.05));

    // A reload keeps both links, and so does saving while unloaded.
    io::Reference& r = *io::refs::find("lib");
    std::vector<std::string> warnings;
    io::refs::unload(r);
    CHECK(parentOf(local).is_null());
    CHECK(roughness(local) == doctest::Approx(0.6));
    run("saveScene", args({scene.string()}));
    run("openScene", args({scene.string()}));
    io::refs::load(*io::refs::find("lib"), warnings);
    CHECK(warnings.empty());
    CHECK(parentOf(local) == "lib:MI_Base");
    CHECK(parentOf("lib:MI_Deep") == "M_Local");

    // Dropping a referenced instance's parent is an edit of the reference.
    run("setMaterialOverride", args({"lib:MI_Base", "metallic"}));
    run("makeMaterialUnique", args({"lib:MI_Base"}));
    run("saveScene", args({scene.string()}));
    run("openScene", args({scene.string()}));
    CHECK(parentOf("lib:MI_Base").is_null());
    CHECK(roughness("lib:MI_Base") == doctest::Approx(0.6));
    set("lib:M_Base.roughness", 0.7);
    CHECK(roughness("lib:MI_Base") == doctest::Approx(0.6));
}

TEST_CASE("an override made on a referenced instance survives, and other inputs keep following")
{
    chain();
    const auto lib = tempFile("instances_lib.lila"), scene = tempFile("instances_scene.lila");
    run("saveScene", args({lib.string()}));
    run("newScene");
    run("createReference", {{"args", {lib.string()}}, {"namespace", "lib"}});
    run("setMaterialOverride", args({"lib:MI_Base", "roughness"}));
    set("lib:MI_Base.metallic", 0.4);
    set("lib:M_Base.roughness", 0.8);
    set("lib:M_Base.baseColorR", 0.2);
    run("saveScene", args({scene.string()}));
    run("openScene", args({scene.string()}));
    CHECK(overridesOf("lib:MI_Base") == json::array({"metallic", "roughness"}));
    CHECK(roughness("lib:MI_Base") == doctest::Approx(0.3));
    CHECK(red("lib:MI_Base") == doctest::Approx(0.2));
}

TEST_CASE("importing a scene keeps its links")
{
    chain();
    const auto lib = tempFile("instances_lib.lila");
    run("saveScene", args({lib.string()}));
    run("newScene");
    run("createReference", {{"args", {lib.string()}}, {"namespace", "lib"}});
    run("importReference", args({"lib"}));
    CHECK(parentOf("lib:MI_Deep") == "lib:MI_Base");
    set("lib:M_Base.roughness", 0.9);
    CHECK(roughness("lib:MI_Deep") == doctest::Approx(0.9));

    chain();
    std::vector<std::string> warnings;
    io::instantiate(io::readSceneFile(lib, nullptr), "in", 0, lib.parent_path(), warnings);
    CHECK(warnings.empty());
    CHECK(parentOf("in:MI_Base") == "in:M_Base");
    CHECK(parentOf("MI_Base") == "M_Base");
}

TEST_CASE("listeners hear a change on every instance it reaches")
{
    chain();
    std::set<NodeId> heard;
    const int listener = g().addListener([&](Change c, NodeId id) {
        if (c == Change::Value)
            heard.insert(id);
    });
    set("M_Base.roughness", 0.8);
    g().removeListener(listener);
    CHECK(heard.contains(g().find("MI_Base")->id()));
    CHECK(heard.contains(g().find("MI_Deep")->id()));
}
} // namespace material_instances
