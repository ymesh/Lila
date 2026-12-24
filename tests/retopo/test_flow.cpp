#include "retopo/Corpus.h"
#include "geo/ObjIO.h"
#include "geo/Primitives.h"
#include "retopo/Retopo.h"
#include "scene/MeshBoolean.h"

#include <doctest/doctest.h>
#include <glm/gtc/constants.hpp>
#include <glm/gtc/matrix_transform.hpp>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <string>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <set>
#include <sstream>

using namespace lila;

namespace
{
retopo::QuadRemeshResult remesh(const geo::Mesh& m, int faces, int symmetry = -1)
{
    retopo::QuadRemeshOptions o{.targetFaces = faces};
    o.symmetryAxis = symmetry;
    if (const char* a = std::getenv("LILA_AB_ADAPT"))
        o.adaptivity = std::atof(a);
    if (const char* t = std::getenv("LILA_AB_TIMEOUT"))
        o.timeout = std::atof(t);
    return retopo::quadRemesh(m, o);
}

void check(const char* name, const geo::Mesh& m, int faces, geo::Index maxIrregular)
{
    retopo::QuadRemeshResult r = remesh(m, faces);
    REQUIRE(r.ok());
    if (std::getenv("LILA_RETOPO_DUMP"))
        geo::writeObjFile((std::filesystem::temp_directory_path() / (std::string("flow_") + name + ".obj")).string(), r.mesh);
    MESSAGE(name << ": " << r.metrics.summary());
    CHECK(r.layout == "flow");
    CHECK(r.defects == 0);
    CHECK(r.metrics.triangles + r.metrics.ngons == 0);
    CHECK(r.metrics.irregular <= maxIrregular);
    CHECK(std::abs(double(r.mesh.numFaces()) / faces - 1.0) <= 0.1);
}
} // namespace

TEST_CASE("flow layout turns only at a few poles")
{
    check("sphere", geo::makeSphere({.radius = 50.0, .subdivAxis = 48, .subdivHeight = 48}), 600, 10);
    check("cube", geo::makeCube({.subdivX = 8, .subdivY = 8, .subdivZ = 8}), 600, 8);
    check("cylinder", geo::makeCylinder({.radius = 30.0, .height = 120.0, .subdivAxis = 48, .subdivHeight = 8, .subdivCaps = 4, .capFill = geo::CapFill::Fan}), 600, 8);
}

