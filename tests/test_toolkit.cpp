#include <doctest/doctest.h>

#include "TestUtil.h"

#include "ops/Command.h"
#include "ops/Undo.h"
#include "geo/Mesh.h"
#include "geo/Ops.h"
#include "scene/Graph.h"
#include "scene/LastOp.h"
#include "scene/MeshNodes.h"

#include <algorithm>
#include <functional>

using namespace lila;
using json = nlohmann::json;
using namespace testutil;

TEST_CASE("connectPoints splits faces between non-neighbouring points")
{
    geo::Mesh m;
    for (int i = 0; i < 4; ++i)
        m.addPoint({double(i % 2 == 0 ? 0 : 1), 0.0, double(i < 2 ? 0 : 1)});
    m.addFace({0, 1, 3, 2});
    CHECK(geo::connectPoints(m, std::vector<geo::Index>{0, 1}).empty());
    CHECK(geo::connectPoints(m, std::vector<geo::Index>{0, 3}).size() == 1);
    CHECK(m.numFaces() == 2);
}

TEST_CASE("polyMirror directions and world space")
{
    namespace lo = scene::lastOp;
    auto xRange = [](const std::string& m) {
        json pts = run("meshData", {{"args", {m}}})["points"];
        double least = 1e9, most = -1e9;
        for (const json& p : pts)
        {
            least = std::min(least, p[0].get<double>());
            most = std::max(most, p[0].get<double>());
        }
        return std::pair{least, most};
    };
    run("newScene");
    std::string cube = run("polyCube", {{"width", 100.0}, {"height", 100.0}, {"depth", 100.0}})[0];
    run("polyMirror", {{"args", {cube}}});
    CHECK(faces(cube) == 10);
    run("undo");
    CHECK(faces(cube) == 6);
    run("polyMirror", {{"args", {cube}}, {"direction", "both"}});
    CHECK(faces(cube) == 12);
    run("undo");
    CHECK_THROWS_AS(run("polyMirror", {{"args", {cube}}, {"direction", "up"}}), CommandError);
    CHECK_THROWS_AS(run("polyMirror", {{"args", {cube}}, {"space", "parent"}}), CommandError);

    run("setAttr", {{"args", {cube + ".translate", {20.0, 0.0, 0.0}}}});
    run("polyMirror", {{"args", {cube}}, {"space", "world"}, {"direction", "negative"}});
    auto [xMin, xMax] = xRange(cube);
    CHECK(xMin == doctest::Approx(-50.0));
    CHECK(xMax == doctest::Approx(10.0));
    run("undo");

    run("select", {{"args", {cube}}});
    runUi("polyMirror", {{"axis", "z"}});
    CHECK(faces(cube) == 10);
    lo::rerun({{"direction", "both"}});
    CHECK(faces(cube) == 12);
    lo::rerun({{"direction", "positive"}});
    lo::makeNonDestructive();
    json stack = run("modifiers", {{"args", {cube}}});
    REQUIRE(stack.size() == 1);
    CHECK(run("getAttr", {{"args", {stack[0].get<std::string>() + ".axis"}}}) == 2);
    CHECK(run("getAttr", {{"args", {stack[0].get<std::string>() + ".direction"}}}) == 0);
    CHECK(faces(cube) == 10);
    run("setAttr", {{"args", {stack[0].get<std::string>() + ".direction", 2}}});
    CHECK(faces(cube) == 12);
}

