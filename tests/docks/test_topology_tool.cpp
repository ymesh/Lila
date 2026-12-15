#include <doctest/doctest.h>

#include "ops/Command.h"
#include "ops/Undo.h"
#include "core/MainQueue.h"
#include "core/PrefStore.h"
#include "geo/Primitives.h"
#include "geo/Topology.h"
#include "retopo/RetopoCommands.h"
#include "retopo/TopologyCommands.h"
#include "scene/Duplicate.h"
#include "scene/Graph.h"
#include "scene/MeshNodes.h"
#include "scene/Node.h"
#include "scene/SceneCommands.h"
#include "ui/Actions.h"
#include "ui/Outliner.h"
#include "ui/Overlay.h"
#include "render/FrameState.h"
#include "ui/RetopoDrawTool.h"
#include "ui/SurfaceSnap.h"
#include "ui/TopologyTool.h"
#include "ui/TopologyToolkit.h"
#include "ui/ViewportTool.h"

#include <QApplication>
#include <QCheckBox>
#include <QDoubleSpinBox>
#include <QKeyEvent>
#include <QLabel>
#include <QListWidget>
#include <QMouseEvent>
#include <QWheelEvent>

#include <glm/gtc/matrix_transform.hpp>

#include <chrono>
#include <cmath>

using namespace lila;
using json = nlohmann::json;

namespace
{
void setup()
{
    static bool done = false;
    if (!done)
    {
        mainq::init();
        ops::registerBuiltins();
        scene::types::registerBuiltins();
        scene::registerCommands();
        retopo::registerCommands();
        done = true;
    }
    // Pencil strokes land exactly where the synthetic drags put them unless a test turns these on.
    PrefStore::get().set("general", "/topology/pencil/lazy", 0.0);
    PrefStore::get().set("general", "/topology/pencil/smoothing", 0.0);
    ui::viewportTools::set(nullptr);
    scene::Graph::current().clear();
    UndoStack::get().clear();
    PrefStore::get().set("general", "/topology/edgeLength", 10.0);
    PrefStore::get().set("general", "/topology/brush", 5.0);
}

scene::Node* meshNode(const std::string& name, geo::Mesh mesh)
{
    scene::Graph& g = scene::Graph::current();
    scene::Node* n = g.createNode(*scene::types::find("mesh"), name, scene::kNoNode, false);
    g.setValue({n->id(), scene::MeshNode::kInMesh, -1}, scene::MeshPtr(std::make_shared<geo::Mesh>(std::move(mesh))));
    return n;
}

/** Looking down -Y at the XZ plane, 1 px per cm, world origin at pixel (100, 100), +X right and +Z down the screen. */
ui::ViewInfo topView()
{
    ui::ViewInfo v;
    v.eye = {0.0, 200.0, 0.0};
    v.view = glm::lookAt(v.eye, glm::dvec3(0.0), glm::dvec3(0.0, 0.0, -1.0));
    v.proj = glm::ortho(-100.0, 100.0, -100.0, 100.0, 1.0, 400.0);
    v.width = v.height = 200.0;
    v.ortho = true;
    v.camera = "top";
    return v;
}

/** Looking down -Z, 1 px per cm, world origin at pixel (100, 100), +Y up the screen. */
ui::ViewInfo frontView()
{
    ui::ViewInfo v;
    v.eye = {0.0, 0.0, 200.0};
    v.view = glm::lookAt(v.eye, glm::dvec3(0.0), glm::dvec3(0.0, 1.0, 0.0));
    v.proj = glm::ortho(-100.0, 100.0, -100.0, 100.0, 1.0, 400.0);
    v.width = v.height = 200.0;
    v.ortho = true;
    v.camera = "front";
    return v;
}

QPointF px(double x, double z) { return QPointF(100.0 + x, 100.0 + z); }

ui::TopologyTool* tool() { return ui::activeTopologyTool(); }

void begin(ui::TopoMode mode)
{
    scene::Node* ref = scene::Graph::current().find("ref");
    REQUIRE(ref);
    ui::viewportTools::set(std::make_unique<ui::TopologyTool>(ref->id(), "topo", mode));
    REQUIRE(tool());
}

/** A left drag through the points, optionally with modifiers, as the viewport delivers it. */
void drag(const std::vector<QPointF>& pts, const ui::ViewInfo& view, Qt::KeyboardModifiers mods = Qt::NoModifier)
{
    REQUIRE(pts.size() >= 1);
    QMouseEvent press(QEvent::MouseButtonPress, pts.front(), pts.front(), Qt::LeftButton, Qt::LeftButton, mods);
    tool()->mousePress(&press, view);
    for (size_t i = 1; i < pts.size(); ++i)
    {
        QMouseEvent move(QEvent::MouseMove, pts[i], pts[i], Qt::NoButton, Qt::LeftButton, mods);
        tool()->mouseMove(&move, view);
    }
    QMouseEvent release(QEvent::MouseButtonRelease, pts.back(), pts.back(), Qt::LeftButton, Qt::NoButton, mods);
    tool()->mouseRelease(&release, view);
}

/** Points every 2 px along straight segments through the corners. */
std::vector<QPointF> path(const std::vector<QPointF>& corners)
{
    std::vector<QPointF> out{corners.front()};
    for (size_t i = 1; i < corners.size(); ++i)
    {
        QPointF a = corners[i - 1], b = corners[i];
        int steps = std::max(1, int(std::hypot(b.x() - a.x(), b.y() - a.y()) / 2.0));
        for (int k = 1; k <= steps; ++k)
            out.push_back(a + (b - a) * (double(k) / steps));
    }
    return out;
}

void toolWheel(QPointF at, int notches, const ui::ViewInfo& view, Qt::KeyboardModifiers mods = Qt::NoModifier)
{
    QWheelEvent e(at, at, QPoint(), QPoint(0, 120 * notches), Qt::NoButton, mods, Qt::NoScrollPhase, false);
    tool()->wheel(&e, view);
}

void toolKey(int k)
{
    QKeyEvent e(QEvent::KeyPress, k, Qt::NoModifier);
    tool()->keyPress(&e, topView());
}

const geo::Mesh* topoMesh()
{
    scene::Graph& g = scene::Graph::current();
    g.evaluate();
    scene::Node* n = g.find("topo");
    return n ? n->as<scene::MeshPtr>(scene::MeshNode::kOutMesh).get() : nullptr;
}

std::vector<retopo::ConstructRecord> records()
{
    scene::Node* n = scene::Graph::current().find("topo");
    return n ? retopo::retopoConstructs(scene::Graph::current(), *n) : std::vector<retopo::ConstructRecord>{};
}

geo::Mesh plane()
{
    geo::PlaneOptions o;
    o.width = 160.0;
    o.depth = 160.0;
    o.subdivX = 40;
    o.subdivZ = 40;
    return geo::makePlane(o);
}

bool allQuads(const geo::Mesh& m)
{
    for (geo::Index f = 0; f < m.faceCapacity(); ++f)
        if (m.faceValid(f) && m.faceSize(f) != 4)
            return false;
    return true;
}
} // namespace

TEST_CASE("topology tool: patch, wheel and pull on a closed shape")
{
    setup();
    meshNode("ref", plane());
    begin(ui::TopoMode::Patch);
    ui::ViewInfo view = topView();
    drag(path({px(-40, -30), px(40, -30), px(40, 30), px(-40, 30), px(-40, -28)}), view);
    const geo::Mesh* m = topoMesh();
    REQUIRE(m);
    CHECK(m->numFaces() > 4);
    CHECK(allQuads(*m));
    std::vector<retopo::ConstructRecord> recs = records();
    REQUIRE(recs.size() == 1);
    CHECK(recs[0].kind == retopo::ConstructKind::Patch);
    CHECK(tool()->activeConstruct() == recs[0].id);
    size_t faces = m->numFaces();

    toolWheel(px(0, -29), 1, view, Qt::ControlModifier);
    CHECK(topoMesh()->numFaces() != faces);
    CHECK(records().size() == 1);
    CHECK(records()[0].live);

    drag(path({px(0, 0), px(20, 10)}), view);
    CHECK(records()[0].spec.contains("pull"));
    CHECK(allQuads(*topoMesh()));

    toolKey(Qt::Key_Return);
    CHECK(records().empty());
    CHECK(topoMesh()->numFaces() > 4);
    ui::viewportTools::set(nullptr);
}

TEST_CASE("topology tool: Ctrl Shift click deletes a whole live strip, Delete the active one")
{
    setup();
    meshNode("ref", plane());
    ui::ViewInfo view = topView();
    begin(ui::TopoMode::Strip);
    drag(path({px(-60, -60), px(0, -60)}), view);
    drag(path({px(-60, -30), px(0, -30)}), view);
    REQUIRE(records().size() == 2);
    const int kept = records()[0].id;
    drag({px(-31, -30)}, view, Qt::ControlModifier | Qt::ShiftModifier);
    REQUIRE(records().size() == 1);
    CHECK(records()[0].id == kept);
    tool()->setActiveConstruct(kept);
    QKeyEvent del(QEvent::KeyPress, Qt::Key_Delete, Qt::NoModifier);
    CHECK(tool()->hotkey(del, "edit.delete"));
    CHECK(records().empty());
    CHECK(topoMesh()->numFaces() == 0);
    ui::viewportTools::set(nullptr);
}