namespace
{
/** Hard Surface's settings. */
retopo::QuadRemeshResult remeshHard(const geo::Mesh& m, int faces)
{
    retopo::QuadRemeshOptions o{.targetFaces = faces};
    o.adaptivity = 0.5;
    o.jointDensity = 0.0;
    o.jointPoleAvoidance = 0.0;
    o.edgesAround = 8;
    o.sharpAngle = 30.0;
    o.symmetryAxis = -1;
    return retopo::quadRemesh(m, o);
}

/** Length of the result's edges lying on the circle of radius r round Y at height y: the rim's own loop if it was kept. */
double rimLoop(const geo::Mesh& m, double r, double y)
{
    const double tol = 1e-3 * r;
    // Points between the source's 48 corners lie on its chords, inside the circle by up to the sagitta.
    const double sag = r * (1.0 - std::cos(glm::pi<double>() / 48.0));
    auto on = [&](const glm::dvec3& p) { return std::abs(p.y - y) < tol && std::abs(std::hypot(p.x, p.z) - r) < sag + tol; };
    double length = 0.0;
    for (geo::Index e = 0; e < m.edgeCapacity(); ++e)
        if (m.edgeValid(e))
        {
            const glm::dvec3 a = m.position(m.edgePoint(e, 0)), b = m.position(m.edgePoint(e, 1));
            if (on(a) && on(b))
                length += glm::distance(a, b);
        }
    return length;
}

/** A disc with a smaller boss on top, revolved round Y: four closed creases, none with a corner. */
geo::Mesh steppedDisc()
{
    const std::vector<std::pair<double, double>> profile = {{12.0, 0.0}, {12.0, 3.0}, {7.0, 3.0}, {7.0, 6.0}};
    constexpr int seg = 48;
    std::vector<glm::dvec3> pts{{0.0, 0.0, 0.0}};
    for (const auto& [r, y] : profile)
        for (int k = 0; k < seg; ++k)
        {
            const double a = 2.0 * glm::pi<double>() * k / seg;
            pts.push_back({r * std::cos(a), y, r * std::sin(a)});
        }
    pts.push_back({0.0, 6.0, 0.0});
    const geo::Index top = geo::Index(pts.size() - 1);
    auto ring = [&](int i, int k) { return geo::Index(1 + i * seg + (k % seg)); };
    std::vector<geo::Index> sizes, idx;
    for (int k = 0; k < seg; ++k)
    {
        sizes.push_back(3);
        idx.insert(idx.end(), {0, ring(0, k + 1), ring(0, k)});
        for (int i = 0; i + 1 < int(profile.size()); ++i)
        {
            sizes.push_back(4);
            idx.insert(idx.end(), {ring(i, k), ring(i, k + 1), ring(i + 1, k + 1), ring(i + 1, k)});
        }
        sizes.push_back(3);
        idx.insert(idx.end(), {top, ring(int(profile.size()) - 1, k), ring(int(profile.size()) - 1, k + 1)});
    }
    return geo::Mesh::fromPolygons(pts, sizes, idx);
}

/** A bolt head: a round flange under a hexagon, whose sides leave crescents two corners wide between them. */
geo::Mesh flangedHexagon()
{
    constexpr int seg = 48;
    auto hexagon = [](double a) {
        const double third = glm::pi<double>() / 3.0, in = std::fmod(a, third) - 0.5 * third;
        return 9.0 * std::cos(0.5 * third) / std::cos(in);
    };
    std::vector<glm::dvec3> pts{{0.0, 0.0, 0.0}};
    for (int i = 0; i < 4; ++i)
        for (int k = 0; k < seg; ++k)
        {
            const double a = 2.0 * glm::pi<double>() * k / seg, r = i < 2 ? 12.0 : hexagon(a);
            pts.push_back({r * std::cos(a), std::array{0.0, 2.0, 2.0, 9.0}[i], r * std::sin(a)});
        }
    pts.push_back({0.0, 9.0, 0.0});
    const geo::Index top = geo::Index(pts.size() - 1);
    auto ring = [&](int i, int k) { return geo::Index(1 + i * seg + (k % seg)); };
    std::vector<geo::Index> sizes, idx;
    for (int k = 0; k < seg; ++k)
    {
        sizes.insert(sizes.end(), {3, 4, 4, 4, 3});
        idx.insert(idx.end(), {0, ring(0, k + 1), ring(0, k)});
        for (int i = 0; i < 3; ++i)
            idx.insert(idx.end(), {ring(i, k), ring(i, k + 1), ring(i + 1, k + 1), ring(i + 1, k)});
        idx.insert(idx.end(), {top, ring(3, k), ring(3, k + 1)});
    }
    return geo::Mesh::fromPolygons(pts, sizes, idx);
}
} // namespace

TEST_CASE("a small bolt head is laid whole at few quads, with no points left over")
{
    const geo::Mesh head = flangedHexagon();
    retopo::QuadRemeshOptions o;
    o.sharpAngle = 30.0;
    o.method = retopo::RemeshMethod::Patches;
    for (int target : {110, 160, 220, 400})
    {
        CAPTURE(target);
        o.targetFaces = target;
        const retopo::QuadRemeshResult r = retopo::quadRemesh(head, o);
        REQUIRE(r.ok());
        MESSAGE(r.metrics.summary());
        CHECK(r.defects == 0);
        std::set<geo::Index> used;
        for (geo::Index e = 0; e < r.mesh.edgeCapacity(); ++e)
            if (r.mesh.edgeValid(e))
                used.insert({r.mesh.edgePoint(e, 0), r.mesh.edgePoint(e, 1)});
        double reach = 0.0;
        int loose = 0;
        for (geo::Index p = 0; p < r.mesh.pointCapacity(); ++p)
            if (r.mesh.pointValid(p))
            {
                loose += !used.contains(p);
                reach = std::max(reach, std::hypot(r.mesh.position(p).x, r.mesh.position(p).z));
            }
        CHECK(loose == 0);
        CHECK(reach == doctest::Approx(12.0).epsilon(0.01));
    }
}

TEST_CASE("the remesh method picks patches or the flow")
{
    const geo::Mesh disc = steppedDisc();
    retopo::QuadRemeshOptions o;
    o.targetFaces = 1500;
    o.sharpAngle = 30.0;
    SUBCASE("patches are laid when asked for")
    {
        o.method = retopo::RemeshMethod::Patches;
        const retopo::QuadRemeshResult r = retopo::quadRemesh(disc, o);
        REQUIRE(r.ok());
        CHECK(r.layout == "patches");
        CHECK(r.symmetryAxis < 0);
    }
    SUBCASE("flow never lays patches")
    {
        o.method = retopo::RemeshMethod::Flow;
        const retopo::QuadRemeshResult r = retopo::quadRemesh(disc, o);
        REQUIRE(r.ok());
        for (const retopo::RemeshAttempt& a : r.attempts)
            CHECK(a.layout != "patches");
    }
    SUBCASE("patches say why when they give way to the flow")
    {
        o.method = retopo::RemeshMethod::Patches;
        const retopo::QuadRemeshResult r = retopo::quadRemesh(geo::makePlane({.width = 20.0, .depth = 20.0, .subdivX = 8, .subdivZ = 8}), o);
        REQUIRE(r.ok());
        CHECK(r.layout != "patches");
        CHECK(!r.notes.empty());
    }
}

