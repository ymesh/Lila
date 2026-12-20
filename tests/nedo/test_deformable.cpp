#include "nedo/Deformable.h"
#include "nedo/FleshSettle.h"

#include <doctest/doctest.h>

#include <cmath>
#include <cstdlib>
#include <glm/gtc/matrix_transform.hpp>
#include <memory>

using namespace lila;
using glm::vec3;

namespace
{
/** The shipped weights, or the file LILA_NEDO_WEIGHTS names; null skips the simulation cases. */
const nedo::Network* simWeights()
{
    static std::unique_ptr<nedo::Network> own;
    static const nedo::Network* chosen = [] {
        if (const char* path = std::getenv("LILA_NEDO_WEIGHTS"))
        {
            own = nedo::Network::load(path);
            return static_cast<const nedo::Network*>(own.get());
        }
        return nedo::shipped();
    }();
    return chosen;
}

/** A closed box mesh, outward facing. */
void box(const vec3& lo, const vec3& hi, std::vector<vec3>& pts, std::vector<std::array<int, 3>>& tris)
{
    pts.clear();
    tris.clear();
    for (int i = 0; i < 8; ++i)
        pts.push_back({(i & 1) ? hi.x : lo.x, (i & 2) ? hi.y : lo.y, (i & 4) ? hi.z : lo.z});
    const int q[6][4] = {{0, 4, 6, 2}, {1, 3, 7, 5}, {0, 1, 5, 4}, {2, 6, 7, 3}, {0, 2, 3, 1}, {4, 5, 7, 6}};
    for (const auto& f : q)
    {
        tris.push_back({f[0], f[1], f[2]});
        tris.push_back({f[0], f[2], f[3]});
    }
}

/** An nu x nv sheet in the xz plane at height y. */
void sheet(int nu, int nv, float size, float y, std::vector<vec3>& pts, std::vector<std::array<int, 3>>& tris)
{
    pts.clear();
    tris.clear();
    for (int j = 0; j < nv; ++j)
        for (int i = 0; i < nu; ++i)
            pts.push_back({size * (float(i) / float(nu - 1) - 0.5f), y, size * (float(j) / float(nv - 1) - 0.5f)});
    for (int j = 0; j + 1 < nv; ++j)
        for (int i = 0; i + 1 < nu; ++i)
        {
            const int a = j * nu + i;
            tris.push_back({a, a + nu, a + 1});
            tris.push_back({a + 1, a + nu, a + nu + 1});
        }
}

float lowest(const std::vector<vec3>& x)
{
    float y = 1e30f;
    for (const vec3& p : x)
        y = std::min(y, p.y);
    return y;
}

float highest(const std::vector<vec3>& x)
{
    float y = -1e30f;
    for (const vec3& p : x)
        y = std::max(y, p.y);
    return y;
}

bool finite(const std::vector<vec3>& x)
{
    for (const vec3& p : x)
        if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z))
            return false;
    return true;
}
} // namespace

TEST_CASE("nedo lattice: a box fills with tets that embed its corners exactly")
{
    std::vector<vec3> pts;
    std::vector<std::array<int, 3>> tris;
    box({0, 0, 0}, {0.2f, 0.1f, 0.1f}, pts, tris);
    const nedo::TetLattice lat = nedo::TetLattice::fill(pts, tris, 0.025f);
    REQUIRE(!lat.tets.empty());
    CHECK(lat.tets.size() % 6 == 0);
    const auto back = lat.embed(lat.points);
    for (size_t i = 0; i < pts.size(); ++i)
    {
        CHECK(lat.pointTet[i] >= 0);
        CHECK(glm::length(back[i] - pts[i]) < 1e-4f);
    }
}

TEST_CASE("nedo distance grid: negative inside a closed mesh, positive outside")
{
    std::vector<vec3> pts;
    std::vector<std::array<int, 3>> tris;
    box({-0.1f, -0.1f, -0.1f}, {0.1f, 0.1f, 0.1f}, pts, tris);
    const auto g = nedo::DistanceGrid::fromTriangles(pts, tris, 0.01f, 0.05f);
    CHECK(g.sample({0, 0, 0}) == doctest::Approx(-0.1f).epsilon(0.05));
    CHECK(g.sample({0.2f, 0, 0}) == doctest::Approx(0.1f).epsilon(0.05));
    vec3 grad;
    g.sample({0.15f, 0, 0}, &grad);
    CHECK(grad.x > 0.9f);
}

