#include <doctest/doctest.h>

#include "TestUtil.h"

#include "core/PrefStore.h"
#include "geo/Primitives.h"
#include "ops/Command.h"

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
