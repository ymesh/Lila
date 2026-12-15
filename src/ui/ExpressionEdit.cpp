#include "ui/ExpressionEdit.h"

#include "python/Python.h"
#include "rigmath/PythonExpression.h"
#include "scene/Graph.h"
#include "scene/Node.h"
#include "ui/CodeEdit.h"
#include "ui/editor/CodeEditor.h"
#include "ui/editor/Interpreter.h"

#include <QTimer>

namespace lila::ui
{
namespace
{
using scene::Graph;
namespace px = scene::pyexpr;

QList<CompletionEntry> expressionCompletions(scene::NodeId id, const QString& base)
{
    const scene::Node* n = Graph::current().node(id);
    if (!n)
        return {};
    QList<CompletionEntry> out;
    auto add = [&](const std::string& name, CompletionKind kind, const std::string& detail, const char* order) {
        CompletionEntry e;
        e.label = e.insertText = QString::fromStdString(name);
        e.detail = QString::fromStdString(detail);
        e.sortText = order + e.label;
        e.kind = kind;
        out.append(e);
    };
    const bool stateful = n->as<bool>(px::kStateful);
    const std::vector<python::ScopeName> scope = python::expressionScope();
    if (!base.isEmpty())
    {
        if (base == "state" && stateful)
            return interp::complete("dict");
        for (const scene::AttrDef& d : n->type().attrs)
            if ((d.flags & scene::AttrUser) && base == QString::fromStdString(d.name))
                return d.type == scene::PlugType::Vec3     ? interp::complete("lila.math.Vector")
                       : d.type == scene::PlugType::Matrix ? interp::complete("lila.math.Matrix")
                       : d.type == scene::PlugType::String ? interp::complete("str")
                                                           : QList<CompletionEntry>();
        for (const python::ScopeName& s : scope)
            if (s.isClass && base == QString::fromStdString(s.name))
                return interp::complete("lila.math." + base);
        return {};
    }
    for (const scene::AttrDef& d : n->type().attrs)
        if ((d.flags & scene::AttrUser) && !(d.flags & scene::AttrHidden))
            add(d.name, CompletionKind::Variable, (d.flags & scene::AttrOutput) ? "output" : "input", "a");
    for (const auto& [index, value] : n->elements(px::kInputs))
        add("v" + std::to_string(index), CompletionKind::Variable, "input", "a");
    add("output", CompletionKind::Variable, "output", "b");
    add("time", CompletionKind::Variable, "seconds", "b");
    add("frame", CompletionKind::Variable, "frame", "b");
    if (stateful)
    {
        add("state", CompletionKind::Variable, "kept between frames", "b");
        add("first", CompletionKind::Variable, "start frame", "b");
        add("dt", CompletionKind::Variable, "seconds per frame", "b");
    }
    for (const python::ScopeName& s : scope)
        add(s.name, s.isClass ? CompletionKind::Class : s.callable ? CompletionKind::Function : CompletionKind::Variable, {}, "m");
    return out;
}
} // namespace

CodeEdit* expressionCodeEdit(QWidget* parent, scene::NodeId id, bool showError)
{
    static const int clearsDrafts = Graph::current().addListener([](scene::Change c, scene::NodeId) {
        if (c == scene::Change::Cleared)
            CodeEdit::clearDrafts();
    });
    (void)clearsDrafts;

    auto* box = new CodeEdit(parent, 8, CodeEdit::Language::Python);
    box->python()->setUntitledName("Expression");
    box->python()->completer = [id](const QString& base) { return expressionCompletions(id, base); };
    if (const scene::Node* n = Graph::current().node(id))
        box->showText(n->as<std::string>(px::kCode));
    box->setDraftKey(QString("expression:%1").arg(id));
    if (showError)
    {
        auto refresh = [box, id] {
            Graph& g = Graph::current();
            g.evaluate();
            if (const scene::Node* n = g.node(id))
                box->setError(QString::fromStdString(n->as<std::string>(px::kError)));
        };
        refresh();
        // After the caller's own slot has set the code.
        QObject::connect(box, &CodeEdit::applied, box, [box, refresh] { QTimer::singleShot(0, box, refresh); });
    }
    return box;
}
} // namespace lila::ui
