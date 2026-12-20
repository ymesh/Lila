#include "ui/InkPanel.h"

#include "core/Log.h"
#include "core/PrefStore.h"
#include "ops/Command.h"
#include "scene/Graph.h"
#include "scene/Ink.h"
#include "scene/SceneIndex.h"
#include "ui/AttributeEditor.h"
#include "ui/ColorPopup.h"
#include "ui/Controls.h"
#include "ui/Icons.h"
#include "ui/Panels.h"
#include "ui/SpinScrub.h"
#include "ui/Theme.h"
#include "ui/ViewportDisplay.h"

#include <QApplication>
#include <QCheckBox>
#include <QDoubleSpinBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QSignalBlocker>
#include <QPointer>
#include <QTimer>
#include <QToolButton>
#include <QVBoxLayout>

#include <algorithm>
#include <memory>

namespace lila::ui::inkPanel
{
namespace vd = viewportDisplay;

QToolButton* swatch(QWidget* parent, glm::dvec3 linear, std::function<void(const glm::dvec3&)> changed)
{
    auto* b = new QToolButton(parent);
    b->setProperty("lilaRawColors", true);
    b->setFixedSize(36, 20);
    b->setToolTip("Line colour");
    auto paint = [b](const glm::dvec3& c) {
        b->setStyleSheet(QString("QToolButton { background: %1; border: 1px solid %2; border-radius: 3px; }")
                             .arg(colorMath::display(c).name(), themeColor("border").name()));
    };
    paint(linear);
    auto current = std::make_shared<glm::dvec3>(linear);
    QObject::connect(b, &QToolButton::clicked, b, [b, current, paint, changed] {
        colorPopup::Options o;
        o.value.color = *current;
        o.title = "Line Colour";
        o.changed = [paint, changed, current](const colorPopup::Value& v) {
            *current = v.color;
            paint(v.color);
            changed(v.color);
        };
        colorPopup::show(colorPopup::placeFor(b), o);
    });
    return b;
}

void setAttr(const std::string& plug, const nlohmann::json& value)
{
    try
    {
        ops::execute("setAttr", {{"args", {plug, value}}}, CallSource::UI);
    }
    catch (const CommandError& e)
    {
        log::error("{}", e.what());
    }
}

void addPlainOutline(QHBoxLayout* row, QWidget* parent)
{
    PrefStore& p = PrefStore::get();
    const bool cm = p.value<std::string>("general", vd::kOutlineUnits, "cm") == "cm";
    QDoubleSpinBox* width = controls::valueField(0.0, 100.0, 2, cm ? "cm" : "px", parent);
    width->setSingleStep(cm ? 0.1 : 0.5);
    setSpinDefault(width, cm ? 0.5 : 1.5);
    width->setValue(p.value<double>("general", vd::kOutlineWidth, cm ? 0.5 : 1.5));
    width->setToolTip("cm: part of the object, thinner further away. px: one width at any distance.");
    QObject::connect(width, &QDoubleSpinBox::valueChanged, width, [](double v) { PrefStore::get().set("general", vd::kOutlineWidth, v); });
    row->addWidget(width, 1);
    auto* units = new controls::Segmented(parent);
    units->add("cm", {}, "Width in cm: lines thin out with distance", 0);
    units->add("px", {}, "Width in pixels: one width at any distance", 1);
    units->setCurrent(cm ? 0 : 1);
    QObject::connect(units, &controls::Segmented::picked, width, [width](int i) {
        const bool toCm = i == 0;
        PrefStore::get().set("general", vd::kOutlineUnits, std::string(toCm ? "cm" : "px"));
        // The other unit's number means something else: start it from that unit's default.
        width->setSuffix(toCm ? " cm" : " px");
        width->setSingleStep(toCm ? 0.1 : 0.5);
        setSpinDefault(width, toCm ? 0.5 : 1.5);
        width->setValue(toCm ? 0.5 : 1.5);
    });
    row->addWidget(units);
    glm::dvec3 color(0.01);
    if (const nlohmann::json c = p.value("general", vd::kOutlineColor, nlohmann::json()); c.is_array() && c.size() == 3)
        color = glm::dvec3(c[0].get<double>(), c[1].get<double>(), c[2].get<double>());
    row->addWidget(swatch(parent, color, [](const glm::dvec3& c) {
        PrefStore::get().set("general", vd::kOutlineColor, nlohmann::json::array({c.r, c.g, c.b}));
    }));
}

namespace
{
std::vector<scene::Node*> lineSets()
{
    scene::Graph& g = scene::Graph::current();
    const std::vector<scene::Node*>& all = scene::sceneIndex::ofType(g, "inkSet");
    std::vector<scene::Node*> out(all.begin(), all.end());
    std::ranges::sort(out, {}, [](const scene::Node* n) { return n->name(); });
    return out;
}

/** What the panel shows, to rebuild only when it changes. */
std::string signature()
{
    namespace ik = scene::ink;
    const PrefStore& p = PrefStore::get();
    std::string s = std::to_string(p.value<bool>("general", vd::kOutline, false)) + "|" + p.value<std::string>("general", vd::kOutlineUnits, "cm") + "|" +
                    std::to_string(p.value<double>("general", vd::kOutlineWidth, 1.5)) + "|" + p.value("general", vd::kOutlineColor, nlohmann::json()).dump();
    for (const scene::Node* n : lineSets())
    {
        const glm::dvec3 c = n->as<glm::dvec3>(ik::kColor);
        s += "|" + n->name() + std::to_string(n->as<bool>(ik::kEnabled)) + std::to_string(n->as<double>(ik::kWidth)) +
             std::to_string(n->as<int64_t>(ik::kWidthUnits)) + std::to_string(c.r) + std::to_string(c.g) + std::to_string(c.b);
    }
    return s;
}

class InkPanelWidget : public QWidget
{
public:
    explicit InkPanelWidget(QWidget* parent) : QWidget(parent)
    {
        mLayout = new QVBoxLayout(this);
        mLayout->setContentsMargins(8, 8, 8, 8);
        mLayout->setSpacing(4);
        auto* timer = new QTimer(this);
        timer->setInterval(400);
        connect(timer, &QTimer::timeout, this, [this] { refresh(); });
        timer->start();
        rebuild();
    }

private:
    void refresh()
    {
        if (!isVisible())
            return;
        // Not while a field of the panel is being typed into: the rebuild would take its focus.
        if (QWidget* f = QApplication::focusWidget(); f && isAncestorOf(f))
            return;
        if (signature() != mShown)
            rebuild();
    }