TEST_CASE("polyMirror object space mirrors through the pivot, boundingBox through the bounds centre")
{
    namespace lo = scene::lastOp;
    auto xRange = [](const std::string& m, bool base = true) {
        json pts = run("meshData", {{"args", {m}}, {"base", base}})["points"];
        double least = 1e9, most = -1e9;
        for (const json& p : pts)
        {
            least = std::min(least, p[0].get<double>());
            most = std::max(most, p[0].get<double>());
        }
        return std::pair{least, most};
    };
    run("newScene");
    // Frozen at x 200 with the pivot moved onto the mesh's -x face: the object origin is far from both.
    std::string cube = run("polyCube", {{"width", 100.0}, {"height", 100.0}, {"depth", 100.0}})[0];
    run("setAttr", {{"args", {cube + ".translate", {200.0, 0.0, 0.0}}}});
    run("freezeTransforms", {{"args", {cube}}});
    run("setAttr", {{"args", {cube + ".rotatePivot", {150.0, 0.0, 0.0}}}});
    run("setAttr", {{"args", {cube + ".scalePivot", {150.0, 0.0, 0.0}}}});

    run("polyMirror", {{"args", {cube}}});
    auto [pMin, pMax] = xRange(cube);
    CHECK(pMin == doctest::Approx(50.0));
    CHECK(pMax == doctest::Approx(250.0));
    run("undo");

    run("polyMirror", {{"args", {cube}}, {"space", "boundingBox"}, {"direction", "both"}});
    auto [bMin, bMax] = xRange(cube);
    CHECK(bMin == doctest::Approx(150.0));
    CHECK(bMax == doctest::Approx(250.0));
    CHECK(faces(cube) == 12);
    run("undo");

    run("polyMirror", {{"args", {cube}}, {"flip", true}});
    auto [fMin, fMax] = xRange(cube);
    CHECK(fMin == doctest::Approx(50.0));
    CHECK(fMax == doctest::Approx(150.0));
    run("undo");

    run("select", {{"args", {cube}}});
    runUi("polyMirror", {{"axis", "x"}});
    lo::makeNonDestructive();
    json stack = run("modifiers", {{"args", {cube}}});
    REQUIRE(stack.size() == 1);
    CHECK(run("getAttr", {{"args", {stack[0].get<std::string>() + ".offset"}}}).get<double>() == doctest::Approx(150.0));
    auto [mMin, mMax] = xRange(cube, false);
    CHECK(mMin == doctest::Approx(50.0));
    CHECK(mMax == doctest::Approx(250.0));
    run("undo");

    runUi("polyMirror", {{"axis", "x"}, {"space", "world"}});
    CHECK_THROWS_AS(lo::makeNonDestructive(), CommandError);
}

TEST_CASE("polyMirror adjusts through every direction and space, undoing and redoing on a transformed mesh")
{
    namespace lo = scene::lastOp;
    auto points = [](const std::string& m) { return run("meshData", {{"args", {m}}, {"base", true}}); };
    run("newScene");
    std::string cube = run("polyCube", {{"width", 100.0}, {"height", 100.0}, {"depth", 100.0}, {"subdivisionsX", 3}})[0];
    run("setAttr", {{"args", {cube + ".translate", {30.0, 10.0, -5.0}}}});
    run("setAttr", {{"args", {cube + ".rotate", {0.0, 35.0, 20.0}}}});
    run("setAttr", {{"args", {cube + ".scale", {1.0, 2.0, 0.5}}}});
    run("select", {{"args", {cube}}});
    const json original = points(cube);
    runUi("polyMirror", {{"axis", "x"}});
    REQUIRE(lo::live());
    std::vector<json> results = {points(cube)};
    for (const char* space : {"object", "boundingBox", "world"})
        for (const char* direction : {"positive", "negative", "both"})
            for (bool weld : {true, false})
                for (const char* axis : {"x", "y", "z"})
                {
                    CAPTURE(space);
                    CAPTURE(direction);
                    CAPTURE(axis);
                    lo::rerun({{"axis", axis}, {"direction", direction}, {"space", space}, {"weld", weld}});
                    CHECK(faces(cube) > 0);
                    results.push_back(points(cube));
                }
    // Undo walks back through every setting to the original, redo forward again, twice over.
    for (int pass = 0; pass < 2; ++pass)
    {
        for (size_t k = results.size(); k-- > 0;)
        {
            CHECK(points(cube) == results[k]);
            run("undo");
        }
        CHECK(points(cube) == original);
        for (size_t k = 0; k < results.size(); ++k)
        {
            run("redo");
            CHECK(points(cube) == results[k]);
        }
    }
}

