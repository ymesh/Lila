#include <doctest/doctest.h>

#include "TestUtil.h"

#include "ops/Command.h"
#include "geo/Attribute.h"
#include "geo/Mesh.h"
#include "scene/Components.h"
#include "scene/Graph.h"
#include "scene/Isolation.h"
#include "scene/MeshNodes.h"

#include <cmath>
#include <set>

using namespace lila;
using json = nlohmann::json;
using namespace testutil;

namespace
{
size_t hardEdges(const std::string& m)
{
    scene::Graph& g = scene::Graph::current();
    g.evaluate();
    const geo::Mesh& mesh = *g.find(m)->as<scene::MeshPtr>(scene::MeshNode::kOutMesh);
    std::span<const bool> hard = mesh.edgeAttrs().get<bool>(geo::attr::kHard);
    size_t n = 0;
    for (geo::Index e = 0; e < hard.size(); ++e)
        n += mesh.edgeValid(e) && hard[e] ? 1 : 0;
    return n;
}
} // namespace

TEST_CASE("polyInsertLoop follows symmetry")
{
    run("newScene");
    std::string plane = run("polyPlane", {{"width", 100.0}, {"depth", 100.0}, {"subdivisionsX", 4}, {"subdivisionsZ", 1}})[0];
    run("setSymmetry", {{"args", {plane}}, {"axis", "x"}});
    run("selectComponents", {{"args", {plane}}, {"edges", {0}}});
    run("polyInsertLoop");
    CHECK(faces(plane) == 6);
    CHECK(run("symmetryCheck", {{"args", {plane}}})[plane]["unmatched"].get<int>() == 0);
    run("undo");
    run("selectComponents", {{"args", {plane}}, {"edges", {0}}});
    run("polyInsertLoop", {{"count", 2}});
    CHECK(faces(plane) == 8);
}

TEST_CASE("polyInsertLoop version 1 spacing upgrades to the same loops")
{
    std::string name = "polyInsertLoop";
    CHECK(ops::upgradeCall(name, {{"count", 3}, {"spacing", 1.0}}, 1)["spacing"].get<double>() == doctest::Approx(0.5));
    CHECK(ops::upgradeCall(name, {{"count", 3}, {"spacing", 0.5}}, 1)["spacing"].get<double>() == doctest::Approx(0.25));
    CHECK(ops::upgradeCall(name, {{"count", 3}, {"spacing", 1.5}}, 1)["spacing"].get<double>() == doctest::Approx(0.75));
    CHECK(ops::upgradeCall(name, {{"count", 2}, {"spacing", 3.0}}, 1)["spacing"].get<double>() == doctest::Approx(1.0));
    CHECK_FALSE(ops::upgradeCall(name, {{"count", 3}}, 1).contains("spacing"));
}

TEST_CASE("polyInsertLoop spreads several loops round fraction under symmetry")
{
    run("newScene");
    std::string plane = run("polyPlane", {{"width", 100.0}, {"depth", 100.0}, {"subdivisionsX", 4}, {"subdivisionsZ", 1}})[0];
    run("setSymmetry", {{"args", {plane}}, {"axis", "x"}});
    run("selectComponents", {{"args", {plane}}, {"edges", {0}}});
    run("polyInsertLoop", {{"count", 2}, {"fraction", 0.3}, {"spacing", 0.25}});
    CHECK(faces(plane) == 8);
    CHECK(run("symmetryCheck", {{"args", {plane}}})[plane]["unmatched"].get<int>() == 0);
}

