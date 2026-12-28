#include <doctest/doctest.h>

#include "TestUtil.h"

#include "core/PrefStore.h"
#include "geo/Primitives.h"
#include "ops/Command.h"
#include "scene/Graph.h"

#include <filesystem>

using namespace lila;
using json = nlohmann::json;
using namespace testutil;

TEST_CASE("references load, keep edits across reload, and save")
{
    // The asset: a group with a locator, plus a connection inside it.
    run("newScene");
    run("group", {{"empty", true}, {"name", "Root"}});
    run("spaceLocator", {{"name", "Tip"}});
    run("parent", {{"args", {"Tip", "Root"}}});
    run("setAttr", {{"args", {"Tip.ty", 5}}});
    run("spaceLocator", {{"name", "Driven"}});
    run("connectAttr", {{"args", {"Tip.translate", "Driven.rotate"}}});
    std::string asset = tempPath("refs", "asset.lilaa");
    run("saveScene", {{"args", {asset}}});

    // The shot references it twice and edits one copy.
    run("newScene");
    CHECK(run("createReference", {{"args", {asset}}, {"namespace", "hero"}}) == "hero");
    CHECK(run("createReference", {{"args", {asset}}}) == "asset");
    CHECK(get("hero:Tip.ty") == doctest::Approx(5));
    CHECK(get("hero:Driven.ry") == doctest::Approx(5));
    run("setAttr", {{"args", {"hero:Tip.tx", 3}}});
    run("spaceLocator", {{"name", "Prop"}});
    run("parent", {{"args", {"Prop", "hero:Tip"}}});

    CHECK_THROWS_AS(run("delete", {{"args", {"hero:Tip"}}}), CommandError);
    CHECK_THROWS_AS(run("rename", {{"args", {"hero:Tip", "Other"}}}), CommandError);

    // Upstream change: the asset's Tip moves up.
    {
        run("saveScene", {{"args", {tempPath("refs", "shot.lila")}}});
        run("newScene");
        run("openScene", {{"args", {asset}}});
        run("setAttr", {{"args", {"Tip.ty", 7}}});
        run("saveScene", {{"args", {asset}}});
        run("newScene");
        run("openScene", {{"args", {tempPath("refs", "shot.lila")}}});
    }
    CHECK(get("hero:Tip.ty") == doctest::Approx(7)); // upstream
    CHECK(get("hero:Tip.tx") == doctest::Approx(3)); // local edit kept
    CHECK(get("asset:Tip.tx") == doctest::Approx(0));
    CHECK(run("listRelatives", {{"args", {"Prop"}}, {"parent", true}}) == json::array({"hero:Tip"}));

    run("unloadReference", {{"args", {"hero"}}});
    CHECK(!run("objExists", {{"args", {"hero:Tip"}}}).get<bool>());
    CHECK(run("objExists", {{"args", {"Prop"}}}).get<bool>());
    run("loadReference", {{"args", {"hero"}}});
    CHECK(get("hero:Tip.tx") == doctest::Approx(3));
    CHECK(run("listRelatives", {{"args", {"Prop"}}, {"parent", true}}) == json::array({"hero:Tip"}));

    run("reloadReference", {{"args", {"hero"}}});
    CHECK(get("hero:Tip.tx") == doctest::Approx(3));

    run("importReference", {{"args", {"asset"}}});
    run("rename", {{"args", {"asset:Tip", "Imported"}}});
    run("removeReference", {{"args", {"hero"}}});
    CHECK(!run("objExists", {{"args", {"hero:Root"}}}).get<bool>());
    CHECK(run("references").empty());
}

TEST_CASE("locks on referenced nodes are reference edits")
{
    auto locked = [](const std::string& plug) { return run("getAttr", {{"args", {plug}}, {"lock", true}}).get<bool>(); };

    run("newScene");
    run("spaceLocator", {{"name", "Tip"}});
    run("setAttr", {{"args", {"Tip.rx"}}, {"lock", true}});
    std::string asset = tempPath("refs", "lockAsset.lilaa");
    run("saveScene", {{"args", {asset}}});

    run("newScene");
    run("createReference", {{"args", {asset}}, {"namespace", "hero"}});
    CHECK(locked("hero:Tip.rx"));
    run("setAttr", {{"args", {"hero:Tip.ty"}}, {"lock", true}});
    run("setAttr", {{"args", {"hero:Tip.rx"}}, {"lock", false}});
    run("setAttr", {{"args", {"hero:Tip.rx", 30}}});

    std::string shot = tempPath("refs", "lockShot.lila");
    run("saveScene", {{"args", {shot}}});
    run("newScene");
    run("openScene", {{"args", {shot}}});
    CHECK(locked("hero:Tip.ty"));
    CHECK(!locked("hero:Tip.rx"));
    CHECK(get("hero:Tip.rx") == doctest::Approx(30));
    CHECK(!locked("hero:Tip.tx"));

    run("unloadReference", {{"args", {"hero"}}});
    run("loadReference", {{"args", {"hero"}}});
    CHECK(locked("hero:Tip.ty"));
    CHECK(!locked("hero:Tip.rx"));

    run("reloadReference", {{"args", {"hero"}}});
    CHECK(locked("hero:Tip.ty"));
    CHECK(!locked("hero:Tip.rx"));
    CHECK(get("hero:Tip.rx") == doctest::Approx(30));
}