TEST_CASE("topology tool: loops ring an opening, corners lined up, the wheel adds rings")
{
    setup();
    meshNode("ref", plane());
    ui::ViewInfo view = topView();
    PrefStore::get().set("general", "/topology/loopsRings", 3);
    PrefStore::get().set("general", "/topology/loopsInner", 1);
    begin(ui::TopoMode::Loops);
    // A mouth: two corners joined by an upper and a lower lip.
    drag(path({px(-30, 0), px(-10, -8), px(10, -8), px(30, 0), px(10, 8), px(-10, 8), px(-29, 1)}), view);
    std::vector<retopo::ConstructRecord> recs = records();
    REQUIRE(recs.size() == 1);
    CHECK(recs[0].kind == retopo::ConstructKind::Loops);
    const geo::Mesh* m = topoMesh();
    REQUIRE(m);
    CHECK(allQuads(*m));
    const int points = recs[0].counts.at(0);
    CHECK(points % 2 == 0);
    CHECK(int(m->numFaces()) == points * 4);
    // Every ring stays outside the one before: the outermost reaches past the line all round.
    double minX = 0.0, maxX = 0.0;
    for (geo::Index p = 0; p < m->pointCapacity(); ++p)
        if (m->pointValid(p))
        {
            minX = std::min(minX, m->position(p).x);
            maxX = std::max(maxX, m->position(p).x);
        }
    CHECK(minX < -35.0);
    CHECK(maxX > 35.0);
    toolWheel(px(0, -12), 1, view, Qt::ControlModifier | Qt::AltModifier);
    CHECK(records()[0].spec["rings"].get<int>() == 4);
    CHECK(int(topoMesh()->numFaces()) == points * 5);
    // The new ring goes inside the band the rings already cover, which doesn't grow.
    double widerX = 0.0;
    for (geo::Index p = 0; p < topoMesh()->pointCapacity(); ++p)
        if (topoMesh()->pointValid(p))
            widerX = std::max(widerX, topoMesh()->position(p).x);
    CHECK(widerX == doctest::Approx(maxX).epsilon(0.08));
    // Shift-wheel over a corner knot packs a point in either side of it, through every ring.
    const nlohmann::json knots = records()[0].spec["knots"];
    const nlohmann::json corners = records()[0].spec["corners"];
    size_t corner = 0;
    while (corner < corners.size() && corners[corner].get<int>() == 0)
        ++corner;
    REQUIRE(corner < corners.size());
    // Not on the knot, just nearest it: Loops never resize the brush with Shift-wheel.
    const double brush = ui::TopologyTool::brushRadius();
    toolWheel(px(knots[corner][0].get<double>() + 25.0, -knots[corner][2].get<double>() + 10.0), 1, view, Qt::ShiftModifier);
    CHECK(records()[0].counts.at(0) == points + 2);
    CHECK(ui::TopologyTool::brushRadius() == doctest::Approx(brush));
    CHECK(allQuads(*topoMesh()));
    // Pinch Corners closes the line onto its corners, so edges fan out of each corner in triangles.
    REQUIRE(tool()->editConstruct(records()[0].id, [](nlohmann::json& spec) { spec["pinchCorners"] = true; }));
    CHECK_FALSE(allQuads(*topoMesh()));
    REQUIRE(tool()->editConstruct(records()[0].id, [](nlohmann::json& spec) { spec["pinchCorners"] = false; }));
    CHECK(allQuads(*topoMesh()));
    // Wedge Corners: two edges leave the lip points beside each corner in a V, the rings crossing between them as quads.
    const size_t quads = topoMesh()->numFaces();
    REQUIRE(tool()->editConstruct(records()[0].id, [](nlohmann::json& spec) { spec["wedgeCorners"] = true; }));
    CHECK(allQuads(*topoMesh()));
    // The wheel still adds rings and corner points with wedges on.
    {
        const size_t wedged = topoMesh()->numFaces();
        const int ringsBefore = records()[0].spec["rings"].get<int>();
        toolWheel(px(0, -12), 1, view, Qt::ControlModifier | Qt::AltModifier);
        CHECK(records()[0].spec["rings"].get<int>() == ringsBefore + 1);
        CHECK(topoMesh()->numFaces() > wedged);
        const int pointsBefore = records()[0].counts.at(0);
        toolWheel(px(knots[corner][0].get<double>() + 25.0, -knots[corner][2].get<double>() + 10.0), 1, view, Qt::ShiftModifier);
        CHECK(records()[0].counts.at(0) == pointsBefore + 2);
        toolWheel(px(knots[corner][0].get<double>() + 25.0, -knots[corner][2].get<double>() + 10.0), -1, view, Qt::ShiftModifier);
        toolWheel(px(0, -12), -1, view, Qt::ControlModifier | Qt::AltModifier);
        CHECK(topoMesh()->numFaces() == wedged);
        // Ctrl+Shift-wheel fans more edges out of both corners: quads across every ring, all facing one way.
        const size_t rings = size_t(records()[0].spec["rings"].get<int>() + records()[0].spec["inner"].get<int>());
        for (size_t n = 1; n <= 4; ++n)
        {
            CAPTURE(n);
            toolWheel(px(0, -12), 1, view, Qt::ControlModifier | Qt::ShiftModifier);
            CHECK(records()[0].spec["wedgeSubdivisions"].get<size_t>() == n);
            const geo::Mesh& fan = *topoMesh();
            size_t up = 0;
            for (geo::Index f = 0; f < fan.faceCapacity(); ++f)
                if (fan.faceValid(f))
                    up += fan.faceNormal(f).y > 0.5;
            CHECK(allQuads(fan));
            CHECK(fan.numFaces() == wedged + n * rings * 2);
            CHECK((up == fan.numFaces() || up == 0));
        }
        toolWheel(px(0, -12), -1, view, Qt::ControlModifier | Qt::ShiftModifier);
        CHECK(records()[0].spec["wedgeSubdivisions"].get<int>() == 3);
        REQUIRE(tool()->editConstruct(records()[0].id, [](nlohmann::json& spec) { spec["wedgeSubdivisions"] = 0; }));
        CHECK(topoMesh()->numFaces() == wedged);
    }
    REQUIRE(tool()->editConstruct(records()[0].id, [](nlohmann::json& spec) { spec["wedgeCorners"] = false; }));
    CHECK(topoMesh()->numFaces() == quads);
    // The rings stay apart at the corners instead of bunching onto the line's corner point.
    {
        const geo::Mesh& lm = *topoMesh();
        double shortest = 1e9, total = 0.0;
        int edges = 0;
        for (geo::Index e = 0; e < lm.edgeCapacity(); ++e)
            if (lm.edgeValid(e))
            {
                const double len = glm::length(lm.position(lm.edgePoint(e, 0)) - lm.position(lm.edgePoint(e, 1)));
                shortest = std::min(shortest, len);
                total += len;
                ++edges;
            }
        REQUIRE(edges > 0);
        CHECK(shortest > 0.15 * total / edges);
    }
    // An open line is not an opening.
    drag(path({px(-30, 50), px(30, 50)}), view);
    CHECK(records().size() == 1);
    // A loop drawn by hand that runs on past its start, or stops short of it, still closes.
    drag(path({px(40, 40), px(70, 40), px(70, 70), px(40, 70), px(40, 30)}), view);
    CHECK(records().size() == 2);
    drag(path({px(-70, 40), px(-40, 40), px(-40, 70), px(-70, 70), px(-70, 62)}), view);
    CHECK(records().size() == 3);
    ui::viewportTools::set(nullptr);
}

TEST_CASE("topology tool: a loop left 60 px open still closes, a straight line doesn't")
{
    setup();
    meshNode("ref", plane());
    ui::ViewInfo view = topView();
    begin(ui::TopoMode::Loops);
    drag(path({px(-40, -60), px(40, -60), px(40, 0)}), view);
    CHECK(records().empty());
    drag(path({px(-40, -40), px(40, -40), px(40, 40), px(-40, 40), px(-40, 20)}), view);
    CHECK(records().size() == 1);
    // With the lazy string on, a small round loop that ends short of its start, as drawn by hand.
    ui::viewportTools::set(nullptr);
    setup();
    meshNode("ref", plane());
    PrefStore::get().set("general", "/topology/pencil/lazy", 10.0);
    begin(ui::TopoMode::Loops);
    std::vector<QPointF> round;
    for (int k = 0; k <= 80; ++k)
    {
        const double a = -1.5708 + k / 80.0 * 5.6;
        round.push_back(px(25.0 * std::cos(a), 25.0 * std::sin(a)));
    }
    drag(round, view);
    CHECK(records().size() == 1);
    PrefStore::get().set("general", "/topology/pencil/lazy", 0.0);
    ui::viewportTools::set(nullptr);
}

TEST_CASE("topology tool: with symmetry, half a loop from the middle back to it makes the whole loop")
{
    setup();
    meshNode("ref", plane());
    ui::ViewInfo view = topView();
    PrefStore::get().set("general", "/topology/loopsRings", 2);
    PrefStore::get().set("general", "/topology/loopsInner", 0);
    begin(ui::TopoMode::Pencil);
    drag(path({px(60, 60), px(70, 70)}), view);
    ops::execute("setSymmetry", {{"args", {"topo"}}, {"axis", "x"}});
    tool()->setMode(ui::TopoMode::Loops);
    drag(path({px(0, -8), px(15, -9), px(30, 0), px(15, 9), px(0, 8)}), view);
    REQUIRE(records().size() == 1);
    const geo::Mesh* m = topoMesh();
    REQUIRE(m);
    CHECK(allQuads(*m));
    int unpaired = 0, onPlane = 0;
    for (geo::Index p = 0; p < m->pointCapacity(); ++p)
    {
        if (!m->pointValid(p))
            continue;
        const glm::dvec3 q = m->position(p);
        if (std::abs(q.x) < 1e-6)
        {
            ++onPlane;
            continue;
        }
        bool found = false;
        for (geo::Index r = 0; r < m->pointCapacity() && !found; ++r)
            found = m->pointValid(r) && glm::length(m->position(r) - glm::dvec3(-q.x, q.y, q.z)) < 1e-4;
        unpaired += !found;
    }
    CHECK(unpaired == 0);
    // Each of the three rings crosses the middle twice.
    CHECK(onPlane == 6);
    CHECK(m->numFaces() >= 16);
    // Any point count keeps the halves joined: only the first and last rings' crossings are on the border.
    for (int step : {1, 1, -1})
    {
        toolWheel(px(0, -9), step, view, Qt::ControlModifier);
        m = topoMesh();
        int borderOnPlane = 0;
        for (geo::Index p = 0; p < m->pointCapacity(); ++p)
            borderOnPlane += m->pointValid(p) && std::abs(m->position(p).x) < 1e-6 && m->isBoundaryPoint(p);
        INFO("points " << records()[0].counts.at(0));
        CHECK(borderOnPlane == 4);
    }
    ui::viewportTools::set(nullptr);
}

