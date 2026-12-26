#include <doctest/doctest.h>

#include "TestUtil.h"

#include "geo/Mesh.h"
#include "scene/Components.h"
#include "scene/Graph.h"
#include "scene/Isolation.h"
#include "scene/MeshNodes.h"
#include "scene/Modifiers.h"
#include "ui/Camera.h"
#include "ui/PaintSelect.h"

using namespace lila;
using namespace lila::ui;
using dockstest::run;

namespace
{
ViewInfo paintFrontView()
{
    Camera cam;
    cam.yaw = 0.0;
    cam.pitch = 0.0;
    cam.distance = 300.0;
    ViewInfo v;
    v.view = cam.view();
    v.proj = cam.proj(1.0);
    v.eye = cam.eye();
    v.width = 400;
    v.height = 400;
    return v;
}

scene::MeshPtr cageOf(scene::NodeId id)
{
    scene::Graph& g = scene::Graph::current();
    g.evaluate();
    return scene::modifiers::cage(g, id);
}
} // namespace

TEST_CASE("the selection brush takes the nearest surface and nothing behind it")
{
    dockstest::registerTexGraphUi();
    run("newScene");
    const std::string front = run("polySphere", {{"radius", 40}})[0];
    const std::string back = run("polySphere", {{"radius", 60}})[0];
    run("move", {{"args", {back}}, {"by", {0, 0, -150}}});
    run("select", {{"args", {front, back}}});
    scene::Graph& g = scene::Graph::current();
    const scene::NodeId frontId = g.find(front)->id(), backId = g.find(back)->id();
    const ViewInfo view = paintFrontView();
    for (auto mode : {scene::ComponentMode::Vertex, scene::ComponentMode::Edge, scene::ComponentMode::Face})
    {
        CAPTURE(int(mode));
        scene::components::setMode(mode);
        const auto under = paintSelect::componentsUnder(view, {200, 200}, 25.0);
        REQUIRE(under.contains(frontId));
        CHECK(!under.at(frontId).empty());
        CHECK(!under.contains(backId));
        for (uint32_t id : under.at(frontId))
            CHECK(paintSelect::frontFacing(*cageOf(frontId), glm::dmat4(1.0), mode, id, view));
    }

    // With the front sphere moved aside the same circle reaches the one behind.
    run("move", {{"args", {front}}, {"by", {500, 0, 0}}});
    CHECK(paintSelect::componentsUnder(view, {200, 200}, 25.0).contains(backId));
    scene::components::setMode(scene::ComponentMode::Object);
}

TEST_CASE("the selection brush reaches past faces isolated away")
{
    dockstest::registerTexGraphUi();
    run("newScene");
    const std::string name = run("polyCube", {{"width", 100}, {"height", 100}, {"depth", 100}})[0];
    const scene::NodeId id = scene::Graph::current().find(name)->id();
    run("select", {{"args", {name}}});
    // Flipped, the back face is turned to the camera but hidden behind the front one.
    run("polyFlip");
    const scene::MeshPtr m = cageOf(id);
    geo::Index back = geo::kInvalid;
    for (geo::Index f = 0; f < m->faceCapacity(); ++f)
        if (m->faceValid(f) && m->faceCentroid(f).z < -49.0)
            back = f;
    REQUIRE(back != geo::kInvalid);
    scene::components::setMode(scene::ComponentMode::Face);
    const ViewInfo view = paintFrontView();
    CHECK(paintSelect::componentsUnder(view, {200, 200}, 20.0).empty());

    scene::isolation::Set set;
    set.partial[id] = {{back}, m->faceCapacity()};
    set.nodes.insert(id);
    set.touch();
    scene::isolation::setActiveProvider([&] { return &set; });
    const auto under = paintSelect::componentsUnder(view, {200, 200}, 20.0);
    scene::isolation::setActiveProvider({});
    REQUIRE(under.contains(id));
    for (uint32_t f : under.at(id))
        CHECK(f == back);
    scene::components::setMode(scene::ComponentMode::Object);
}
