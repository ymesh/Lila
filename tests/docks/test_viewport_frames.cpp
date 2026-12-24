#include <doctest/doctest.h>

#include "gn/Gn.h"
#include "gn/InstanceView.h"
#include "ops/Command.h"
#include "render/FrameState.h"
#include "retopo/RetopoCommands.h"
#include "scene/Components.h"
#include "scene/Graph.h"
#include "scene/SceneCommands.h"
#include "ui/HudIssues.h"
#include "ui/ViewportHud.h"
#include "ui/ViewportWidget.h"

#include <QApplication>
#include <QMouseEvent>

using namespace lila;
using json = nlohmann::json;

namespace
{
size_t drawsOf(const render::FrameState& s, scene::NodeId id)
{
    size_t n = 0;
    for (const render::MeshDraw& d : s.meshes)
        n += d.node == uint64_t(id);
    return n;
}
} // namespace

TEST_CASE("viewport: a modified mesh's cage wire is laid on only once something shows it")
{
    ops::registerBuiltins();
    scene::types::registerBuiltins();
    scene::registerCommands();
    ops::execute("newScene", json::object());
    const std::string cube = ops::execute("polyCube", {{"name", "Caged"}})[0];
    ops::execute("addModifier", {{"args", {cube}}, {"kind", "subdivision"}});
    ops::execute("select", {{"args", json::array()}});
    scene::Graph& g = scene::Graph::current();
    g.evaluate();
    const scene::NodeId id = g.find(cube)->id();

    ui::ViewportWidget view;
    view.resize(400, 300);
    // Shaded, nothing selected: the surface alone, no wire laid onto the subdivided result.
    const size_t unselected = drawsOf(view.liveFrame(), id);
    CHECK(unselected == 1);

    // Selecting it shows the cage wire, so the next frame builds it.
    ops::execute("select", {{"args", {cube}}});
    const size_t selected = drawsOf(view.liveFrame(), id);
    CHECK(selected > unselected);
}

TEST_CASE("viewport: a geometry-nodes generator on an empty mesh draws its instances")
{
    ops::registerBuiltins();
    scene::types::registerBuiltins();
    scene::registerCommands();
    gn::registerTypes();
    gn::registerCommands();
    ops::execute("newScene", json::object());
    // The way Buildings makes its cells: an empty mesh whose modifier makes geometry beside instances.
    const std::string mesh = ops::execute("createMesh", {{"points", json::array()}, {"faces", json::array()}, {"name", "Cell"}}).get<std::string>();
    auto gnArgs = [](std::initializer_list<json> a) { return json{{"args", json(a)}}; };
    ops::execute("gnCreateGroup", gnArgs({"Gen"}));
    const std::string grid = ops::execute("gnAddNode", gnArgs({"Gen", "MeshGrid"})).get<std::string>();
    const std::string iop = ops::execute("gnAddNode", gnArgs({"Gen", "InstanceOnPoints"})).get<std::string>();
    const std::string cube = ops::execute("gnAddNode", gnArgs({"Gen", "MeshCube"})).get<std::string>();
    const std::string join = ops::execute("gnAddNode", gnArgs({"Gen", "JoinGeometry"})).get<std::string>();
    ops::execute("gnConnect", gnArgs({"Gen", grid + ".mesh", iop + ".points"}));
    ops::execute("gnConnect", gnArgs({"Gen", cube + ".mesh", iop + ".instance"}));
    ops::execute("gnConnect", gnArgs({"Gen", grid + ".mesh", join + ".geometry"}));
    ops::execute("gnConnect", gnArgs({"Gen", iop + ".instances", join + ".geometry"}));
    ops::execute("gnConnect", gnArgs({"Gen", join + ".geometry", "GroupOutput.geometry"}));
    ops::execute("gnApply", gnArgs({mesh, "Gen"}));
    ops::execute("select", {{"args", json::array()}});
    scene::Graph& g = scene::Graph::current();
    g.evaluate();
    const scene::NodeId id = g.find(mesh)->id();
    REQUIRE(gn::instanceViewFor(g, id));

    ui::ViewportWidget view;
    view.resize(400, 300);
    const render::FrameState frame = view.liveFrame();
    size_t placements = 0;
    for (const render::MeshDraw& d : frame.meshes)
        if (d.node == uint64_t(id) && d.instances)
            placements += d.instances->size();
    // The grid's points each carry a cube, drawn instanced next to the grid itself.
    CHECK(drawsOf(frame, id) >= 2);
    CHECK(placements >= 4);
}