TEST_CASE("topology tool: a strip round a tight turn narrows inside instead of folding")
{
    setup();
    meshNode("ref", plane());
    ui::ViewInfo view = topView();
    PrefStore::get().set("general", "/topology/brush", 15.0);
    begin(ui::TopoMode::Strip);
    // A loop far tighter than the 30 cm wide strip.
    drag(path({px(-20, -8), px(20, -8), px(20, 8), px(-20, 8), px(-20, -6)}), view);
    REQUIRE(records().size() == 1);
    const geo::Mesh* m = topoMesh();
    REQUIRE(m);
    // Folded quads face down the screen; every face of a flat strip faces the same way as the plane.
    int up = 0, down = 0;
    for (geo::Index f = 0; f < m->faceCapacity(); ++f)
        if (m->faceValid(f))
        {
            std::vector<geo::Index> pts = m->facePoints(f);
            glm::dvec3 n(0.0);
            for (size_t k = 0; k < pts.size(); ++k)
                n += glm::cross(m->position(pts[k]), m->position(pts[(k + 1) % pts.size()]));
            up += n.y > 1e-6;
            down += n.y < -1e-6;
        }
    INFO("up " << up << ", down " << down);
    CHECK((up == 0 || down == 0));
    ui::viewportTools::set(nullptr);
}

TEST_CASE("topology tool: strips stay editable, snap to neighbours, gaps fill, cap closes a border")
{
    setup();
    meshNode("ref", plane());
    ui::ViewInfo view = topView();
    begin(ui::TopoMode::Strip);
    drag(path({px(-60, -60), px(0, -60)}), view);
    drag(path({px(-60, -30), px(0, -30)}), view);
    // Adding one strip leaves the other live, so its knots still show and drag.
    REQUIRE(records().size() == 2);
    CHECK(records()[0].live);
    CHECK(records()[1].live);

    // Knots dragged next to the other strip: its border joins the other's.
    const size_t pointsBefore = topoMesh()->numPoints();
    for (double x : {-60.0, -40.0, -20.0, 0.0})
        drag({px(x, -30), px(x, -49)}, view);
    CHECK(topoMesh()->numPoints() < pointsBefore);

    // Shift-click in the gap between two retopo vertices pairs fills it.
    ui::viewportTools::set(nullptr);
    setup();
    meshNode("ref", plane());
    begin(ui::TopoMode::Strip);
    drag(path({px(-40, -60), px(-20, -60)}), view);
    drag(path({px(0, -60), px(20, -60)}), view);
    const size_t faces = topoMesh()->numFaces();
    drag({px(-10, -60)}, view, Qt::ShiftModifier);
    CHECK(topoMesh()->numFaces() == faces + 1);

    // Cap fills a closed border.
    ui::viewportTools::set(nullptr);
    setup();
    meshNode("ref", plane());
    begin(ui::TopoMode::Strip);
    drag(path({px(-40, -40), px(40, -40), px(40, 40), px(-40, 40), px(-40, -38)}), view);
    const size_t ring = topoMesh()->numFaces();
    tool()->setMode(ui::TopoMode::Cap);
    drag({px(-35, 0)}, view);
    CHECK(topoMesh()->numFaces() > ring);
    ui::viewportTools::set(nullptr);
}

TEST_CASE("topology tool: strips stay mirrored, the wheel over a strip changes its loops")
{
    setup();
    meshNode("ref", plane());
    ui::ViewInfo view = topView();
    begin(ui::TopoMode::Pencil);
    drag(path({px(60, 60), px(70, 70)}), view);
    ops::execute("setSymmetry", {{"args", {"topo"}}, {"axis", "x"}});
    tool()->setMode(ui::TopoMode::Strip);
    auto report = [&](const char* when) {
        const geo::Mesh* m = topoMesh();
        int unpaired = 0, onPlane = 0, borderOnPlane = 0;
        for (geo::Index p = 0; p < m->pointCapacity(); ++p)
        {
            if (!m->pointValid(p)) continue;
            glm::dvec3 q = m->position(p);
            if (std::abs(q.x) < 1e-6) { ++onPlane; borderOnPlane += m->isBoundaryPoint(p); continue; }
            bool found = false;
            for (geo::Index r = 0; r < m->pointCapacity() && !found; ++r)
                found = m->pointValid(r) && glm::length(m->position(r) - glm::dvec3(-q.x, q.y, q.z)) < 1e-4;
            unpaired += !found;
        }
        INFO(when << ": on plane " << onPlane << ", border on plane " << borderOnPlane);
        CHECK(unpaired == 0);
        CHECK(records().back().live);
    };
    drag(path({px(-30, 0), px(50, 0)}), view);
    report("across");
    // Right over a knot: Ctrl-wheel still means loops; Shift-wheel there is the knot's width.
    const nlohmann::json spec = records().back().spec;
    const std::vector<int> counts = records().back().counts;
    const nlohmann::json knot = spec["knots"][1];
    const QPointF knotPx = px(knot[0].get<double>(), -knot[2].get<double>());
    {
        // The plain wheel is the camera's, never the tool's.
        QWheelEvent plain(knotPx, knotPx, QPoint(), QPoint(0, 120), Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase, false);
        CHECK_FALSE(tool()->wheel(&plain, view));
    }
    toolWheel(knotPx, 1, view, Qt::ControlModifier);
    CHECK(records().back().counts.at(0) == counts.at(0) + 1);
    CHECK_FALSE(records().back().spec.contains("scales"));
    toolWheel(knotPx, 1, view, Qt::ShiftModifier);
    CHECK(records().back().spec.contains("scales"));
    report("wheel");
    toolWheel(px(20, 0), 1, view, Qt::ControlModifier | Qt::AltModifier);
    report("ctrl wheel");
    drag(path({px(-60, 40), px(-2, 40)}), view);
    report("ends near middle");
    drag(path({px(4, -40), px(4, 40)}), view);
    report("along middle");
    ui::viewportTools::set(nullptr);
}

TEST_CASE("topology tool: a cap follows the end it closes")
{
    setup();
    geo::CylinderOptions o;
    o.radius = 20.0;
    o.height = 120.0;
    o.subdivAxis = 48;
    o.subdivHeight = 12;
    o.caps = true;
    meshNode("ref", geo::makeCylinder(o));
    begin(ui::TopoMode::Cylinder);
    ui::ViewInfo view = frontView();
    // Two rings below the top end (y = 60), screen y running with world y here: a tube whose open top the cap closes.
    drag({QPointF(60, 140), QPointF(140, 140)}, view);
    drag({QPointF(60, 70), QPointF(140, 70)}, view);
    REQUIRE(topoMesh());
    double ringTop = -1e9;
    for (geo::Index p = 0; p < topoMesh()->pointCapacity(); ++p)
        if (topoMesh()->pointValid(p))
            ringTop = std::max(ringTop, topoMesh()->position(p).y);
    const size_t faces = topoMesh()->numFaces();
    tool()->setMode(ui::TopoMode::Cap);
    drag({QPointF(100, 100.0 + ringTop)}, view);
    REQUIRE(topoMesh()->numFaces() > faces);
    double top = -1e9;
    for (geo::Index p = 0; p < topoMesh()->pointCapacity(); ++p)
        if (topoMesh()->pointValid(p))
            top = std::max(top, topoMesh()->position(p).y);
    // Carried out along the tube onto its end, not left flat across the ring.
    CHECK(top == doctest::Approx(60.0).epsilon(0.02));
    ui::viewportTools::set(nullptr);
}

TEST_CASE("topology tool: strip, strokes, bridge and sweep")
{
    setup();
    meshNode("ref", plane());
    ui::ViewInfo view = topView();

    begin(ui::TopoMode::Strip);
    drag(path({px(-60, -60), px(0, -60), px(0, 0)}), view);
    std::vector<retopo::ConstructRecord> recs = records();
    REQUIRE(recs.size() == 1);
    CHECK(recs[0].kind == retopo::ConstructKind::Strip);
    REQUIRE(topoMesh());
    CHECK(topoMesh()->numFaces() > 3);
    CHECK(allQuads(*topoMesh()));

    tool()->setMode(ui::TopoMode::Stroke);
    drag(path({px(20, 20), px(70, 20)}), view);
    recs = records();
    REQUIRE(recs.size() == 2);
    CHECK(recs[1].kind == retopo::ConstructKind::Stroke);
    size_t before = topoMesh()->numFaces();
    drag(path({px(20, 50), px(70, 50)}), view);
    recs = records();
    REQUIRE(recs.size() == 2);
    CHECK(recs[1].kind == retopo::ConstructKind::Bridge);
    CHECK(topoMesh()->numFaces() > before);

    // From the bridge's far corner, outward: a sweep of the border beside it.
    before = topoMesh()->numFaces();
    drag(path({px(70, 50), px(70, 75)}), view);
    recs = records();
    REQUIRE(recs.size() == 3);
    CHECK(recs[2].kind == retopo::ConstructKind::Sweep);
    CHECK(topoMesh()->numFaces() > before);
    for (geo::Index e = 0; e < topoMesh()->edgeCapacity(); ++e)
        if (topoMesh()->edgeValid(e))
            CHECK(topoMesh()->edgeFaceCount(e) <= 2);
    ui::viewportTools::set(nullptr);
}

