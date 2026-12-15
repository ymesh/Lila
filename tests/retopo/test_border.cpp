#include "TestUtil.h"
#include "ops/Command.h"
#include "ops/Undo.h"
#include "geo/Primitives.h"
#include "geo/TestUtil.h"
#include "retopo/Retopo.h"
#include "scene/Graph.h"
#include "scene/MeshNodes.h"

#include <doctest/doctest.h>

#include <chrono>
#include <cmath>

using namespace lila;
using namespace retopotest;
using geo::Index;

namespace
{
/** A border edge of the mesh whose midpoint is nearest p. */
Index borderEdgeNear(const geo::Mesh& m, const glm::dvec3& p)
{
    Index best = geo::kInvalid;
    double bestD = 1e300;
    for (Index e = 0; e < m.edgeCapacity(); ++e)
        if (m.edgeValid(e) && m.isBoundaryEdge(e))
        {
            double d = glm::length((m.position(m.edgePoint(e, 0)) + m.position(m.edgePoint(e, 1))) * 0.5 - p);
            if (d < bestD)
            {
                bestD = d;
                best = e;
            }
        }
    return best;
}

/** Consecutive run edges join at the listed points. */
void checkChained(const geo::Mesh& m, const retopo::BorderRun& r)
{
    REQUIRE(r.points.size() == r.edges.size() + (r.closed ? 0 : 1));
    for (size_t i = 0; i < r.edges.size(); ++i)
    {
        Index a = r.points[i], b = r.points[(i + 1) % r.points.size()];
        CHECK(m.findEdge(a, b) == r.edges[i]);
    }
}
} // namespace

TEST_CASE("border walk: whole loop and angle threshold on a grid")
{
    geo::PlaneOptions o;
    o.width = 30.0;
    o.depth = 30.0;
    o.subdivX = 3;
    o.subdivZ = 3;
    geo::Mesh m = geo::makePlane(o);
    // The middle edge of one side; the border is 12 edges with four 90 degree corners.
    Index e = borderEdgeNear(m, {0.0, 0.0, 15.0});
    REQUIRE(e != geo::kInvalid);

    retopo::BorderRun loop = retopo::walkBorder(m, e);
    CHECK(loop.closed);
    CHECK(loop.edges.size() == 12);
    CHECK(loop.edges.front() == e);
    checkChained(m, loop);

    retopo::BorderRun side = retopo::walkBorder(m, e, 45.0);
    CHECK_FALSE(side.closed);
    CHECK(side.edges.size() == 3);
    checkChained(m, side);
    for (Index p : {side.points.front(), side.points.back()})
    {
        glm::dvec3 c = m.position(p);
        CHECK(std::abs(std::abs(c.x) - 15.0) < 1e-9);
        CHECK(std::abs(c.z - 15.0) < 1e-9);
    }

    CHECK(retopo::walkBorder(m, e, 91.0).closed);
    CHECK(retopo::walkBorder(m, e, 89.0).edges.size() == 3);

    // Interior edges have no border run.
    for (Index i = 0; i < m.edgeCapacity(); ++i)
        if (m.edgeValid(i) && !m.isBoundaryEdge(i))
        {
            CHECK(retopo::walkBorder(m, i).edges.empty());
            break;
        }
}

TEST_CASE("border walk: open cylinder rims are smooth loops")
{
    geo::CylinderOptions o;
    o.caps = false;
    o.subdivAxis = 16;
    geo::Mesh m = geo::makeCylinder(o);
    Index e = borderEdgeNear(m, {50.0, 50.0, 0.0});
    REQUIRE(e != geo::kInvalid);
    // 16 sides turn 22.5 degrees each.
    retopo::BorderRun r = retopo::walkBorder(m, e, 30.0);
    CHECK(r.closed);
    CHECK(r.edges.size() == 16);
    checkChained(m, r);
    CHECK(retopo::walkBorder(m, e, 20.0).edges.size() == 1);
}