TEST_CASE("viewport: object display states of a group reach the draws of the meshes under it")
{
    ops::registerBuiltins();
    scene::types::registerBuiltins();
    scene::registerCommands();
    ops::execute("newScene", json::object());
    const std::string cube = ops::execute("polyCube", {{"name", "Shown"}})[0];
    ops::execute("group", {{"args", {cube}}, {"name", "Holder"}});
    ops::execute("select", {{"args", json::array()}});
    scene::Graph& g = scene::Graph::current();
    const scene::NodeId id = g.find(cube)->id();
    ui::ViewportWidget view;
    view.resize(400, 300);
    auto frameFlags = [&](bool render) {
        g.evaluate();
        const render::FrameState s = render ? view.renderFrame({}) : view.liveFrame();
        uint32_t flags = 0;
        for (const render::MeshDraw& d : s.meshes)
            if (d.node == uint64_t(id))
                flags |= d.flags;
        return flags;
    };
    auto set = [&](const json& flags) {
        json call = flags;
        call["args"] = {"Holder"};
        ops::execute("objectDisplay", call);
    };
    CHECK(frameFlags(false) == render::DrawShaded);

    set({{"castsShadows", false}, {"receiveShadows", false}});
    CHECK(frameFlags(false) == (render::DrawShaded | render::DrawNoCast | render::DrawNoReceive));
    set({{"castsShadows", true}, {"receiveShadows", true}});
    CHECK(frameFlags(false) == render::DrawShaded);

    set({{"template", true}});
    CHECK(frameFlags(false) == (render::DrawWire | render::DrawWireDepth));
    set({{"template", false}});

    set({{"boundingBox", true}});
    CHECK(frameFlags(false) == (render::DrawWire | render::DrawWireDepth));
    CHECK((frameFlags(true) & render::DrawShaded) != 0);
    set({{"boundingBox", false}});

    set({{"renderable", false}});
    CHECK(frameFlags(false) == render::DrawShaded);
    CHECK(frameFlags(true) == 0);
    set({{"renderable", true}});
    CHECK((frameFlags(true) & render::DrawShaded) != 0);
}

TEST_CASE("viewport: hovering a Mesh Issues line highlights what it counts, clicking selects it")
{
    ops::registerBuiltins();
    scene::types::registerBuiltins();
    scene::registerCommands();
    retopo::registerCommands();
    ops::execute("newScene", json::object());
    // A pentagon beside a quad: one n-gon.
    const json points = {{0, 0, 0}, {10, 0, 0}, {10, 10, 0}, {0, 10, 0}, {20, 0, 0}, {25, 5, 0}, {20, 10, 0}};
    const std::string mesh = ops::execute("createMesh", {{"points", points}, {"faces", {{0, 1, 2, 3}, {1, 4, 5, 6, 2}}}, {"name", "Pent"}}).get<std::string>();
    ops::execute("select", {{"args", {mesh}}});
    scene::Graph& g = scene::Graph::current();
    g.evaluate();
    const scene::NodeId id = g.find(mesh)->id();

    ui::ViewportWidget view;
    view.resize(800, 600);
    view.frameSelection(false);
    const render::FrameState rest = view.liveFrame();

    // The line sits somewhere down the left edge: walk the cursor down until the view answers.
    auto send = [&](QEvent::Type type, QPointF at, Qt::MouseButton button) {
        QMouseEvent e(type, at, view.mapToGlobal(at), button, type == QEvent::MouseButtonPress ? Qt::MouseButtons(button) : Qt::NoButton, Qt::NoModifier);
        QApplication::sendEvent(&view, &e);
    };
    std::optional<QPointF> line;
    for (double y = 4.0; y < 400.0 && !line; y += 6.0)
    {
        send(QEvent::MouseMove, {30.0, y}, Qt::NoButton);
        if (view.cursor().shape() == Qt::PointingHandCursor)
            line = QPointF(30.0, y);
    }
    REQUIRE(line);
    const render::FrameState hovered = view.liveFrame();
    CHECK(hovered.linesXray.size() == rest.linesXray.size() + 10);
    CHECK(hovered.tris3d.size() == rest.tris3d.size() + 9);

    // Off the line the highlight goes.
    send(QEvent::MouseMove, {400.0, 590.0}, Qt::NoButton);
    CHECK(view.liveFrame().linesXray.size() == rest.linesXray.size());

    send(QEvent::MouseButtonPress, *line, Qt::LeftButton);
    send(QEvent::MouseButtonRelease, *line, Qt::LeftButton);
    CHECK(scene::components::mode() == scene::ComponentMode::Face);
    CHECK(scene::components::selected(id, scene::ComponentMode::Face) == scene::components::Ids{1});
    CHECK(g.isSelected(id));
    ops::execute("undo", json::object());
    CHECK(scene::components::selected(id, scene::ComponentMode::Face).empty());
}

TEST_CASE("mesh issue hits: a changed mesh is searched again, a clean one has none")
{
    ops::registerBuiltins();
    scene::types::registerBuiltins();
    scene::registerCommands();
    ops::execute("newScene", json::object());
    const std::string cube = ops::execute("polyCube", {{"name", "Clean"}})[0];
    ops::execute("select", {{"args", {cube}}});
    scene::Graph& g = scene::Graph::current();
    g.evaluate();
    bool pending = false;
    CHECK(ui::hud::findIssueHits(g, {retopo::MeshIssue::Ngon}, pending).empty());
    CHECK_FALSE(pending);
    const auto quads = ui::hud::findIssueHits(g, {retopo::MeshIssue::Hole, retopo::MeshIssue::Triangle}, pending);
    CHECK(quads.empty());
    ops::execute("select", {{"args", json::array()}});
    CHECK(ui::hud::findIssueHits(g, {retopo::MeshIssue::Ngon}, pending).empty());
}
