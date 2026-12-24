#include "TestUtil.h"

#include "scene/Components.h"
#include "scene/Diagnostics.h"
#include "scene/Skin.h"

#include <filesystem>

using namespace rigtest;
using namespace lila::scene;

namespace
{
double maxY(const std::vector<glm::dvec3>& pts)
{
    double y = -1e300;
    for (auto& p : pts)
        y = std::max(y, p.y);
    return y;
}
} // namespace

TEST_CASE("skinning a cylinder with a joint chain bends it and undo restores")
{
    std::string mesh = skinnedCylinder();
    json info = run("skinInfo", {{"args", {mesh}}});
    CHECK(info["influences"] == json::array({"bone_a", "bone_b", "bone_c"}));
    CHECK(info["unnormalized"] == 0);
    CHECK(info["unweighted"] == 0);
    CHECK(info["maxUsed"].get<int>() <= 4);

    std::vector<glm::dvec3> rest = points(mesh);
    CHECK(maxY(rest) == doctest::Approx(50));

    // Bend the middle joint 90 degrees about Z: the top half swings over to -X.
    run("setAttr", {{"args", {"bone_b.rotate", v3(0, 0, 90)}}});
    std::vector<glm::dvec3> bent = points(mesh);
    REQUIRE(bent.size() == rest.size());
    double topX = 0.0;
    int bottomStill = 0, bottom = 0;
    for (size_t i = 0; i < rest.size(); ++i)
    {
        if (rest[i].y > 49.0)
            topX = std::min(topX, bent[i].x);
        if (rest[i].y < -49.0)
        {
            ++bottom;
            // Closest-distance binding leaves a sliver of the far bone here, as Maya's does.
            bottomStill += glm::length(bent[i] - rest[i]) < 0.5;
        }
    }
    CHECK(topX < -40.0);
    CHECK(maxY(bent) < 20.0);
    CHECK(bottom > 0);
    CHECK(bottomStill == bottom);

    run("undo");
    std::vector<glm::dvec3> back = points(mesh);
    for (size_t i = 0; i < rest.size(); ++i)
        CHECK(glm::length(back[i] - rest[i]) < 1e-9);

    // Undoing the bind itself leaves the plain mesh and no skin.
    run("undo");
    CHECK(skin::find(graph(), node(mesh).id()) == kNoNode);
    CHECK(points(mesh).size() == rest.size());
    run("redo");
    CHECK(skin::find(graph(), node(mesh).id()) != kNoNode);
}

TEST_CASE("dual quaternion and envelope")
{
    std::string mesh = skinnedCylinder();
    NodeId skin = skin::find(graph(), node(mesh).id());
    std::string sc = graph().node(skin)->name();
    std::vector<glm::dvec3> rest = points(mesh);
    run("setAttr", {{"args", {"bone_b.rotate", v3(0, 0, 90)}}});
    run("setAttr", {{"args", {sc + ".envelope", 0.0}}});
    std::vector<glm::dvec3> off = points(mesh);
    for (size_t i = 0; i < rest.size(); ++i)
        CHECK(glm::length(off[i] - rest[i]) < 1e-9);
    run("setAttr", {{"args", {sc + ".envelope", 1.0}}});
    run("setAttr", {{"args", {sc + ".skinningMethod", 1}}});
    CHECK(maxY(points(mesh)) < 20.0);
}

TEST_CASE("skinned meshes save and load in both formats")
{
    std::string mesh = skinnedCylinder();
    run("setAttr", {{"args", {"bone_b.rotate", v3(0, 0, 45)}}});
    std::vector<glm::dvec3> before = points(mesh);
    json weightsBefore = run("skinPercent", {{"args", {mesh}}, {"vertices", {0, 5, 17}}});
    auto dir = std::filesystem::temp_directory_path() / "lila_rig_tests";
    for (const char* ext : {".lila", ".lilaa"})
    {
        auto path = (dir / (std::string("skinned") + ext)).string();
        run("saveScene", {{"args", {path}}});
        run("newScene");
        run("openScene", {{"args", {path}}});
        std::vector<glm::dvec3> after = points(mesh);
        REQUIRE(after.size() == before.size());
        for (size_t i = 0; i < before.size(); ++i)
            CHECK(glm::length(after[i] - before[i]) < 1e-4);
        CHECK(run("skinPercent", {{"args", {mesh}}, {"vertices", {0, 5, 17}}}) == weightsBefore);
        CHECK(run("skinInfo", {{"args", {mesh}}})["influences"].size() == 3);
        // Still live after loading.
        run("setAttr", {{"args", {"bone_b.rotate", v3(0, 0, 90)}}});
        CHECK(maxY(points(mesh)) < 20.0);
        run("setAttr", {{"args", {"bone_b.rotate", v3(0, 0, 45)}}});
    }
}