TEST_CASE("border walk: a loop cut by one sharp corner opens there")
{
    // A 12-gon with one point pulled out into a spike: every turn is about 30 degrees except at the spike.
    geo::Mesh m;
    std::vector<Index> pts;
    for (int k = 0; k < 12; ++k)
    {
        double a = k * 3.14159265358979323846 / 6.0, r = k == 0 ? 30.0 : 10.0;
        pts.push_back(m.addPoint({r * std::cos(a), r * std::sin(a), 0.0}));
    }
    m.addFace(pts);
    Index e = m.findEdge(pts[3], pts[4]);
    retopo::BorderRun r = retopo::walkBorder(m, e, 45.0);
    CHECK_FALSE(r.closed);
    CHECK(r.edges.size() == 12);
    CHECK(r.points.front() == pts[0]);
    CHECK(r.points.back() == pts[0]);
    checkChained(m, r);
    CHECK(retopo::walkBorder(m, e, 170.0).closed);
}

TEST_CASE("commands: retopoDrawAddFace faces= extrudes a strip in one undo step")
{
    scene::Graph::current().clear();
    UndoStack::get().clear();
    auto P = [](double x, double y) { return json::array({x, y, 0.0}); };
    ops::execute("retopoDrawAddFace", {{"mesh", "strip"}, {"create", true}, {"points", {P(0, 0), P(10, 0), P(10, 10), P(0, 10)}}});
    ops::execute("retopoDrawAddFace", {{"mesh", "strip"}, {"points", {P(10, 0), P(20, 0), P(20, 10), P(10, 10)}}, {"weld", 0.5}});
    // The bottom border, extruded down; the repeated first face is skipped.
    json faces = {{P(0, 0), P(10, 0), P(10, -5), P(0, -5)},
                  {P(10, 0), P(20, 0), P(20, -5), P(10, -5)},
                  {P(0, 0), P(10, 0), P(10, -5), P(0, -5)}};
    ops::execute("retopoDrawAddFace", {{"mesh", "strip"}, {"faces", faces}, {"weld", 0.5}});
    {
        const geo::Mesh& m = outMesh("strip");
        CHECK(m.numFaces() == 4);
        CHECK(m.numPoints() == 9);
        CHECK(geo::test::isValid(m));
    }
    UndoStack::get().undo();
    CHECK(outMesh("strip").numFaces() == 2);
    CHECK_THROWS(ops::execute("retopoDrawAddFace", {{"mesh", "strip"}, {"faces", {{P(0, 0), P(10, 0), P(10, 10), P(0, 10)}}}, {"weld", 0.5}}));
    scene::Graph::current().clear();
    UndoStack::get().clear();
}

TEST_CASE("commands: retopo draw follows radial symmetry")
{
    scene::Graph::current().clear();
    UndoStack::get().clear();
    auto P = [](double x, double y, double z) { return json::array({x, y, z}); };
    ops::execute("retopoDrawAddFace", {{"mesh", "rim"}, {"create", true}, {"points", {P(20, 0, 1), P(30, 0, 1), P(30, 10, 1), P(20, 10, 1)}}});
    ops::execute("setSymmetry", {{"args", {"rim"}}, {"axis", "radial"}, {"count", 6}, {"radialAxis", "y"}});
    ops::execute("retopoDrawAddFace", {{"mesh", "rim"}, {"points", {P(20, 0, 5), P(30, 0, 5), P(30, 10, 5), P(20, 10, 5)}}});
    {
        // The first face was drawn before symmetry: alone; the second comes with its five turned copies.
        const geo::Mesh& m = outMesh("rim");
        CHECK(m.numFaces() == 7);
        CHECK(geo::test::isValid(m));
    }
    json move = {{"mesh", "rim"}, {"points", {4}}, {"positions", {P(21, 1, 5)}}};
    ops::execute("retopoDrawMove", move);
    const geo::Mesh m = outMesh("rim");
    const auto spec = scene::symmetrySpec(*scene::Graph::current().find("rim"));
    REQUIRE(spec);
    geo::SymmetryMap map = geo::SymmetryMap::buildFor(m, *spec, 1e-3);
    Index followers = 0;
    for (int g = 1; g < map.order(); ++g)
        if (const Index q = map.image(g, 4); q != geo::kInvalid && q != 4)
        {
            CHECK(glm::length(m.position(q) - map.transform(g, m.position(4))) < 1e-9);
            ++followers;
        }
    CHECK(followers == 5);
    scene::Graph::current().clear();
    UndoStack::get().clear();
}