namespace
{
scene::MeshPtr loopMesh(const std::string& m)
{
    scene::Graph& g = scene::Graph::current();
    g.evaluate();
    return g.find(m)->as<scene::MeshPtr>(scene::MeshNode::kOutMesh);
}

/** The edge from a to b, and whether a is its second point. */
std::pair<int, bool> loopEdgeFrom(const std::string& name, const glm::dvec3& a, const glm::dvec3& b)
{
    const scene::MeshPtr m = loopMesh(name);
    for (geo::Index e = 0; e < m->edgeCapacity(); ++e)
        if (m->edgeValid(e))
            for (int k = 0; k < 2; ++k)
                if (glm::distance(m->position(m->edgePoint(e, k)), a) < 1e-4 && glm::distance(m->position(m->edgePoint(e, 1 - k)), b) < 1e-4)
                    return {int(e), k == 1};
    return {-1, false};
}

bool loopHasPoint(const std::string& name, const glm::dvec3& p)
{
    const scene::MeshPtr m = loopMesh(name);
    for (geo::Index i = 0; i < m->pointCapacity(); ++i)
        if (m->pointValid(i) && glm::distance(m->position(i), p) < 1e-4)
            return true;
    return false;
}

/** The faces' summed area, each of which must be a real face. */
double loopArea(const std::string& name)
{
    const scene::MeshPtr m = loopMesh(name);
    double area = 0.0;
    for (geo::Index f = 0; f < m->faceCapacity(); ++f)
        if (m->faceValid(f))
        {
            const std::vector<geo::Index> p = m->facePoints(f);
            CHECK(p.size() >= 3);
            glm::dvec3 a(0.0);
            for (size_t i = 0; i < p.size(); ++i)
                a += glm::cross(m->position(p[i]), m->position(p[(i + 1) % p.size()]));
            CHECK(glm::length(a) > 1e-3);
            area += glm::length(a) * 0.5;
        }
    return area;
}

int loopUnmatched(const std::string& m) { return run("symmetryCheck", {{"args", {m}}})[m]["unmatched"].get<int>(); }

std::string loopPlane(int x, int z)
{
    run("newScene");
    return run("polyPlane", {{"width", 100.0}, {"depth", 100.0}, {"subdivisionsX", x}, {"subdivisionsZ", z}, {"generator", false}})[0];
}

void loopAtDistance(const std::string& m, std::pair<int, bool> e, double d)
{
    REQUIRE(e.first >= 0);
    run("polyInsertLoop", {{"mesh", m}, {"edge", e.first}, {"mode", "equalDistance"}, {"distance", d}, {"fromEnd", e.second}});
}
} // namespace

TEST_CASE("polyInsertLoop equalDistance mirrors its loop")
{
    const std::string p = loopPlane(4, 1);
    run("setSymmetry", {{"args", {p}}, {"axis", "x"}});
    loopAtDistance(p, loopEdgeFrom(p, {50, 0, -50}, {25, 0, -50}), 5.0);
    CHECK(faces(p) == 6);
    for (double x : {45.0, -45.0})
        for (double z : {-50.0, 50.0})
            CHECK(loopHasPoint(p, {x, 0, z}));
    CHECK(loopUnmatched(p) == 0);
    CHECK(loopArea(p) == doctest::Approx(10000.0));
    run("undo");
    CHECK(faces(p) == 4);
}

TEST_CASE("polyInsertLoop equalDistance on a ring that crosses the mirror plane")
{
    for (double d : {20.0, 50.0, 80.0})
    {
        CAPTURE(d);
        const std::string p = loopPlane(1, 2);
        run("setSymmetry", {{"args", {p}}, {"axis", "x"}});
        loopAtDistance(p, loopEdgeFrom(p, {-50, 0, 0}, {50, 0, 0}), d);
        CHECK(faces(p) == (d == 50.0 ? 4 : 6));
        for (double z : {-50.0, 0.0, 50.0})
            for (double x : {d - 50.0, 50.0 - d})
                CHECK(loopHasPoint(p, {x, 0, z}));
        CHECK(loopUnmatched(p) == 0);
        CHECK(loopArea(p) == doctest::Approx(10000.0));
    }
}

TEST_CASE("polyInsertLoop equalDistance across the plane where the two loops cross or run past the short edge")
{
    // The edges across the plane are 100, 100 and 40 long.
    for (double d : {10.0, 30.0, 45.0})
    {
        CAPTURE(d);
        const std::string p = loopPlane(1, 2);
        json pts = run("meshData", {{"args", {p}}, {"base", true}})["points"];
        for (json& q : pts)
            if (q[2].get<double>() > 49.0)
                q[0] = q[0].get<double>() * 0.4;
        run("setMeshPoints", {{"args", {p}}, {"points", pts}});
        run("setSymmetry", {{"args", {p}}, {"axis", "x"}});
        loopAtDistance(p, loopEdgeFrom(p, {-50, 0, 0}, {50, 0, 0}), d);
        CHECK(loopUnmatched(p) == 0);
        CHECK(loopArea(p) == doctest::Approx(50.0 * 100.0 + 50.0 * 70.0));
        // Each face's image is a face too: matching points alone would miss a loop missing on one side.
        const scene::MeshPtr m = loopMesh(p);
        std::set<std::set<std::pair<long, long>>> all;
        auto corners = [&](geo::Index f, double flip) {
            std::set<std::pair<long, long>> out;
            for (geo::Index q : m->facePoints(f))
                out.insert({std::lround(m->position(q).x * flip * 1000.0), std::lround(m->position(q).z * 1000.0)});
            return out;
        };
        for (geo::Index f = 0; f < m->faceCapacity(); ++f)
            if (m->faceValid(f))
                all.insert(corners(f, 1.0));
        for (geo::Index f = 0; f < m->faceCapacity(); ++f)
            if (m->faceValid(f))
                CHECK(all.contains(corners(f, -1.0)));
    }
}

