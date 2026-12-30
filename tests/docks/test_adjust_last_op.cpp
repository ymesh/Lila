#include <doctest/doctest.h>

#include "core/MainQueue.h"
#include "ops/Command.h"
#include "ops/Undo.h"
#include "scene/LastOp.h"
#include "scene/Node.h"
#include "scene/SceneCommands.h"
#include "ui/AdjustLastOp.h"
#include "ui/ExtrudeHandles.h"
#include "ui/ViewInfo.h"
#include "ui/SpinScrub.h"

#include <glm/gtc/matrix_transform.hpp>

#include <QAbstractSpinBox>
#include <QApplication>
#include <QElapsedTimer>
#include <QLabel>
#include <QMouseEvent>

#include <utility>

using namespace lila;
using json = nlohmann::json;

namespace
{
void sendMouse(QWidget* w, QEvent::Type type, QPoint at, Qt::MouseButton button, Qt::MouseButtons buttons)
{
    QMouseEvent e(type, at, w->mapToGlobal(at), button, buttons, Qt::NoModifier);
    QApplication::sendEvent(w, &e);
}

/** Drags w sideways, letting the editor's queued re-runs happen between moves as they would live. */
void scrub(QWidget* w, Qt::MouseButton button, int dx)
{
    const QPoint at(4, 4);
    sendMouse(w, QEvent::MouseButtonPress, at, button, button);
    for (int x = 6; x <= dx; x += 6)
    {
        sendMouse(w, QEvent::MouseMove, at + QPoint(x, 0), Qt::NoButton, button);
        QApplication::processEvents();
    }
    sendMouse(w, QEvent::MouseButtonRelease, at + QPoint(dx, 0), button, Qt::NoButton);
    QApplication::processEvents();
}

QLabel* labelNamed(QWidget* root, const QString& text)
{
    for (QLabel* l : root->findChildren<QLabel*>())
        if (l->text() == text)
            return l;
    return nullptr;
}

bool showsText(QWidget* root, const QString& part)
{
    for (QLabel* l : root->findChildren<QLabel*>())
        if (l->text().contains(part))
            return true;
    return false;
}

void installOnce()
{
    static bool installed = false;
    if (std::exchange(installed, true))
        return;
    mainq::init();
    ops::registerBuiltins();
    scene::types::registerBuiltins();
    scene::registerCommands();
    scene::lastOp::install();
    ui::installSpinScrub(qApp);
}

double thickness()
{
    const scene::lastOp::Op* op = scene::lastOp::current();
    REQUIRE(op);
    return op->call.value("thickness", 0.0);
}
} // namespace

TEST_CASE("scrubbing an Adjust Last Op field re-runs the op instead of finding the undo stack busy")
{
    installOnce();
    ops::execute("newScene", json::object());
    UndoStack::get().clear();
    const std::string cube = ops::execute("polyCube", {{"width", 100.0}, {"height", 100.0}, {"depth", 100.0}})[0];
    ops::execute("selectComponents", {{"args", {cube}}, {"faces", {0}}});
    ops::execute("polyExtrude", {{"thickness", 20.0}}, CallSource::UI);
    REQUIRE(scene::lastOp::live());

    ui::LastOpEditor editor;
    editor.resize(320, 400);
    editor.refresh();
    editor.show();
    QApplication::processEvents();

    QLabel* label = labelNamed(&editor, "Thickness");
    REQUIRE(label);
    scrub(label, Qt::LeftButton, 60);
    CHECK(thickness() != doctest::Approx(20.0));
    CHECK_FALSE(UndoStack::get().chunkOpen());
    CHECK_FALSE(showsText(&editor, "busy"));

    // A middle-drag on the field scrubs through the app-wide filter, which must leave the stack free too.
    const double before = thickness();
    QAbstractSpinBox* field = qobject_cast<QAbstractSpinBox*>(label->buddy());
    if (!field)
        for (QAbstractSpinBox* s : editor.findChildren<QAbstractSpinBox*>())
            if (s->isVisible())
            {
                field = s;
                break;
            }
    REQUIRE(field);
    scrub(field, Qt::MiddleButton, 60);
    CHECK(thickness() != doctest::Approx(before));
    CHECK_FALSE(UndoStack::get().chunkOpen());
    CHECK_FALSE(showsText(&editor, "busy"));
}

