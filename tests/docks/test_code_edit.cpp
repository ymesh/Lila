#include <doctest/doctest.h>

#include "TestUtil.h"

#include "rigmath/MathNodes.h"
#include "scene/Graph.h"
#include "ui/CodeEdit.h"
#include "ui/ExpressionEdit.h"
#include "ui/editor/CodeEditor.h"

#include <QKeyEvent>
#include <QMainWindow>
#include <QScrollArea>

#include <memory>

using namespace lila;
using namespace dockstest;

namespace
{
void codeBoxKey(QWidget* w, int key, Qt::KeyboardModifiers mods = Qt::NoModifier, const QString& text = {})
{
    QKeyEvent e(QEvent::KeyPress, key, mods, text);
    QApplication::sendEvent(w, &e);
}

bool offers(const QList<ui::CompletionEntry>& list, const char* label)
{
    for (const ui::CompletionEntry& e : list)
        if (e.label == label)
            return true;
    return false;
}
} // namespace

TEST_CASE("code box: Python lines are entered with Return, applied with Ctrl+Enter, reverted with Escape")
{
    ui::CodeEdit box(nullptr, 6, ui::CodeEdit::Language::Python);
    REQUIRE(box.python());
    QString sent;
    QObject::connect(&box, &ui::CodeEdit::applied, &box, [&](const QString& t) { sent = t; });
    box.showText("if first:");
    box.python()->moveCursor(QTextCursor::End);
    codeBoxKey(box.python(), Qt::Key_Return, Qt::NoModifier, "\r");
    CHECK(box.python()->blockCount() == 2);
    CHECK(sent.isEmpty());
    box.python()->insertPlainText("a = 1");
    codeBoxKey(box.python(), Qt::Key_Return, Qt::ControlModifier);
    CHECK(sent == "if first:\n    a = 1");
    box.python()->insertPlainText("23");
    codeBoxKey(box.python(), Qt::Key_Escape);
    CHECK(box.text() == "if first:\n    a = 1");

    const int small = box.python()->minimumHeight();
    box.python()->setPlainText(QString("x\n").repeated(15));
    CHECK(box.python()->minimumHeight() > small);
}

TEST_CASE("code box: unapplied edits come back when the box is rebuilt, but not over other code")
{
    auto make = [](const char* applied) {
        auto box = std::make_unique<ui::CodeEdit>(nullptr, 6, ui::CodeEdit::Language::Python);
        box->showText(applied);
        box->setDraftKey("test");
        return box;
    };
    ui::CodeEdit::clearDrafts();
    make("a")->python()->setPlainText("a + 1");
    CHECK(make("a")->text() == "a + 1");
    CHECK(make("b")->text() == "b");
    CHECK(make("a")->text() == "a");

    // Two panels on one node: what one applies, the other no longer holds as an edit.
    auto box = make("a");
    box->python()->setPlainText("a + 2");
    box->showText("a + 2");
    box->showText("a + 3");
    CHECK(box->text() == "a + 3");
    ui::CodeEdit::clearDrafts();
}

TEST_CASE("a pythonExpression's code is a Python box in the node editor, completing its own ports")
{
    registerTexGraphUi();
    rigmath::registerTypes();
    if (!ops::find("pythonExpression"))
        rigmath::registerCommands();
    run("newScene");
    run("pythonExpression", {{"name", "px"}, {"inputs", {{"target", "matrix"}}}, {"outputs", {{"aim", "vector"}}}, {"stateful", true}});
    run("select", {{"args", {"px"}}});

    QMainWindow win;
    auto* editor = new ui::NodeEditor(&win, "scene");
    win.setCentralWidget(editor);
    pump();
    editor->selectAll();
    pump();
    auto* box = editor->findChild<ui::CodeEdit*>();
    REQUIRE(box);
    REQUIRE(box->python());
    box->python()->setPlainText("aim = (1, 2, 3)\ncount = 1");
    codeBoxKey(box->python(), Qt::Key_Return, Qt::ControlModifier);
    pump();
    CHECK(run("getAttr", {{"args", {"px.code"}}}) == "aim = (1, 2, 3)\ncount = 1");

    const auto names = box->python()->completer({});
    CHECK(offers(names, "target"));
    CHECK(offers(names, "aim"));
    CHECK(offers(names, "state"));
    CHECK_FALSE(offers(names, "polyCube"));
    run("newScene");
}