TEST_CASE("polyInsertLoop equalDistance follows radial symmetry")
{
    run("newScene");
    const std::string c = run("polyCylinder", {{"generator", false}})[0];
    run("setSymmetry", {{"args", {c}}, {"axis", "radial"}, {"radialAxis", "y"}, {"count", 4}});
    geo::Index side = geo::kInvalid;
    {
        const scene::MeshPtr m = loopMesh(c);
        for (geo::Index e = 0; e < m->edgeCapacity() && side == geo::kInvalid; ++e)
            if (m->edgeValid(e) && std::abs(m->position(m->edgePoint(e, 0)).y - m->position(m->edgePoint(e, 1)).y) > 1.0)
                side = e;
    }
    const size_t before = faces(c);
    const double area = loopArea(c);
    loopAtDistance(c, {int(side), false}, 1.0);
    CHECK(faces(c) > before);
    CHECK(loopUnmatched(c) == 0);
    CHECK(loopArea(c) == doctest::Approx(area));
}

TEST_CASE("polyInsertLoop and polyKnife distances are cm on a scaled object")
{
    for (const char* command : {"polyInsertLoop", "polyKnife"})
        for (bool mirror : {false, true})
        {
            CAPTURE(command);
            CAPTURE(mirror);
            const std::string p = loopPlane(4, 1);
            run("setAttr", {{"args", {p + ".scale", json::array({2.0, 1.0, 3.0})}}});
            if (mirror)
                run("setSymmetry", {{"args", {p}}, {"axis", "x"}});
            // 10 cm in the world is 5 object units along x.
            const auto e = loopEdgeFrom(p, {50, 0, -50}, {25, 0, -50});
            if (std::string(command) == "polyKnife")
                run("polyKnife", {{"mesh", p}, {"loopEdge", e.first}, {"distance", 10.0}, {"fromEnd", e.second}});
            else
                loopAtDistance(p, e, 10.0);
            CHECK(loopHasPoint(p, {45, 0, -50}));
            CHECK(loopHasPoint(p, {45, 0, 50}));
            CHECK(loopHasPoint(p, {-45, 0, 50}) == mirror);
        }
}

TEST_CASE("polyOffsetLoop and polyEditEdgeFlow are undoable edits")
{
    run("newScene");
    std::string plane = run("polyPlane", {{"width", 100.0}, {"depth", 100.0}, {"subdivisionsX", 4}, {"subdivisionsZ", 4}})[0];
    run("selectComponents", {{"args", {plane}}, {"edges", {0}}});
    run("selectLoop");
    run("polyOffsetLoop");
    // The border loop has faces on one side only: each of the 12 border faces is cut once.
    CHECK(faces(plane) == 28);
    run("undo");
    CHECK(faces(plane) == 16);

    int centre = -1;
    const json before = run("meshData", {{"args", {plane}}, {"base", true}});
    for (size_t i = 0; i < before["points"].size(); ++i)
        if (std::abs(before["points"][i][0].get<double>()) < 1e-6 && std::abs(before["points"][i][2].get<double>()) < 1e-6)
            centre = int(i);
    REQUIRE(centre >= 0);
    run("selectComponents", {{"args", {plane}}, {"vertices", {centre}}});
    run("moveComponents", {{"by", {0.0, 10.0, 0.0}}});
    run("polyEditEdgeFlow", {{"adjustEdgeFlow", 0.0}});
    const json after = run("meshData", {{"args", {plane}}, {"base", true}});
    CHECK(after["points"][size_t(centre)][1].get<double>() == doctest::Approx(0.0));
    run("undo");
    const json undone = run("meshData", {{"args", {plane}}, {"base", true}});
    CHECK(undone["points"][size_t(centre)][1].get<double>() == doctest::Approx(10.0));
}