TEST_CASE("nedo soft body: a soft cube drops onto the floor, settles and keeps its volume")
{
    if (!simWeights())
        return;
    std::vector<vec3> pts;
    std::vector<std::array<int, 3>> tris;
    box({-0.1f, 0.2f, -0.1f}, {0.1f, 0.4f, 0.1f}, pts, tris);
    const nedo::TetLattice lat = nedo::TetLattice::fill(pts, tris, 0.04f);
    nedo::Settings s;
    s.network = simWeights();
    s.floorY = 0.f;
    nedo::Material m;
    nedo::Deformable body;
    std::string err;
    REQUIRE_MESSAGE(body.reset(lat.points, {}, lat.tets, m, s, &err), err);
    for (int f = 0; f < 120; ++f)
        body.step();
    REQUIRE(finite(body.positions()));
    CHECK(lowest(body.positions()) > -0.005f);
    CHECK(lowest(body.positions()) < 0.02f);
    const float rest = highest(lat.points) - lowest(lat.points);
    const float height = highest(body.positions()) - lowest(body.positions());
    MESSAGE("soft cube height " << height << " m at rest " << rest << ", residual " << body.measure().residual);
    CHECK(height > 0.6f * rest);
    CHECK(height < 1.05f * rest);
}

TEST_CASE("nedo crush: a plate dents a plastic block, which keeps the dent after the plate lifts")
{
    if (!simWeights())
        return;
    std::vector<vec3> pts;
    std::vector<std::array<int, 3>> tris;
    box({-0.1f, 0.f, -0.1f}, {0.1f, 0.2f, 0.1f}, pts, tris);
    const nedo::TetLattice lat = nedo::TetLattice::fill(pts, tris, 0.04f);
    std::vector<vec3> plate;
    std::vector<std::array<int, 3>> plateTris;
    box({-0.3f, 0.f, -0.3f}, {0.3f, 0.05f, 0.3f}, plate, plateTris);
    const auto grid = nedo::DistanceGrid::fromTriangles(plate, plateTris, 0.01f, 0.05f);
    nedo::Settings s;
    s.network = simWeights();
    s.floorY = 0.f;
    s.iterations = 10;
    nedo::Material m;
    m.yield = 0.05f;
    nedo::Deformable body;
    REQUIRE(body.reset(lat.points, {}, lat.tets, m, s));
    // The plate comes down from above the block to half its height, then lifts away.
    for (int f = 0; f < 150; ++f)
    {
        const float t = float(f) / 90.f;
        const float bottom = f < 90 ? 0.25f - 0.15f * t : 0.1f + 0.5f * float(f - 90) / 60.f;
        body.setColliders({{&grid, glm::translate(glm::mat4(1.f), vec3(0.f, -bottom, 0.f))}});
        body.step();
    }
    for (int f = 0; f < 60; ++f)
        body.step();
    REQUIRE(finite(body.positions()));
    const float height = highest(body.positions());
    MESSAGE("crushed block height " << height << " m (was 0.2), plastic strain " << body.measure().plasticStrain);
    CHECK(height < 0.17f);
    CHECK(body.measure().plasticStrain > 0.0);
}

TEST_CASE("nedo sheet: a sheet drapes over a box without passing into it")
{
    if (!simWeights())
        return;
    std::vector<vec3> pts;
    std::vector<std::array<int, 3>> tris;
    sheet(31, 31, 0.8f, 0.4f, pts, tris);
    std::vector<vec3> prop;
    std::vector<std::array<int, 3>> propTris;
    box({-0.15f, 0.f, -0.15f}, {0.15f, 0.3f, 0.15f}, prop, propTris);
    const auto grid = nedo::DistanceGrid::fromTriangles(prop, propTris, 0.01f, 0.05f);
    nedo::Settings s;
    s.network = simWeights();
    s.floorY = 0.f;
    nedo::Material m;
    nedo::Deformable cloth;
    REQUIRE(cloth.reset(pts, tris, {}, m, s));
    cloth.setColliders({{&grid, glm::mat4(1.f)}});
    for (int f = 0; f < 150; ++f)
        cloth.step();
    REQUIRE(finite(cloth.positions()));
    int inside = 0;
    for (const vec3& p : cloth.positions())
        inside += grid.sample(p) < -0.003f;
    MESSAGE("sheet over box: highest " << highest(cloth.positions()) << ", lowest " << lowest(cloth.positions()));
    CHECK(inside == 0);
    CHECK(highest(cloth.positions()) < 0.32f);
    CHECK(highest(cloth.positions()) > 0.29f);
}

TEST_CASE("nedo tearing: a sheet pulled apart by its corners tears in two")
{
    if (!simWeights())
        return;
    std::vector<vec3> pts;
    std::vector<std::array<int, 3>> tris;
    const int nu = 21;
    sheet(nu, nu, 0.4f, 1.f, pts, tris);
    nedo::Settings s;
    s.network = simWeights();
    s.gravity = vec3(0.f);
    nedo::Material m;
    m.tear = 1.3f;
    nedo::Deformable cloth;
    REQUIRE(cloth.reset(pts, tris, {}, m, s));
    const std::vector<int> left{0, nu * (nu - 1)}, right{nu - 1, nu * nu - 1};
    for (int f = 0; f < 120; ++f)
    {
        const float pull = 0.004f * float(f);
        std::vector<nedo::Pin> pins;
        for (int v : left)
            pins.push_back({v, pts[size_t(v)] - vec3(pull, 0.f, 0.f)});
        for (int v : right)
            pins.push_back({v, pts[size_t(v)] + vec3(pull, 0.f, 0.f)});
        // Pins follow their vertices through splits, since a split keeps the lowest index on the original side.
        cloth.setPins(pins);
        cloth.step();
    }
    int pieces = 0;
    cloth.pieces(&pieces);
    REQUIRE(finite(cloth.positions()));
    CHECK(pieces >= 2);
}