TEST_CASE("hard surface keeps closed crease loops with no corners as edge loops")
{
    // The rims' polygons are 48-gons: their own loop measures their perimeter, not the circle's.
    const double chord48 = 48.0 * 2.0 * std::sin(glm::pi<double>() / 48.0);
    SUBCASE("short wide cylinder")
    {
        retopo::QuadRemeshResult r = remeshHard(geo::makeCylinder({.radius = 12.0, .height = 3.0, .subdivAxis = 48, .capFill = geo::CapFill::Ngon}), 1500);
        REQUIRE(r.ok());
        MESSAGE(r.metrics.summary());
        for (double y : {-1.5, 1.5})
            CHECK(rimLoop(r.mesh, 12.0, y) > 0.97 * 12.0 * chord48);
    }
    SUBCASE("stepped disc")
    {
        retopo::QuadRemeshResult r = remeshHard(steppedDisc(), 1500);
        REQUIRE(r.ok());
        MESSAGE(r.metrics.summary());
        CHECK(rimLoop(r.mesh, 12.0, 0.0) > 0.97 * 12.0 * chord48);
        CHECK(rimLoop(r.mesh, 12.0, 3.0) > 0.97 * 12.0 * chord48);
        CHECK(rimLoop(r.mesh, 7.0, 3.0) > 0.97 * 7.0 * chord48);
        CHECK(rimLoop(r.mesh, 7.0, 6.0) > 0.97 * 7.0 * chord48);
    }
}

namespace
{
/** A box with a row of round holes straight through it from top to bottom. */
geo::Mesh drilledPlate()
{
    const geo::Mesh box = geo::makeCube({.width = 20.0, .height = 2.0, .depth = 8.0});
    const geo::Mesh drill = geo::makeCylinder({.radius = 1.5, .height = 6.0, .subdivAxis = 32, .capFill = geo::CapFill::Ngon});
    std::vector<scene::BooleanOperand> ops{{&box, glm::dmat4(1.0)}};
    for (double x : {-6.0, 0.0, 6.0})
        ops.push_back({&drill, glm::translate(glm::dmat4(1.0), glm::dvec3(x, 0.0, 0.0))});
    scene::BooleanOptions bo;
    bo.op = scene::BooleanOp::Difference;
    return scene::meshBoolean(ops, glm::dmat4(1.0), bo).mesh;
}
} // namespace

TEST_CASE("hard surface patches turn only where the shape does")
{
    SUBCASE("a drilled plate: a ring round every hole, four poles each side of it")
    {
        const retopo::QuadRemeshResult r = remeshHard(drilledPlate(), 1500);
        REQUIRE(r.ok());
        MESSAGE(r.metrics.summary());
        CHECK(r.layout == "patches");
        CHECK(r.defects == 0);
        CHECK(r.metrics.triangles + r.metrics.ngons == 0);
        // Eight box corners and four poles at each of the six rims, and room for a couple of pairs more.
        CHECK(r.metrics.irregular <= 8 + 6 * 4 + 8);
        CHECK(std::abs(double(r.mesh.numFaces()) / 1500.0 - 1.0) <= 0.15);
        for (double y : {-1.0, 1.0})
            for (double x : {-6.0, 0.0, 6.0})
            {
                double length = 0.0;
                for (geo::Index e = 0; e < r.mesh.edgeCapacity(); ++e)
                    if (r.mesh.edgeValid(e))
                    {
                        const glm::dvec3 a = r.mesh.position(r.mesh.edgePoint(e, 0)), b = r.mesh.position(r.mesh.edgePoint(e, 1));
                        auto on = [&](const glm::dvec3& p) { return std::abs(p.y - y) < 1e-3 && std::abs(std::hypot(p.x - x, p.z) - 1.5) < 0.02; };
                        length += on(a) && on(b) ? glm::distance(a, b) : 0.0;
                    }
                CHECK(length > 0.94 * 2.0 * glm::pi<double>() * 1.5);
            }
    }
    SUBCASE("an O-ring thinner than a quad: rows straight across it")
    {
        const retopo::QuadRemeshResult r = remeshHard(geo::makeTorus({.radius = 50.0, .sectionRadius = 1.0, .subdivAxis = 48, .subdivHeight = 8}), 700);
        REQUIRE(r.ok());
        MESSAGE(r.metrics.summary());
        CHECK(r.defects == 0);
        CHECK(r.metrics.triangles + r.metrics.ngons == 0);
        CHECK(r.metrics.irregular <= 16);
    }
    SUBCASE("the same mesh comes out the same every time")
    {
        const geo::Mesh plate = drilledPlate();
        const retopo::QuadRemeshResult a = remeshHard(plate, 900), b = remeshHard(plate, 900);
        REQUIRE(a.ok());
        REQUIRE(a.mesh.pointCapacity() == b.mesh.pointCapacity());
        REQUIRE(a.mesh.numFaces() == b.mesh.numFaces());
        int moved = 0;
        for (geo::Index p = 0; p < a.mesh.pointCapacity(); ++p)
            moved += a.mesh.position(p) != b.mesh.position(p);
        CHECK(moved == 0);
    }
}