TEST_CASE("extract, connect and selection helpers")
{
    run("newScene");
    std::string cube = run("polyCube", {{"width", 100.0}, {"height", 100.0}, {"depth", 100.0}})[0];
    run("selectComponents", {{"args", {cube}}, {"faces", {0, 1}}});
    json made = run("polyExtract");
    REQUIRE(made.size() == 1);
    std::string piece = made[0];
    CHECK(faces(cube) == 4);
    CHECK(faces(piece) == 2);
    run("undo");
    CHECK(faces(cube) == 6);
    CHECK_FALSE(run("objExists", {{"args", {piece}}}).get<bool>());

    run("selectComponents", {{"args", {cube}}, {"edges", {json::array({0, 11})}}});
    run("polyConnect");
    CHECK(faces(cube) > 6);

    run("newScene");
    std::string plane = run("polyPlane", {{"width", 100.0}, {"depth", 100.0}, {"subdivisionsX", 4}, {"subdivisionsZ", 4}})[0];
    run("selectComponents", {{"args", {plane}}, {"faces", {json::array({0, 15})}}});
    run("shrinkSelection");
    CHECK(selectedCount(plane, "faces") == 4);
    std::string other = run("polyPlane", {{"width", 100.0}, {"depth", 100.0}})[0];
    run("selectComponents", {{"args", {plane}}, {"faces", {0}}});
    run("selectComponents", {{"args", {other}}, {"faces", {0}}, {"add", true}});
    run("shrinkSelection");
    CHECK(selectedCount(plane, "faces") == 0);
    CHECK(selectedCount(other, "faces") == 0);
    run("undo");
    CHECK(selectedCount(plane, "faces") == 1);
    CHECK(selectedCount(other, "faces") == 1);
    run("selectComponents", {{"args", {plane}}, {"faces", {json::array({0, 15})}}});
    run("selectBorder");
    CHECK(run("selectMode") == "edge");
    CHECK(selectedCount(plane, "edges") == 16);

    run("newScene");
    cube = run("polyCube", {{"width", 100.0}, {"height", 100.0}, {"depth", 100.0}})[0];
    run("selectComponents", {{"args", {cube}}, {"faces", {0}}});
    run("selectByAngle", {{"angle", 30}});
    CHECK(selectedCount(cube, "faces") == 1);
    run("selectByAngle", {{"angle", 100}});
    CHECK(selectedCount(cube, "faces") == 6);
}

TEST_CASE("execute listeners see top-level commands only")
{
    run("newScene");
    int before = 0, after = 0;
    int id = ops::addExecuteListener([&](const ExecuteEvent& e) { (e.done ? after : before)++; });
    run("polyCube", {{"width", 100.0}, {"height", 100.0}, {"depth", 100.0}});
    CHECK(before == 1);
    CHECK(after == 1);
    run("select", {{"clear", true}});
    CHECK_THROWS_AS(run("polyExtrude"), CommandError);
    CHECK(after == 3);
    ops::removeExecuteListener(id);
    uint64_t serial = UndoStack::get().serial();
    run("polyCube", {{"width", 100.0}, {"height", 100.0}, {"depth", 100.0}});
    CHECK(UndoStack::get().serial() != serial);
}