namespace
{
/** Triangles from a centre point to a closed rim. */
geo::Mesh fan(const std::vector<glm::dvec3>& rim)
{
    geo::Mesh m;
    const Index c = m.addPoint({0.0, 0.0, 0.0});
    std::vector<Index> ids;
    for (const glm::dvec3& p : rim)
        ids.push_back(m.addPoint(p));
    for (size_t i = 0; i < ids.size(); ++i)
        m.addFace(std::vector<Index>{c, ids[i], ids[(i + 1) % ids.size()]});
    return m;
}

geo::Mesh square(double r) { return fan({{r, r, 0}, {-r, r, 0}, {-r, -r, 0}, {r, -r, 0}}); }
} // namespace

TEST_CASE("matchBorder: corners and edges of the reference's border take the border points near them")
{
    // Points near the corners and the middles, all a little inside.
    geo::Mesh m = fan({{8, 9, 0}, {0, 9, 0}, {-9, 8.5, 0}, {-9, 0, 0}, {-9, -9, 0}, {0.5, -9, 0}, {9, -8, 0}, {9, 0, 0}});
    const retopo::BorderMatch r = retopo::matchBorder(m, square(10));
    CHECK(r.points == 8);
    CHECK(r.matched == 8);
    CHECK(r.corners == 4);
    CHECK(glm::length(m.position(1) - glm::dvec3(10, 10, 0)) < 1e-9);
    CHECK(glm::length(m.position(2) - glm::dvec3(0, 10, 0)) < 1e-9);
    CHECK(glm::length(m.position(3) - glm::dvec3(-10, 10, 0)) < 1e-9);
    CHECK(glm::length(m.position(6) - glm::dvec3(0.5, -10, 0)) < 1e-9);
    CHECK(geo::test::isValid(m));
}

TEST_CASE("matchBorder: a border far inside the reference stays, and so does one facing the other way")
{
    geo::Mesh m = square(10);
    const retopo::BorderMatch r = retopo::matchBorder(m, square(100));
    CHECK(r.matched == 0);
    CHECK(r.outOfReach == 4);
    CHECK(m.position(1) == glm::dvec3(10, 10, 0));
    geo::Mesh back = fan({{9, -9, 0}, {-9, -9, 0}, {-9, 9, 0}, {9, 9, 0}});
    CHECK(retopo::matchBorder(back, square(10)).matched == 0);
}

TEST_CASE("matchBorder: on a thin box the rim of the side the mesh lies on is taken")
{
    geo::CubeOptions o;
    o.width = 20.0;
    o.height = 20.0;
    o.depth = 1.0;
    geo::Mesh m = square(9);
    for (glm::dvec3& p : m.positions())
        p.z = 0.5;
    CHECK(retopo::matchBorder(m, geo::makeCube(o)).corners == 4);
    for (Index p = 1; p < 5; ++p)
    {
        CHECK(std::abs(m.position(p).x) == doctest::Approx(10.0));
        CHECK(std::abs(m.position(p).y) == doctest::Approx(10.0));
        CHECK(m.position(p).z == doctest::Approx(0.5));
    }
}

TEST_CASE("matchBorder: of two points in reach of a corner the nearer takes it, and no face folds")
{
    geo::Mesh m = fan({{9, 5, 0}, {8.5, 8.5, 0}, {5, 9, 0}, {-9, 9, 0}, {-9, -9, 0}, {9, -9, 0}});
    const retopo::BorderMatch r = retopo::matchBorder(m, square(10));
    CHECK(glm::length(m.position(2) - glm::dvec3(10, 10, 0)) < 1e-9);
    CHECK(r.corners == 4);
    for (Index f = 0; f < m.faceCapacity(); ++f)
        CHECK(m.faceNormal(f).z > 0.99);
}

