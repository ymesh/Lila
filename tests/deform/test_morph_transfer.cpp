#include <doctest/doctest.h>

#include "TestUtil.h"

#include "ops/Command.h"
#include "geo/Mesh.h"
#include "scene/Deformers.h"
#include "scene/Graph.h"
#include "scene/MeshNodes.h"
#include "scene/Morphs.h"

using namespace lila;
using namespace lila::scene;
using json = nlohmann::json;
using namespace deformtest;

namespace
{
std::vector<glm::dvec3> worldPointsOf(const std::string& mesh)
{
    std::vector<glm::dvec3> p = points(mesh);
    const glm::dmat4 w = graph().find(mesh)->as<glm::dmat4>(Transform::kWorldMatrix);
    for (glm::dvec3& x : p)
        x = glm::dvec3(w * glm::dvec4(x, 1.0));
    return p;
}

/** Gives mesh a morph with one target whose offset at each point is shape(point), object space. Returns the target node. */
std::string addShape(const std::string& mesh, const std::string& name, const std::function<glm::dvec3(const glm::dvec3&)>& shape)
{
    std::string m = run("morph", {{"args", {mesh}}});
    std::vector<glm::dvec3> rest = points(mesh);
    auto d = std::make_shared<MorphDeltas>();
    for (size_t p = 0; p < rest.size(); ++p)
    {
        d->indices.push_back(uint32_t(p));
        d->deltas.push_back(shape(rest[p]));
    }
    NodeId t = morphs::addTarget(graph(), graph().find(m)->id(), name, d, 0.0);
    return graph().node(t)->name();
}

std::string targetOn(const std::string& mesh, const std::string& name)
{
    for (const json& t : run("morphTargets", {{"args", {mesh}}}))
        if (t["name"] == name)
            return t["node"];
    FAIL("no target " << name << " on " << mesh);
    return {};
}

/** Two plates 0.2 apart facing each other, like closed lips. Open moves the upper up 5 and the lower down 5. */
std::string closedLips()
{
    run("newScene");
    std::string upper = run("polyPlane", {{"name", "Upper"}, {"width", 10}, {"depth", 10}, {"subdivisionsX", 10}, {"subdivisionsZ", 10}})[0];
    run("setAttr", {{"args", {upper + ".ty", 0.1}}});
    run("setAttr", {{"args", {upper + ".rx", 180.0}}});
    std::string lower = run("polyPlane", {{"name", "Lower"}, {"width", 10}, {"depth", 10}, {"subdivisionsX", 10}, {"subdivisionsZ", 10}})[0];
    run("setAttr", {{"args", {lower + ".ty", -0.1}}});
    std::string mouth = run("polyCombine", {{"args", {upper, lower}}, {"name", "Mouth"}});
    addShape(mouth, "Open", [](const glm::dvec3& p) { return glm::dvec3(0, p.y > 0 ? 5 : -5, 0); });
    return mouth;
}
} // namespace

TEST_CASE("transferMorphTargets carries a shape onto different topology and placement")
{
    run("newScene");
    std::string src = run("polyPlane", {{"name", "Dense"}, {"width", 10}, {"depth", 10}, {"subdivisionsX", 12}, {"subdivisionsZ", 12}})[0];
    auto field = [](const glm::dvec3& p) { return glm::dvec3(0.1 * p.z, 0.3 * p.x + 0.2 * p.z, 0.0); };
    std::string st = addShape(src, "Bulge", field);
    run("setAttr", {{"args", {st + ".sliderMax", 2.0}}});
    run("setAttr", {{"args", {st + ".interpolation", 1}}});

    std::string dst = run("polyPlane", {{"name", "Retopo"}, {"width", 8}, {"depth", 8}, {"subdivisionsX", 5}, {"subdivisionsZ", 7}})[0];
    run("setAttr", {{"args", {dst + ".tx", 0.5}}});
    run("setAttr", {{"args", {dst + ".ry", 90.0}}});

    json r = run("transferMorphTargets", {{"args", {src, dst}}});
    REQUIRE(r.size() == 1);
    CHECK(r[0]["fallbackCount"] == 0);
    CHECK(r[0]["targets"][0]["tornEdges"] == 0);
    std::string dt = targetOn(dst, "Bulge");
    CHECK(std::get<double>(graph().value(graph().plug(dt + ".sliderMax"))) == doctest::Approx(2.0));

    std::vector<glm::dvec3> rest = worldPointsOf(dst);
    run("setAttr", {{"args", {dt + ".weight", 1.0}}});
    std::vector<glm::dvec3> moved = worldPointsOf(dst);
    // The source sits at the origin unrotated, so its object space is world space.
    for (size_t p = 0; p < rest.size(); ++p)
        CHECK(near(moved[p] - rest[p], field(rest[p]), 1e-6));

    // Running it again replaces the target rather than adding a second.
    run("transferMorphTargets", {{"args", {src, dst}}});
    CHECK(run("morphTargets", {{"args", {dst}}}).size() == 1);
    for (int i = 0; i < 3; ++i)
        run("undo");
    CHECK(graph().find(dt) == nullptr);
}