TEST_CASE("animation on referenced nodes survives unloading and reloading")
{
    run("newScene");
    run("spaceLocator", {{"name", "Ctl"}});
    const std::string asset = tempPath("refs", "animAsset.lila");
    run("saveScene", {{"args", {asset}}});
    run("newScene");
    run("createReference", {{"args", {asset}}, {"namespace", "hero"}});
    run("setKeyframe", {{"args", {"hero:Ctl.tx"}}, {"time", 1}, {"value", 0}});
    run("setKeyframe", {{"args", {"hero:Ctl.tx"}}, {"time", 11}, {"value", 10}});
    run("spaceLocator", {{"name", "Follower"}});
    run("connectAttr", {{"args", {"hero:Ctl.ty", "Follower.ty"}}});
    const auto check = [] {
        run("currentTime", {{"args", {11}}});
        CHECK(get("hero:Ctl.tx") == doctest::Approx(10));
        run("setAttr", {{"args", {"hero:Ctl.ty", 7}}});
        CHECK(get("Follower.ty") == doctest::Approx(7));
        run("currentTime", {{"args", {1}}});
        CHECK(get("hero:Ctl.tx") == doctest::Approx(0));
    };
    check();
    run("reloadReference", {{"args", {"hero"}}});
    check();
    run("referenceState", {{"args", {"hero"}}, {"state", "unloaded"}});
    const std::string shot = tempPath("refs", "animShot.lila");
    run("saveScene", {{"args", {shot}}});
    run("newScene");
    run("openScene", {{"args", {shot}}});
    run("referenceState", {{"args", {"hero"}}, {"state", "full"}});
    check();
}

TEST_CASE("references load in full, as proxies or as boxes")
{
    using lila::scene::Graph;
    run("newScene");
    run("group", {{"empty", true}, {"name", "Rock"}});
    run("polySphere", {{"name", "Shape"}, {"radius", 50.0}});
    run("parent", {{"args", {"Shape", "Rock"}}});
    run("setAttr", {{"args", {"Shape.ty", 50}}});
    const std::string asset = tempPath("refs", "stateAsset.lila");
    run("saveScene", {{"args", {asset}}});

    run("newScene");
    run("group", {{"empty", true}, {"name", "Set"}});
    for (const char* ns : {"a", "b"})
        run("createReference", {{"args", {asset}}, {"namespace", ns}});
    run("parent", {{"args", {"a:Rock", "Set"}}});
    run("spaceLocator", {{"name", "Moss"}});
    run("parent", {{"args", {"Moss", "a:Rock"}}});
    const auto state = [](const char* ns) { return run("referenceState", {{"args", {ns}}})[ns].get<std::string>(); };
    const auto is = [](const std::string& name, const char* type) { return Graph::current().find(name) && Graph::current().find(name)->type().isA(type); };
    const auto meshOf = [](const std::string& name) {
        const auto* n = Graph::current().find(name);
        return n->as<lila::scene::MeshPtr>(n->type().attrIndex("standInMesh"));
    };

    CHECK(state("a") == "full");
    run("referenceState", {{"args", {"a", "b"}}, {"state", "proxy"}});
    CHECK(state("a") == "proxy");
    CHECK(is("a:Rock", "referenceStandIn"));
    CHECK(!run("objExists", {{"args", {"a:Shape"}}}).get<bool>());
    REQUIRE(meshOf("a:Rock"));
    CHECK(meshOf("a:Rock") == meshOf("b:Rock"));
    CHECK(run("listRelatives", {{"args", {"Moss"}}, {"parent", true}}) == json::array({"a:Rock"}));
    CHECK(run("listRelatives", {{"args", {"a:Rock"}}, {"parent", true}}) == json::array({"Set"}));

    // Moved as a proxy, then saved, opened and loaded.
    run("setAttr", {{"args", {"a:Rock.tx", 120}}});
    run("parent", {{"args", {"b:Rock", "Set"}}});
    const std::string shot = tempPath("refs", "stateShot.lila");
    run("saveScene", {{"args", {shot}}});
    run("newScene");
    run("openScene", {{"args", {shot}}});
    CHECK(state("a") == "proxy");
    CHECK(get("a:Rock.tx") == doctest::Approx(120));
    run("referenceState", {{"args", {"a", "b"}}, {"state", "full"}});
    CHECK(is("a:Rock", "transform"));
    CHECK(!is("a:Rock", "referenceStandIn"));
    CHECK(get("a:Rock.tx") == doctest::Approx(120));
    CHECK(get("a:Shape.ty") == doctest::Approx(50));
    CHECK(run("listRelatives", {{"args", {"b:Rock"}}, {"parent", true}}) == json::array({"Set"}));
    CHECK(run("listRelatives", {{"args", {"Moss"}}, {"parent", true}}) == json::array({"a:Rock"}));

    // A box: no mesh, the bounds of the object in its own space.
    run("referenceState", {{"args", {"Set"}}, {"state", "unloaded"}});
    CHECK(state("b") == "unloaded");
    CHECK(!meshOf("b:Rock"));
    const auto* box = Graph::current().find("b:Rock");
    CHECK(box->as<glm::dvec3>(box->type().attrIndex("boundsMax")).y == doctest::Approx(100.0).epsilon(0.02));

    // Only one in full, the rest as proxies.
    run("referenceState", {{"args", {"b"}}, {"state", "full"}});
    run("referenceState", {{"args", {"a"}}, {"state", "full"}, {"only", true}});
    CHECK(state("a") == "full");
    CHECK(state("b") == "proxy");

    // An export loads what it needs; one that can't load leaves the proxy as it was.
    run("exportObj", {{"args", {tempPath("refs", "state.obj"), "b:Rock"}}});
    CHECK(state("b") == "full");
    run("referenceState", {{"args", {"b"}}, {"state", "proxy"}});
    std::filesystem::rename(asset, asset + ".away");
    CHECK_THROWS(run("referenceState", {{"args", {"b"}}, {"state", "full"}}));
    CHECK(state("b") == "proxy");
    CHECK(run("listRelatives", {{"args", {"b:Rock"}}, {"parent", true}}) == json::array({"Set"}));
    std::filesystem::rename(asset + ".away", asset);
    run("removeReference", {{"args", {"b"}}});
    CHECK(!run("objExists", {{"args", {"b:Rock"}}}).get<bool>());
}