TEST_CASE("weights normalize, prune and set exactly")
{
    std::string mesh = skinnedCylinder();
    run("skinPercent", {{"args", {mesh}}, {"vertices", {0}}, {"transformValue", {{"bone_c", 0.25}}}});
    json w = run("skinPercent", {{"args", {mesh}}, {"vertices", {0}}})[0]["weights"];
    CHECK(w["bone_c"].get<double>() == doctest::Approx(0.25));
    double sum = 0.0;
    for (auto& [k, v] : w.items())
        sum += v.get<double>();
    CHECK(sum == doctest::Approx(1.0));

    // Unnormalized input, then normalizeWeights fixes it.
    run("skinPercent", {{"args", {mesh}}, {"vertices", {1}}, {"transformValue", {{"bone_a", 0.5}, {"bone_b", 0.2}}}, {"normalize", false}});
    json raw = run("skinPercent", {{"args", {mesh}}, {"vertices", {1}}})[0]["weights"];
    run("normalizeWeights", {{"args", {mesh}}});
    json fixed = run("skinPercent", {{"args", {mesh}}, {"vertices", {1}}})[0]["weights"];
    sum = 0.0;
    for (auto& [k, v] : fixed.items())
        sum += v.get<double>();
    CHECK(sum == doctest::Approx(1.0));
    CHECK(run("skinInfo", {{"args", {mesh}}})["unnormalized"] == 0);

    run("pruneWeights", {{"args", {mesh}}, {"threshold", 0.3}});
    for (const json& p : run("skinPercent", {{"args", {mesh}}}))
    {
        double s = 0.0;
        for (auto& [k, v] : p["weights"].items())
        {
            CHECK(v.get<double>() >= 0.3 - 1e-6);
            s += v.get<double>();
        }
        CHECK(s == doctest::Approx(1.0));
    }
}

TEST_CASE("copy and mirror skin weights")
{
    std::string mesh = skinnedCylinder();
    std::string other = run("polyCylinder", {{"name", "Copy"}, {"radius", 10}, {"height", 100}, {"subdivisionsHeight", 10}, {"caps", false}})[0];
    run("skinCluster", {{"args", {"bone_a", other}}, {"bindTo", "selected"}});
    CHECK(run("skinInfo", {{"args", {other}}})["influences"].size() == 1);
    run("copySkinWeights", {{"args", {mesh, other}}});
    CHECK(run("skinInfo", {{"args", {other}}})["influences"].size() == 3);
    json a = run("skinPercent", {{"args", {mesh}}, {"vertices", {3, 40}}});
    json b = run("skinPercent", {{"args", {other}}, {"vertices", {3, 40}}});
    for (int k = 0; k < 2; ++k)
        for (auto& [j, v] : a[k]["weights"].items())
            CHECK(b[k]["weights"].value(j, 0.0) == doctest::Approx(v.get<double>()).epsilon(1e-3));

    // Mirror: paint one side, mirror, the other side matches.
    run("skinPercent", {{"args", {mesh}}, {"vertices", {0}}, {"transformValue", {{"bone_c", 1.0}}}});
    MeshPtr m = outMesh(mesh);
    glm::dvec3 p0 = m->position(0);
    int partner = -1;
    for (geo::Index p = 0; p < m->pointCapacity(); ++p)
        if (glm::length(m->position(p) - glm::dvec3(-p0.x, p0.y, p0.z)) < 1e-6)
            partner = int(p);
    REQUIRE(partner >= 0);
    REQUIRE(p0.x > 0.0);
    run("mirrorSkinWeights", {{"args", {mesh}}});
    json mirrored = run("skinPercent", {{"args", {mesh}}, {"vertices", {partner}}})[0]["weights"];
    CHECK(mirrored.value("bone_c", 0.0) == doctest::Approx(1.0));
}