TEST_CASE("topology tool: a stroke alongside a border fills the band between them")
{
    const double lazy = ui::TopologyTool::pencilLazyRadius();
    // Steadied and not; on to a raised far end, and ending in the open.
    for (double steady : {0.0, 10.0})
        for (bool raised : {true, false})
            for (bool backward : {false, true})
            {
                if (backward && !raised)
                    continue;
                CAPTURE(steady);
                CAPTURE(raised);
                CAPTURE(backward);
                setup();
                PrefStore::get().set("general", "/topology/pencil/lazy", steady);
                meshNode("ref", plane());
                auto P = [](double x, double y) { return json::array({x, 0.0, y}); };
                auto face = [&](double x0, double x1, double y0, double y1) {
                    ops::execute("retopoDrawAddFace", {{"mesh", "topo"}, {"reference", "ref"}, {"create", true}, {"weld", 0.01},
                                                       {"points", {P(x0, y0), P(x1, y0), P(x1, y1), P(x0, y1)}}});
                };
                // An unevenly spaced row, with a block standing on its left end and maybe one on its right.
                const std::vector<double> xs{-60, -40, -25, -5, 10, 35, 50, 70};
                for (size_t i = 0; i + 1 < xs.size(); ++i)
                    face(xs[i], xs[i + 1], -20, 0);
                face(-60, -40, 0, 20);
                if (raised)
                    face(50, 70, 0, 20);
                begin(ui::TopoMode::Stroke);
                const ui::ViewInfo view = topView();
                std::vector<QPointF> line = path({px(-40, -20), px(5, -22), px(50, -20)});
                if (backward)
                    std::reverse(line.begin(), line.end());
                drag(line, view);
                REQUIRE(records().size() == 1);
                CHECK(records()[0].kind == retopo::ConstructKind::Patch);
                const geo::Mesh& m = *topoMesh();
                CHECK(allQuads(m));
                // One quad over each border edge from -40 to 50, and no second points along the border.
                CHECK(m.numFaces() == xs.size() - 1 + (raised ? 2 : 1) + 5);
                CHECK(m.numPoints() == xs.size() * 2 + (raised ? 4 : 2) + (raised ? 4 : 5));
                for (geo::Index e = 0; e < m.edgeCapacity(); ++e)
                    if (m.edgeValid(e))
                    {
                        CHECK(m.edgeFaceCount(e) <= 2);
                        const glm::dvec3 a = m.position(m.edgePoint(e, 0)), b = m.position(m.edgePoint(e, 1));
                        if (std::abs(std::min(a.z, b.z)) < 1e-6 && std::max(a.z, b.z) > 1.0)
                            CHECK(std::abs(a.x - b.x) < 2.0);
                    }
            }
    PrefStore::get().set("general", "/topology/pencil/lazy", lazy);
    ui::viewportTools::set(nullptr);
}

TEST_CASE("topology tool: cylinder rings, pencil guides, auto region and handles")
{
    setup();
    SUBCASE("cylinder")
    {
        geo::CylinderOptions o;
        o.radius = 20.0;
        o.height = 120.0;
        o.subdivAxis = 48;
        o.subdivHeight = 12;
        o.caps = false;
        meshNode("ref", geo::makeCylinder(o));
        begin(ui::TopoMode::Cylinder);
        ui::ViewInfo view = frontView();
        // Lines across the upright tube at two heights (screen y down is world -Y).
        drag({QPointF(60, 140), QPointF(140, 140)}, view);
        std::vector<retopo::ConstructRecord> recs = records();
        REQUIRE(recs.size() == 1);
        CHECK(recs[0].kind == retopo::ConstructKind::Cylinder);
        drag({QPointF(60, 60), QPointF(140, 60)}, view);
        REQUIRE(topoMesh());
        CHECK(topoMesh()->numFaces() >= 16);
        CHECK(allQuads(*topoMesh()));
        size_t faces = topoMesh()->numFaces();
        // Across the middle of the cylinder: a ring inserted, not a new cylinder.
        drag({QPointF(60, 100), QPointF(140, 100)}, view);
        CHECK(records().size() == 1);
        CHECK(records()[0].spec["rings"].size() == 3);
        toolWheel(QPointF(100, 80), 1, view, Qt::ControlModifier);
        CHECK(records()[0].spec["points"].get<int>() == 9);
        CHECK(topoMesh()->numFaces() != faces);
    }
    SUBCASE("pencil")
    {
        meshNode("ref", plane());
        begin(ui::TopoMode::Pencil);
        ui::ViewInfo view = topView();
        drag(path({px(-50, 0), px(50, 0)}), view);
        drag(path({px(0, -50), px(0, 50)}), view);
        scene::Node* topo = scene::Graph::current().find("topo");
        REQUIRE(topo);
        CHECK(retopo::retopoGuides(*topo).size() == 2);
        drag(path({px(-10, -40), px(10, -40)}), view, Qt::ControlModifier);
        CHECK(retopo::retopoGuides(*topo).size() == 1);
        // Starting on a guide's end carries it on in its colour; ending back at its start closes it.
        std::vector<retopo::Guide> before = retopo::retopoGuides(*topo);
        drag(path({px(50, 0), px(50, 40)}), view);
        std::vector<retopo::Guide> after = retopo::retopoGuides(*topo);
        REQUIRE(after.size() == 1);
        CHECK(after[0].points.size() > before[0].points.size());
        CHECK(after[0].color == before[0].color);
        CHECK_FALSE(after[0].closed);
        drag(path({px(50, 40), px(-50, 40), px(-50, 0)}), view);
        after = retopo::retopoGuides(*topo);
        REQUIRE(after.size() == 1);
        CHECK(after[0].closed);
    }
    SUBCASE("pencil: a picked guide redraws where it is drawn over, MMB bends it")
    {
        meshNode("ref", plane());
        begin(ui::TopoMode::Pencil);
        ui::ViewInfo view = topView();
        drag(path({px(-50, 0), px(50, 0)}), view);
        scene::Node* topo = scene::Graph::current().find("topo");
        REQUIRE(topo);
        // Unpicked, a stroke from the middle of a guide starts a new one.
        drag(path({px(0, 0), px(0, 30)}), view);
        REQUIRE(retopo::retopoGuides(*topo).size() == 2);
        drag(path({px(-10, 30), px(10, 30)}), view, Qt::ControlModifier);
        REQUIRE(retopo::retopoGuides(*topo).size() == 1);

        drag({px(0, 0)}, view);
        drag(path({px(-20, 0), px(-10, 20), px(10, 20), px(20, 0)}), view);
        std::vector<retopo::Guide> g = retopo::retopoGuides(*topo);
        REQUIRE(g.size() == 1);
        CHECK(g[0].points.front().x == doctest::Approx(-50.0));
        CHECK(g[0].points.back().x == doctest::Approx(50.0));
        for (const glm::dvec3& p : g[0].points)
            if (std::abs(p.x) < 5.0)
                CHECK(p.z == doctest::Approx(-20.0).epsilon(0.05));

        // From the middle out into open space: replaces the guide on the side it heads to.
        drag(path({px(30, 0), px(45, 30)}), view);
        g = retopo::retopoGuides(*topo);
        REQUIRE(g.size() == 1);
        CHECK(g[0].points.front().x == doctest::Approx(-50.0));
        CHECK(g[0].points.back().x == doctest::Approx(45.0).epsilon(0.05));
        CHECK(g[0].points.back().z == doctest::Approx(-30.0).epsilon(0.05));

        auto mdrag = [&](QPointF from, QPointF to, Qt::KeyboardModifiers mods) {
            QMouseEvent press(QEvent::MouseButtonPress, from, from, Qt::MiddleButton, Qt::MiddleButton, mods);
            REQUIRE(tool()->mousePress(&press, view));
            QMouseEvent move(QEvent::MouseMove, to, to, Qt::NoButton, Qt::MiddleButton, mods);
            tool()->mouseMove(&move, view);
            QMouseEvent release(QEvent::MouseButtonRelease, to, to, Qt::MiddleButton, Qt::NoButton, mods);
            tool()->mouseRelease(&release, view);
        };
        // Bend: the brush (5 cm) sets how far along the guide the pull reaches.
        mdrag(px(-40, 0), px(-40, 10), Qt::NoModifier);
        g = retopo::retopoGuides(*topo);
        double lowest = 0.0;
        for (const glm::dvec3& p : g[0].points)
        {
            if (p.x < -25.0)
                lowest = std::min(lowest, p.z);
            if (p.x < -46.0 || (p.x > -34.0 && p.x < -25.0))
                CHECK(p.z == doctest::Approx(0.0));
        }
        CHECK(lowest == doctest::Approx(-10.0).epsilon(0.1));
        // Ctrl moves it whole.
        const glm::dvec3 front = g[0].points.front();
        mdrag(px(0, 20), px(0, 25), Qt::ControlModifier);
        g = retopo::retopoGuides(*topo);
        CHECK(g[0].points.front().z == doctest::Approx(front.z - 5.0));
        UndoStack::get().undo();
        CHECK(retopo::retopoGuides(*topo)[0].points.front().z == doctest::Approx(front.z));
    }
    SUBCASE("pencil width draws bands that keep their width when redrawn")
    {
        meshNode("ref", plane());
        PrefStore::get().set("general", "/topology/pencil/width", 20.0);
        begin(ui::TopoMode::Pencil);
        ui::ViewInfo view = topView();
        drag(path({px(-50, 0), px(50, 0)}), view);
        scene::Node* topo = scene::Graph::current().find("topo");
        REQUIRE(topo);
        REQUIRE(retopo::retopoGuides(*topo).size() == 1);
        CHECK(retopo::retopoGuides(*topo)[0].width == doctest::Approx(20.0));
        drag({px(0, 0)}, view);
        drag(path({px(-20, 0), px(0, 10), px(20, 0)}), view);
        CHECK(retopo::retopoGuides(*topo)[0].width == doctest::Approx(20.0));
        // Shift-wheel with the Pencil sizes its bands, not the shared brush.
        const double brush = ui::TopologyTool::brushRadius();
        toolWheel(px(0, 40), 1, view, Qt::ShiftModifier);
        CHECK(ui::TopologyTool::pencilWidth() == doctest::Approx(22.0));
        CHECK(ui::TopologyTool::brushRadius() == doctest::Approx(brush));
        PrefStore::get().set("general", "/topology/pencil/width", 0.0);
    }
    SUBCASE("lazy pencil trails the cursor, smoothing keeps the ends")
    {
        meshNode("ref", plane());
        PrefStore::get().set("general", "/topology/pencil/lazy", 10.0);
        PrefStore::get().set("general", "/topology/pencil/smoothing", 1.0);
        begin(ui::TopoMode::Pencil);
        ui::ViewInfo view = topView();
        drag(path({px(-50, 0), px(0, 20), px(50, 0)}), view);
        scene::Node* topo = scene::Graph::current().find("topo");
        REQUIRE(topo);
        std::vector<retopo::Guide> g = retopo::retopoGuides(*topo);
        REQUIRE(g.size() == 1);
        CHECK(g[0].points.front().x == doctest::Approx(-50.0).epsilon(0.02));
        CHECK(g[0].points.back().x < 45.0);
        CHECK(g[0].points.back().x > 30.0);
    }
    SUBCASE("pencil with symmetry meets the middle and continues from the mirror")
    {
        meshNode("ref", plane());
        begin(ui::TopoMode::Pencil);
        ui::ViewInfo view = topView();
        drag(path({px(30, 0), px(30, 30)}), view);
        scene::Node* topo = scene::Graph::current().find("topo");
        REQUIRE(topo);
        ops::execute("setSymmetry", {{"args", {"topo"}}, {"axis", "x"}});
        // Drawn from the mirror image's end: the guide on the +X side carries on.
        drag(path({px(-30, 30), px(-30, 60)}), view);
        std::vector<retopo::Guide> g = retopo::retopoGuides(*topo);
        REQUIRE(g.size() == 1);
        CHECK(g[0].points.back().x == doctest::Approx(30.0).epsilon(0.05));
        CHECK(g[0].points.back().z == doctest::Approx(-60.0).epsilon(0.05));
        // Across the middle: cut where it meets the plane.
        drag(path({px(40, -40), px(-20, -40)}), view);
        g = retopo::retopoGuides(*topo);
        REQUIRE(g.size() == 2);
        for (const glm::dvec3& p : g[1].points)
            CHECK(p.x >= -1e-6);
        CHECK(g[1].points.back().x == doctest::Approx(0.0));
        // Ending a few pixels short of the middle lands on it.
        drag(path({px(40, -70), px(4, -70)}), view);
        g = retopo::retopoGuides(*topo);
        REQUIRE(g.size() == 3);
        CHECK(g[2].points.back().x == doctest::Approx(0.0));
    }
    SUBCASE("auto region and handles")
    {
        meshNode("ref", plane());
        begin(ui::TopoMode::Region);
        ui::ViewInfo view = topView();
        drag(path({px(-30, 0), px(30, 0)}), view);
        CHECK(tool()->regionFaceCount() > 20);
        toolKey(Qt::Key_Return);
        std::vector<retopo::ConstructRecord> recs = records();
        REQUIRE(recs.size() == 1);
        CHECK(recs[0].kind == retopo::ConstructKind::Region);
        REQUIRE(topoMesh());
        CHECK(topoMesh()->numFaces() > 4);
        CHECK(tool()->regionFaceCount() == 0);
        const int id = recs[0].id;

        // Faces sets the density; one far past the limit is refused instead of running for minutes.
        CHECK(tool()->editConstruct(id, [](nlohmann::json& spec) { spec["targetFaces"] = 60; }));
        CHECK(records()[0].counts.at(0) == doctest::Approx(60).epsilon(0.5));
        const size_t faces = topoMesh()->numFaces();
        CHECK_FALSE(tool()->editConstruct(id, [](nlohmann::json& spec) {
            spec.erase("targetFaces");
            spec["edgeLength"] = 0.001;
        }));
        CHECK(topoMesh()->numFaces() == faces);

        // The region undoes like any other edit.
        ops::execute("undo", nlohmann::json::object());
        CHECK(records()[0].spec.value("targetFaces", 0) == 0);
        ops::execute("undo", nlohmann::json::object());
        CHECK((!topoMesh() || topoMesh()->numFaces() == 0));
        ops::execute("redo", nlohmann::json::object());
        ops::execute("redo", nlohmann::json::object());
        REQUIRE(topoMesh());
        CHECK(topoMesh()->numFaces() == faces);

        tool()->setMode(ui::TopoMode::Handles);
        drag(path({px(-20, 0), px(20, 0)}), view);
        geo::Mesh before = *topoMesh();
        drag(path({px(-20, 0), px(-20, 15)}), view);
        const geo::Mesh* after = topoMesh();
        double moved = 0.0;
        for (geo::Index p = 0; p < before.pointCapacity() && p < after->pointCapacity(); ++p)
            if (before.pointValid(p) && after->pointValid(p))
                moved = std::max(moved, glm::length(after->position(p) - before.position(p)));
        CHECK(moved > 3.0);
    }
    ui::viewportTools::set(nullptr);
}