TEST_CASE("nedo fracture: a brittle bar pulled from both ends breaks")
{
    if (!simWeights())
        return;
    std::vector<vec3> pts;
    std::vector<std::array<int, 3>> tris;
    box({-0.2f, 0.5f, -0.03f}, {0.2f, 0.56f, 0.03f}, pts, tris);
    const nedo::TetLattice lat = nedo::TetLattice::fill(pts, tris, 0.03f);
    nedo::Settings s;
    s.network = simWeights();
    s.gravity = vec3(0.f);
    nedo::Material m;
    m.fracture = 1.1f;
    nedo::Deformable bar;
    REQUIRE(bar.reset(lat.points, {}, lat.tets, m, s));
    std::vector<int> left, right;
    for (size_t i = 0; i < lat.points.size(); ++i)
    {
        if (lat.points[i].x < -0.19f)
            left.push_back(int(i));
        if (lat.points[i].x > 0.19f)
            right.push_back(int(i));
    }
    for (int f = 0; f < 90; ++f)
    {
        std::vector<nedo::Pin> pins;
        const float pull = 0.003f * float(f);
        for (int v : left)
            pins.push_back({v, lat.points[size_t(v)] - vec3(pull, 0.f, 0.f)});
        for (int v : right)
            pins.push_back({v, lat.points[size_t(v)] + vec3(pull, 0.f, 0.f)});
        bar.setPins(pins);
        bar.step();
    }
    int pieces = 0;
    bar.pieces(&pieces);
    REQUIRE(finite(bar.positions()));
    CHECK(pieces >= 2);
}

namespace
{
double volumeOf(const nedo::TetLattice& l, const std::vector<vec3>& x)
{
    double v = 0.0;
    for (const auto& t : l.tets)
        v += std::abs(glm::determinant(glm::mat3(x[size_t(t[1])] - x[size_t(t[0])], x[size_t(t[2])] - x[size_t(t[0])], x[size_t(t[3])] - x[size_t(t[0])]))) / 6.0;
    return v;
}
} // namespace

TEST_CASE("flesh settle: a rigidly turned pose stays exactly as posed")
{
    std::vector<vec3> pts;
    std::vector<std::array<int, 3>> tris;
    box(vec3(-0.05f), vec3(0.05f, 0.2f, 0.05f), pts, tris);
    const auto lattice = nedo::TetLattice::fill(pts, tris, 0.02f);
    std::vector<char> held(lattice.points.size(), 0);
    held[0] = 1;
    std::vector<vec3> posed;
    const glm::mat4 m = glm::rotate(glm::translate(glm::mat4(1.f), vec3(0.3f, -0.2f, 1.f)), 2.5f, glm::normalize(vec3(1.f, 2.f, -1.f)));
    for (const vec3& p : lattice.points)
        posed.push_back(vec3(m * glm::vec4(p, 1.f)));
    const auto x = nedo::FleshSettle(lattice, held).solve(posed, 60);
    for (size_t i = 0; i < x.size(); ++i)
        CHECK(glm::length(x[i] - posed[i]) < 1e-4f);
}

TEST_CASE("flesh settle: a pinched twist gets its volume back and settles")
{
    std::vector<vec3> pts;
    std::vector<std::array<int, 3>> tris;
    box(vec3(-0.05f, 0.f, -0.05f), vec3(0.05f, 0.3f, 0.05f), pts, tris);
    const auto lattice = nedo::TetLattice::fill(pts, tris, 0.02f);
    // Linear skinning of a 150 degree twist collapses the middle.
    const glm::mat4 turn = glm::rotate(glm::mat4(1.f), glm::radians(150.f), vec3(0.f, 1.f, 0.f));
    std::vector<vec3> posed;
    std::vector<char> held;
    for (const vec3& p : lattice.points)
    {
        const float w = glm::clamp((p.y - 0.1f) / 0.1f, 0.f, 1.f);
        posed.push_back(glm::mix(p, vec3(turn * glm::vec4(p, 1.f)), w));
        held.push_back(w <= 0.f || w >= 1.f);
    }
    const nedo::FleshSettle flesh(lattice, held);
    const double rest = volumeOf(lattice, lattice.points), pinched = volumeOf(lattice, posed);
    const auto x = flesh.solve(posed, 60), longer = flesh.solve(posed, 600);
    CHECK(pinched < 0.95 * rest);
    CHECK(std::abs(volumeOf(lattice, x) - rest) < 0.5 * (rest - pinched));
    float drift = 0.f;
    for (size_t i = 0; i < x.size(); ++i)
    {
        if (held[i])
            CHECK(x[i] == posed[i]);
        drift = std::max(drift, glm::length(x[i] - longer[i]));
    }
    CHECK(drift < 0.01f);
}
