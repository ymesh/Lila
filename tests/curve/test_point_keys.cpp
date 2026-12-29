#include <doctest/doctest.h>

#include "TestUtil.h"

#include "curve/CurveNodes.h"
#include "curve/PointKeys.h"
#include "ops/Command.h"
#include "ops/Undo.h"
#include "scene/Anim.h"
#include "scene/Components.h"
#include "scene/Graph.h"
#include "scene/MeshNodes.h"

#include <glm/gtc/matrix_transform.hpp>

#include <filesystem>

using namespace lila;
using namespace lila::scene;
using json = nlohmann::json;
using D3 = glm::dvec3;
using namespace curvetest;

namespace
{
json doCmd(const char* cmd, json call = json::object()) { return ops::execute(cmd, call); }

struct Keyed
{
    std::string name;

    explicit Keyed(const char* type = "poly", bool closed = false)
    {
        doCmd("newScene");
        anim::setAutoKey(false);
        name = doCmd("curve", {{"type", type}, {"points", {{0, 0, 0}, {10, 0, 0}, {20, 0, 0}, {30, 0, 0}}}, {"closed", closed}, {"name", "Path"}});
        doCmd("select", {{"args", {name}}});
        components::setMode(ComponentMode::Vertex);
        at(0.0);
    }
    ~Keyed()
    {
        components::setMode(ComponentMode::Object);
        anim::setAutoKey(false);
    }

    Graph& g() const { return Graph::current(); }
    NodeId id() const { return g().find(name)->id(); }
    void at(double t) const { g().setTime(t); }
    const curve::Splines& shape() const { return curve::shapeSplines(g(), id()); }
    D3 point(size_t i) const { return shape().front().points.at(i); }
    void pick(size_t i, curve::PointRole r = curve::PointRole::Point) const
    {
        components::select(id(), ComponentMode::Vertex, {curve::componentId(0, i, r)});
    }
    void move(D3 d) const { transformSelectedComponents("Move", glm::translate(glm::dmat4(1.0), d)); }
    /** Keys point i at 0 s where it is and at 1 s lifted by 10. */
    void lift(size_t i) const
    {
        pick(i);
        at(0.0);
        doCmd("setKeyframe");
        at(1.0);
        move({0, 10, 0});
        doCmd("setKeyframe");
    }
};

void samePlace(const D3& a, const D3& b)
{
    CAPTURE(a.x);
    CAPTURE(a.y);
    CAPTURE(a.z);
    CHECK(glm::distance(a, b) < 1e-6);
}
} // namespace

TEST_CASE("point keys: Set Key keys the selected points and nothing else")
{
    Keyed k;
    k.pick(1);
    CHECK(doCmd("setKeyframe") == 3);
    CHECK(anim::animatedPlugs(k.g(), k.id()).size() == 3);
    k.at(1.0);
    k.move({0, 10, 0});
    samePlace(k.point(1), {10, 10, 0});
    doCmd("setKeyframe");
    k.at(0.0);
    samePlace(k.point(1), {10, 0, 0});
    k.at(0.5);
    CHECK(k.point(1).y > 1.0);
    CHECK(k.point(1).y < 9.0);
    samePlace(k.point(2), {20, 0, 0});
    k.at(1.0);
    samePlace(k.point(1), {10, 10, 0});

    components::setMode(ComponentMode::Object);
    doCmd("setKeyframe");
    CHECK(anim::animatedPlugs(k.g(), k.id()).size() > 3);
}

TEST_CASE("point keys: a move holds until the time changes, or keys with Auto Key")
{
    Keyed k;
    k.lift(1);
    k.at(0.0);
    k.move({0, 0, 5});
    samePlace(k.point(1), {10, 0, 5});
    doCmd("undo");
    samePlace(k.point(1), {10, 0, 0});
    k.move({0, 0, 5});
    k.at(1.0);
    k.at(0.0);
    samePlace(k.point(1), {10, 0, 0});

    anim::setAutoKey(true);
    k.move({0, 0, 5});
    k.at(1.0);
    k.at(0.0);
    samePlace(k.point(1), {10, 0, 5});
    k.pick(2);
    k.move({0, 0, 5});
    CHECK(anim::animatedPlugs(k.g(), k.id()).size() == 3);
}