TEST_CASE("Bind Skin binds every selected mesh, and those under a selected group")
{
    const std::string bound = skinnedCylinder();
    auto tube = [](const char* name) { return run("polyCylinder", {{"name", name}, {"radius", 10}, {"height", 100}})[0].get<std::string>(); };
    const std::string a = tube("A"), b = tube("B"), c = tube("C");
    auto skinned = [](const std::string& mesh) { return skin::find(graph(), node(mesh).id()) != kNoNode; };

    run("select", {{"args", {"bone_a", a, b}}});
    CHECK(run("skinCluster").size() == 2);
    for (const std::string& mesh : {a, b})
    {
        REQUIRE(skinned(mesh));
        const json info = run("skinInfo", {{"args", {mesh}}});
        CHECK(info["influences"].size() == 3);
        CHECK(info["unweighted"] == 0);
    }
    CHECK_FALSE(skinned(c));

    run("undo");
    CHECK_FALSE(skinned(a));
    CHECK_FALSE(skinned(b));

    const std::string group = run("group", {{"args", {a, b}}, {"name", "Gear"}});
    CHECK(run("skinCluster", {{"args", {"bone_a", group, bound, c}}}).size() == 3);
    CHECK(skinned("A"));
    CHECK(skinned("B"));
    CHECK(skinned(c));
    CHECK_THROWS_AS(run("skinCluster", {{"args", {"bone_a", "A", c}}}), CommandError);
}

TEST_CASE("a saved Bind Skin call with several meshes still binds the last one")
{
    skinnedCylinder();
    const std::string a = run("polyCube", {{"name", "A"}})[0], b = run("polyCube", {{"name", "B"}})[0];
    std::string name = "skinCluster";
    const json call = ops::upgradeCall(name, {{"args", {"bone_a", a, b}}}, 1);
    CHECK(call["args"] == json::array({"bone_a", b}));
}

TEST_CASE("heatmap bind, unbind and bind pose")
{
    run("newScene");
    std::string mesh = run("polyCylinder", {{"name", "Tube"}, {"radius", 10}, {"height", 100}, {"subdivisionsHeight", 10}})[0];
    run("select", {{"args", json::array()}});
    run("joint", {{"position", v3(0, -50, 0)}, {"name", "bone_a"}});
    run("joint", {{"position", v3(0, 0, 0)}, {"name", "bone_b"}});
    run("joint", {{"position", v3(0, 50, 0)}, {"name", "bone_c"}});
    run("skinCluster", {{"args", {"bone_a", mesh}}, {"method", "heatmap"}, {"maxInfluences", 2}});
    json info = run("skinInfo", {{"args", {mesh}}});
    CHECK(info["unnormalized"] == 0);
    CHECK(info["maxUsed"].get<int>() <= 2);

    std::vector<glm::dvec3> rest = points(mesh);
    run("setAttr", {{"args", {"bone_b.rotate", v3(0, 0, 60)}}});
    run("goToBindPose", {{"args", {mesh}}});
    std::vector<glm::dvec3> bound = points(mesh);
    for (size_t i = 0; i < rest.size(); ++i)
        CHECK(glm::length(bound[i] - rest[i]) < 1e-6);
    // A joint anywhere in the skeleton resets the skins bound to it.
    run("setAttr", {{"args", {"bone_b.rotate", v3(0, 0, 60)}}});
    run("goToBindPose", {{"args", {"bone_c"}}});
    bound = points(mesh);
    for (size_t i = 0; i < rest.size(); ++i)
        CHECK(glm::length(bound[i] - rest[i]) < 1e-6);

    run("setAttr", {{"args", {"bone_b.rotate", v3(0, 0, 60)}}});
    run("unbindSkin", {{"args", {mesh}}});
    CHECK(skin::find(graph(), node(mesh).id()) == kNoNode);
    std::vector<glm::dvec3> plain = points(mesh);
    for (size_t i = 0; i < rest.size(); ++i)
        CHECK(glm::length(plain[i] - rest[i]) < 1e-9);
    for (NodeId id : graph().nodes())
        CHECK(graph().node(id)->type().name != "skinInfluence");
}

namespace
{
double weightOf(const std::string& mesh, int p, const std::string& joint)
{
    return run("skinPercent", {{"args", {mesh}}, {"vertices", {p}}})[0]["weights"].value(joint, 0.0);
}
} // namespace