TEST_CASE("polyDuplicateFaces copies faces into the same mesh")
{
    run("newScene");
    std::string cube = run("polyCube", {{"width", 100.0}, {"height", 100.0}, {"depth", 100.0}})[0];
    run("selectComponents", {{"args", {cube}}, {"faces", {0}}});
    run("polyDuplicateFaces");
    CHECK(faces(cube) == 7);
    CHECK(run("componentSelection")[cube]["faces"].size() == 1);
    run("undo");
    CHECK(faces(cube) == 6);
}

TEST_CASE("component edits in object mode take the whole mesh")
{
    run("newScene");
    std::string plane = run("polyPlane", {{"width", 100.0}, {"depth", 100.0}})[0];
    const int before = faces(plane);
    run("select", {{"args", {plane}}});
    run("selectMode", {{"args", {"object"}}});
    run("polyExtrude", {{"thickness", 1.0}});
    // An open plane keeps a back-facing base: the top, four sides and the base.
    CHECK(faces(plane) == before + 5);
    CHECK(run("selectMode") == "face");
    run("undo");
    CHECK(faces(plane) == before);
    CHECK(run("selectMode") == "object");

    std::string cube = run("polyCube", {{"width", 100.0}, {"height", 100.0}, {"depth", 100.0}})[0];
    run("select", {{"args", {cube}}});

    run("polySoftEdge", {{"angle", 0.0}});
    CHECK(hardEdges(cube) == 12);
    CHECK(run("selectMode") == "object");
    run("polySoftEdge", {{"angle", 180.0}});
    CHECK(hardEdges(cube) == 0);
    run("polySoftEdge", {{"angle", 30.0}});
    CHECK(hardEdges(cube) == 12);
}

TEST_CASE("polyMirror flip keeps nothing of the original")
{
    run("newScene");
    std::string cube = run("polyCube", {{"width", 100.0}, {"height", 100.0}, {"depth", 100.0}})[0];
    run("setAttr", {{"args", {cube + ".translate", {20.0, 0.0, 0.0}}}});
    run("polyMirror", {{"args", {cube}}, {"space", "world"}, {"flip", true}});
    CHECK(faces(cube) == 6);
    double least = 1e9, most = -1e9;
    const json data = run("meshData", {{"args", {cube}}});
    for (const json& p : data["points"])
    {
        least = std::min(least, p[0].get<double>());
        most = std::max(most, p[0].get<double>());
    }
    CHECK(least == doctest::Approx(-90.0));
    CHECK(most == doctest::Approx(10.0));
}

TEST_CASE("showLastHidden shows what the last hide hid")
{
    run("newScene");
    std::string a = run("polyCube", {{"width", 100.0}, {"height", 100.0}, {"depth", 100.0}})[0];
    std::string b = run("polyCube", {{"width", 100.0}, {"height", 100.0}, {"depth", 100.0}})[0];
    run("hide", {{"args", {a}}});
    run("hide", {{"args", {b}}});
    json shown = run("showLastHidden");
    REQUIRE(shown.size() == 1);
    CHECK(run("getAttr", {{"args", {b + ".visibility"}}}) == true);
    CHECK(run("getAttr", {{"args", {a + ".visibility"}}}) == false);
}

TEST_CASE("isolation sets take in objects made from isolated ones")
{
    using scene::isolation::Set;
    Set set;
    CHECK_FALSE(scene::isolation::inheritInto(set, {7}, {1}));
    set.nodes = {1, 2};
    CHECK_FALSE(scene::isolation::inheritInto(set, {7}, {3}));
    CHECK(scene::isolation::inheritInto(set, {7, 8}, {3, 2}));
    CHECK(set.nodes.contains(7));
    CHECK(set.nodes.contains(8));
}

TEST_CASE("merging exactly two vertices ignores the distance and meets at their centre")
{
    run("newScene");
    std::string plane = run("polyPlane", {{"width", 100.0}, {"depth", 100.0}, {"subdivisionsX", 1}, {"subdivisionsZ", 1}})[0];
    scene::Graph& g = scene::Graph::current();
    auto mesh = [&]() -> const geo::Mesh& {
        g.evaluate();
        return *g.find(plane)->as<scene::MeshPtr>(scene::MeshNode::kOutMesh);
    };
    const glm::dvec3 mid = (mesh().position(0) + mesh().position(1)) * 0.5;
    run("selectComponents", {{"args", {plane}}, {"vertices", {0, 1}}});
    run("polyMerge");
    CHECK(run("meshInfo", {{"args", {plane}}})["points"].get<int>() == 3);
    bool atMid = false;
    for (geo::Index p = 0; p < mesh().pointCapacity(); ++p)
        atMid |= mesh().pointValid(p) && glm::distance(mesh().position(p), mid) < 1e-4;
    CHECK(atMid);
    run("undo");
    run("selectComponents", {{"args", {plane}}, {"vertices", {0, 1, 2}}});
    run("polyMerge");
    CHECK(run("meshInfo", {{"args", {plane}}})["points"].get<int>() == 4);
}