TEST_CASE("point keys: an unkeyed move and an unkeyed channel stay through sampling other times")
{
    const Keyed k;
    k.lift(1);
    k.at(0.0);
    const std::string tx = k.name + ".tx";
    doCmd("setKeyframe", {{"args", {tx}}});
    k.pick(1);
    k.move({0, 3, 0});
    doCmd("setAttr", {{"args", {tx, 7.0}}});

    const auto held = k.g().heldValues();
    for (double t : {0.5, 1.0})
    {
        k.g().setTime(t, false);
        k.g().evaluate();
    }
    k.g().setTime(0.0, false);
    k.g().holdAgain(held);
    k.g().evaluate();
    CHECK(k.point(1).y == doctest::Approx(3.0));
    CHECK(doCmd("getAttr", {{"args", {tx}}}).get<double>() == doctest::Approx(7.0));
    CHECK(k.g().heldValues() == held);

    k.at(1.0);
    k.at(0.0);
    CHECK(k.point(1).y == doctest::Approx(0.0));
}

TEST_CASE("point keys: undo takes the keys and their plugs away")
{
    Keyed k;
    k.pick(1);
    doCmd("setKeyframe");
    REQUIRE(curve::pointkeys::any(*k.g().node(k.id())));
    doCmd("undo");
    CHECK(!curve::pointkeys::any(*k.g().node(k.id())));
    CHECK(anim::animatedPlugs(k.g(), k.id()).empty());
    samePlace(k.point(1), {10, 0, 0});
    doCmd("redo");
    CHECK(anim::animatedPlugs(k.g(), k.id()).size() == 3);
}

TEST_CASE("point keys: they stay on their point through edits of the curve")
{
    for (const char* type : {"poly", "bezier", "nurbs"})
    {
        CAPTURE(type);
        Keyed k(type);
        k.lift(2);
        k.at(0.0);
        const D3 was = k.point(2);
        doCmd("insertCurvePoint", {{"args", {k.name}}, {"parameter", 0.5}});
        REQUIRE(k.shape().front().size() == 5);
        // A NURBS insert moves the control points around it to keep the shape; the others leave them.
        const D3 rest = k.point(3);
        if (k.shape().front().kind != curve::Kind::Nurbs)
            samePlace(rest, was);
        k.at(1.0);
        CHECK(k.point(3).x == doctest::Approx(rest.x));
        CHECK(k.point(3).y == doctest::Approx(10.0));
        CHECK(k.point(2).y < 9.0);

        doCmd("reverseCurve", {{"args", {k.name}}});
        CHECK(k.point(1).y == doctest::Approx(10.0));
        k.at(0.0);
        samePlace(k.point(1), rest);
    }
}

TEST_CASE("point keys: deleting points")
{
    Keyed k;
    k.lift(2);
    k.pick(0);
    doCmd("deleteCurvePoints");
    REQUIRE(k.shape().front().size() == 3);
    k.at(0.0);
    samePlace(k.point(1), {20, 0, 0});
    k.at(1.0);
    samePlace(k.point(1), {20, 10, 0});

    const size_t nodes = k.g().nodes().size();
    k.pick(1);
    doCmd("deleteCurvePoints");
    CHECK(!curve::pointkeys::any(*k.g().node(k.id())));
    CHECK(k.g().nodes().size() == nodes - 3);
    doCmd("undo");
    k.at(0.0);
    samePlace(k.point(1), {20, 0, 0});
    k.at(1.0);
    samePlace(k.point(1), {20, 10, 0});
}

TEST_CASE("point keys: a cut that rebuilds the curve finds the point again")
{
    Keyed k("bezier");
    k.lift(1);
    doCmd("detachCurve", {{"args", {k.name}}, {"parameter", 2.0}});
    REQUIRE(k.shape().front().size() == 3);
    k.at(0.0);
    samePlace(k.point(1), {10, 0, 0});
    k.at(1.0);
    samePlace(k.point(1), {10, 10, 0});
}

