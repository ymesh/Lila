#include <doctest/doctest.h>

#include "TestUtil.h"

#include "geo/Debevel.h"
#include "geo/FoldEdges.h"
#include "geo/Ops.h"
#include "geo/Primitives.h"
#include "scene/Debevel.h"
#include "scene/Graph.h"
#include "scene/MeshNodes.h"

using namespace lila;
using geo::Index;
using json = nlohmann::json;
using namespace testutil;

namespace
{
std::vector<Index> validEdges(const geo::Mesh& m)
{
    std::vector<Index> out;
    for (Index e = 0; e < m.edgeCapacity(); ++e)
        if (m.edgeValid(e))
            out.push_back(e);
    return out;
}

geo::Mesh bevelled(geo::Mesh m, std::span<const Index> edges, double offset, int segments, double profile = 0.5)
{
    geo::BevelOptions o;
    o.offset = offset;
    o.segments = segments;
    o.profile = profile;
    geo::bevelEdges(m, edges, o);
    m.compact();
    return m;
}

/** Largest distance from a point of a to the nearest point of b. */
double farthest(const geo::Mesh& a, const geo::Mesh& b)
{
    double worst = 0.0;
    for (Index p = 0; p < a.pointCapacity(); ++p)
    {
        if (!a.pointValid(p))
            continue;
        double best = 1e30;
        for (Index q = 0; q < b.pointCapacity(); ++q)
            if (b.pointValid(q))
                best = std::min(best, glm::length(a.position(p) - b.position(q)));
        worst = std::max(worst, best);
    }
    return worst;
}

geo::Mesh cube10() { return geo::makeCube({.width = 10, .height = 10, .depth = 10}); }

/** An L-shaped profile 1 cm thick with 10 cm legs, extruded 10 cm along z: convex and concave folds and a thin part. */
geo::Mesh debevelBracket()
{
    const glm::dvec2 profile[6] = {{0, 0}, {10, 0}, {10, 1}, {1, 1}, {1, 10}, {0, 10}};
    std::vector<glm::dvec3> pts;
    for (double z : {0.0, 10.0})
        for (const glm::dvec2& p : profile)
            pts.push_back({p.x, p.y, z});
    std::vector<Index> sizes, idx;
    sizes.push_back(6);
    for (Index i = 6; i-- > 0;)
        idx.push_back(i);
    sizes.push_back(6);
    for (Index i = 0; i < 6; ++i)
        idx.push_back(6 + i);
    for (Index i = 0; i < 6; ++i)
    {
        const Index j = (i + 1) % 6;
        sizes.push_back(4);
        for (Index k : {i, j, 6 + j, 6 + i})
            idx.push_back(k);
    }
    return geo::Mesh::fromPolygons(pts, sizes, idx);
}
} // namespace

TEST_CASE("debevel restores a cube bevelled on every edge")
{
    const geo::Mesh cube = cube10();
    for (int segments : {1, 3})
    {
        CAPTURE(segments);
        const geo::Mesh soft = bevelled(cube, validEdges(cube), 0.5, segments);
        REQUIRE(soft.numFaces() > 6);
        geo::DebevelResult r;
        const geo::Mesh sharp = geo::debevel(soft, {}, &r);
        CHECK(sharp.numFaces() == 6);
        CHECK(sharp.numPoints() == 8);
        CHECK(sharp.numEdges() == 12);
        CHECK(farthest(sharp, cube) < 1e-6);
        CHECK(r.edges.size() == 12);
        CHECK(r.skipped == 0);
        CHECK(r.segments == segments);
        CHECK(r.width == doctest::Approx(0.5).epsilon(0.01));
        CHECK(sharp.validate(geo::kValidateDefault).empty());
        auto hard = sharp.edgeAttrs().get<bool>(geo::attr::kHard);
        REQUIRE(!hard.empty());
        for (Index e : r.edges)
            CHECK(hard[e]);
    }
}

TEST_CASE("debevel restores a single bevelled edge and reads a chamfer as straight")
{
    const geo::Mesh cube = cube10();
    const Index edge = validEdges(cube).front();
    const geo::Mesh soft = bevelled(cube, std::span(&edge, 1), 1.0, 2, 0.25);
    geo::DebevelResult r;
    const geo::Mesh sharp = geo::debevel(soft, {}, &r);
    CHECK(sharp.numFaces() == 6);
    CHECK(sharp.numPoints() == 8);
    CHECK(farthest(sharp, cube) < 1e-6);
    CHECK(r.strips == 1);
    CHECK(r.edges.size() == 1);
    CHECK(r.profile == 0.25);
}