TEST_CASE("skin weights export to text and import back by point id, by closest point and by UV")
{
    std::string mesh = skinnedCylinder();
    run("skinPercent", {{"args", {mesh}}, {"vertices", {5}}, {"transformValue", {{"bone_c", 1.0}}}});
    const json data = run("exportSkinWeights", {{"args", {mesh}}});
    CHECK(data["kind"] == "lilaSkinWeights");
    const json before = run("skinPercent", {{"args", {mesh}}});
    run("floodSkinWeights", {{"args", {mesh}}, {"influence", "bone_a"}, {"value", 1.0}, {"strict", false}});
    CHECK(weightOf(mesh, 5, "bone_c") < 0.5);
    run("importSkinWeights", {{"args", {mesh}}, {"data", data.dump()}});
    CHECK(weightOf(mesh, 5, "bone_c") == doctest::Approx(1.0).epsilon(1e-3));

    // A copy moved aside takes the weights by UV, where closest point would find nothing near.
    std::string other = run("polyCylinder", {{"name", "Moved"}, {"radius", 10}, {"height", 100}, {"subdivisionsHeight", 10}, {"caps", false}})[0];
    run("move", {{"args", {other}}, {"by", v3(500, 0, 0)}});
    run("skinCluster", {{"args", {"bone_a", other}}, {"bindTo", "selected"}});
    run("importSkinWeights", {{"args", {other}}, {"data", data.dump()}, {"match", "uv"}});
    for (int p : {5, 20, 40})
        for (auto& [j, v] : before[p]["weights"].items())
            CHECK(weightOf(other, p, j) == doctest::Approx(v.get<double>()).epsilon(1e-2));
}

TEST_CASE("copied and imported skin weights are automatic only where the source's are, or where the influence limit re-splits them")
{
    std::string mesh = skinnedCylinder();
    auto automatic = [](const std::string& m) {
        const NodeId sk = skin::find(graph(), node(m).id());
        return skin::table(graph(), sk).automaticPoints();
    };
    std::string other = run("polyCylinder", {{"name", "Copy"}, {"radius", 10}, {"height", 100}, {"subdivisionsHeight", 10}, {"caps", false}})[0];
    run("skinCluster", {{"args", {"bone_a", other}}, {"bindTo", "selected"}});
    REQUIRE(!automatic(mesh).empty());

    run("copySkinWeights", {{"args", {mesh, other}}});
    CHECK(automatic(other) == automatic(mesh));

    const std::vector<uint32_t> all = automatic(mesh);
    const std::vector<uint32_t> accepted(all.begin() + 1, all.end());
    run("acceptSkinWeights", {{"args", {mesh}}, {"vertices", accepted}});
    REQUIRE(automatic(mesh).size() == 1);
    for (const char* match : {"pointIndex", "closestPoint"})
    {
        CAPTURE(match);
        run("copySkinWeights", {{"args", {mesh, other}}, {"surfaceAssociation", match}});
        CHECK(automatic(other) == automatic(mesh));
    }
    const json data = run("exportSkinWeights", {{"args", {mesh}}});
    run("acceptSkinWeights", {{"args", {other}}});
    run("importSkinWeights", {{"args", {other}}, {"data", data.dump()}});
    CHECK(automatic(other) == automatic(mesh));

    run("acceptSkinWeights", {{"args", {mesh}}});
    run("copySkinWeights", {{"args", {mesh, other}}, {"surfaceAssociation", "closestPoint"}});
    CHECK(automatic(other).empty());

    // Three joints on a vertex, onto a skin that holds two: the two left share what the third had.
    run("skinPercent", {{"args", {mesh}}, {"vertices", {5}}, {"transformValue", {{"bone_a", 0.5}, {"bone_b", 0.3}, {"bone_c", 0.2}}}});
    run("acceptSkinWeights", {{"args", {mesh}}});
    graph().setValue({skin::find(graph(), node(other).id()), SkinClusterNode::kMaxInfluences, -1}, int64_t(2));
    run("copySkinWeights", {{"args", {mesh, other}}});
    const std::vector<uint32_t> split = automatic(other);
    CHECK(std::find(split.begin(), split.end(), 5u) != split.end());
}