TEST_CASE("a torus, with no poles, comes out as a clean grid")
{
    retopo::QuadRemeshResult r = remesh(geo::makeTorus({.subdivAxis = 64, .subdivHeight = 32}), 800);
    REQUIRE(r.ok());
    MESSAGE(r.metrics.summary());
    CHECK(r.metrics.irregular == 0);
}

namespace
{
/** Points whose mirror image across the axis isn't a point. */
int pointsWithNoImage(const geo::Mesh& m, int axis)
{
    std::vector<glm::dvec3> pts;
    for (geo::Index p = 0; p < m.pointCapacity(); ++p)
        if (m.pointValid(p))
            pts.push_back(m.position(p));
    return int(std::count_if(pts.begin(), pts.end(), [&](glm::dvec3 p) {
        p[axis] = -p[axis];
        return std::none_of(pts.begin(), pts.end(), [&](const glm::dvec3& q) { return glm::distance(p, q) < 1e-6; });
    }));
}
} // namespace

TEST_CASE("a symmetric remesh mirrors its half with one straight loop down the middle")
{
    geo::Mesh m = geo::makeSphere({.radius = 50.0, .subdivAxis = 48, .subdivHeight = 48});
    retopo::QuadRemeshResult r = remesh(m, 800, 0);
    REQUIRE(r.ok());
    MESSAGE(r.metrics.summary());
    CHECK(r.defects == 0);
    CHECK(pointsWithNoImage(r.mesh, 0) == 0);
}

TEST_CASE("mirrored hard surface patches match exactly and meet in one loop")
{
    retopo::QuadRemeshOptions o;
    o.targetFaces = 1500;
    o.sharpAngle = 30.0;
    o.method = retopo::RemeshMethod::Patches;
    auto check = [](const retopo::QuadRemeshResult& r, int axis) {
        REQUIRE(r.ok());
        MESSAGE(r.metrics.summary());
        CHECK(r.layout == "patches");
        CHECK(r.symmetryAxis == axis);
        CHECK(r.defects == 0);
        CHECK(pointsWithNoImage(r.mesh, axis) == 0);
        // The plane is crossed by whole edges only, two at each of its points.
        std::map<geo::Index, int> onPlane;
        int crossing = 0;
        for (geo::Index e = 0; e < r.mesh.edgeCapacity(); ++e)
        {
            if (!r.mesh.edgeValid(e))
                continue;
            const geo::Index a = r.mesh.edgePoint(e, 0), b = r.mesh.edgePoint(e, 1);
            const double x = r.mesh.position(a)[axis], y = r.mesh.position(b)[axis];
            crossing += x * y < 0.0;
            if (x == 0.0 && y == 0.0)
            {
                ++onPlane[a];
                ++onPlane[b];
            }
        }
        CHECK(crossing == 0);
        CHECK(!onPlane.empty());
        for (const auto& [p, edges] : onPlane)
            CHECK(edges == 2);
    };
    SUBCASE("a drilled plate, its middle hole cut in half")
    {
        o.symmetryAxis = 0;
        check(retopo::quadRemesh(drilledPlate(), o), 0);
    }
    SUBCASE("a stepped disc")
    {
        o.symmetryAxis = 2;
        check(retopo::quadRemesh(steppedDisc(), o), 2);
    }
    SUBCASE("automatic symmetry")
    {
        o.autoSymmetry = true;
        const retopo::QuadRemeshResult r = retopo::quadRemesh(drilledPlate(), o);
        REQUIRE(r.symmetryAxis >= 0);
        check(r, r.symmetryAxis);
    }
}