TEST_CASE("topology tool: Fill Rest retopologises everything left and joins every border round it")
{
    setup();
    meshNode("ref", plane());
    begin(ui::TopoMode::Patch);
    ui::ViewInfo view = topView();
    auto patchAt = [&](double x) {
        drag(path({px(x - 15, -15), px(x + 15, -15), px(x + 15, 15), px(x - 15, 15), px(x - 15, -13)}), view);
        toolKey(Qt::Key_Return);
    };
    auto boundaryLoops = [] { return int(geo::boundaryLoops(*topoMesh()).size()); };

    SUBCASE("two patches: the remesh is joined to both")
    {
        patchAt(-40.0);
        patchAt(40.0);
        REQUIRE(boundaryLoops() == 2);
        const size_t before = topoMesh()->numFaces();
        json r = ops::execute("retopoFillRest", {{"mesh", "topo"}, {"targetFaces", 800}});
        CHECK(r["borders"].get<int>() == 2);
        CHECK(topoMesh()->numFaces() > before + 200);
        // Only the reference's own outer edge is left open: both patch borders are joined.
        CHECK(boundaryLoops() == 1);
        // Nothing is left to fill.
        CHECK(ops::execute("retopoFillRest", {{"mesh", "topo"}, {"targetFaces", 800}})["faces"].get<int>() == 0);
        // One step undoes it all.
        ops::execute("undo", json::object());
        CHECK(topoMesh()->numFaces() == before);
    }
    SUBCASE("a ring's opening stays open")
    {
        PrefStore::get().set("general", "/topology/loopsRings", 2);
        PrefStore::get().set("general", "/topology/loopsInner", 0);
        tool()->setMode(ui::TopoMode::Loops);
        drag(path({px(-30, 0), px(-10, -10), px(10, -10), px(30, 0), px(10, 10), px(-10, 10), px(-29, 1)}), view);
        REQUIRE(boundaryLoops() == 2);
        json r = ops::execute("retopoFillRest", {{"mesh", "topo"}, {"targetFaces", 800}});
        CHECK(r["borders"].get<int>() == 1);
        // The plane's own edge and the ring's opening.
        CHECK(boundaryLoops() == 2);
        CHECK(r["open"].get<int>() == 2);
    }
    SUBCASE("a ring denser than the remesh grows rows before it")
    {
        PrefStore::get().set("general", "/topology/loopsRings", 2);
        PrefStore::get().set("general", "/topology/loopsInner", 0);
        tool()->setMode(ui::TopoMode::Loops);
        drag(path({px(-30, 0), px(-10, -10), px(10, -10), px(30, 0), px(10, 10), px(-10, 10), px(-29, 1)}), view);
        // More points round the ring than the remesh would put there.
        REQUIRE(tool()->editConstruct(records()[0].id, [](nlohmann::json& spec) { spec["points"] = 40; }));
        json r = ops::execute("retopoFillRest", {{"mesh", "topo"}, {"targetFaces", 150}});
        CHECK(r["rows"].get<int>() > 0);
        CHECK(boundaryLoops() == 2);
        // Off, nothing is grown.
        ops::execute("undo", json::object());
        CHECK(ops::execute("retopoFillRest", {{"mesh", "topo"}, {"targetFaces", 150}, {"growBorders", false}})["rows"].get<int>() == 0);
    }
    SUBCASE("with symmetry the result is mirrored")
    {
        tool()->setMode(ui::TopoMode::Pencil);
        drag(path({px(60, 60), px(70, 70)}), view);
        ops::execute("setSymmetry", {{"args", {"topo"}}, {"axis", "x"}});
        tool()->setMode(ui::TopoMode::Patch);
        patchAt(40.0);
        REQUIRE(boundaryLoops() == 2);
        json r = ops::execute("retopoFillRest", {{"mesh", "topo"}, {"targetFaces", 800}});
        CHECK(r["faces"].get<int>() > 100);
        CHECK(boundaryLoops() == 1);
        const geo::Mesh* m = topoMesh();
        int unpaired = 0;
        for (geo::Index p = 0; p < m->pointCapacity(); ++p)
        {
            if (!m->pointValid(p))
                continue;
            const glm::dvec3 q = m->position(p);
            bool found = false;
            for (geo::Index o = 0; o < m->pointCapacity() && !found; ++o)
                found = m->pointValid(o) && glm::length(m->position(o) - glm::dvec3(-q.x, q.y, q.z)) < 1e-3;
            unpaired += !found;
        }
        CHECK(unpaired == 0);
    }
    ui::viewportTools::set(nullptr);
}

TEST_CASE("retopo draw: a dense retopo mesh draws fast enough to orbit")
{
    setup();
    geo::PlaneOptions o;
    o.width = o.depth = 160.0;
    o.subdivX = o.subdivZ = 200;
    meshNode("ref", geo::makePlane(o));
    geo::PlaneOptions r = o;
    r.subdivX = r.subdivZ = 120;
    scene::Node* retopo = meshNode("retopo", geo::makePlane(r));
    ops::execute("retopoDrawSetReference", {{"mesh", "retopo"}, {"reference", "ref"}});
    (void)retopo;
    ui::viewportTools::set(std::make_unique<ui::RetopoDrawTool>(scene::Graph::current().find("ref")->id(), "retopo"));
    ui::ViewInfo view = topView();
    view.ortho = false;
    view.proj = glm::perspective(glm::radians(50.0), 1.0, 1.0, 1000.0);
    view.eye = {0.0, 200.0, 50.0};
    view.view = glm::lookAt(view.eye, glm::dvec3(0.0), glm::dvec3(0.0, 0.0, -1.0));
    auto frame = [&] {
        render::FrameState fs;
        std::vector<render::OverlayVertex> verts;
        ui::OverlayPainter p(verts, 1.0);
        auto t0 = std::chrono::steady_clock::now();
        ui::viewportTools::active()->draw(fs, p, view);
        return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    };
    const double first = frame();
    // The fastest frame, so other load on the machine doesn't count.
    double still = frame();
    for (int i = 0; i < 9; ++i)
        still = std::min(still, frame());
    MESSAGE("dense retopo draw: first " << first << " ms, still view " << still << " ms");
    // A still view reuses the occlusion pass: about 5 ms alone, under a 60 Hz frame with the full suite running beside it.
    CHECK(still < 16.0);
    ui::viewportTools::set(nullptr);
}