TEST_CASE("copying skin weights to another skeleton matches joints by name, then by position")
{
    std::string mesh = skinnedCylinder();
    // A second skeleton: a namespace on two names, the third renamed, and the whole thing a little off.
    std::string other = run("polyCylinder", {{"name", "Other"}, {"radius", 10}, {"height", 100}, {"subdivisionsHeight", 10}, {"caps", false}})[0];
    run("select", {{"args", json::array()}});
    run("joint", {{"position", v3(1, -49, 0)}, {"name", "rig_a"}});
    run("joint", {{"position", v3(1, 1, 0)}, {"name", "rig_b"}});
    run("joint", {{"position", v3(1, 51, 0)}, {"name", "top"}});
    run("rename", {{"args", {"rig_a", "other:bone_a"}}});
    run("rename", {{"args", {"rig_b", "other:bone_b"}}});
    run("skinCluster", {{"args", {"other:bone_a", other}}, {"bindTo", "selected"}});
    run("copySkinWeights", {{"args", {mesh, other}}});
    json infs = run("skinInfo", {{"args", {other}}})["influences"];
    CHECK(infs.size() == 3);
    for (const json& i : infs)
        CHECK(i.dump().find("bone_c") == std::string::npos);
    for (int p : {5, 20, 40})
    {
        CHECK(weightOf(other, p, "other:bone_a") == doctest::Approx(weightOf(mesh, p, "bone_a")).epsilon(1e-2));
        CHECK(weightOf(other, p, "top") == doctest::Approx(weightOf(mesh, p, "bone_c")).epsilon(1e-2));
    }
}

TEST_CASE("copying skin weights onto a rotated copy: auto uses point id, and closest point can work in object space")
{
    std::string mesh = skinnedCylinder();
    run("skinPercent", {{"args", {mesh}}, {"vertices", {5}}, {"transformValue", {{"bone_c", 1.0}}}});
    std::string other = run("polyCylinder", {{"name", "Turned"}, {"radius", 10}, {"height", 100}, {"subdivisionsHeight", 10}, {"caps", false}})[0];
    run("setAttr", {{"args", {other + ".rotate", v3(90, 0, 0)}}});
    run("skinCluster", {{"args", {"bone_a", other}}, {"bindTo", "selected"}});
    json r = run("copySkinWeights", {{"args", {mesh, other}}});
    CHECK(r[other]["match"] == "point id");
    CHECK(weightOf(other, 5, "bone_c") == doctest::Approx(1.0).epsilon(1e-3));
    run("undo");
    r = run("copySkinWeights", {{"args", {mesh, other}}, {"surfaceAssociation", "closestPoint"}, {"space", "object"}});
    CHECK(r[other]["match"] == "closest point");
    CHECK(weightOf(other, 5, "bone_c") == doctest::Approx(1.0).epsilon(1e-2));
}

TEST_CASE("a copy onto a skin that also holds the source's joints keeps the weights on its own skeleton")
{
    std::string mesh = skinnedCylinder();
    std::string other = run("polyCylinder", {{"name", "Other"}, {"radius", 10}, {"height", 100}, {"subdivisionsHeight", 10}, {"caps", false}})[0];
    run("select", {{"args", json::array()}});
    run("joint", {{"position", v3(0, -50, 0)}, {"name", "own_a"}});
    run("joint", {{"position", v3(0, 0, 0)}, {"name", "own_b"}});
    run("joint", {{"position", v3(0, 50, 0)}, {"name", "own_c"}});
    run("skinCluster", {{"args", {"own_a", other}}, {"bindTo", "selected"}});
    // As an earlier copy left it: the source's joints on the destination skin too.
    const NodeId sk = skin::find(graph(), node(other).id());
    for (const char* j : {"bone_a", "bone_b", "bone_c"})
        skin::addInfluence(graph(), sk, node(j).id());
    run("copySkinWeights", {{"args", {mesh, other}}, {"joints", "closestJoint"}});
    for (int p : {5, 20, 40})
        for (const char* j : {"bone_a", "bone_b", "bone_c"})
            CHECK(weightOf(other, p, j) == 0.0);
    CHECK(weightOf(other, 5, "own_a") + weightOf(other, 5, "own_b") + weightOf(other, 5, "own_c") == doctest::Approx(1.0));
}

