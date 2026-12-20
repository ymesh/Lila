#include <doctest/doctest.h>

#include "TestUtil.h"
#include "core/MainQueue.h"
#include "geo/Manifold.h"
#include "scene/Diagnostics.h"
#include "scene/Graph.h"
#include "scene/ManifoldInput.h"
#include "scene/MeshNodes.h"

using namespace lila;
using namespace lila::scene;
using namespace testutil;

namespace
{
/** A 1 x 2 x 1 column made of two boxes that keep the face between them, so its four middle edges have three faces. */
std::string columnWithWall(bool wall)
{
    nlohmann::json points = nlohmann::json::array();
    for (int y = 0; y < 3; ++y)
        for (auto [x, z] : {std::pair{0, 0}, {1, 0}, {1, 1}, {0, 1}})
            points.push_back({double(x), double(y), double(z)});
    nlohmann::json faces = {{0, 1, 2, 3}, {8, 11, 10, 9}};
    for (int level = 0; level < 2; ++level)
        for (int i = 0; i < 4; ++i)
        {
            const int a = level * 4 + i, b = level * 4 + (i + 1) % 4;
            faces.push_back({a, a + 4, b + 4, b});
        }
    if (wall)
        faces.push_back({4, 5, 6, 7});
    return run("createMesh", {{"points", points}, {"faces", faces}, {"name", wall ? "Walled" : "Clean"}}).get<std::string>();
}

size_t warnings(const std::string& name)
{
    mainq::drain();
    const Node* n = Graph::current().find(name);
    if (!n)
        return 0;
    size_t out = 0;
    for (const diagnostics::Issue* i : diagnostics::issuesOf(n->id()))
        out += i->source == manifoldInput::kSource;
    return out;
}
} // namespace

TEST_CASE("manifold: findNonManifold finds the edges and points around an inner wall")
{
    run("newScene");
    Graph& g = Graph::current();
    const std::string walled = columnWithWall(true), clean = columnWithWall(false);
    const MeshPtr a = std::get<MeshPtr>(g.value({g.find(walled)->id(), MeshNode::kOutMesh, -1}));
    const MeshPtr b = std::get<MeshPtr>(g.value({g.find(clean)->id(), MeshNode::kOutMesh, -1}));
    REQUIRE(a);
    REQUIRE(b);
    const geo::NonManifold bad = geo::findNonManifold(*a);
    CHECK(bad.edges.size() == 4);
    CHECK(bad.points.size() == 4);
    CHECK(bad.touching == 0);
    CHECK(geo::findNonManifold(*b).empty());
}

TEST_CASE("manifold: a bevel modifier over non-manifold input warns until it is turned off")
{
    run("newScene");
    const std::string walled = columnWithWall(true), clean = columnWithWall(false);
    const std::string walledMod = run("autoBevel", {{"args", {walled}}}).at(0).get<std::string>();
    run("autoBevel", {{"args", {clean}}});
    CHECK(warnings(walled) == 1);
    CHECK(warnings(clean) == 0);

    run("setAttr", {{"args", {walledMod + ".enabled", false}}});
    CHECK(warnings(walled) == 0);
    run("undo");
    CHECK(warnings(walled) == 1);

    run("removeModifier", {{"args", {walledMod}}});
    CHECK(warnings(walled) == 0);
}