TEST_CASE("adjusting the last operation re-runs it as one undo step")
{
    namespace lo = scene::lastOp;
    lo::install();
    run("newScene");
    std::string cube = run("polyCube", {{"width", 100.0}, {"height", 100.0}, {"depth", 100.0}})[0];
    run("selectComponents", {{"args", {cube}}, {"faces", {0}}});
    runUi("selectByAngle", {{"angle", 100}});
    REQUIRE(lo::current());
    CHECK(lo::current()->command == "selectByAngle");
    CHECK(lo::live());
    CHECK(selectedCount(cube, "faces") == 6);
    lo::rerun({{"angle", 30}});
    CHECK(selectedCount(cube, "faces") == 1);
    CHECK(lo::live());
    lo::rerun({{"angle", 100}});
    CHECK(selectedCount(cube, "faces") == 6);
    // Each adjustment undoes on its own, then the op itself.
    run("undo");
    CHECK(selectedCount(cube, "faces") == 1);
    CHECK(lo::live());
    run("undo");
    CHECK(selectedCount(cube, "faces") == 6);
    CHECK(lo::live());
    run("undo");
    CHECK(selectedCount(cube, "faces") == 1);
    CHECK_FALSE(lo::live());

    run("selectComponents", {{"args", {cube}}, {"edges", {0}}});
    runUi("polyBevel", {{"offset", 1}});
    int one = faces(cube);
    lo::rerun({{"segments", 3}});
    int three = faces(cube);
    CHECK(three > one);
    lo::rerun({{"segments", 1}});
    CHECK(faces(cube) == one);
    run("undo");
    CHECK(faces(cube) == three);
    run("undo");
    CHECK(faces(cube) == one);
    run("undo");
    CHECK(faces(cube) == 6);

    run("newScene");
    cube = run("polyCube", {{"width", 100.0}, {"height", 100.0}, {"depth", 100.0}})[0];
    run("select", {{"args", {cube}}});
    runUi("polyMirror", {{"axis", "x"}});
    int mirrored = faces(cube);
    CHECK_THROWS_AS(lo::rerun({{"axis", "q"}}), CommandError);
    CHECK(faces(cube) == mirrored);
    CHECK(lo::live());

    run("newScene");
    cube = run("polyCube", {{"width", 100.0}, {"height", 100.0}, {"depth", 100.0}})[0];
    run("select", {{"args", {cube}}});
    runUi("polySubdivide");
    CHECK(faces(cube) == 24);
    CHECK(lo::modifierEquivalent("polySubdivide") == "subdivision");
    lo::makeNonDestructive();
    CHECK(run("modifiers", {{"args", {cube}}}).size() == 1);
    CHECK(faces(cube) == 24);
    run("undo");
    CHECK(run("modifiers", {{"args", {cube}}}).empty());
    CHECK(faces(cube) == 6);

    // Turning Smooth off in the popup keeps the box, and carries over to the modifier.
    run("select", {{"args", {cube}}});
    runUi("polySubdivide");
    const auto corners = [&] {
        const geo::Mesh m = meshOf(cube);
        int n = 0;
        for (geo::Index p = 0; p < m.pointCapacity(); ++p)
            n += m.pointValid(p) && glm::length(glm::abs(m.position(p)) - glm::dvec3(50.0)) < 1e-9;
        return n;
    };
    CHECK(corners() == 0);
    lo::rerun({{"smoothMesh", false}});
    CHECK(faces(cube) == 24);
    CHECK(corners() == 8);
    lo::makeNonDestructive();
    CHECK(run("modifiers", {{"args", {cube}}}).size() == 1);
    CHECK(faces(cube) == 24);
    CHECK(corners() == 8);

    // Subdividing only some faces has no modifier, and adjusting it keeps to those faces.
    run("newScene");
    cube = run("polyCube", {{"width", 100.0}, {"height", 100.0}, {"depth", 100.0}})[0];
    run("selectComponents", {{"args", {cube}}, {"faces", {0}}});
    runUi("polySubdivide");
    CHECK(faces(cube) == 9);
    CHECK(lo::modifierEquivalent(*lo::current()).empty());
    CHECK_THROWS_AS(lo::makeNonDestructive(), CommandError);
    lo::rerun({{"levels", 2}, {"smooth", true}});
    CHECK(faces(cube) == 21);
}