TEST_CASE("copying skin weights onto picked vertices leaves the other vertices alone")
{
    std::string mesh = skinnedCylinder();
    std::string other = run("polyCylinder", {{"name", "Picked"}, {"radius", 10}, {"height", 100}, {"subdivisionsHeight", 10}, {"caps", false}})[0];
    run("skinCluster", {{"args", {"bone_a", other}}, {"bindTo", "selected"}});
    for (int p : {5, 20, 40})
        run("skinPercent", {{"args", {mesh}}, {"vertices", {p}}, {"transformValue", {{"bone_c", 1.0}}}});

    // Another object kept selected while vertices are picked on the destination alone.
    run("selectMode", {{"args", {"object"}}});
    run("select", {{"args", {mesh}}});
    run("selectModeOn", {{"args", {other, "vertex"}}});
    CHECK(run("selectMode") == "vertex");
    CHECK(graph().isSelected(node(mesh).id()));
    CHECK(graph().isSelected(node(other).id()));
    CHECK(components::wholeObjects() == std::vector<NodeId>{node(mesh).id()});
    CHECK(components::liveSelection() == std::vector<NodeId>{node(other).id()});
    CHECK_THROWS(run("copySkinWeights"));

    run("selectComponents", {{"args", {other}}, {"vertices", {5, 20}}});
    json r = run("copySkinWeights");
    CHECK(r.size() == 1);
    CHECK(r[other]["points"] == 2);
    CHECK(weightOf(other, 5, "bone_c") == doctest::Approx(1.0));
    CHECK(weightOf(other, 20, "bone_c") == doctest::Approx(1.0));
    CHECK(weightOf(other, 40, "bone_a") == doctest::Approx(1.0));
    run("undo");
    CHECK(weightOf(other, 5, "bone_a") == doctest::Approx(1.0));

    // The same from a plain multi-selection in either order.
    run("selectMode", {{"args", {"object"}}});
    CHECK(components::wholeObjects().empty());
    run("select", {{"args", {other, mesh}}});
    run("selectComponents", {{"args", {other}}, {"vertices", {40}}});
    r = run("copySkinWeights");
    CHECK(r[other]["points"] == 1);
    CHECK(weightOf(other, 40, "bone_c") == doctest::Approx(1.0));
    CHECK(weightOf(other, 5, "bone_a") == doctest::Approx(1.0));

    run("copySkinWeights", {{"args", {mesh, other}}, {"vertices", {5}}});
    CHECK(weightOf(other, 5, "bone_c") == doctest::Approx(1.0));
    CHECK(weightOf(other, 20, "bone_a") == doctest::Approx(1.0));
    run("selectMode", {{"args", {"object"}}});
}

TEST_CASE("undoing a component mode on one mesh restores the mode, the selection and what was whole")
{
    std::string a = skinnedCylinder();
    std::string b = run("polyCube", {{"name", "Other"}})[0];
    run("selectMode", {{"args", {"object"}}});
    run("select", {{"args", {a}}});
    run("selectModeOn", {{"args", {b, "edge"}}});
    run("undo");
    CHECK(run("selectMode") == "object");
    CHECK(!graph().isSelected(node(b).id()));
    run("redo");
    CHECK(run("selectMode") == "edge");
    CHECK(components::wholeObjects() == std::vector<NodeId>{node(a).id()});

    // A third mesh joins the one being edited, and an object kept whole can join too.
    std::string c = run("polyCube", {{"name", "Third"}})[0];
    run("select", {{"args", {a}}});
    run("selectModeOn", {{"args", {b, "edge"}}});
    run("selectModeOn", {{"args", {c, "vertex"}}});
    CHECK(components::liveSelection() == std::vector<NodeId>{node(b).id(), node(c).id()});
    run("selectModeOn", {{"args", {a, "vertex"}}});
    CHECK(components::wholeObjects().empty());
    run("selectMode", {{"args", {"object"}}});
}