TEST_CASE("transferMorphTargets keeps closed lips apart by facing")
{
    std::string mouth = closedLips();
    // A retopologized upper lip sitting nearer the lower lip's surface than its own.
    std::string lip = run("polyPlane", {{"name", "UpperLip"}, {"width", 8}, {"depth", 8}, {"subdivisionsX", 5}, {"subdivisionsZ", 5}})[0];
    run("setAttr", {{"args", {lip + ".ty", -0.05}}});
    run("setAttr", {{"args", {lip + ".rx", 180.0}}});

    json r = run("transferMorphTargets", {{"args", {mouth, lip}}});
    CHECK(r[0]["fallbackCount"] == 0);
    CHECK(r[0]["targets"][0]["tornEdges"] == 0);
    std::string t = targetOn(lip, "Open");
    std::vector<glm::dvec3> rest = worldPointsOf(lip);
    run("setAttr", {{"args", {t + ".weight", 1.0}}});
    std::vector<glm::dvec3> open = worldPointsOf(lip);
    for (size_t p = 0; p < rest.size(); ++p)
        CHECK(near(open[p] - rest[p], {0, 5, 0}));

    // Without the facing test the nearest surface wins: the wrong lip. The copy takes the source's weight.
    run("setAttr", {{"args", {targetOn(mouth, "Open") + ".weight", 1.0}}});
    run("transferMorphTargets", {{"args", {mouth, lip}}, {"normalAngle", 180.0}});
    open = worldPointsOf(lip);
    CHECK(near(open[0] - rest[0], {0, -5, 0}));
}

TEST_CASE("transferMorphTargets reports edges that bind across the lips as torn")
{
    std::string mouth = closedLips();
    // A wall through the mouth: its top half binds to the upper lip and its bottom half to the lower.
    std::string wall = run("polyPlane", {{"name", "Wall"}, {"width", 4}, {"depth", 4}, {"subdivisionsX", 6}, {"subdivisionsZ", 5}})[0];
    run("setAttr", {{"args", {wall + ".rx", 90.0}}});
    json r = run("transferMorphTargets", {{"args", {mouth, wall}}, {"normalAngle", 180.0}});
    CHECK(r[0]["targets"][0]["tornEdges"] == 7);
    CHECK(r[0]["targets"][0]["worstEdge"].is_array());

    // With the facing test on, a wall faces neither lip: every point reports falling back.
    r = run("transferMorphTargets", {{"args", {mouth, wall}}});
    CHECK(r[0]["fallbackCount"] == 42);
}

TEST_CASE("transferMorphTargets in uv space follows the layout, not the placement")
{
    run("newScene");
    std::string src = run("polyPlane", {{"name", "Src"}, {"width", 10}, {"depth", 10}, {"subdivisionsX", 10}, {"subdivisionsZ", 10}})[0];
    auto field = [](const glm::dvec3& p) { return glm::dvec3(0.0, 0.2 * p.x - 0.1 * p.z, 0.0); };
    addShape(src, "Wave", field);
    // Same layout, half the size, far away.
    std::string dst = run("polyPlane", {{"name", "Dst"}, {"width", 5}, {"depth", 5}, {"subdivisionsX", 4}, {"subdivisionsZ", 6}})[0];
    run("setAttr", {{"args", {dst + ".tx", 40.0}}});

    json r = run("transferMorphTargets", {{"args", {src, dst}}, {"space", "uv"}});
    CHECK(r[0]["fallbackCount"] == 0);
    std::string t = targetOn(dst, "Wave");
    std::vector<glm::dvec3> rest = points(dst);
    run("setAttr", {{"args", {t + ".weight", 1.0}}});
    std::vector<glm::dvec3> moved = points(dst);
    for (size_t p = 0; p < rest.size(); ++p)
        CHECK(near(moved[p] - rest[p], field(rest[p] * 2.0), 1e-6));

    CHECK_THROWS(run("transferMorphTargets", {{"args", {src, dst}}, {"space", "uv"}, {"uvSet", "uv5"}}));
}

TEST_CASE("transferMorphTargets brings in-betweens, point weights and the weight's driver")
{
    run("newScene");
    std::string src = run("polyPlane", {{"name", "Face"}, {"width", 10}, {"depth", 10}, {"subdivisionsX", 8}, {"subdivisionsZ", 8}})[0];
    std::string st = addShape(src, "Smile", [](const glm::dvec3&) { return glm::dvec3(0, 4, 0); });
    NodeId stId = graph().find(st)->id();
    auto half = std::make_shared<MorphDeltas>();
    for (uint32_t p = 0; p < points(src).size(); ++p)
    {
        half->indices.push_back(p);
        half->deltas.push_back({1, 0, 0});
    }
    morphs::setInBetween(graph(), stId, 0.5, half);
    auto pw = std::make_shared<PointWeights>();
    pw->values.assign(points(src).size(), 0.5f);
    morphs::setPointWeights(graph(), stId, pw);
    run("spaceLocator", {{"name", "ctl"}});
    run("connectAttr", {{"args", {"ctl.tx", st + ".weight"}}});

    std::string dst = run("polyPlane", {{"name", "Low"}, {"width", 10}, {"depth", 10}, {"subdivisionsX", 3}, {"subdivisionsZ", 3}})[0];
    run("transferMorphTargets", {{"args", {src, dst}}});
    std::string dt = targetOn(dst, "Smile");
    json info = run("morphTargets", {{"args", {dst}}})[0];
    CHECK(info["inBetweens"] == json::array({0.5}));
    CHECK(info["driver"] == "ctl.translateX");

    std::vector<glm::dvec3> rest = points(dst);
    run("setAttr", {{"args", {"ctl.tx", 0.5}}});
    CHECK(near(points(dst)[0] - rest[0], {0.5, 0, 0}));
    run("setAttr", {{"args", {"ctl.tx", 1.0}}});
    CHECK(near(points(dst)[0] - rest[0], {0, 2, 0}));

    // drivers=False copies the weight's value instead.
    run("transferMorphTargets", {{"args", {src, dst}}, {"drivers", false}});
    CHECK(run("morphTargets", {{"args", {dst}}})[0]["driver"].is_null());
}
