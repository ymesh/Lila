#include "geo/InkStrokes.h"
#include "geo/Primitives.h"

#include <doctest/doctest.h>

#include <algorithm>
#include <cmath>

using namespace lila;
using namespace lila::geo;
using namespace lila::geo::ink;

namespace
{
size_t countKind(const std::vector<Stroke>& strokes, StrokeKind kind)
{
    return size_t(std::ranges::count_if(strokes, [&](const Stroke& s) { return s.kind == kind; }));
}

/** A triangle soup of the mesh with every corner its own vertex, as a render mesh splits them. */
void soup(const Mesh& m, std::vector<glm::vec3>& positions, std::vector<glm::vec3>& normals, std::vector<uint32_t>& indices)
{
    for (Index f = 0; f < m.faceCapacity(); ++f)
        if (m.faceValid(f))
        {
            const std::vector<Index> pts = m.facePoints(f);
            for (size_t i = 1; i + 1 < pts.size(); ++i)
                for (Index p : {pts[0], pts[i], pts[i + 1]})
                {
                    indices.push_back(uint32_t(positions.size()));
                    positions.push_back(glm::vec3(m.position(p)));
                    normals.push_back(glm::vec3(m.faceNormal(f)));
                }
        }
}
} // namespace

TEST_CASE("ink: a cube's creases are its twelve edges, one stroke each")
{
    const Mesh cube = makeCube();
    StrokeOptions o;
    o.silhouettes = false;
    const auto sm = prepare(cube, o);
    CHECK(sm->edges.size() == 12);
    // Three creases meet at every corner, so none chain through it.
    const std::vector<Stroke> s = strokes(*sm, o, glm::dvec3(500.0, 400.0, 300.0), false, {});
    CHECK(countKind(s, StrokeKind::Crease) == 12);
    for (const Stroke& st : s)
        CHECK(st.points.size() == 2);
}

TEST_CASE("ink: a sphere's silhouette is one closed loop facing the eye, on the sphere")
{
    SphereOptions so;
    so.radius = 50.0;
    so.subdivAxis = 32;
    so.subdivHeight = 24;
    const Mesh sphere = makeSphere(so);
    StrokeOptions o;
    const auto sm = prepare(sphere, o);
    CHECK(sm->edges.empty()); // smooth and closed: no creases, no borders
    const glm::dvec3 eye(0.0, 0.0, 400.0);
    const std::vector<Stroke> s = strokes(*sm, o, eye, false, {});
    REQUIRE(s.size() == 1);
    CHECK(s[0].kind == StrokeKind::Silhouette);
    CHECK(s[0].closed);
    CHECK(s[0].points.size() >= 32);
    REQUIRE(s[0].normals.size() == s[0].points.size());
    for (size_t i = 0; i < s[0].points.size(); ++i)
    {
        const glm::dvec3 p = s[0].points[i];
        CHECK(glm::length(p) == doctest::Approx(50.0).epsilon(0.02));
        // Seen from the eye the silhouette is where the view ray grazes the surface.
        CHECK(std::abs(glm::dot(s[0].normals[i], glm::normalize(p - eye))) < 0.05);
    }
}

TEST_CASE("ink: orthographic silhouettes follow the view direction")
{
    const Mesh sphere = makeSphere();
    StrokeOptions o;
    const auto sm = prepare(sphere, o);
    const std::vector<Stroke> s = strokes(*sm, o, {}, true, glm::dvec3(0.0, -1.0, 0.0));
    REQUIRE(s.size() == 1);
    // Looking straight down, the outline is the equator.
    for (const glm::dvec3& p : s[0].points)
        CHECK(std::abs(p.y) < 3.0);
}

TEST_CASE("ink: borders of an open plane, marked edges, and crease angle")
{
    PlaneOptions po;
    po.subdivX = 4;
    po.subdivZ = 4;
    Mesh plane = makePlane(po);
    StrokeOptions o;
    o.silhouettes = false;
    auto sm = prepare(plane, o);
    CHECK(sm->edges.size() == 16);
    const std::vector<Stroke> loop = strokes(*sm, o, glm::dvec3(0.0, 300.0, 0.0), false, {});
    REQUIRE(loop.size() == 1);
    CHECK(loop[0].kind == StrokeKind::Border);
    CHECK(loop[0].closed);

    // Mark one inner edge.
    std::span<float> marked = plane.edgeAttrs().getOrAdd<float>(kMarkedAttr);
    Index inner = kInvalid;
    for (Index e = 0; e < plane.edgeCapacity(); ++e)
        if (plane.edgeValid(e) && plane.edgeFaceCount(e) == 2)
        {
            inner = e;
            break;
        }
    REQUIRE(inner != kInvalid);
    marked[inner] = 1.0f;
    sm = prepare(plane, o);
    CHECK(std::ranges::count_if(sm->edges, [](const StrokeMesh::Edge& e) { return e.kind == StrokeKind::Marked; }) == 1);
    o.marked = false;
    CHECK(prepare(plane, o)->edges.size() == 16);

    // A cube's 90 degree folds are creases at 40 degrees, not at 100.
    StrokeOptions wide;
    wide.silhouettes = false;
    wide.creaseAngle = 100.0;
    CHECK(prepare(makeCube(), wide)->edges.empty());
}

TEST_CASE("ink: split triangles weld back into the mesh's creases")
{
    const Mesh cube = makeCube();
    std::vector<glm::vec3> positions, normals;
    std::vector<uint32_t> indices;
    soup(cube, positions, normals, indices);
    StrokeOptions o;
    o.silhouettes = false;
    const auto sm = prepareTriangles(positions, normals, indices, o);
    CHECK(sm->positions.size() == 8);
    CHECK(sm->triangles.size() == 12);
    // The quads' diagonals are flat, so only the twelve folds remain.
    CHECK(sm->edges.size() == 12);
    for (const StrokeMesh::Edge& e : sm->edges)
        CHECK(e.kind == StrokeKind::Crease);
}

TEST_CASE("ink: a hard-edged cube has no silhouettes across its faces, only along edges")
{
    const Mesh cube = makeCube();
    StrokeOptions o;
    o.creases = false;
    const auto sm = prepare(cube, o);
    CHECK(sm->hardEdges.size() == 12);
    const glm::dvec3 eye(300.0, 250.0, 400.0);
    const std::vector<Stroke> s = strokes(*sm, o, eye, false, {});
    REQUIRE_FALSE(s.empty());
    // Each silhouette point lies on a cube edge: two of its coordinates at the half size.
    for (const Stroke& st : s)
        for (const glm::dvec3& p : st.points)
        {
            const int onFace = int(std::abs(std::abs(p.x) - 50.0) < 1e-6) + int(std::abs(std::abs(p.y) - 50.0) < 1e-6) +
                               int(std::abs(std::abs(p.z) - 50.0) < 1e-6);
            CHECK(onFace >= 2);
        }
    // Seen from a corner, the outline is a hexagon: six edges.
    CHECK(countKind(s, StrokeKind::Silhouette) >= 1);
    size_t points = 0;
    for (const Stroke& st : s)
        points += st.points.size();
    CHECK(points >= 6);
}

TEST_CASE("ink: a torus seen from the side has an outline and inner contours")
{
    const Mesh torus = makeTorus();
    StrokeOptions o;
    const auto sm = prepare(torus, o);
    const std::vector<Stroke> s = strokes(*sm, o, glm::dvec3(0.0, 80.0, 400.0), false, {});
    CHECK(countKind(s, StrokeKind::Silhouette) >= 2);
    for (const Stroke& st : s)
        CHECK(st.points.size() == st.normals.size());
}