TEST_CASE("debevel restores a subdivided cube, whose sides are several coplanar faces")
{
    const geo::Mesh cube = geo::makeCube({.width = 10, .height = 10, .depth = 10, .subdivX = 3, .subdivY = 2, .subdivZ = 3});
    const geo::Mesh soft = bevelled(cube, geo::foldEdges(cube), 0.4, 2);
    geo::DebevelResult r;
    const geo::Mesh sharp = geo::debevel(soft, {}, &r);
    CHECK(sharp.numFaces() == cube.numFaces());
    CHECK(sharp.numPoints() == cube.numPoints());
    CHECK(farthest(sharp, cube) < 1e-6);
    CHECK(r.skipped == 0);
}

TEST_CASE("debevel restores convex and concave folds on a thin bracket")
{
    const geo::Mesh bracket = debevelBracket();
    for (int segments : {1, 3})
    {
        CAPTURE(segments);
        const geo::Mesh soft = bevelled(bracket, validEdges(bracket), 0.2, segments);
        geo::DebevelOptions o;
        o.maxWidth = 0.6;
        geo::DebevelResult r;
        const geo::Mesh sharp = geo::debevel(soft, o, &r);
        CHECK(sharp.numFaces() == bracket.numFaces());
        CHECK(sharp.numPoints() == bracket.numPoints());
        CHECK(farthest(sharp, bracket) < 1e-6);
        CHECK(r.edges.size() == bracket.numEdges());
        CHECK(r.skipped == 0);
    }
}

TEST_CASE("debevel restores a cylinder's rounded cap rims")
{
    const geo::Mesh cyl = geo::makeCylinder({.radius = 10, .height = 20, .subdivAxis = 24});
    std::vector<Index> rims;
    for (Index e : validEdges(cyl))
        if (std::abs(std::abs(cyl.position(cyl.edgePoint(e, 0)).y - cyl.position(cyl.edgePoint(e, 1)).y)) < 1e-9 &&
            glm::length(glm::dvec2(cyl.position(cyl.edgePoint(e, 0)).x, cyl.position(cyl.edgePoint(e, 0)).z)) > 9.0 &&
            glm::length(glm::dvec2(cyl.position(cyl.edgePoint(e, 1)).x, cyl.position(cyl.edgePoint(e, 1)).z)) > 9.0)
            rims.push_back(e);
    REQUIRE(rims.size() == 48);
    const geo::Mesh soft = bevelled(cyl, rims, 0.5, 2);
    geo::DebevelResult r;
    const geo::Mesh sharp = geo::debevel(soft, {}, &r);
    CHECK(sharp.numPoints() == cyl.numPoints());
    CHECK(sharp.numFaces() == cyl.numFaces());
    CHECK(farthest(sharp, cyl) < 1e-6);
    CHECK(r.edges.size() == 48);
}

TEST_CASE("debevel leaves sharp meshes, thin parts and hand-removed strips alone")
{
    const geo::Mesh cube = cube10();
    geo::DebevelResult r;
    CHECK(geo::debevel(cube, {}, &r).numFaces() == 6);
    CHECK(r.strips == 0);
    CHECK(r.faces.empty());

    // A 1 cm thick slab: its edge faces are narrow but fold 180 degrees between faces that face away from each other.
    const geo::Mesh slab = geo::makeCube({.width = 10, .height = 1, .depth = 10});
    CHECK(geo::debevel(slab, {}, &r).numFaces() == 6);
    CHECK(r.strips == 0);

    const Index edge = validEdges(cube).front();
    const geo::Mesh soft = bevelled(cube, std::span(&edge, 1), 1.0, 1);
    geo::debevel(soft, {}, &r);
    REQUIRE(r.faces.size() == 1);
    const Index strip = r.faces.front();
    geo::DebevelOptions keep;
    keep.removeFaces = std::span(&strip, 1);
    CHECK(geo::debevel(soft, keep, &r).numFaces() == soft.numFaces());
    CHECK(r.strips == 0);

    // Too wide for the limit: skipped, then taken when picked by hand.
    geo::DebevelOptions narrow;
    narrow.maxWidth = 0.5;
    CHECK(geo::debevel(soft, narrow, &r).numFaces() == soft.numFaces());
    narrow.addFaces = std::span(&strip, 1);
    CHECK(geo::debevel(soft, narrow, &r).numFaces() == 6);
}

TEST_CASE("face matcher finds faces after the mesh is rebuilt")
{
    const geo::Mesh cube = cube10();
    const Index edge = validEdges(cube).front();
    const geo::Mesh soft = bevelled(cube, std::span(&edge, 1), 1.0, 1);
    std::vector<geo::FaceRef> refs;
    for (Index f = 0; f < soft.faceCapacity(); ++f)
        refs.push_back(geo::faceRef(soft, f));
    geo::Mesh moved = soft;
    // Rebuild with the faces in reverse order, so ids no longer line up.
    geo::Mesh rebuilt;
    for (Index p = 0; p < moved.pointCapacity(); ++p)
        rebuilt.addPoint(moved.position(p));
    for (Index f = moved.faceCapacity(); f-- > 0;)
        rebuilt.addFace(moved.facePoints(f));
    geo::FaceMatcher matcher(rebuilt);
    for (const geo::FaceRef& ref : refs)
    {
        const Index f = matcher.find(ref, false);
        REQUIRE(f != geo::kInvalid);
        CHECK(glm::length(rebuilt.faceCentroid(f) - ref.centroid) < 1e-9);
    }
}