TEST_CASE("point keys: an opened loop moves both ends with their key")
{
    Keyed k("poly", true);
    k.lift(0);
    doCmd("openCurve", {{"args", {k.name}}});
    REQUIRE(k.shape().front().size() == 5);
    k.at(1.0);
    samePlace(k.point(0), {0, 10, 0});
    samePlace(k.point(4), {0, 10, 0});
}

TEST_CASE("point keys: Bezier handles ride their point, and take keys of their own")
{
    Keyed k("bezier");
    k.pick(1);
    doCmd("setCurveHandleType", {{"type", "free"}});
    k.lift(1);
    const auto out = [&] { return k.shape().front().handleR.at(1); };
    k.at(0.0);
    const D3 rest = out();
    k.at(1.0);
    samePlace(out(), rest + D3(0, 10, 0));

    k.pick(1, curve::PointRole::HandleR);
    k.at(0.0);
    CHECK(doCmd("setKeyframe") == 3);
    k.at(1.0);
    samePlace(out(), rest);
    doCmd("reverseCurve", {{"args", {k.name}}});
    samePlace(k.shape().front().handleL.at(2), rest);
}

TEST_CASE("point keys: a NURBS edit point keys the control points it moves")
{
    Keyed k("nurbs");
    k.pick(0, curve::PointRole::Edit);
    CHECK(doCmd("setKeyframe") == 12);
}

TEST_CASE("point keys: a dragged NURBS edit point plays back between its keys")
{
    doCmd("newScene");
    anim::setAutoKey(false);
    const std::string name = doCmd("curve", {{"type", "nurbs"}, {"points", {{-20, 0, 0}, {-7, 0, 5}, {5, 0, -8}, {15, 0, 6}, {25, 0, -3}}}, {"name", "Path"}});
    doCmd("select", {{"args", {name}}});
    components::setMode(ComponentMode::Vertex);
    Graph& g = Graph::current();
    const NodeId id = g.find(name)->id();
    const auto shape = [&] { return curve::shapeSplines(g, id).front(); };
    g.setTime(0.0);
    const std::vector<D3> rest = curve::editPoints(shape());
    const std::vector<D3> points = shape().points;
    components::select(id, ComponentMode::Vertex, {curve::componentId(0, 1, curve::PointRole::Edit)});
    doCmd("setKeyframe");
    g.setTime(1.0);
    transformSelectedComponents("Move", glm::translate(glm::dmat4(1.0), D3(1, 4, 0)));
    doCmd("setKeyframe");

    CHECK(shape().size() == points.size());
    CHECK(glm::distance(curve::editPoints(shape())[1], rest[1] + D3(1, 4, 0)) < 1e-5);
    CHECK(glm::distance(curve::editPoints(shape())[2], rest[2]) < 1e-5);
    g.setTime(0.0);
    REQUIRE(shape().size() == points.size());
    for (size_t i = 0; i < points.size(); ++i)
        CHECK(glm::distance(shape().points[i], points[i]) < 1e-6);
    components::setMode(ComponentMode::Object);
}

TEST_CASE("curve: moving an edit point keeps the control points' count and the other edit points")
{
    curve::Spline open;
    open.kind = curve::Kind::Nurbs;
    open.degree = 3;
    open.points = {{-20, 0, 0}, {-7, 0, 5}, {5, 0, -8}, {15, 0, 6}, {25, 0, -3}, {30, 2, 1}};
    curve::Spline closed = open;
    closed.closed = true;
    curve::Spline line = open;
    line.degree = 1;
    for (curve::Spline s : {open, closed, line})
    {
        const std::vector<D3> before = curve::editPoints(s);
        REQUIRE(before.size() > 2);
        const size_t count = s.size();
        const D3 to = before[1] + D3(2, 5, -1);
        curve::moveEditPoints(s, {{1, to}});
        CHECK(s.size() == count);
        const std::vector<D3> after = curve::editPoints(s);
        REQUIRE(after.size() == before.size());
        for (size_t i = 0; i < after.size(); ++i)
            CHECK(glm::distance(after[i], i == 1 ? to : before[i]) < 1e-5);
    }
    curve::Spline circle = curve::circle({0, 0, 0}, {0, 1, 0}, 10.0);
    const std::vector<double> weights = circle.weights;
    const D3 to = curve::editPoints(circle)[0] + D3(0, 3, 0);
    curve::moveEditPoints(circle, {{0, to}});
    CHECK(circle.weights == weights);
    CHECK(glm::distance(curve::editPoints(circle)[0], to) < 1e-5);
}