TEST_CASE("fitToSurface: a row of points beside a ridge moves onto it, borders stay")
{
    // A roof along Z, its ridge at x = 0.
    geo::Mesh roof;
    const std::vector<glm::dvec3> corners = {{-50, 0, -50}, {-50, 0, 50}, {0, 40, 50}, {0, 40, -50}, {50, 0, 50}, {50, 0, -50}};
    for (const glm::dvec3& p : corners)
        roof.addPoint(p);
    roof.addFace(std::vector<Index>{0, 1, 2, 3});
    roof.addFace(std::vector<Index>{3, 2, 4, 5});
    const geo::MeshBvh bvh(roof);

    geo::PlaneOptions po;
    po.width = po.depth = 80.0;
    po.subdivX = po.subdivZ = 4;
    geo::Mesh m = geo::makePlane(po);
    auto onRoof = [](double x, double z) { return glm::dvec3(x, 40.0 - 0.8 * std::abs(x), z); };
    std::vector<Index> row;
    for (Index p = 0; p < m.pointCapacity(); ++p)
    {
        const glm::dvec3 at = m.position(p);
        if (std::abs(at.x) < 1e-6 && !m.isBoundaryPoint(p))
            row.push_back(p);
        m.setPosition(p, onRoof(at.x + (std::abs(at.x) < 1e-6 ? 4.0 : 0.0), at.z));
    }
    REQUIRE(row.size() == 3);
    const geo::Mesh before = m;
    const retopo::SurfaceFit r = retopo::fitToSurface(m, roof, bvh);
    CHECK(r.moved >= 3);
    CHECK(r.gapAfter < r.gapBefore);
    for (Index p : row)
        CHECK(std::abs(m.position(p).x) < 1.0);
    for (Index p = 0; p < m.pointCapacity(); ++p)
    {
        geo::BvhClosest c;
        REQUIRE(bvh.closestPoint(m.position(p), c));
        CHECK(c.distance < 1e-6);
        if (m.isBoundaryPoint(p))
            CHECK(m.position(p) == before.position(p));
    }
}

TEST_CASE("fitToSurface: a mesh already on a flat surface isn't touched")
{
    geo::PlaneOptions po;
    po.subdivX = po.subdivZ = 4;
    geo::Mesh m = geo::makePlane(po);
    const geo::Mesh before = m;
    const geo::Mesh ref = geo::makePlane({});
    CHECK(retopo::fitToSurface(m, ref, geo::MeshBvh(ref)).moved == 0);
    for (Index p = 0; p < m.pointCapacity(); ++p)
        CHECK(m.position(p) == before.position(p));
}

TEST_CASE("fitToSurface: closes the gap on a lumpy surface" * doctest::timeout(120))
{
    auto height = [](double x, double z) { return 6.0 * std::sin(x * 0.13) * std::cos(z * 0.11) + 5.0 * std::exp(-(x * x + z * z) / 60.0); };
    geo::PlaneOptions fine;
    fine.width = fine.depth = 100.0;
    fine.subdivX = fine.subdivZ = 160;
    geo::Mesh ref = geo::makePlane(fine);
    for (glm::dvec3& p : ref.positions())
        p.y = height(p.x, p.z);
    const geo::MeshBvh bvh(ref);
    geo::PlaneOptions coarse = fine;
    coarse.subdivX = coarse.subdivZ = 10;
    geo::Mesh m = geo::makePlane(coarse);
    retopo::projectMesh(m, ref, bvh);
    const retopo::SurfaceFit r = retopo::fitToSurface(m, ref, bvh);
    MESSAGE("moved " << r.moved << ", gap " << r.gapBefore << " to " << r.gapAfter);
    CHECK(r.gapAfter < 0.95 * r.gapBefore);
    CHECK(geo::test::isValid(m));
    for (Index f = 0; f < m.faceCapacity(); ++f)
        CHECK(m.faceNormal(f).y > 0.0);
}

TEST_CASE("fitToSurface: dense timing" * doctest::skip())
{
    geo::SphereOptions so;
    so.subdivAxis = 600;
    so.subdivHeight = 400;
    const geo::Mesh ref = geo::makeSphere(so);
    const geo::MeshBvh bvh(ref);
    so.subdivAxis = 100;
    so.subdivHeight = 100;
    geo::Mesh m = geo::makeSphere(so);
    const auto start = std::chrono::steady_clock::now();
    const retopo::SurfaceFit r = retopo::fitToSurface(m, ref, bvh);
    MESSAGE(m.numPoints() << " points, " << r.moved << " moved, "
                          << std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count() << " s");
}
