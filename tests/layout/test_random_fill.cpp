#include "geo/Primitives.h"
#include "layout/RandomFill.h"
#include "layout/Resolve.h"

#include <doctest/doctest.h>

#include <memory>

using namespace lila;
using namespace lila::layout;

namespace
{
size_t panelCount(const PanelLayout& l, const std::shared_ptr<const geo::Mesh>& mesh)
{
    return Resolved::build(l, mesh)->panels().size();
}
} // namespace

TEST_CASE("fillRandom outlines a cube's sides and cuts them into more panels")
{
    auto cube = std::make_shared<const geo::Mesh>(geo::makeCube({.width = 100, .height = 100, .depth = 100, .subdivX = 4, .subdivY = 4, .subdivZ = 4}));
    Surface surface(*cube);
    EditContext ctx{surface, 0.5, 0.5};

    PanelLayout outline = PanelLayout::withDefaultSets();
    RandomFillOptions only;
    only.levels = 0; // no cuts: lines only on the sharp edges
    fillRandom(outline, ctx, only);
    CHECK(panelCount(outline, cube) == 6);

    PanelLayout cut = PanelLayout::withDefaultSets();
    RandomFillOptions o;
    o.seed = 5;
    const EditResult r = fillRandom(cut, ctx, o);
    CHECK(r.changed);
    CHECK(r.note.empty());
    CHECK(panelCount(cut, cube) > 12);

    // One cut across each side, through its middle: twelve panels.
    PanelLayout halves = PanelLayout::withDefaultSets();
    RandomFillOptions once;
    once.levels = 1;
    once.minPanel = 0.5;
    fillRandom(halves, ctx, once);
    CHECK(panelCount(halves, cube) == 12);
}

TEST_CASE("fillRandom is the same for a seed and differs for another")
{
    auto plane = std::make_shared<const geo::Mesh>(geo::makePlane({100.0, 100.0, 20, 20}));
    Surface surface(*plane);
    EditContext ctx{surface, 0.5, 0.5};
    auto runs = [&](uint32_t seed) {
        PanelLayout l = PanelLayout::withDefaultSets();
        RandomFillOptions o;
        o.seed = seed;
        fillRandom(l, ctx, o);
        return l.toJson().dump();
    };
    CHECK(runs(2) == runs(2));
    CHECK(runs(2) != runs(3));
}

TEST_CASE("fillRandom leaves a side that bends too far uncut and says so")
{
    auto sphere = std::make_shared<const geo::Mesh>(geo::makeSphere({.radius = 50.0}));
    Surface surface(*sphere);
    EditContext ctx{surface, 0.5, 0.5};
    PanelLayout l = PanelLayout::withDefaultSets();
    const EditResult r = fillRandom(l, ctx, {});
    CHECK(!r.note.empty());
}


TEST_CASE("fillRandom on a cube of single quads")
{
    auto cube = std::make_shared<const geo::Mesh>(geo::makeCube({.width = 100, .height = 100, .depth = 100}));
    Surface surface(*cube);
    EditContext ctx{surface, surface.size() / 200.0};
    PanelLayout l = PanelLayout::withDefaultSets();
    RandomFillOptions o;
    o.levels = 1;
    o.outlineSharpEdges = false;
    MESSAGE("start");
    fillRandom(l, ctx, o);
    MESSAGE("cuts only done " << l.runs.size());
    PanelLayout l2 = PanelLayout::withDefaultSets();
    RandomFillOptions only;
    only.levels = 0;
    fillRandom(l2, ctx, only);
    MESSAGE("outline only done " << l2.runs.size());
    PanelLayout l3 = PanelLayout::withDefaultSets();
    fillRandom(l3, ctx, {});
    CHECK(panelCount(l3, cube) > 6);
}
