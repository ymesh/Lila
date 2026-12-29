#include <doctest/doctest.h>

#include "TestUtil.h"

#include "curve/Along.h"
#include "curve/Pipe.h"
#include "curve/Stitch.h"
#include "curve/Sweep.h"
#include "geo/Mesh.h"
#include "geo/Primitives.h"
#include "scene/Anim.h"
#include "scene/Graph.h"

#include <cmath>

using namespace lila;
using namespace lila::curve;
using json = nlohmann::json;
using D3 = glm::dvec3;
using namespace curvetest;

namespace
{
int openRangeEdges(const geo::Mesh& m)
{
    int open = 0;
    for (geo::Index e = 0; e < m.edgeCapacity(); ++e)
        open += m.edgeValid(e) && m.isBoundaryEdge(e) ? 1 : 0;
    return open;
}

/** The largest V on faces of the body, which run 0 to 1 along the whole path. */
float maxBodyV(const geo::Mesh& m)
{
    float v = 0.0f;
    auto uv = m.cornerAttrs().get<glm::vec2>(geo::attr::uvName(0));
    for (geo::Index f = 0; f < m.faceCapacity(); ++f)
        if (m.faceValid(f))
            m.forEachFaceCorner(f, [&](geo::Index c) {
                if (uv[c].x <= 1.0f)
                    v = std::max(v, uv[c].y);
            });
    return v;
}

Spline ring(double r, D3 centre) { return circle(centre, D3(0, 1, 0), r); }
} // namespace

TEST_CASE("path range: a sweep is cut exactly and keeps its UVs, taper and rings")
{
    const Path path = pathFrom(polyline({D3(0), D3(100, 0, 0), D3(100, 0, 100)}));
    SweepOptions o;
    o.startCap = o.endCap = CapMode::Grid;
    o.scale = [](double s) { return 1.0 - s / 400.0; };
    const geo::Mesh whole = sweep(circleProfile(8, 5.0), path, o).mesh;

    o.range = {0.0, 0.25};
    SweepResult r = sweep(circleProfile(8, 5.0), path, o);
    CHECK(r.mesh.validate().empty());
    CHECK(openRangeEdges(r.mesh) == 0);
    CHECK(r.rings.size() == 2);
    CHECK(r.mesh.bounds().max.x == doctest::Approx(50.0));
    CHECK(r.rings.back().scale == doctest::Approx(1.0 - 50.0 / 400.0));
    CHECK(maxBodyV(r.mesh) == doctest::Approx(0.25));
    // The cut near the mitred corner stays square to the pipe.
    o.range = {0.0, 0.45};
    CHECK(sweep(circleProfile(8, 5.0), path, o).mesh.bounds().max.x == doctest::Approx(90.0));

    o.range = {0.25, 0.75};
    r = sweep(circleProfile(8, 5.0), path, o);
    CHECK(r.rings.size() == 3);
    CHECK(r.rings.front().origin.x == doctest::Approx(50.0));
    CHECK(r.rings.back().origin.z == doctest::Approx(50.0));

    o.range = {0.0, 1.0};
    CHECK(sweep(circleProfile(8, 5.0), path, o).mesh.numFaces() == whole.numFaces());
    for (PathRange none : {PathRange{0.0, 0.0}, PathRange{0.6, 0.4}})
    {
        o.range = none;
        CHECK(sweep(circleProfile(8, 5.0), path, o).mesh.numFaces() == 0);
    }
}

TEST_CASE("path range: a closed sweep opens, and splits keep their parts")
{
    const Path loop = pathFrom(ring(50.0, D3(0)));
    SweepOptions o;
    o.startCap = o.endCap = CapMode::Grid;
    CHECK(openRangeEdges(sweep(circleProfile(8, 5.0), loop, o).mesh) == 0);
    // Past the last station, where the loop's closing span is cut.
    for (double end : {0.5, 0.999})
    {
        CAPTURE(end);
        o.range = {0.0, end};
        SweepResult r = sweep(circleProfile(8, 5.0), loop, o);
        CHECK(r.mesh.validate().empty());
        CHECK(openRangeEdges(r.mesh) == 0);
        CHECK(r.rings.back().s == doctest::Approx(loop.length * end));
    }

    SweepOptions split;
    split.splits = {25.0, 50.0, 75.0};
    split.range = {0.6, 0.9};
    SweepResult r = sweep(circleProfile(8, 5.0), pathFrom(polyline({D3(0), D3(100, 0, 0)})), split);
    CHECK(r.parts == 4);
    CHECK(r.rings.front().part == 2);
    CHECK(r.rings.back().part == 3);
}