TEST_CASE("point keys: a controlled point keys its control")
{
    Keyed k;
    components::setMode(ComponentMode::Object);
    doCmd("curveControls", {{"args", {k.name}}});
    doCmd("select", {{"args", {k.name}}});
    components::setMode(ComponentMode::Vertex);
    k.pick(1);
    CHECK(doCmd("setKeyframe") == 3);
    CHECK(!curve::pointkeys::any(*k.g().node(k.id())));
    CHECK(anim::animatedPlugs(k.g(), k.g().find("Path_ctrl1")->id()).size() == 3);
}

TEST_CASE("point keys: editors show the selected points' keys")
{
    Keyed k;
    k.lift(1);
    k.pick(2);
    k.at(2.0);
    doCmd("setKeyframe");
    CHECK(anim::keyTimes(k.g(), {k.id()}) == std::vector<double>{2.0});
    const auto plugs = anim::editedPlugs(k.g(), k.id());
    REQUIRE(plugs.size() == 3);
    CHECK(anim::pointChannelLabel(k.g(), plugs[1].plug) == "Point 2 Y");
    doCmd("cutKey");
    CHECK(anim::keyTimes(k.g(), {k.id()}).empty());
    components::setMode(ComponentMode::Object);
    CHECK(anim::keyTimes(k.g(), {k.id()}).size() == 2);
}

TEST_CASE("point keys: freezing transforms carries them")
{
    Keyed k;
    k.lift(1);
    components::setMode(ComponentMode::Object);
    k.at(0.0);
    doCmd("setAttr", {{"args", {k.name + ".translate", {0, 0, 7}}}});
    doCmd("setAttr", {{"args", {k.name + ".rotate", {0, 0, 90}}}});
    const D3 a = curve::splinesOf(k.g().value({k.id(), curve::CurveShape::kWorldSpace, -1})).front().points[1];
    k.at(1.0);
    const D3 b = curve::splinesOf(k.g().value({k.id(), curve::CurveShape::kWorldSpace, -1})).front().points[1];
    k.at(0.0);
    doCmd("freezeTransforms", {{"args", {k.name}}});
    samePlace(k.point(1), a);
    k.at(1.0);
    samePlace(k.point(1), b);
}

TEST_CASE("point keys: saved, loaded and duplicated")
{
    Keyed k;
    k.lift(1);
    const std::string copy = doCmd("duplicate", {{"args", {k.name}}})[0];
    CHECK(curve::shapeSplines(k.g(), k.g().find(copy)->id()).front().points[1].y == doctest::Approx(10.0));

    const std::string path = (std::filesystem::temp_directory_path() / "lila_point_keys.lila").string();
    doCmd("saveScene", {{"args", {path}}});
    doCmd("newScene");
    doCmd("openScene", {{"args", {path}}});
    k.at(0.0);
    samePlace(k.point(1), {10, 0, 0});
    k.at(1.0);
    samePlace(k.point(1), {10, 10, 0});
    std::filesystem::remove(path);
}

TEST_CASE("point keys: a sweep along the curve follows")
{
    Keyed k;
    k.lift(1);
    components::setMode(ComponentMode::Object);
    doCmd("extrude", {{"args", {k.name}}});
    const auto top = [&] {
        double y = -1e9;
        for (NodeId id : k.g().nodes())
            if (const Node* n = k.g().node(id); n->type().isA("mesh"))
            {
                k.g().evaluate();
                const MeshPtr m = n->as<MeshPtr>(MeshNode::kOutMesh);
                for (geo::Index p = 0; p < m->numPoints(); ++p)
                    y = std::max(y, double(m->position(p).y));
            }
        return y;
    };
    k.at(0.0);
    const double flat = top();
    k.at(1.0);
    CHECK(top() > flat + 5.0);
}