TEST_CASE("the Subdivide popup shows one Smooth, and the smoothing options only while it is on")
{
    installOnce();
    ops::execute("newScene", json::object());
    UndoStack::get().clear();
    const std::string cube = ops::execute("polyCube", {{"width", 100.0}, {"height", 100.0}, {"depth", 100.0}})[0];
    auto rows = [](std::initializer_list<const char*> names) {
        ui::LastOpEditor editor;
        editor.refresh();
        editor.show();
        QApplication::processEvents();
        std::vector<int> out;
        for (const char* name : names)
        {
            int visible = 0;
            for (QWidget* w : editor.findChildren<QWidget*>())
            {
                const QVariant text = w->property("text");
                visible += w->isVisible() && text.isValid() && text.toString() == name;
            }
            out.push_back(visible);
        }
        return out;
    };
    ops::execute("select", {{"args", {cube}}});
    ops::execute("polySubdivide", json::object(), CallSource::UI);
    CHECK(rows({"Smooth", "Keep Hard Edges", "UVs", "UV Corners"}) == std::vector<int>{1, 1, 1, 1});
    scene::lastOp::rerun({{"smoothMesh", false}});
    CHECK(rows({"Smooth", "Keep Hard Edges", "UVs", "UV Corners"}) == std::vector<int>{1, 0, 0, 0});
    ops::execute("undo", json::object());
    ops::execute("selectComponents", {{"args", {cube}}, {"faces", {0}}});
    ops::execute("polySubdivide", json::object(), CallSource::UI);
    CHECK(rows({"Smooth", "Keep Hard Edges", "UVs", "UV Corners"}) == std::vector<int>{1, 0, 0, 0});
}

TEST_CASE("Escape after an extrude keeps it and ends its handles")
{
    installOnce();
    ops::execute("newScene", json::object());
    UndoStack::get().clear();
    const std::string cube = ops::execute("polyCube", {{"width", 100.0}, {"height", 100.0}, {"depth", 100.0}})[0];
    ops::execute("selectComponents", {{"args", {cube}}, {"faces", {0}}});
    ops::execute("polyExtrude", {{"thickness", 20.0}}, CallSource::UI);

    ui::ExtrudeHandles handles;
    REQUIRE(handles.active());
    const size_t steps = UndoStack::get().undoCount();
    CHECK(handles.finish());
    CHECK_FALSE(handles.active());
    CHECK_FALSE(scene::lastOp::reachable());
    CHECK(UndoStack::get().undoCount() == steps);
    CHECK_FALSE(handles.finish());
}

TEST_CASE("Extrude handles show when the extruded faces go all the way round")
{
    installOnce();
    ops::execute("newScene", json::object());
    UndoStack::get().clear();
    const std::string cube = ops::execute("polyCube", {{"width", 100.0}, {"height", 100.0}, {"depth", 100.0}})[0];
    ops::execute("selectComponents", {{"args", {cube}}, {"faces", {0, 1, 2, 3, 4, 5}}});
    ops::execute("polyExtrude", {{"thickness", 20.0}}, CallSource::UI);

    ui::ViewInfo view;
    view.width = 400;
    view.height = 400;
    view.eye = {300, 200, 400};
    view.view = glm::lookAt(view.eye, glm::dvec3(0.0), glm::dvec3(0, 1, 0));
    view.proj = glm::perspective(glm::radians(45.0), 1.0, 1.0, 10000.0);

    ui::ExtrudeHandles handles;
    REQUIRE(handles.active());
    bool thickness = false;
    bool offset = false;
    for (int y = 0; y < 400; y += 2)
        for (int x = 0; x < 400; x += 2)
        {
            const ui::ExtrudeHandles::Handle h = handles.pick(QPointF(x, y), view);
            thickness |= h == ui::ExtrudeHandles::Handle::Thickness;
            offset |= h == ui::ExtrudeHandles::Handle::Offset;
        }
    CHECK(thickness);
    CHECK(offset);
}