TEST_CASE("duplicating a referenced node leaves its namespace behind")
{
    run("newScene");
    run("group", {{"empty", true}, {"name", "Body"}});
    run("spaceLocator", {{"name", "Arm"}});
    run("parent", {{"args", {"Arm", "Body"}}});
    run("spaceLocator", {{"name", "Prop3"}});
    const std::string asset = tempPath("refs", "dup.lilaa");
    run("saveScene", {{"args", {asset}}});
    run("newScene");
    run("createReference", {{"args", {asset}}, {"namespace", "masc"}});
    CHECK(run("duplicate", {{"args", {"masc:Body"}}}) == json::array({"Body1"}));
    CHECK(run("listRelatives", {{"args", {"Body1"}}}) == json::array({"Arm"}));
    CHECK(run("duplicate", {{"args", {"masc:Body"}}}) == json::array({"Body2"}));
    CHECK(run("duplicate", {{"args", {"masc:Prop3"}}}) == json::array({"Prop4"}));
    CHECK(run("duplicate", {{"args", {"masc:Body"}}, {"name", "Hero"}}) == json::array({"Hero"}));
    run("removeReference", {{"args", {"masc"}}});
    CHECK(run("objExists", {{"args", {"Body1"}}}).get<bool>());
}

TEST_CASE("mesh edits on a reference survive binary saves, nested and unloaded")
{
    PrefStore::get().set("general", "/scene/pageMeshKB", 1.0);
    const std::string asset = tempPath("refs", "dense.lila"), shot = tempPath("refs", "dense_shot.lila"),
                      film = tempPath("refs", "dense_film.lila");
    auto setMesh = [](const std::string& node, double height) {
        geo::PlaneOptions o;
        o.subdivX = o.subdivZ = 40;
        geo::Mesh m = geo::makePlane(o);
        for (glm::dvec3& p : m.positions())
            p.y = height;
        g().setValue({id(node), scene::MeshNode::kInMesh, -1}, scene::MeshPtr(std::make_shared<geo::Mesh>(std::move(m))));
    };
    auto height = [](const std::string& node) {
        const geo::Mesh m = meshOf(node);
        REQUIRE(m.numPoints() > 0);
        return m.position(0).y;
    };

    run("newScene");
    g().createNode(*scene::types::find("mesh"), "Slab", scene::kNoNode, false);
    setMesh("Slab", 1.0);
    run("saveScene", {{"args", {asset}}});

    run("newScene");
    run("createReference", {{"args", {asset}}, {"namespace", "a"}});
    setMesh("a:Slab", 5.0);
    run("saveScene", {{"args", {shot}}});
    run("newScene");
    run("openScene", {{"args", {shot}}});
    CHECK(height("a:Slab") == doctest::Approx(5));

    run("newScene");
    run("createReference", {{"args", {shot}}, {"namespace", "s"}});
    CHECK(height("s:a:Slab") == doctest::Approx(5));
    run("saveScene", {{"args", {film}}});

    // Saved unloaded, the edits are only in the reference record; they go out again with every save.
    run("openScene", {{"args", {shot}}});
    run("unloadReference", {{"args", {"a"}}});
    run("saveScene", {{"args", {shot}}});
    run("openScene", {{"args", {shot}}});
    run("saveScene", {{"args", {shot}}});
    run("saveScene", {{"args", {shot}}});
    run("openScene", {{"args", {shot}}});
    run("loadReference", {{"args", {"a"}}});
    CHECK(height("a:Slab") == doctest::Approx(5));

    run("newScene");
    PrefStore::get().set("general", "/scene/pageMeshKB", 256.0);
}