TEST_CASE("a duplicated skinned mesh stays bound: to the same joints, or to their copies when they are duplicated too")
{
    const std::string mesh = skinnedCylinder();
    const std::string copy = run("duplicate", {{"args", {mesh}}})[0];
    CHECK(run("skinInfo", {{"args", {copy}}})["influences"] == json::array({"bone_a", "bone_b", "bone_c"}));
    const std::vector<glm::dvec3> rest = points(copy);
    run("setAttr", {{"args", {"bone_b.rotate", v3(0, 0, 90)}}});
    const std::vector<glm::dvec3> a = points(mesh), b = points(copy);
    REQUIRE(a.size() == b.size());
    for (size_t i = 0; i < a.size(); ++i)
        CHECK(glm::length(a[i] - b[i]) < 1e-9);
    CHECK(maxY(b) < maxY(rest) - 10.0);
    run("setAttr", {{"args", {"bone_b.rotate", v3(0, 0, 0)}}});

    // Weights are the copy's own.
    run("removeInfluence", {{"args", {copy, "bone_c"}}});
    CHECK(run("skinInfo", {{"args", {mesh}}})["influences"].size() == 3);

    const json both = run("duplicate", {{"args", {mesh, "bone_a"}}});
    const NodeId skin = skin::find(graph(), node(both[0]).id());
    const NodeId joints = node(both[1]).id();
    const auto infs = skin::influences(graph(), skin);
    REQUIRE(infs.size() == 3);
    for (const skin::Influence& i : infs)
    {
        NodeId top = i.joint;
        while (graph().parent(top) != graph().parent(joints))
            top = graph().parent(top);
        CHECK(top == joints);
    }
    run("undo");
    CHECK(skin::influences(graph(), skin::find(graph(), node(mesh).id())).size() == 3);
}

TEST_CASE("the automatic weights warning goes with the skinCluster")
{
    const std::string mesh = skinnedCylinder();
    run("validate", {{"args", {"skinWeights"}}});
    REQUIRE(diagnostics::issuesOf(node(mesh).id()).size() == 1);
    run("unbindSkin", {{"args", {mesh}}});
    graph().evaluate();
    CHECK(diagnostics::issuesOf(node(mesh).id()).empty());
}

TEST_CASE("addInfluence and removeInfluence act on every selected mesh, whatever the order")
{
    const std::string a = skinnedCylinder();
    const std::string b = run("duplicate", {{"args", {a}}})[0];
    const std::string x = run("duplicate", {{"args", {"bone_c"}}})[0];
    const std::string y = run("duplicate", {{"args", {"bone_c"}}})[0];
    auto count = [](const std::string& mesh) { return run("skinInfo", {{"args", {mesh}}})["influences"].size(); };
    const std::vector<glm::dvec3> rest = points(a);

    run("select", {{"args", {x, y, a, b}}});
    const json added = run("addInfluence");
    REQUIRE(added.size() == 2);
    for (const auto& [mesh, joints] : added.items())
        CHECK(joints.size() == 2);
    CHECK(count(a) == 5);
    CHECK(count(b) == 5);
    const std::vector<glm::dvec3> after = points(a);
    for (size_t i = 0; i < rest.size(); ++i)
        CHECK(glm::length(after[i] - rest[i]) < 1e-9);
    for (const auto& [mesh, joints] : run("addInfluence").items())
        CHECK(joints.empty());
    CHECK(count(a) == 5);

    run("removeInfluence");
    CHECK(count(a) == 3);
    CHECK(count(b) == 3);
    run("undo");
    CHECK(count(a) == 5);
    CHECK(count(b) == 5);
}

TEST_CASE("removeInfluence leaves no point without weight and never empties a skin")
{
    const std::string mesh = skinnedCylinder();
    CHECK_THROWS(run("removeInfluence", {{"args", {mesh, "bone_a", "bone_b", "bone_c"}}}));
    CHECK(run("skinInfo", {{"args", {mesh}}})["influences"].size() == 3);
    run("removeInfluence", {{"args", {mesh, "bone_a", "bone_c"}}});
    const json info = run("skinInfo", {{"args", {mesh}}});
    CHECK(info["influences"] == json::array({"bone_b"}));
    CHECK(info["unweighted"] == 0);
    CHECK(info["unnormalized"] == 0);
}

TEST_CASE("weight only a removed joint had goes to its closest parent in the skin")
{
    const std::string mesh = skinnedCylinder();
    const NodeId sk = skin::find(graph(), node(mesh).id());
    const auto infs = skin::influences(graph(), sk);
    auto indexOf = [&](const char* name) {
        return std::find_if(infs.begin(), infs.end(), [&](const skin::Influence& i) { return i.name == name; })->index;
    };
    WeightTable t = skin::table(graph(), sk);
    t.points[0] = {{indexOf("bone_c"), 1.0f}};
    skin::setWeights(graph(), sk, t);
    run("removeInfluence", {{"args", {"bone_c", mesh}}});
    const WeightTable after = skin::table(graph(), sk);
    REQUIRE(after.points[0].size() == 1);
    CHECK(after.points[0][0].first == indexOf("bone_b"));
    CHECK(after.points[0][0].second == doctest::Approx(1.0));
}