TEST_CASE("symmetric selection picks the mirror images")
{
    run("newScene");
    std::string plane = run("polyPlane", {{"width", 100.0}, {"depth", 100.0}, {"subdivisionsX", 4}, {"subdivisionsZ", 1}})[0];
    auto selectedFaces = [&] {
        const json sel = run("componentSelection");
        return sel.empty() ? size_t(0) : sel.begin()->value("faces", json::array()).size();
    };
    run("selectComponents", {{"args", {plane}}, {"faces", {0}}, {"symmetric", true}});
    CHECK(selectedFaces() == 1);
    run("setSymmetry", {{"args", {plane}}, {"axis", "x"}});
    run("selectComponents", {{"args", {plane}}, {"faces", {0}}, {"symmetric", true}});
    CHECK(selectedFaces() == 2);
    run("selectComponents", {{"args", {plane}}, {"faces", {1}}});
    run("symmetrizeSelection");
    CHECK(selectedFaces() == 2);
    run("polySplitRings", {{"count", 1}});
    CHECK(run("symmetryCheck", {{"args", {plane}}})[plane]["unmatched"].get<int>() == 0);
}

TEST_CASE("polySplitRings in object mode splits the whole mesh")
{
    run("newScene");
    std::string plane = run("polyPlane", {{"width", 400.0}, {"depth", 100.0}, {"subdivisionsX", 4}, {"subdivisionsZ", 1}})[0];
    run("select", {{"args", {plane}}});
    run("selectMode", {{"args", {"object"}}});
    auto points = [&] { return run("meshInfo", {{"args", {plane}}})["points"].get<int>(); };
    // Along the strip: one loop down its length. Across: one per column.
    run("polySplitRings");
    CHECK(faces(plane) == 8);
    CHECK(points() == 15);
    run("undo");
    run("select", {{"args", {plane}}});
    run("selectMode", {{"args", {"object"}}});
    run("polySplitRings", {{"direction", "across"}});
    CHECK(points() == 18);
}

TEST_CASE("polySplitRings on edges: along beside them, across through their ring")
{
    run("newScene");
    std::string plane = run("polyPlane", {{"width", 400.0}, {"depth", 100.0}, {"subdivisionsX", 4}, {"subdivisionsZ", 1}})[0];
    run("selectMode", {{"args", {"edge"}}});
    run("selectComponents", {{"args", {plane}}, {"edges", {0}}});
    run("polySplitRings");
    CHECK(faces(plane) == 8);
    run("undo");
    run("selectMode", {{"args", {"edge"}}});
    run("selectComponents", {{"args", {plane}}, {"edges", {0}}});
    run("polySplitRings", {{"direction", "across"}});
    CHECK(faces(plane) == 5);
}

TEST_CASE("splitRings modifier splits live, on the selection or the whole mesh")
{
    run("newScene");
    std::string plane = run("polyPlane", {{"width", 400.0}, {"depth", 100.0}, {"subdivisionsX", 4}, {"subdivisionsZ", 1}})[0];
    run("select", {{"args", {plane}}});
    run("selectMode", {{"args", {"object"}}});
    std::string whole = run("addModifier", {{"args", {plane}}, {"kind", "splitRings"}}).get<std::string>();
    CHECK(faces(plane) == 8);
    run("setAttr", {{"args", {whole + ".count", 3}}});
    CHECK(faces(plane) == 16);
    run("undo");
    run("undo");

    run("selectComponents", {{"args", {plane}}, {"edges", {0}}});
    run("addModifier", {{"args", {plane}}, {"kind", "splitRings"}});
    CHECK(faces(plane) == 8);
}