TEST_CASE("zz flow corpus timing" * doctest::skip())
{
    // One corpus case per run, by index: lila_retopo_tests -tc="zz flow corpus timing" -ns, with LILA_CORPUS_CASE=n.
    const char* which = std::getenv("LILA_CORPUS_CASE");
    if (!which)
        return;
    std::vector<corpus::Case> cases = corpus::all();
    size_t i = size_t(std::atoi(which));
    if (i >= cases.size())
        return;
    auto start = std::chrono::steady_clock::now();
    retopo::QuadRemeshResult r = remesh(cases[i].mesh, 600);
    double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    std::printf("%s: %.2f s %s, %d defects\n", cases[i].name.c_str(), s, r.ok() ? r.metrics.summary().c_str() : r.error.c_str(), r.defects);
    if (const char* out = std::getenv("LILA_AB_OUT"))
        std::ofstream(out) << geo::writeObj(r.mesh);
    if (const char* src = std::getenv("LILA_AB_SRC"))
        std::ofstream(src) << geo::writeObj(cases[i].mesh);
}

TEST_CASE("zz remesh obj" * doctest::skip())
{
    // LILA_AB_OBJ=world-space obj, LILA_AB_MATRIX=its world matrix (16 numbers, column major), LILA_AB_FACES, LILA_AB_SYM, LILA_AB_OUT=result obj.
    const char* path = std::getenv("LILA_AB_OBJ");
    if (!path)
        return;
    geo::ObjReadResult read = geo::readObjFile(path);
    REQUIRE(read.ok());
    geo::Mesh m = read.objects.front().mesh;
    if (const char* mat = std::getenv("LILA_AB_MATRIX"))
    {
        std::istringstream in(mat);
        glm::dmat4 w(1.0);
        for (int c = 0; c < 4; ++c)
            for (int r = 0; r < 4; ++r)
                in >> w[c][r];
        glm::dmat4 inv = glm::inverse(w);
        for (glm::dvec3& p : m.positions())
            p = glm::dvec3(inv * glm::dvec4(p, 1.0));
    }
    retopo::QuadRemeshOptions o;
    o.targetFaces = std::getenv("LILA_AB_FACES") ? std::atoi(std::getenv("LILA_AB_FACES")) : 500;
    o.symmetryAxis = std::getenv("LILA_AB_SYM") ? std::atoi(std::getenv("LILA_AB_SYM")) : -1;
    o.resolveGaps = !std::getenv("LILA_NO_GAPS");
    o.useHardEdges = !std::getenv("LILA_NO_HARD");
    if (const char* a = std::getenv("LILA_AB_ADAPT"))
        o.adaptivity = std::atof(a);
    if (const char* a = std::getenv("LILA_AB_AROUND"))
        o.edgesAround = std::atoi(a);
    if (const char* a = std::getenv("LILA_AB_SHARP"))
        o.sharpAngle = std::atof(a);
    if (std::getenv("LILA_AB_GRID"))
        o.method = retopo::RemeshMethod::Grid;
    if (const char* t = std::getenv("LILA_AB_TOL"))
        o.countTolerance = std::atof(t);
    const auto started = std::chrono::steady_clock::now();
    retopo::QuadRemeshResult r = retopo::quadRemesh(m, o);
    const double took = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    std::printf("%s, %d defects, %s, %.2f s\n", r.ok() ? r.metrics.summary().c_str() : r.error.c_str(), r.defects, r.layout.c_str(), took);
    for (const retopo::RemeshAttempt& at : r.attempts)
        std::printf("  %s %u faces %d defects %u irregular\n", at.layout.c_str(), unsigned(at.faces), at.defects, unsigned(at.irregular));
    if (const char* out = std::getenv("LILA_AB_OUT"))
        std::ofstream(out) << geo::writeObj(r.mesh);
}

TEST_CASE("quad remesh gives up past its timeout and says how far it got")
{
    retopo::QuadRemeshOptions o{.targetFaces = 4000};
    o.timeout = 1e-6;
    retopo::QuadRemeshResult r = retopo::quadRemesh(geo::makeSphere({.radius = 50.0, .subdivAxis = 96, .subdivHeight = 96}), o);
    REQUIRE(!r.ok());
    MESSAGE(r.error);
    CHECK(r.error.rfind("gave up after", 0) == 0);
    CHECK(r.mesh.numFaces() == 0);
}