TEST_CASE("adjust-last-op edits are undo steps of their own")
{
    namespace lo = scene::lastOp;
    lo::install();
    UndoStack& undo = UndoStack::get();
    run("newScene");
    std::string cube = run("polyCube", {{"width", 100.0}, {"height", 100.0}, {"depth", 100.0}})[0];
    run("selectComponents", {{"args", {cube}}, {"faces", {0}}});
    auto points = [&] { return run("meshData", {{"args", {cube}}})["points"]; };
    auto thickness = [] { return lo::current()->call["thickness"].get<double>(); };

    runUi("polyInset", {{"thickness", 5}});
    json p5 = points();
    lo::rerun({{"thickness", 10}});
    CHECK(undo.undoLabel() == "Adjust Inset: thickness");
    json p10 = points();
    lo::rerun({{"thickness", 15}});
    json p15 = points();
    CHECK(p5 != p10);
    CHECK(p10 != p15);
    // The same value again is no step at all.
    size_t steps = undo.undoCount();
    CHECK(lo::rerun({{"thickness", 15}}).is_null());
    CHECK(undo.undoCount() == steps);

    run("undo");
    CHECK(points() == p10);
    CHECK(thickness() == 10);
    CHECK(lo::live());
    run("undo");
    CHECK(points() == p5);
    CHECK(thickness() == 5);
    CHECK(lo::live());
    run("redo");
    CHECK(points() == p10);
    CHECK(thickness() == 10);
    run("redo");
    CHECK(points() == p15);
    CHECK(thickness() == 15);

    run("undo");
    run("undo");
    run("undo");
    CHECK(faces(cube) == 6);
    CHECK_FALSE(lo::live());
    run("redo");
    CHECK(points() == p5);
    CHECK(lo::live());
    CHECK(thickness() == 5);

    // A new edit after undoing drops the redo steps.
    lo::rerun({{"thickness", 20}});
    json p20 = points();
    CHECK_FALSE(undo.canRedo());
    run("undo");
    CHECK(points() == p5);
    run("redo");
    CHECK(points() == p20);
    CHECK(thickness() == 20);

    // A drag is one step, and a cancelled drag leaves none.
    steps = undo.undoCount();
    for (double t : {21.0, 22.0, 23.0})
        lo::rerun({{"thickness", t}}, CallSource::Script, true);
    lo::endDrag();
    CHECK(undo.undoCount() == steps + 1);
    CHECK(thickness() == 23);
    run("undo");
    CHECK(points() == p20);
    for (double t : {30.0, 31.0})
        lo::rerun({{"thickness", t}}, CallSource::Script, true);
    lo::endDrag(false);
    CHECK(undo.undoCount() == steps);
    CHECK(points() == p20);
    CHECK(thickness() == 20);
    CHECK(lo::live());

    // Jumping through the history lands on the op's settings too.
    run("undoJump", {{"position", int(steps) - 1}});
    CHECK(points() == p5);
    CHECK(thickness() == 5);
    CHECK(lo::live());
    run("undoJump", {{"position", int(steps)}});
    CHECK(points() == p20);
    CHECK(thickness() == 20);

    // Back through every setting to before the op.
    lo::rerun({{"thickness", 8}});
    run("undo");
    CHECK(thickness() == 20);
    run("undo");
    run("undo");
    CHECK(faces(cube) == 6);
}

namespace
{
size_t pointTotal(const std::string& mesh) { return run("meshData", {{"args", {mesh}}})["points"].size(); }

/** Edges of the mesh whose both ends pass. */
json edgesWhere(const std::string& mesh, const std::function<bool(const glm::dvec3&)>& on)
{
    scene::Graph::current().evaluate();
    const scene::MeshPtr m = scene::Graph::current().find(mesh)->as<scene::MeshPtr>(scene::MeshNode::kOutMesh);
    json out = json::array();
    for (geo::Index e = 0; e < m->edgeCapacity(); ++e)
        if (m->edgeValid(e))
            if (on(m->position(m->edgePoint(e, 0))) && on(m->position(m->edgePoint(e, 1))))
                out.push_back(e);
    return out;
}

std::string splitGrid()
{
    run("newScene");
    return run("polyPlane", {{"width", 100.0}, {"depth", 100.0}, {"subdivisionsX", 4}, {"subdivisionsZ", 4}})[0];
}
const auto kCentre = [](const glm::dvec3& p) { return std::abs(p.x) < 1e-6; };
} // namespace