TEST_CASE("addInfluence weights=closest takes weight near the new joint and leaves locked and far weight alone")
{
    const std::string mesh = skinnedCylinder();
    const std::string x = run("joint", {{"position", v3(0, -25, 0)}, {"name", "twist"}, {"parent", "bone_a"}});
    const NodeId sk = skin::find(graph(), node(mesh).id());
    const WeightTable before = skin::table(graph(), sk);
    auto apply = [&](const std::string& weights) {
        run("addInfluence", {{"args", {x, mesh}}, {"weights", weights}});
        const WeightTable t = skin::table(graph(), sk);
        const auto infs = skin::influences(graph(), sk);
        const uint32_t index = std::find_if(infs.begin(), infs.end(), [](const skin::Influence& i) { return i.name == "twist"; })->index;
        return std::pair{t, index};
    };
    {
        auto [t, i] = apply("zero");
        for (size_t p = 0; p < t.points.size(); ++p)
            CHECK(t.get(p, i) == 0.0f);
        run("undo");
    }
    auto check = [&](bool lockedA) {
        auto [t, i] = apply("closest");
        const std::vector<glm::dvec3> pts = points(mesh);
        float near = 0.0f;
        for (size_t p = 0; p < pts.size(); ++p)
        {
            float sum = 0.0f;
            for (const auto& e : t.points[p])
                sum += e.second;
            CHECK(sum == doctest::Approx(1.0f));
            CHECK(t.points[p].size() <= 4);
            if (std::abs(pts[p].y + 25.0) < 6.0)
                near = std::max(near, t.get(p, i));
            if (pts[p].y > 49.0)
                CHECK(t.get(p, i) < 0.01f);
            if (lockedA)
                CHECK(t.get(p, 0) == doctest::Approx(before.get(p, 0)));
        }
        return near;
    };
    CHECK(check(false) > 0.2f);
    const WeightTable atRest = skin::table(graph(), sk);
    run("undo");
    CHECK(skin::influences(graph(), sk).size() == 3);

    // Bending a joint above the new one doesn't change what it gets.
    run("setAttr", {{"args", {"bone_b.rotate", v3(0, 0, 90)}}});
    const WeightTable posed = apply("closest").first;
    for (size_t p = 0; p < posed.points.size(); ++p)
        for (const auto& e : atRest.points[p])
            CHECK(posed.get(p, e.first) == doctest::Approx(e.second).epsilon(1e-3));
    run("undo");
    run("setAttr", {{"args", {"bone_b.rotate", v3(0, 0, 0)}}});

    const auto infs = skin::influences(graph(), sk);
    const auto a = std::find_if(infs.begin(), infs.end(), [](const skin::Influence& i) { return i.name == "bone_a"; });
    REQUIRE(a->index == 0);
    graph().setValue({a->link, SkinInfluenceNode::kLockWeights}, true);
    check(true);
}

TEST_CASE("addInfluence weights=closest goes into the base of a layered skin")
{
    const std::string mesh = skinnedCylinder();
    const std::string x = run("joint", {{"position", v3(0, -25, 0)}, {"name", "twist"}, {"parent", "bone_a"}});
    run("addSkinLayer", {{"args", {mesh}}});
    const NodeId sk = skin::find(graph(), node(mesh).id());
    run("addInfluence", {{"args", {x, mesh}}, {"weights", "closest"}});
    const auto infs = skin::influences(graph(), sk);
    const uint32_t i = std::find_if(infs.begin(), infs.end(), [](const skin::Influence& f) { return f.name == "twist"; })->index;
    const auto l = skin::layers(graph(), sk);
    float base = 0.0f, shown = 0.0f;
    const WeightTable t = skin::table(graph(), sk);
    for (size_t p = 0; p < t.points.size(); ++p)
    {
        base = std::max(base, l->layers[0].weights.get(p, i));
        shown = std::max(shown, t.get(p, i));
    }
    CHECK(base > 0.2f);
    CHECK(shown > 0.2f);
}