TEST_CASE("splitRings modifier selection can be edited, applied and cancelled")
{
    run("newScene");
    std::string plane = run("polyPlane", {{"width", 400.0}, {"depth", 100.0}, {"subdivisionsX", 4}, {"subdivisionsZ", 1}})[0];
    run("select", {{"args", {plane}}});
    run("selectMode", {{"args", {"object"}}});
    std::string mod = run("addModifier", {{"args", {plane}}, {"kind", "splitRings"}}).get<std::string>();
    CHECK(faces(plane) == 8);

    run("splitRingsEditSelection", {{"args", {mod}}});
    CHECK(faces(plane) == 4);
    CHECK(run("selectMode") == "face");
    CHECK(run("componentSelection")[plane]["faces"].size() == 4);
    run("selectComponents", {{"args", {plane}}, {"edges", {0}}});
    run("splitRingsApplySelection", {{"args", {plane}}});
    CHECK(faces(plane) == 8);
    CHECK(run("selectMode") == "object");

    run("splitRingsEditSelection", {{"args", {plane}}});
    CHECK(run("componentSelection")[plane]["edges"] == json::array({0}));
    run("selectComponents", {{"args", {plane}}, {"edges", {1, 2}}});
    run("splitRingsCancelSelection", {{"args", {plane}}});
    CHECK(faces(plane) == 8);

    run("splitRingsEditSelection", {{"args", {plane}}});
    run("selectMode", {{"args", {"object"}}});
    CHECK_THROWS(run("splitRingsApplySelection", {{"args", {plane}}}));
    run("splitRingsCancelSelection", {{"args", {plane}}});
    CHECK(faces(plane) == 8);
}

TEST_CASE("component mode on a mesh leaves the meshes parented under it alone")
{
    run("newScene");
    const std::string parent = run("polyCube")[0];
    const std::string child = run("polyCube")[0];
    const std::string group = run("group", {{"args", {parent}}});
    scene::Graph& g = scene::Graph::current();
    const scene::NodeId parentId = g.find(parent)->id(), childId = g.find(child)->id();
    run("parent", {{"args", {child, g.path(parentId)}}});

    run("select", {{"args", {g.path(parentId)}}});
    run("selectMode", {{"args", {"face"}}});
    CHECK(scene::components::hilitedMeshes() == std::vector<scene::NodeId>{parentId});
    run("selectAllComponents");
    CHECK(scene::components::selected(parentId, scene::ComponentMode::Face).size() == 6);
    CHECK(scene::components::selected(childId, scene::ComponentMode::Face).empty());

    run("selectMode", {{"args", {"object"}}});
    run("select", {{"args", {group}}});
    CHECK(scene::components::hilitedMeshes().size() == 2);
}

TEST_CASE("a selected group stands for the meshes under it")
{
    run("newScene");
    const std::string a = run("polyCube")[0], b = run("polyCube")[0], outside = run("polyCube")[0];
    const std::string inner = run("group", {{"args", {b}}});
    const std::string outer = run("group", {{"args", {a, inner}}});
    auto path = [](const std::string& name) { return scene::Graph::current().find(name)->path(); };
    run("selectMode", {{"args", {"object"}}});
    run("select", {{"args", {outer}}});

    SUBCASE("hard edges")
    {
        run("polySoftEdge", {{"angle", 180.0}});
        CHECK(hardEdges(a) == 0);
        CHECK(hardEdges(b) == 0);
        const size_t untouched = hardEdges(outside);
        run("polySoftEdge", {{"angle", 0.0}});
        CHECK(hardEdges(a) == 12);
        CHECK(hardEdges(b) == 12);
        CHECK(hardEdges(outside) == untouched);
        run("undo");
        CHECK(hardEdges(b) == 0);
    }
    SUBCASE("triangulate")
    {
        run("polyTriangulate");
        CHECK(faces(a) == 12);
        CHECK(faces(b) == 12);
        CHECK(faces(outside) == 6);
    }
    SUBCASE("modifiers and deformers")
    {
        CHECK(run("autoBevel").size() == 2);
        CHECK(run("applyAllModifiers").is_null());
        CHECK(run("deltaMush").size() == 2);
    }
    SUBCASE("a mesh picked along with its group counts once")
    {
        run("select", {{"args", {a, outer}}});
        CHECK(scene::selectedMeshes(scene::Graph::current()).size() == 2);
        CHECK(scene::withGroupMeshes({path(a), path(outer)}) == std::vector<std::string>{path(a), path(b)});
    }
    SUBCASE("instances under a group are edited once")
    {
        run("select", {{"args", {a}}});
        run("instance");
        run("select", {{"args", {outer}}});
        const size_t before = faces(a);
        CHECK(run("autoBevel").size() == 2);
        CHECK(faces(a) > before);
    }
}
