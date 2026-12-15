#include <doctest/doctest.h>

#include "TestUtil.h"

#include "scene/Graph.h"
#include "retopo/TopologyCommands.h"
#include "scene/Modifiers.h"

using namespace lila;
using namespace testutil;

TEST_CASE("editBakes says a generator would be baked, and asking leaves it in place")
{
    run("newScene");
    const std::string live = run("polyCube", {{"name", "Live"}})[0];
    const std::string plain = run("polyCube", {{"name", "Plain"}, {"generator", false}})[0];
    scene::Graph& g = scene::Graph::current();
    const scene::NodeId liveId = g.find(live)->id(), plainId = g.find(plain)->id();
    const size_t nodes = g.nodes().size();

    CHECK(scene::modifiers::editBakes(g, liveId));
    CHECK_FALSE(scene::modifiers::editBakes(g, plainId));
    CHECK(g.nodes().size() == nodes);

    scene::modifiers::editPlug(g, liveId);
    CHECK_FALSE(scene::modifiers::editBakes(g, liveId));
}

TEST_CASE("reading a mesh's retopo constructs never bakes its generator")
{
    run("newScene");
    const std::string live = run("polyCube", {{"name", "LiveRetopo"}})[0];
    scene::Graph& g = scene::Graph::current();
    const scene::Node& n = *g.find(live);
    const size_t nodes = g.nodes().size();
    CHECK(retopo::retopoConstructs(g, n).empty());
    CHECK(scene::modifiers::editBakes(g, n.id()));
    CHECK(g.nodes().size() == nodes);
}