    QHBoxLayout* row(const QString& label)
    {
        auto* r = new QHBoxLayout;
        r->setSpacing(4);
        if (!label.isNull())
        {
            auto* l = new QLabel(label, mBody);
            l->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
            l->setFixedWidth(52);
            r->addWidget(l);
        }
        mBodyLayout->addLayout(r);
        return r;
    }

    void heading(const QString& text)
    {
        auto* l = new QLabel(text, mBody);
        controls::setRole(l, "sectionTitle");
        mBodyLayout->addSpacing(6);
        mBodyLayout->addWidget(l);
    }

    void rebuild()
    {
        namespace ik = scene::ink;
        mShown = signature();
        delete mBody;
        mBody = new QWidget(this);
        mBodyLayout = new QVBoxLayout(mBody);
        mBodyLayout->setContentsMargins(0, 0, 0, 0);
        mBodyLayout->setSpacing(4);
        mLayout->insertWidget(0, mBody);

        PrefStore& p = PrefStore::get();
        auto* on = new QCheckBox("Ink", mBody);
        on->setChecked(p.value<bool>("general", vd::kOutline, false));
        on->setToolTip("Draw the Line Sets in the viewport (renders always do)");
        connect(on, &QCheckBox::toggled, this, [](bool v) { PrefStore::get().set("general", vd::kOutline, v); });
        mBodyLayout->addWidget(on);

        const std::vector<scene::Node*> sets = lineSets();
        if (sets.empty())
        {
            heading("Outline");
            addPlainOutline(row("Width"), mBody);
        }
        else
        {
            heading("Line Sets");
            for (const scene::Node* n : sets)
            {
                const std::string name = n->name();
                QHBoxLayout* r = row(QString());
                auto* enabled = new QCheckBox(QString::fromStdString(name), mBody);
                enabled->setChecked(n->as<bool>(ik::kEnabled));
                enabled->setToolTip("Draw this Line Set");
                connect(enabled, &QCheckBox::toggled, this, [name](bool v) { setAttr(name + ".enabled", v); });
                r->addWidget(enabled, 1);
                QDoubleSpinBox* width = controls::valueField(0.0, 100.0, 1, n->as<int64_t>(ik::kWidthUnits) == 1 ? "cm" : "px", mBody);
                width->setSingleStep(0.5);
                width->setValue(n->as<double>(ik::kWidth));
                setSpinAttrDefault(width, "inkSet", "width");
                width->setToolTip("Line width");
                width->setFixedWidth(72);
                connect(width, &QDoubleSpinBox::valueChanged, this, [name](double v) { setAttr(name + ".width", v); });
                r->addWidget(width);
                r->addWidget(swatch(mBody, n->as<glm::dvec3>(ik::kColor),
                                    [name](const glm::dvec3& c) { setAttr(name + ".color", nlohmann::json::array({c.r, c.g, c.b})); }));
                auto* edit = new QToolButton(mBody);
                edit->setIcon(icon("adjustments-horizontal"));
                edit->setAutoRaise(true);
                edit->setToolTip("Select it to edit every setting in the Attribute Editor");
                connect(edit, &QToolButton::clicked, this, [name] {
                    try
                    {
                        ops::execute("select", {{"args", {name}}}, CallSource::UI);
                    }
                    catch (const CommandError& e)
                    {
                        log::error("{}", e.what());
                    }
                });
                r->addWidget(edit);
            }
        }
        mBodyLayout->addSpacing(6);
        mBodyLayout->addWidget(controls::row("render.inkSet", "brush", mBody));
        mBodyLayout->addWidget(controls::row("render.inkBake", "vector-spline", mBody));
        mBodyLayout->addStretch(1);
    }

