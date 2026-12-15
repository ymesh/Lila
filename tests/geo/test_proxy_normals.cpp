#include "geo/ColorSets.h"
#include "geo/Normals.h"
#include "geo/Primitives.h"
#include "geo/ProxyNormals.h"

#include <doctest/doctest.h>

using namespace lila;
using namespace lila::geo;

namespace
{
/** The stored corner normal at the corner of point p in face f. */
glm::vec3 normalAt(const Mesh& m, Index f, Index p)
{
    auto n = m.cornerAttrs().get<glm::vec3>(attr::kNormal);
    return n[m.findCorner(f, p)];
}

/** A face and one of its points nearest to `at`. */
std::pair<Index, Index> cornerNear(const Mesh& m, const glm::dvec3& at)
{
    Index best = kInvalid;
    for (Index p = 0; p < m.pointCapacity(); ++p)
        if (m.pointValid(p) && (best == kInvalid || glm::distance(m.position(p), at) < glm::distance(m.position(best), at)))
            best = p;
    return {m.pointFaces(best).front(), best};
}
} // namespace

TEST_CASE("proxy normals: a sphere proxy turns a cube's corners radial")
{
    Mesh m = makeCube();
    ProxyNormalOptions o;
    o.source = ProxySource::Sphere;
    applyProxyNormals(m, o);
    const auto [f, p] = cornerNear(m, glm::dvec3(50, 50, 50));
    CHECK(glm::dot(normalAt(m, f, p), glm::normalize(glm::vec3(1, 1, 1))) > 0.99f);
}

TEST_CASE("proxy normals: the hull shades a split flat face as one soft curve, mix and weights scale it")
{
    CubeOptions co;
    co.subdivX = co.subdivY = co.subdivZ = 6;
    Mesh m = makeCube(co);
    ProxyNormalOptions o;
    o.source = ProxySource::Hull;
    o.smoothness = 40.0;
    Mesh soft = m;
    applyProxyNormals(soft, o);
    // The middle of the top keeps pointing up; near its edge it leans out over the side.
    const auto [fc, pc] = cornerNear(soft, glm::dvec3(0, 50, 0));
    CHECK(normalAt(soft, fc, pc).y > 0.95f);
    const auto [fe, pe] = cornerNear(soft, glm::dvec3(33, 50, 0));
    const glm::vec3 edge = normalAt(soft, fe, pe);
    CHECK(edge.x > 0.15f);
    CHECK(edge.y > 0.3f);

    Mesh none = m;
    o.mix = 0.0;
    applyProxyNormals(none, o);
    CHECK(normalAt(none, fe, pe).x == doctest::Approx(0.0).epsilon(1e-4));

    Mesh painted = m;
    colors::add(painted, "mask", glm::vec4(0.0f, 0.0f, 0.0f, 1.0f));
    o.mix = 1.0;
    o.weightSet = "mask";
    applyProxyNormals(painted, o);
    CHECK(normalAt(painted, fe, pe).x == doctest::Approx(0.0).epsilon(1e-4));
}

TEST_CASE("proxy normals: a mesh source hands over its own normals")
{
    Mesh m = makeCube();
    SphereOptions so;
    so.radius = 200.0;
    const Mesh sphere = makeSphere(so);
    ProxyNormalOptions o;
    o.source = ProxySource::Mesh;
    o.mesh = &sphere;
    applyProxyNormals(m, o);
    const auto [f, p] = cornerNear(m, glm::dvec3(50, 50, 50));
    CHECK(glm::dot(normalAt(m, f, p), glm::normalize(glm::vec3(1, 1, 1))) > 0.95f);
}

TEST_CASE("outline hull: pushed out along unsplit normals, inside out, outline normals its only colour set")
{
    Mesh m = makeCube();
    colors::add(m, "paint", glm::vec4(1.0f, 0.0f, 0.0f, 1.0f));
    const Mesh hull = outlineHull(m, 2.0);
    CHECK(hull.numPoints() == m.numPoints());
    CHECK(colors::sets(hull) == std::vector<std::string>{std::string(kOutlineNormalSet)});
    const glm::dvec3 corner = hull.position(cornerNear(hull, glm::dvec3(60, 60, 60)).second);
    CHECK(glm::length(corner) == doctest::Approx(glm::length(glm::dvec3(50.0)) + 2.0).epsilon(1e-3));
    // The top face now faces down, into the mesh.
    for (Index f = 0; f < hull.faceCapacity(); ++f)
        if (hull.faceValid(f) && hull.faceCentroid(f).y > 50.0)
            CHECK(hull.faceNormal(f).y < -0.9);
}
