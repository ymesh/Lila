#include <doctest/doctest.h>

#include "TestUtil.h"

#include "geo/Mesh.h"
#include "scene/Graph.h"
#include "scene/Isolation.h"
#include "scene/MeshNodes.h"
#include "scene/Modifiers.h"
#include "ui/Actions.h"
#include "ui/Camera.h"
#include "ui/KnifeTool.h"
#include "ui/TargetWeldTool.h"
#include "ui/ViewportTool.h"

#include <QKeyEvent>
#include <QMouseEvent>

#include <cmath>

using namespace lila;
using namespace lila::ui;
using json = nlohmann::json;
using dockstest::run;

namespace
{
ViewInfo isolateFrontView()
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

/** A 100 cm cube seen from the front, its view showing only the face at the back. */
struct BackFaceOnly
{
    std::string name;
    scene::NodeId id = scene::kNoNode;
    scene::isolation::Set set;
    ViewInfo view = isolateFrontView();

    BackFaceOnly()
    {
        run("newScene");
        name = run("polyCube", {{"width", 100}, {"height", 100}, {"depth", 100}})[0];
        id = scene::Graph::current().find(name)->id();
        const scene::MeshPtr m = mesh();
        for (geo::Index f = 0; f < m->faceCapacity(); ++f)
            if (m->faceNormal(f).z < -0.5)
                set.partial[id] = {{f}, m->faceCapacity()};
        set.nodes.insert(id);
        set.touch();
        view.isolation = &set;
        scene::isolation::setActiveProvider([this] { return &set; });
        run("select", {{"args", {name}}});
    }
    ~BackFaceOnly()
    {
        viewportTools::set(nullptr);
        scene::isolation::setActiveProvider({});
    }

    scene::MeshPtr mesh() const
    {
        scene::Graph& g = scene::Graph::current();
        g.evaluate();
        return scene::modifiers::cage(g, id);
    }
    void mouse(QEvent::Type type, const glm::dvec3& world)
    {
        const QPointF at = *view.project(world);
        const bool up = type == QEvent::MouseButtonRelease;
        QMouseEvent e(type, at, at, Qt::LeftButton, up ? Qt::NoButton : Qt::LeftButton, Qt::NoModifier);
        if (up)
            viewportTools::active()->mouseRelease(&e, view);
        else if (type == QEvent::MouseMove)
            viewportTools::active()->mouseMove(&e, view);
        else
            viewportTools::active()->mousePress(&e, view);
    }
    void click(const glm::dvec3& world)
    {
        mouse(QEvent::MouseButtonPress, world);
        mouse(QEvent::MouseButtonRelease, world);
    }
    void key(int k)
    {
        QKeyEvent e(QEvent::KeyPress, k, Qt::NoModifier);
        viewportTools::active()->keyPress(&e, view);
    }
    /** Points of the mesh off the corners, at the front (z > 0) or the back. */
    int cutPoints(bool front) const
    {
        const scene::MeshPtr m = mesh();
        int n = 0;
        for (geo::Index p = 0; p < m->pointCapacity(); ++p)
            if (m->pointValid(p) && std::abs(m->position(p).x) < 49.0 && (m->position(p).z > 0.0) == front)
                ++n;
        return n;
    }
};
} // namespace

TEST_CASE("the knife reaches past faces isolated away and leaves them uncut")
{
    dockstest::registerTexGraphUi();
    registerKnifeActions();
    for (bool through : {false, true})
    {
        CAPTURE(through);
        BackFaceOnly s;
        REQUIRE(s.set.isPartial(s.id));
        REQUIRE(actions::run("mesh.knife"));
        if (through)
            s.key(Qt::Key_X);
        s.click({0, 49, -50});
        s.click({0, -49, -50});
        s.key(Qt::Key_Return);
        CHECK(s.mesh()->numFaces() == 7);
        CHECK(s.cutPoints(false) == 2);
        CHECK(s.cutPoints(true) == 0);

        // Both halves of the cut face still show, and nothing else does.
        const auto faces = s.set.shownFaces(s.id, *s.mesh());
        for (geo::Index f = 0; f < s.mesh()->faceCapacity(); ++f)
            CHECK(bool(faces[f]) == (s.mesh()->faceNormal(f).z < -0.5));
    }
}

TEST_CASE("the knife cannot start on a face isolated away")
{
    dockstest::registerTexGraphUi();
    registerKnifeActions();
    BackFaceOnly s;
    REQUIRE(actions::run("mesh.knife"));
    // Over the front face, outside the back one's outline.
    s.click({0, 49, 50});
    s.click({0, -49, 50});
    s.key(Qt::Key_Return);
    CHECK(s.mesh()->numFaces() == 6);

    // The same clicks cut once the isolation ends, with the tool still on.
    s.set.clear();
    s.click({0, 49, 50});
    s.click({0, -49, 50});
    s.key(Qt::Key_Return);
    CHECK(s.cutPoints(true) == 2);
}

TEST_CASE("target weld takes only the vertices a view shows")
{
    dockstest::registerTexGraphUi();
    registerTargetWeldActions();
    BackFaceOnly s;
    run("selectMode", {{"args", {"vertex"}}});
    REQUIRE(actions::run("mesh.targetWeld"));
    s.mouse(QEvent::MouseButtonPress, {-50, 50, 50});
    s.mouse(QEvent::MouseMove, {50, 50, 50});
    s.mouse(QEvent::MouseButtonRelease, {50, 50, 50});
    CHECK(s.mesh()->numPoints() == 8);
    s.mouse(QEvent::MouseButtonPress, {-50, 50, -50});
    s.mouse(QEvent::MouseMove, {50, 50, -50});
    s.mouse(QEvent::MouseButtonRelease, {50, 50, -50});
    CHECK(s.mesh()->numPoints() == 7);
}