    QVBoxLayout* mLayout = nullptr;
    QWidget* mBody = nullptr;
    QVBoxLayout* mBodyLayout = nullptr;
    std::string mShown;
};
} // namespace

namespace
{
void run(const char* command, const nlohmann::json& call)
{
    try
    {
        ops::execute(command, call, CallSource::UI);
    }
    catch (const CommandError& e)
    {
        log::error("{}", e.what());
    }
}

/** The mesh's Ink section: the Line Sets that draw it, and its own lines. */
QWidget* meshSection(scene::NodeId id)
{
    namespace ik = scene::ink;
    scene::Graph& g = scene::Graph::current();
    const scene::Node* n = g.node(id);
    if (!n)
        return nullptr;
    const std::vector<scene::Node*> sets = lineSets();
    // Most scenes never use Ink, so the section waits until something does.
    if (sets.empty() && !PrefStore::get().value<bool>("general", vd::kOutline, false) && n->type().attrIndex(ik::kObjectLines) < 0)
        return nullptr;
    const std::string object = n->name();
    auto* w = new QWidget;
    auto* v = new QVBoxLayout(w);
    v->setContentsMargins(0, 0, 0, 0);
    v->setSpacing(4);
    // Line Sets change without this object changing (undo, their own editors), so the ticks follow them.
    std::vector<std::pair<QPointer<QCheckBox>, std::string>> ticks;
    if (sets.empty())
    {
        auto* empty = new QLabel("No Line Sets. Add one to draw lines on this object.", w);
        controls::setRole(empty, "dim");
        empty->setWordWrap(true);
        v->addWidget(empty);
    }
    for (const scene::Node* set : sets)
    {
        const std::string name = set->name();
        auto* r = new QHBoxLayout;
        auto* in = new QCheckBox(QString::fromStdString(name), w);
        in->setChecked(ik::includes(g, *set, id));
        in->setToolTip(set->as<bool>(ik::kEnabled) ? "Draws this object" : "Draws this object (the Line Set is off)");
        QObject::connect(in, &QCheckBox::toggled, in, [object, name](bool on) {
            run("inkInclude", {{"args", {object}}, {"set", name}, {"on", on}});
        });
        ticks.emplace_back(in, name);
        r->addWidget(in, 1);
        auto* edit = new QToolButton(w);
        edit->setIcon(icon("adjustments-horizontal"));
        edit->setAutoRaise(true);
        edit->setToolTip("Select the Line Set to edit it");
        QObject::connect(edit, &QToolButton::clicked, edit, [name] { run("select", {{"args", {name}}}); });
        r->addWidget(edit);
        v->addLayout(r);
    }
    v->addWidget(controls::row("render.inkSet", "brush", w));

    // This object's own lines, over whatever its Line Sets say.
    const int lines = n->type().attrIndex(ik::kObjectLines), width = n->type().attrIndex(ik::kObjectWidth),
              color = n->type().attrIndex(ik::kObjectColor), mix = n->type().attrIndex(ik::kObjectColorMix);
    auto* own = new QHBoxLayout;
    auto* on = new QCheckBox("Lines", w);
    on->setChecked(lines < 0 || n->as<bool>(lines));
    on->setToolTip("Off draws no lines on this object");
    QObject::connect(on, &QCheckBox::toggled, on, [object](bool b) { run("inkObject", {{"args", {object}}, {"lines", b}}); });
    own->addWidget(on, 1);
    QDoubleSpinBox* scale = controls::valueField(0.0, 20.0, 2, QString(QChar(0x00D7)), w);
    scale->setSingleStep(0.1);
    setSpinDefault(scale, 1.0);
    scale->setValue(width < 0 ? 1.0 : n->as<double>(width));
    scale->setToolTip("Scales this object's line width");
    scale->setFixedWidth(72);
    QObject::connect(scale, &QDoubleSpinBox::valueChanged, scale, [object](double x) { run("inkObject", {{"args", {object}}, {"width", x}}); });
    own->addWidget(scale);
    const bool colored = color >= 0 && mix >= 0 && n->as<double>(mix) > 0.0;
    QToolButton* sw = swatch(w, colored ? n->as<glm::dvec3>(color) : glm::dvec3(0.01), [object](const glm::dvec3& c) {
        run("inkObject", {{"args", {object}}, {"color", nlohmann::json::array({c.r, c.g, c.b})}});
    });
    sw->setToolTip(colored ? "This object's line colour" : "Pick a colour to give this object its own line colour");
    own->addWidget(sw);
    if (lines >= 0)
    {
        auto* clear = new QToolButton(w);
        clear->setIcon(icon("x"));
        clear->setAutoRaise(true);
        clear->setToolTip("Clear this object's own line settings");
        QObject::connect(clear, &QToolButton::clicked, clear, [object] { run("inkObject", {{"args", {object}}, {"clear", true}}); });
        own->addWidget(clear);
    }
    v->addSpacing(4);
    v->addLayout(own);
    auto* timer = new QTimer(w);
    timer->setInterval(400);
    QObject::connect(timer, &QTimer::timeout, w, [w, id, ticks] {
        if (!w->isVisible())
            return;
        scene::Graph& graph = scene::Graph::current();
        for (const auto& [box, name] : ticks)
        {
            const scene::Node* set = graph.find(name);
            if (!box || !set || !graph.node(id))
                continue;
            const QSignalBlocker block(box.data());
            box->setChecked(scene::ink::includes(graph, *set, id));
        }
    });
    timer->start();
    return w;
}
} // namespace

void registerPanel()
{
    attributeEditor::addSection("mesh", "Ink", meshSection);
    PrefStore::get().onChanged([shown = PrefStore::get().value<bool>("general", vd::kOutline, false)](const std::string& file) mutable {
        if (file != "general")
            return;
        const bool now = PrefStore::get().value<bool>("general", vd::kOutline, false);
        if (now != shown)
        {
            shown = now;
            attributeEditor::rebuildAll();
        }
    });
    panels::add({.id = kDock,
                 .title = "Ink",
                 .create = [](QWidget* p) -> QWidget* { return new InkPanelWidget(p); },
                 .area = Qt::RightDockWidgetArea,
                 .icon = "brush",
                 .open = false,
                 .toggleAction = "window.ink",
                 .keywords = {"ink", "outline", "line set", "line art", "toon", "freestyle", "contour"},
                 .floatFirst = true,
                 .floatWidth = 320,
                 .floatHeight = 240,
                 .docs = "ink"});
}
} // namespace lila::ui::inkPanel