TEST_CASE("topology toolkit lists the constructs and follows the active one")
{
    setup();
    meshNode("ref", plane());
    begin(ui::TopoMode::Strip);
    drag(path({px(-60, -60), px(0, -60)}), topView());
    ui::TopologyToolkit kit;
    kit.show();
    auto* list = kit.findChild<QListWidget*>();
    REQUIRE(list);
    CHECK(list->count() == 1);
    // Lengths scrub in tenths of a centimetre.
    QApplication::processEvents();
    auto* width = kit.findChild<QDoubleSpinBox*>("construct/width");
    REQUIRE(width);
    CHECK(width->singleStep() == doctest::Approx(0.1));
    // Guides hide from the toolkit and come back.
    auto* guides = kit.findChild<QCheckBox*>("topologyGuides");
    REQUIRE(guides);
    CHECK(guides->isChecked());
    guides->setChecked(false);
    CHECK_FALSE(ui::showGuides());
    guides->setChecked(true);
    CHECK(ui::showGuides());
    ui::viewportTools::set(nullptr);
}

TEST_CASE("retopo draw: drag moves an edge or a face, Ctrl middle-drag moves a loop, a click still places a dot")
{
    setup();
    meshNode("ref", plane());
    scene::Graph& g = scene::Graph::current();
    // A 2x2 grid of 40 cm quads centred on the origin.
    auto P = [](double x, double z) { return json::array({x, 0.0, z}); };
    for (double x : {-40.0, 0.0})
        for (double z : {-40.0, 0.0})
            ops::execute("retopoDrawAddFace", {{"mesh", "retopo"}, {"reference", "ref"}, {"create", true}, {"weld", 0.5},
                                               {"points", {P(x, z), P(x, z + 40), P(x + 40, z + 40), P(x + 40, z)}}});
    auto mesh = [&]() -> const geo::Mesh& {
        g.evaluate();
        return *g.find("retopo")->as<scene::MeshPtr>(scene::MeshNode::kOutMesh);
    };
    REQUIRE(mesh().numFaces() == 4);
    REQUIRE(mesh().numPoints() == 9);
    auto at = [&](double x, double z) {
        const geo::Mesh& m = mesh();
        for (geo::Index p = 0; p < m.pointCapacity(); ++p)
            if (m.pointValid(p) && glm::length(m.position(p) - glm::dvec3(x, 0.0, z)) < 1e-6)
                return true;
        return false;
    };
    ui::viewportTools::set(std::make_unique<ui::RetopoDrawTool>(g.find("ref")->id(), "retopo"));
    auto* draw = ui::activeRetopoDraw();
    REQUIRE(draw);
    const ui::ViewInfo view = topView();
    // World +Z is up the screen in this view.
    auto spx = [](double x, double z) { return px(x, -z); };
    auto dragWith = [&](Qt::MouseButton button, QPointF from, QPointF to, Qt::KeyboardModifiers mods) {
        QMouseEvent press(QEvent::MouseButtonPress, from, from, button, button, mods);
        draw->mousePress(&press, view);
        for (int k = 1; k <= 5; ++k)
        {
            QPointF p = from + (to - from) * (k / 5.0);
            QMouseEvent move(QEvent::MouseMove, p, p, Qt::NoButton, button, mods);
            draw->mouseMove(&move, view);
        }
        QMouseEvent release(QEvent::MouseButtonRelease, to, to, button, Qt::NoButton, mods);
        draw->mouseRelease(&release, view);
    };

    // The right border's upper edge, grabbed at its middle.
    dragWith(Qt::LeftButton, spx(40, -20), spx(46, -20), Qt::NoModifier);
    CHECK(at(46, -40));
    CHECK(at(46, 0));
    CHECK(at(40, 40));

    // The lower left face, grabbed inside.
    dragWith(Qt::MiddleButton, spx(-20, 20), spx(-20, 26), Qt::NoModifier);
    CHECK(at(-40, 6));
    CHECK(at(-40, 46));
    CHECK(at(0, 46));
    CHECK(at(40, 40));

    // The middle column, through its upper edge.
    dragWith(Qt::MiddleButton, spx(0, -20), spx(-8, -20), Qt::ControlModifier);
    CHECK(at(-8, -40));
    CHECK(at(-8, 6));
    CHECK(at(-8, 46));
    CHECK(mesh().numPoints() == 9);

    // A click inside a face places a dot and moves nothing.
    dragWith(Qt::LeftButton, spx(20, 20), spx(20, 20), Qt::NoModifier);
    CHECK(mesh().numPoints() == 9);
    CHECK(at(40, 40));
    CHECK(retopo::retopoDrawDots(*g.find("retopo")).size() == 1);
    ui::viewportTools::set(nullptr);
}

namespace
{
/** Looking down -Z at (x, y), cmPerPx to the pixel, that point at pixel (100, 100). */
ui::ViewInfo zoomedFrontView(double x, double y, double cmPerPx)
{
    ui::ViewInfo v;
    v.eye = {x, y, 200.0};
    v.view = glm::lookAt(v.eye, glm::dvec3(x, y, 0.0), glm::dvec3(0.0, 1.0, 0.0));
    const double half = 100.0 * cmPerPx;
    // Reversed-Z as the viewport's cameras are, so pixel rays start in front of the sphere.
    v.proj = glm::ortho(-half, half, -half, half, 400.0, 1.0);
    v.width = v.height = 200.0;
    v.ortho = true;
    v.camera = "front";
    return v;
}

/** A quad on the front of a 50 cm sphere reference, with Retopo Draw running on it. */
ui::RetopoDrawTool* drawOnSphere()
{
    geo::SphereOptions o;
    o.subdivAxis = 48;
    o.subdivHeight = 48;
    meshNode("ref", geo::makeSphere(o));
    auto S = [](double x, double y) {
        const glm::dvec3 p = glm::normalize(glm::dvec3(x, y, 1.0)) * 50.0;
        return json::array({p.x, p.y, p.z});
    };
    ops::execute("retopoDrawAddFace", {{"mesh", "retopo"}, {"reference", "ref"}, {"create", true},
                                       {"points", {S(-0.4, -0.4), S(0.4, -0.4), S(0.4, 0.4), S(-0.4, 0.4)}}});
    ui::viewportTools::set(std::make_unique<ui::RetopoDrawTool>(scene::Graph::current().find("ref")->id(), "retopo"));
    REQUIRE(ui::activeRetopoDraw());
    return ui::activeRetopoDraw();
}

const geo::Mesh& retopoMesh()
{
    scene::Graph& g = scene::Graph::current();
    g.evaluate();
    return *g.find("retopo")->as<scene::MeshPtr>(scene::MeshNode::kOutMesh);
}

/** The retopo point nearest to p. */
geo::Index nearestPoint(const glm::dvec3& p)
{
    const geo::Mesh& m = retopoMesh();
    geo::Index best = geo::kInvalid;
    for (geo::Index q = 0; q < m.pointCapacity(); ++q)
        if (m.pointValid(q) && (best == geo::kInvalid || glm::length(m.position(q) - p) < glm::length(m.position(best) - p)))
            best = q;
    return best;
}

void drawDrag(Qt::MouseButton button, QPointF from, QPointF to, const ui::ViewInfo& view, Qt::KeyboardModifiers mods = Qt::NoModifier)
{
    ui::RetopoDrawTool* draw = ui::activeRetopoDraw();
    QMouseEvent press(QEvent::MouseButtonPress, from, from, button, button, mods);
    draw->mousePress(&press, view);
    for (int k = 1; k <= 5; ++k)
    {
        QPointF p = from + (to - from) * (k / 5.0);
        QMouseEvent move(QEvent::MouseMove, p, p, Qt::NoButton, button, mods);
        draw->mouseMove(&move, view);
    }
    QMouseEvent release(QEvent::MouseButtonRelease, to, to, button, Qt::NoButton, mods);
    draw->mouseRelease(&release, view);
}
} // namespace

TEST_CASE("retopo fill never covers existing faces")
{
    setup();
    meshNode("ref", plane());
    // A slanted quad, a strip under it and an arm to the right, leaving a V-shaped gap (screen pixels of a top view).
    auto P = [](double x, double y) { return json::array({x - 100.0, 0.0, 100.0 - y}); };
    auto face = [&](std::vector<json> pts) {
        ops::execute("retopoDrawAddFace", {{"mesh", "retopo"}, {"reference", "ref"}, {"create", true}, {"weld", 0.5}, {"points", pts}});
    };
    const json tl = P(70, 40), tr = P(95, 47), a = P(45, 94), b = P(20, 87), c = P(89, 89), d = P(138, 62);
    const json la = P(44, 114), lc = P(106, 100), ld = P(159, 75);
    face({tr, tl, b, a});
    face({a, la, lc, c});
    face({c, lc, ld, d});
    ui::viewportTools::set(std::make_unique<ui::RetopoDrawTool>(scene::Graph::current().find("ref")->id(), "retopo"));
    const int before = int(retopoMesh().numFaces());
    REQUIRE(retopoMesh().numPoints() == 9);
    for (QPointF at : {QPointF(78, 75), QPointF(108, 73)})
    {
        drawDrag(Qt::LeftButton, at, at, topView(), Qt::ShiftModifier);
        REQUIRE(int(retopoMesh().numFaces()) == before + 1);
        for (const json& corner : {tr, a, c, d})
        {
            const geo::Mesh& m = retopoMesh();
            const std::vector<geo::Index> pts = m.facePoints(geo::Index(before));
            const geo::Index p = nearestPoint({corner[0].get<double>(), 0.0, corner[2].get<double>()});
            CHECK(std::find(pts.begin(), pts.end(), p) != pts.end());
        }
        UndoStack::get().undo();
        CHECK(int(retopoMesh().numFaces()) == before);
    }
    ui::viewportTools::set(nullptr);
}