namespace
{
int meshFaces(const std::string& name)
{
    scene::Graph& gr = scene::Graph::current();
    gr.evaluate();
    return int(gr.find(name)->as<scene::MeshPtr>(scene::MeshNode::kOutMesh)->numFaces());
}
} // namespace

TEST_CASE("debevel command swaps a baked bevel for a live one, and Edit Strips overrides it")
{
    run("newScene");
    const std::string cube = run("polyCube", {{"width", 10.0}, {"height", 10.0}, {"depth", 10.0}})[0];
    run("autoBevel", {{"args", {cube}}, {"offset", 0.5}, {"segments", 2}});
    run("bakeModifierStack", {{"args", {cube}}});
    const int baked = meshFaces(cube);
    REQUIRE(baked > 6);

    json r = run("debevel", {{"args", {cube}}});
    REQUIRE(r.size() == 1);
    const std::string mod = r[0]["debevel"], bevel = r[0]["autoBevel"];
    CHECK(r[0]["strips"].get<int>() > 0);
    CHECK(r[0]["skipped"] == 0);
    CHECK(meshFaces(cube) == baked);
    CHECK(run("bevelEdgeInfo", {{"args", {bevel}}})["count"] == 12);
    CHECK(run("getAttr", {{"args", {bevel + ".segments"}}}) == 2);
    CHECK(run("getAttr", {{"args", {bevel + ".offset"}}}).get<double>() == doctest::Approx(0.5).epsilon(0.01));
    run("setAttr", {{"args", {bevel + ".enabled", false}}});
    CHECK(meshFaces(cube) == 6);

    // Deselect everything and apply: every strip is kept.
    run("debevelEditStrips", {{"args", {mod}}});
    CHECK(meshFaces(cube) == baked);
    run("selectComponents", {{"args", {cube}}, {"faces", {json::array({0, 100000})}}, {"deselect", true}});
    run("debevelApplyStrips", {{"args", {mod}}});
    CHECK(run("debevelInfo", {{"args", {mod}}})["strips"] == 0);
    CHECK(meshFaces(cube) == baked);
    run("debevelClearOverrides", {{"args", {mod}}});
    CHECK(meshFaces(cube) == 6);
    run("undo");
    CHECK(meshFaces(cube) == baked);
}

TEST_CASE("debevel picks follow direct edits and go with deleted faces")
{
    run("newScene");
    const std::string cube = run("polyCube", {{"width", 10.0}, {"height", 10.0}, {"depth", 10.0}})[0];
    run("autoBevel", {{"args", {cube}}, {"offset", 0.5}, {"segments", 2}});
    run("bakeModifierStack", {{"args", {cube}}});
    const std::string mod = run("debevel", {{"args", {cube}}})[0]["debevel"];
    run("debevelEditStrips", {{"args", {mod}}});
    run("selectComponents", {{"args", {cube}}, {"faces", {json::array({0, 100000})}}, {"deselect", true}});
    run("debevelApplyStrips", {{"args", {mod}}});

    auto counts = [&] {
        scene::Graph& gr = scene::Graph::current();
        gr.evaluate();
        const scene::Node& n = *gr.find(mod);
        auto o = std::dynamic_pointer_cast<const scene::DebevelOverrides>(n.as<scene::DataPtr>(n.type().attrIndex("overrides")));
        REQUIRE(o);
        return std::pair{int(o->add.size() + o->remove.size()), run("getAttr", {{"args", {mod + ".lostOverrides"}}}).get<int>()};
    };
    const auto [picks, lost] = counts();
    REQUIRE(picks > 3);
    CHECK(lost == 0);

    scene::Graph& gr = scene::Graph::current();
    const scene::Node& n = *gr.find(mod);
    const auto o = std::dynamic_pointer_cast<const scene::DebevelOverrides>(n.as<scene::DataPtr>(n.type().attrIndex("overrides")));
    run("selectComponents", {{"args", {cube}}, {"faces", {o->remove[0].face, o->remove[1].face}}});
    run("deleteComponents");
    CHECK(counts() == std::pair{picks - 2, 0});
    CHECK(run("debevelInfo", {{"args", {mod}}})["strips"] == 0);
    run("undo");
    CHECK(counts() == std::pair{picks, 0});
}