TEST_CASE("separate cuts along the selected components")
{
    std::string plane = splitGrid();
    const json line = edgesWhere(plane, kCentre);
    REQUIRE(line.size() == 4);
    run("selectComponents", {{"args", {plane}}, {"edges", line}});
    json made = run("polySeparate");
    REQUIRE(made.size() == 2);
    CHECK(faces(made[0]) == 8);
    CHECK(faces(made[1]) == 8);
    CHECK_FALSE(run("objExists", {{"args", {plane}}}).get<bool>());
    CHECK(run("selectMode") == "object");
    run("undo");
    CHECK(faces(plane) == 16);

    run("selectComponents", {{"args", {plane}}, {"edges", line}});
    run("convertSelection", {{"args", {"vertex"}}});
    CHECK(run("polySeparate").size() == 2);
    run("undo");

    // A cut that stops short leaves the mesh alone.
    run("selectComponents", {{"args", {plane}}, {"edges", json::array({line[0], line[1]})}});
    CHECK_THROWS(run("polySeparate"));
    CHECK(faces(plane) == 16);

    // Two patches that don't touch; the rest stays in the original.
    run("selectComponents", {{"args", {plane}}, {"faces", {0, 15}}});
    made = run("polySeparate");
    REQUIRE(made.size() == 2);
    CHECK(faces(made[0]) == 1);
    CHECK(faces(plane) == 14);
    run("undo");

    // Naming the object, or turning components off, ignores the selection.
    run("selectComponents", {{"args", {plane}}, {"edges", line}});
    CHECK(run("polySeparate", {{"args", {plane}}}).empty());
    CHECK(faces(plane) == 16);
}

TEST_CASE("separate leaves loose parts the cut doesn't reach in the original")
{
    run("newScene");
    const std::string a = run("polyPlane", {{"width", 100.0}, {"depth", 100.0}, {"subdivisionsX", 2}, {"subdivisionsZ", 2}})[0];
    const std::string b = run("polyCube", {{"position", {500, 0, 0}}})[0];
    const std::string both = run("polyCombine", {{"args", {a, b}}, {"name", "Both"}});
    run("selectComponents", {{"args", {both}}, {"edges", edgesWhere(both, kCentre)}});
    const json made = run("polySeparate");
    REQUIRE(made.size() == 2);
    CHECK(faces(made[0]) == 2);
    CHECK(faces(both) == 6);
}

TEST_CASE("separate a torus along two loops")
{
    run("newScene");
    const std::string torus = run("polyTorus")[0];
    const int before = faces(torus);
    const json loops = edgesWhere(torus, kCentre);
    run("selectComponents", {{"args", {torus}}, {"edges", loops}});
    const json made = run("polySeparate");
    REQUIRE(made.size() == 2);
    CHECK(faces(made[0]) + faces(made[1]) == before);
}

TEST_CASE("separate under a modifier that changes the faces cuts the mesh below it")
{
    const std::string plane = splitGrid();
    const json line = edgesWhere(plane, kCentre);
    run("addModifier", {{"args", {plane}}, {"kind", "subdivision"}});
    run("selectComponents", {{"args", {plane}}, {"edges", line}});
    const json made = run("polySeparate");
    REQUIRE(made.size() == 2);
    CHECK(faces(made[0]) == 8);
    CHECK(faces(made[1]) == 8);
}