TEST_CASE("retopo draw: a point dragged to the symmetry plane welds with its mirror")
{
    setup();
    meshNode("ref", plane());
    auto P = [](double x, double z) { return json::array({x, 0.0, z}); };
    ops::execute("retopoDrawAddFace",
                 {{"mesh", "retopo"}, {"reference", "ref"}, {"create", true}, {"weld", 0.5}, {"points", {P(0, 0), P(50, 0), P(50, 40), P(20, 40)}}});
    scene::Graph& g = scene::Graph::current();
    scene::Node* n = g.find("retopo");
    g.setValue({n->id(), scene::MeshNode::kSymmetry, -1}, int64_t(1));
    ops::execute("retopoDrawAddFace",
                 {{"mesh", "retopo"}, {"reference", "ref"}, {"weld", 0.5}, {"points", {P(50, 0), P(80, 0), P(80, 40), P(50, 40)}}});
    if (retopoMesh().numFaces() == 3)
        ops::execute("retopoDrawAddFace",
                     {{"mesh", "retopo"}, {"reference", "ref"}, {"weld", 0.5}, {"points", {P(0, 0), P(-50, 0), P(-50, 40), P(-20, 40)}}});
    REQUIRE(retopoMesh().numFaces() == 4);
    REQUIRE(retopoMesh().numPoints() == 11);
    ui::viewportTools::set(std::make_unique<ui::RetopoDrawTool>(g.find("ref")->id(), "retopo"));
    const ui::ViewInfo view = topView();
    auto spx = [](double x, double z) { return px(x, -z); };
    auto welded = [&] {
        CHECK(retopoMesh().numPoints() == 10);
        CHECK(retopoMesh().numFaces() == 4);
        const glm::dvec3 mid = retopoMesh().position(nearestPoint({0.0, 0.0, 40.0}));
        CHECK(std::abs(mid.x) < 1e-9);
        CHECK(std::abs(mid.z - 40.0) < 1.0);
    };
    // From either side: on the plane, a little off it, and right across, where the other one was and beyond.
    for (double from : {20.0, -20.0})
        for (double to : {0.0, 4.0, -4.0, from * -1.0, from * -2.5})
        {
            CAPTURE(from);
            CAPTURE(to);
            drawDrag(Qt::LeftButton, spx(from, 40), spx(to, 40), view);
            welded();
            UndoStack::get().undo();
            REQUIRE(retopoMesh().numPoints() == 11);
        }
    // The mirror follows during the drag, and the two are drawn as one point once they meet.
    {
        ui::RetopoDrawTool* draw = ui::activeRetopoDraw();
        auto drawnAt = [&](double x) {
            render::FrameState fs;
            std::vector<render::OverlayVertex> verts;
            ui::OverlayPainter painter(verts, 1.0);
            draw->draw(fs, painter, view);
            return std::ranges::any_of(fs.tris3d, [&](const auto& v) { return glm::length(glm::dvec2(v.pos.x, v.pos.z) - glm::dvec2(x, 40.0)) < 1e-3; });
        };
        auto moveTo = [&](double x) {
            QMouseEvent move(QEvent::MouseMove, spx(x, 40), spx(x, 40), Qt::NoButton, Qt::LeftButton, Qt::NoModifier);
            draw->mouseMove(&move, view);
        };
        QMouseEvent press(QEvent::MouseButtonPress, spx(20, 40), spx(20, 40), Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
        draw->mousePress(&press, view);
        moveTo(12);
        CHECK(drawnAt(12));
        CHECK(drawnAt(-12));
        CHECK_FALSE(drawnAt(-20));
        CHECK_FALSE(draw->merging());
        moveTo(3);
        CHECK(drawnAt(0));
        CHECK(draw->merging());
        moveTo(20);
        CHECK_FALSE(draw->merging());
        QMouseEvent release(QEvent::MouseButtonRelease, spx(20, 40), spx(20, 40), Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
        draw->mouseRelease(&release, view);
        REQUIRE(retopoMesh().numPoints() == 11);
        UndoStack::get().undo();
    }
    // Clear of the plane the two only move, mirrored.
    drawDrag(Qt::LeftButton, spx(20, 40), spx(12, 40), view);
    CHECK(retopoMesh().numPoints() == 11);
    CHECK(retopoMesh().position(nearestPoint({-12.0, 0.0, 40.0})).x == doctest::Approx(-12.0));
    UndoStack::get().undo();
    // Merged into another vertex, the mirrored side merges too.
    drawDrag(Qt::LeftButton, spx(20, 40), spx(50, 40), view);
    CHECK(retopoMesh().numPoints() == 9);
    ui::viewportTools::set(nullptr);
}

TEST_CASE("retopo draw: Ctrl Shift click deletes an edge, with Alt its loop")
{
    setup();
    meshNode("ref", plane());
    auto P = [](double x, double z) { return json::array({x, 0.0, z}); };
    for (double x : {-60.0, -20.0, 20.0})
        for (double z : {-40.0, 0.0})
            ops::execute("retopoDrawAddFace", {{"mesh", "retopo"}, {"reference", "ref"}, {"create", true}, {"weld", 0.5},
                                               {"points", {P(x, z), P(x, z + 40), P(x + 40, z + 40), P(x + 40, z)}}});
    scene::Graph& g = scene::Graph::current();
    ui::viewportTools::set(std::make_unique<ui::RetopoDrawTool>(g.find("ref")->id(), "retopo"));
    const ui::ViewInfo view = topView();
    const Qt::KeyboardModifiers one = Qt::ControlModifier | Qt::ShiftModifier, loop = one | Qt::AltModifier;
    auto click = [&](double x, double z, Qt::KeyboardModifiers mods) { drawDrag(Qt::LeftButton, px(x, -z), px(x, -z), view, mods); };
    REQUIRE(retopoMesh().numFaces() == 6);

    // A border, and the inside of a face, are no loop.
    click(-60, -20, loop);
    click(0, 20, loop);
    CHECK(retopoMesh().numFaces() == 6);
    CHECK(retopoMesh().numPoints() == 12);

    // Right by a vertex still takes the edge's loop.
    click(-20, -3, loop);
    CHECK(retopoMesh().numFaces() == 4);
    CHECK(retopoMesh().numPoints() == 9);
    for (geo::Index f = 0; f < retopoMesh().faceCapacity(); ++f)
        CHECK(retopoMesh().facePoints(f).size() == 4);
    UndoStack::get().undo();
    CHECK(retopoMesh().numFaces() == 6);

    // One edge; Ctrl Alt there takes the face instead.
    click(-20, -20, one);
    CHECK(retopoMesh().numFaces() == 5);
    UndoStack::get().undo();
    click(-22, -20, Qt::ControlModifier | Qt::AltModifier);
    CHECK(retopoMesh().numFaces() == 5);
    UndoStack::get().undo();
    CHECK(retopoMesh().numFaces() == 6);

    // With symmetry the mirrored loop goes too.
    g.setValue({g.find("retopo")->id(), scene::MeshNode::kSymmetry, -1}, int64_t(1));
    click(-20, -20, loop);
    CHECK(retopoMesh().numFaces() == 2);
    CHECK(retopoMesh().numPoints() == 6);
    ui::viewportTools::set(nullptr);
}

TEST_CASE("retopo draw: Shift during a loop drag snaps it")
{
    setup();
    meshNode("ref", plane());
    auto P = [](double x, double z) { return json::array({x, 0.0, z}); };
    ops::execute("retopoDrawAddFace", {{"mesh", "retopo"}, {"reference", "ref"}, {"create", true},
                                       {"points", {P(-40, -40), P(-40, 40), P(40, 40), P(40, -40)}}});
    ui::viewportTools::set(std::make_unique<ui::RetopoDrawTool>(scene::Graph::current().find("ref")->id(), "retopo"));
    const ui::ViewInfo view = topView();
    const QPointF from = px(-25, -40), to = px(-13, -40);
    ui::RetopoDrawTool* draw = ui::activeRetopoDraw();
    QMouseEvent press(QEvent::MouseButtonPress, from, from, Qt::LeftButton, Qt::LeftButton, Qt::ControlModifier);
    draw->mousePress(&press, view);
    QMouseEvent move(QEvent::MouseMove, to, to, Qt::NoButton, Qt::LeftButton, Qt::ControlModifier | Qt::ShiftModifier);
    draw->mouseMove(&move, view);
    QMouseEvent release(QEvent::MouseButtonRelease, to, to, Qt::LeftButton, Qt::NoButton, Qt::ControlModifier | Qt::ShiftModifier);
    draw->mouseRelease(&release, view);
    REQUIRE(retopoMesh().numPoints() == 6);
    // 27 of 80 cm along is 34%, so 30%: x = -16.
    CHECK(std::abs(retopoMesh().position(nearestPoint({-16, 0, 40})).x + 16.0) < 1e-6);
    ui::viewportTools::set(nullptr);
}

TEST_CASE("retopo draw: an inserted loop's points can be grabbed close up")
{
    setup();
    drawOnSphere();
    // Ctrl click on the middle of the top edge, from far enough to see the whole quad.
    const glm::dvec3 corner = glm::normalize(glm::dvec3(0.4, 0.4, 1.0)) * 50.0;
    const ui::ViewInfo far = zoomedFrontView(0.0, 0.0, 1.0);
    drawDrag(Qt::LeftButton, QPointF(100.0, 100.0 + corner.y), QPointF(100.0, 100.0 + corner.y), far, Qt::ControlModifier);
    REQUIRE(retopoMesh().numPoints() == 6);

    const glm::dvec3 top = glm::normalize(glm::dvec3(0.0, 0.4, 1.0)) * 50.0;
    const geo::Index p = nearestPoint(top);
    const glm::dvec3 was = retopoMesh().position(p);
    CHECK(std::abs(was.x) < 0.5);
    // 0.05 cm to the pixel: the occlusion slack is a fraction of a millimetre here.
    const ui::ViewInfo close = zoomedFrontView(was.x, was.y, 0.05);
    drawDrag(Qt::MiddleButton, QPointF(100, 100), QPointF(140, 100), close);
    CHECK(retopoMesh().position(p).x == doctest::Approx(was.x + 2.0).epsilon(0.05));
    CHECK(retopoMesh().position(p).z > 40.0);
    ui::viewportTools::set(nullptr);
}

TEST_CASE("retopo draw: Ctrl Shift click deletes a large face whose middle sinks under a curved reference")
{
    setup();
    drawOnSphere();
    REQUIRE(retopoMesh().numFaces() == 1);
    drawDrag(Qt::LeftButton, QPointF(100, 100), QPointF(100, 100), zoomedFrontView(0.0, 0.0, 0.5),
             Qt::ControlModifier | Qt::ShiftModifier);
    CHECK(retopoMesh().numFaces() == 0);
    ui::viewportTools::set(nullptr);
}

TEST_CASE("retopo draw: X-Ray Reference lets a point under the reference be grabbed")
{
    setup();
    drawOnSphere();
    // A corner pushed 5 cm under the surface.
    const glm::dvec3 corner = glm::normalize(glm::dvec3(0.4, 0.4, 1.0)) * 50.0;
    const geo::Index p = nearestPoint(corner);
    const glm::dvec3 under = corner * 0.9;
    ops::execute("retopoDrawMove", {{"mesh", "retopo"}, {"points", {p}}, {"positions", {json::array({under.x, under.y, under.z})}}});
    const ui::ViewInfo close = zoomedFrontView(under.x, under.y, 0.05);

    ui::setXrayReference(false);
    drawDrag(Qt::MiddleButton, QPointF(100, 100), QPointF(140, 100), close);
    CHECK(glm::length(retopoMesh().position(p) - under) < 1e-9);

    ui::setXrayReference(true);
    drawDrag(Qt::MiddleButton, QPointF(100, 100), QPointF(140, 100), close);
    CHECK(retopoMesh().position(p).x == doctest::Approx(under.x + 2.0).epsilon(0.05));
    CHECK(retopoMesh().position(p).z > 40.0);
    ui::setXrayReference(false);
    ui::viewportTools::set(nullptr);
}

TEST_CASE("retopo session: an existing mesh is edited on a snap surface, and conforms to it")
{
    setup();
    scene::duplicate::registerCommands();
    scene::Node* ref = meshNode("ref", plane());
    geo::Mesh grid = plane();
    for (glm::dvec3& p : grid.positions())
        p = p * 0.5 + glm::dvec3(0.0, 7.0, 0.0);
    scene::Node* nail = meshNode("nail", grid);
    scene::Graph& g = scene::Graph::current();
    g.select({nail->id()});

    // Alone, a mesh is what a new retopo mesh is drawn on.
    CHECK(ui::retopoSession()->reference == nail->id());
    CHECK(ui::retopoSession()->retopo == "nail_retopo");

    ui::surfaceSnap::setSurfaces({ref->id()});
    REQUIRE(ui::retopoSession());
    CHECK(ui::retopoSession()->reference == ref->id());
    CHECK(ui::retopoSession()->retopo == nail->path());
    REQUIRE(ui::connectRetopoSession(*ui::retopoSession()));
    ui::surfaceSnap::clear();
    CHECK(retopo::retopoDrawReference(g, nail->id()) == ref->id());
    CHECK(nail->as<double>(scene::MeshNode::kDrawOffset) > 0.0);

    ops::execute("retopoConform", {{"mesh", "nail"}});
    g.evaluate();
    for (const glm::dvec3& p : nail->as<scene::MeshPtr>(scene::MeshNode::kOutMesh)->positions())
        CHECK(std::abs(p.y) < 1e-9);
    UndoStack::get().undo();
    g.evaluate();
    CHECK(nail->as<scene::MeshPtr>(scene::MeshNode::kOutMesh)->positions()[0].y == doctest::Approx(7.0));

    const std::string copy = ops::execute("duplicate", {{"args", {"nail"}}})[0].get<std::string>();
    CHECK(retopo::retopoDrawReference(g, g.find(copy)->id()) == ref->id());
    g.select({g.find(copy)->id()});
    CHECK(ui::retopoSession()->retopo == g.find(copy)->path());
}

TEST_CASE("retopo conform: interior and border areas leave the other points where they are, with symmetry too")
{
    setup();
    scene::Graph& g = scene::Graph::current();
    meshNode("ref", plane());
    geo::Mesh low;
    for (int z = 0; z < 4; ++z)
        for (int x = 0; x < 4; ++x)
            low.addPoint({x * 30.0 - 45.0, 5.0 + x, z * 30.0 - 45.0});
    for (geo::Index z = 0; z < 3; ++z)
        for (geo::Index x = 0; x < 3; ++x)
        {
            const geo::Index a = z * 4 + x;
            low.addFace(std::vector<geo::Index>{a, a + 4, a + 5, a + 1});
        }
    scene::Node* n = meshNode("low", low);
    ops::execute("retopoDrawSetReference", {{"mesh", "low"}, {"reference", "ref"}});
    for (int64_t symmetry : {0, 1})
    {
        g.setValue({n->id(), scene::MeshNode::kSymmetry, -1}, symmetry);
        for (bool border : {false, true})
        {
            json call = {{"mesh", "low"}, {"area", border ? "border" : "interior"}};
            call[border ? "border" : "fit"] = true;
            ops::execute("retopoConform", call);
            g.evaluate();
            const geo::Mesh m = *n->as<scene::MeshPtr>(scene::MeshNode::kOutMesh);
            for (geo::Index p = 0; p < m.pointCapacity(); ++p)
            {
                if (m.isBoundaryPoint(p) == border)
                    CHECK(std::abs(m.position(p).y) < 1e-9);
                else
                    CHECK(m.position(p) == low.position(p));
            }
            UndoStack::get().undo();
        }
    }
    ui::viewportTools::set(nullptr);
}

TEST_CASE("retopo session: an Outliner click picks the reference and selects nothing, Esc there cancels")
{
    setup();
    scene::Graph& g = scene::Graph::current();
    scene::Node* ref = meshNode("ref", plane());
    scene::Node* low = meshNode("low", plane());
    REQUIRE(g.createNode(*scene::types::find("transform"), "group", scene::kNoNode, false));
    ops::execute("retopoDrawSetReference", {{"mesh", "low"}, {"reference", "ref"}});
    scene::Node* ref2 = meshNode("ref2", plane());
    g.select({low->id()});
    ui::registerRetopoActions();
    ui::Outliner o;
    o.resize(300, 300);
    o.show();
    QApplication::processEvents();
    auto click = [&](const char* name) {
        const auto found = o.findItems(name, Qt::MatchExactly | Qt::MatchRecursive);
        REQUIRE(!found.isEmpty());
        const QPointF at = QRectF(o.visualItemRect(found.front())).topLeft() + QPointF(30, 6);
        for (QEvent::Type type : {QEvent::MouseButtonPress, QEvent::MouseButtonRelease})
        {
            QMouseEvent e(type, at, o.viewport()->mapToGlobal(at), Qt::LeftButton, type == QEvent::MouseButtonPress ? Qt::LeftButton : Qt::NoButton,
                          Qt::NoModifier);
            QApplication::sendEvent(o.viewport(), &e);
        }
        QApplication::processEvents();
    };
    auto selected = [&] { return g.selection() == std::vector<scene::NodeId>{low->id()}; };

    ui::actions::run(json("retopo.pickReference"));
    REQUIRE(ui::activeRetopoPick() == ui::RetopoPick::Reference);
    // Not a mesh, and the retopo mesh itself: the pick waits on.
    click("group");
    click("low");
    CHECK(ui::activeRetopoPick() == ui::RetopoPick::Reference);
    CHECK(selected());
    click("ref2");
    CHECK(ui::activeRetopoPick() == ui::RetopoPick::None);
    CHECK(selected());
    CHECK(retopo::retopoDrawReference(g, low->id()) == ref2->id());
    REQUIRE(ui::activeRetopoDraw());
    CHECK(ui::activeRetopoDraw()->retopoName() == low->path());

    ui::actions::run(json("retopo.pickReference"));
    REQUIRE(ui::activeRetopoPick() == ui::RetopoPick::Reference);
    QKeyEvent esc(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier);
    QApplication::sendEvent(&o, &esc);
    QApplication::processEvents();
    CHECK(ui::activeRetopoPick() == ui::RetopoPick::None);

    // With no pick waiting a click selects again.
    click("ref");
    CHECK(g.selection() == std::vector<scene::NodeId>{ref->id()});
    ui::viewportTools::set(nullptr);
}

TEST_CASE("retopo session: setting the reference turns a lone mesh into the retopo mesh, and relax conforms its border")
{
    setup();
    scene::Node* ref = meshNode("ref", plane());
    geo::Mesh grid = plane();
    for (glm::dvec3& p : grid.positions())
        p = p * 0.5 + glm::dvec3(0.0, 7.0, 0.0);
    scene::Node* nail = meshNode("nail", grid);
    scene::Graph& g = scene::Graph::current();
    g.select({nail->id()});
    ui::viewportTools::set(std::make_unique<ui::RetopoDrawTool>(nail->id(), "nail_retopo"));
    REQUIRE(ui::setSessionReference(ref->id()));
    REQUIRE(ui::activeRetopoDraw());
    CHECK(ui::activeRetopoDraw()->retopoName() == nail->path());
    CHECK(ui::activeRetopoDraw()->reference() == ref->id());

    ui::TopologyToolkit kit;
    kit.show();
    bool shown = false;
    for (QLabel* l : kit.findChildren<QLabel*>())
        shown |= l->text() == QString::fromStdString(nail->path());
    CHECK(shown);

    // A default brush of 60 px reaches a corner at 50 px either way only from near it.
    drawDrag(Qt::LeftButton, px(45, 45), px(51, 51), topView(), Qt::ShiftModifier);
    g.evaluate();
    const geo::Mesh m = *nail->as<scene::MeshPtr>(scene::MeshNode::kOutMesh);
    int landed = 0;
    for (geo::Index p = 0; p < m.pointCapacity(); ++p)
        if (m.isBoundaryPoint(p) && std::abs(m.position(p).y) < 1e-9)
            ++landed;
    CHECK(landed > 0);
    ui::viewportTools::set(nullptr);
}