TEST_CASE("path range: loft, pipe, stitches and copies")
{
    LoftOptions lo;
    lo.samples = 8;
    lo.caps = true;
    lo.smooth = false;
    lo.range = {0.0, 0.25};
    geo::Mesh m = loft({ring(10, D3(0)), ring(10, D3(0, 50, 0)), ring(10, D3(0, 100, 0))}, lo);
    CHECK(m.validate().empty());
    CHECK(openRangeEdges(m) == 0);
    CHECK(m.bounds().max.y == doctest::Approx(25.0));
    CHECK(maxBodyV(m) == doctest::Approx(0.25));
    lo.range = {0.25, 0.75};
    m = loft({ring(10, D3(0)), ring(10, D3(0, 50, 0)), ring(10, D3(0, 100, 0))}, lo);
    CHECK(m.bounds().min.y == doctest::Approx(25.0));
    CHECK(m.bounds().max.y == doctest::Approx(75.0));

    PipeOptions po;
    po.wall = 1.0;
    po.coupling = CouplingKind::Collar;
    po.splitEvery = 25.0;
    CHECK(makePipe(polyline({D3(0), D3(100, 0, 0)}), po).placements.size() == 3);
    po.range = {0.0, 0.6};
    PipeResult pipe = makePipe(polyline({D3(0), D3(100, 0, 0)}), po);
    CHECK(pipe.placements.size() == 2);
    CHECK(openRangeEdges(pipe.mesh) == 0);
    CHECK(pipe.mesh.bounds().max.x == doctest::Approx(60.0));
    // A partial closed tube gets rims at both cuts.
    po.coupling = CouplingKind::None;
    CHECK(openRangeEdges(makePipe(ring(50.0, D3(0)), po).mesh) == 0);

    StitchOptions so;
    auto flat = [](double s, double x) -> std::optional<SurfacePoint> { return SurfacePoint{D3(s, x, 0.0), D3(0, 0, 1)}; };
    const int all = buildStitches(10.0, false, flat, so).stitches;
    so.range = {0.0, 0.5};
    const int half = buildStitches(10.0, false, flat, so).stitches;
    CHECK(half > all / 3);
    CHECK(half < all);
    so.range = {0.0, 0.0};
    CHECK(buildStitches(10.0, false, flat, so).stitches == 0);

    ArrayAlongOptions ao;
    ao.count = 5;
    const Rail rail(polyline({D3(0), D3(100, 0, 0)}));
    const std::vector<ArrayPlacement> full = arrayPlacements(rail, ao, 10.0);
    ao.range = {0.0, 0.5};
    const std::vector<ArrayPlacement> some = arrayPlacements(rail, ao, 10.0);
    REQUIRE(some.size() == 3);
    CHECK(some.back().s0 == doctest::Approx(full[2].s0));
    ao.range = {0.0, 0.0};
    CHECK(arrayPlacements(rail, ao, 10.0).empty());
}

TEST_CASE("path range: keyed pathEnd grows a sweep over time")
{
    run("newScene");
    std::string p = run("curve", {{"type", "poly"}, {"points", pts({D3(0), D3(100, 0, 0)})}, {"name", "Path"}});
    json sw = run("extrude", {{"args", {p}}, {"radius", 2.0}});
    const std::string attr = sw[1].get<std::string>() + ".pathEnd";
    run("setKeyframe", {{"args", {attr}}, {"time", 0.0}, {"value", 0.0}});
    run("setKeyframe", {{"args", {attr}}, {"time", 1.0}, {"value", 1.0}});
    run("currentTime", {{"args", {0.0}}});
    CHECK(meshOf(sw[0])->numFaces() == 0);
    run("currentTime", {{"args", {0.5}}});
    CHECK(meshOf(sw[0])->bounds().max.x == doctest::Approx(50.0));
    run("currentTime", {{"args", {1.0}}});
    CHECK(meshOf(sw[0])->bounds().max.x == doctest::Approx(100.0));

    // The timeline and Delete Key work on the selected mesh, whose keys sit on the sweep that builds it.
    scene::Graph& g = scene::Graph::current();
    const scene::NodeId mesh = g.find(sw[0].get<std::string>())->id();
    CHECK(scene::anim::keyTimes(g, {mesh}) == std::vector<double>{0.0, 1.0});
    run("select", {{"args", {sw[0]}}});
    run("copyKey", {{"time", 1.0}});
    run("pasteKey", {{"time", 2.0}});
    CHECK(scene::anim::keyTimes(g, {mesh}) == std::vector<double>{0.0, 1.0, 2.0});
    CHECK(scene::anim::animatedPlugs(g, mesh).empty());
    run("cutKey", {{"time", 2.0}, {"clear", true}});
    run("cutKey", {{"time", 1.0}, {"clear", true}});
    CHECK(scene::anim::keyTimes(g, {mesh}) == std::vector<double>{0.0});
}

TEST_CASE("keys on everything connected into an object show on its timeline, other objects' keys don't")
{
    run("newScene");
    scene::Graph& g = scene::Graph::current();
    std::string path = run("curve", {{"type", "poly"}, {"points", pts({D3(0), D3(100, 0, 0)})}, {"name", "Path"}});
    json sw = run("extrude", {{"args", {path}}, {"radius", 2.0}});
    const std::string modifier = run("addModifier", {{"args", {sw[0]}}, {"kind", "weightedNormals"}});
    const std::string constraint = run("pointConstraint", {{"args", {path, sw[0]}}});
    auto key = [&](const std::string& attr, double time) { run("setKeyframe", {{"args", {attr}}, {"time", time}, {"value", 1.0}}); };
    const scene::NodeId mesh = g.find(sw[0].get<std::string>())->id();

    key(path + ".translateX", 5.0);
    CHECK(scene::anim::keyTimes(g, {mesh}).empty());

    key(sw[1].get<std::string>() + ".pathEnd", 1.0);
    const auto inputs = scene::anim::connectedInputs(g, mesh);
    for (const std::string& name : {sw[1].get<std::string>(), modifier, constraint})
    {
        CAPTURE(name);
        REQUIRE(g.find(name));
        CHECK(std::ranges::find(inputs, g.find(name)->id()) != inputs.end());
    }
    CHECK(std::ranges::find(inputs, g.find(path)->id()) == inputs.end());
    CHECK(scene::anim::keyTimes(g, {mesh}) == std::vector<double>{1.0});
}