TEST_CASE("separate keeps the shape a deformer gives the mesh")
{
    const std::string plane = splitGrid();
    const json line = edgesWhere(plane, kCentre);
    run("nonlinear", {{"args", {plane}}, {"type", "bend"}, {"axis", "x"}, {"params", {{"angle", 90.0}}}});
    const double bent = run("meshInfo", {{"args", {plane}}})["boundsMax"][0];
    REQUIRE(bent < 49.0);
    run("selectComponents", {{"args", {plane}}, {"edges", line}});
    const json made = run("polySeparate");
    REQUIRE(made.size() == 2);
    const double a = run("meshInfo", {{"args", {made[0]}}})["boundsMax"][0], b = run("meshInfo", {{"args", {made[1]}}})["boundsMax"][0];
    CHECK(std::max(a, b) == doctest::Approx(bent));
}

TEST_CASE("split edges opens the mesh and keeps one object")
{
    const std::string plane = splitGrid();
    const json line = edgesWhere(plane, kCentre);
    run("selectComponents", {{"args", {plane}}, {"edges", line}});
    run("polySplitEdges");
    CHECK(faces(plane) == 16);
    CHECK(pointTotal(plane) == 30);
    CHECK(selectedCount(plane, "edges") == 8);
    run("undo");
    CHECK(pointTotal(plane) == 25);

    // One edge from the border opens at the border only.
    run("selectComponents", {{"args", {plane}}, {"edges", json::array({line[0]})}});
    run("polySplitEdges");
    CHECK(pointTotal(plane) == 26);
    run("undo");

    // A lone inner edge has nowhere to open.
    const json inner = edgesWhere(plane, [](const glm::dvec3& p) { return kCentre(p) && p.z > -1.0 && p.z < 26.0; });
    REQUIRE(inner.size() == 1);
    run("selectComponents", {{"args", {plane}}, {"edges", inner}});
    CHECK_THROWS(run("polySplitEdges"));
    CHECK(pointTotal(plane) == 25);

    // The centre vertex alone comes apart into its four faces.
    run("selectComponents", {{"args", {plane}}, {"vertices", {12}}});
    run("polySplitEdges");
    CHECK(pointTotal(plane) == 28);
    run("undo");

    run("selectComponents", {{"args", {plane}}, {"faces", {0}}});
    run("polySplitEdges");
    CHECK(pointTotal(plane) == 28);
    CHECK(faces(plane) == 16);
}

TEST_CASE("split edges on the symmetry plane pairs the two sides")
{
    const std::string plane = splitGrid();
    run("setSymmetry", {{"args", {plane}}, {"axis", "x"}});
    run("selectComponents", {{"args", {plane}}, {"edges", edgesWhere(plane, kCentre)}});
    run("polySplitEdges");
    REQUIRE(pointTotal(plane) == 30);
    auto mesh = [&] {
        scene::Graph::current().evaluate();
        return scene::Graph::current().find(plane)->as<scene::MeshPtr>(scene::MeshNode::kOutMesh);
    };
    // A centre point on the left side of the cut: its faces all lie at negative x.
    int left = -1;
    for (geo::Index f = 0; f < mesh()->faceCapacity() && left < 0; ++f)
    {
        const std::vector<geo::Index> pts = mesh()->facePoints(f);
        if (std::any_of(pts.begin(), pts.end(), [&](geo::Index p) { return mesh()->position(p).x < -1.0; }))
            for (geo::Index p : pts)
                if (kCentre(mesh()->position(p)))
                    left = int(p);
    }
    REQUIRE(left >= 0);
    run("selectComponents", {{"args", {plane}}, {"vertices", {left}}});
    run("moveComponents", {{"by", {-5, 0, 0}}});
    int moved = 0;
    double sum = 0.0;
    for (geo::Index p = 0; p < mesh()->pointCapacity(); ++p)
        if (const double x = mesh()->position(p).x; std::abs(std::abs(x) - 5.0) < 1e-6)
        {
            ++moved;
            sum += x;
        }
    CHECK(moved == 2);
    CHECK(sum == doctest::Approx(0.0));
}
