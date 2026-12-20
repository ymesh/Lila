#include "ui/VertexColorToolkit.h"

#include "core/PrefStore.h"
#include "geo/ColorSets.h"
#include "scene/Components.h"
#include "scene/Graph.h"
#include "scene/MeshNodes.h"
#include "scene/Modifiers.h"
#include "ui/Actions.h"
#include "ui/AdjustLastOp.h"
#include "ui/Controls.h"
#include "ui/DockSidebar.h"
#include "ui/GradeControls.h"
#include "ui/LevelsEditor.h"
#include "ui/Theme.h"
#include "ui/Icons.h"
#include "ui/OptionBox.h"
#include "ui/ToolkitLayout.h"
#include "ui/UiCommands.h"
#include "ui/ViewportDisplay.h"
#include "vcolor/VertexColors.h"
#include "ui/SpinScrub.h"

#include <QApplication>
#include <QComboBox>
#include <QDockWidget>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QMenu>
#include <QPushButton>
#include <QScrollArea>
#include <QTimer>
#include <QToolButton>
#include <QVBoxLayout>

#include <algorithm>
#include <array>

namespace lila::ui
{
namespace
{
constexpr const char* kVertexColorCollapsedPref = "/vertexColorToolkit/collapsed";
constexpr std::array<const char*, 3> kViewModes = {"shaded", "unlit", "off"};
constexpr std::array<const char*, 5> kChannels = {"rgb", "r", "g", "b", "a"};

QDockWidget* findVertexColorDock()
{
    for (QWidget* w : QApplication::topLevelWidgets())
        if (auto* d = w->findChild<QDockWidget*>(kVertexColorToolkitDock))
            return d;
    return nullptr;
}

QWidget* vcolorGroup(const std::vector<QToolButton*>& buttons, const std::vector<std::string>& more, QWidget* parent)
{
    std::vector<QWidget*> items;
    for (QToolButton* b : buttons)
        if (b)
            items.push_back(b);
    if (!more.empty())
        items.push_back(controls::overflow(more, parent));
    return controls::grid(items, kToolkitColumns, parent);
}

QFormLayout* vcolorForm(QWidget* parent)
{
    auto* f = new QFormLayout(parent);
    f->setContentsMargins(0, 0, 0, 4);
    f->setLabelAlignment(Qt::AlignRight | Qt::AlignVCenter);
    f->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    f->setHorizontalSpacing(8);
    f->setVerticalSpacing(4);
    return f;
}

/**
 * The mesh edits land on, or null while that can't be edited (a modifier editing its input, say) or would have to bake
 * a procedural source first: looking must never change the scene.
 */
const scene::MeshPtr* editableMesh(scene::Graph& g, scene::NodeId id)
{
    try
    {
        if (scene::modifiers::editBakes(g, id))
            return nullptr;
        const auto* m = std::get_if<scene::MeshPtr>(&g.storedValue(scene::modifiers::editPlug(g, id)));
        return m && *m ? m : nullptr;
    }
    catch (const std::exception&)
    {
        return nullptr;
    }
}
} // namespace

VertexColorToolkit::VertexColorToolkit(QWidget* parent) : QWidget(parent)
{
    auto* outer = new QVBoxLayout(this);
    outer->setContentsMargins(0, 0, 0, 0);
    auto* scroll = new QScrollArea(this);
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    outer->addWidget(scroll);
    auto* body = new QWidget(scroll);
    auto* root = new QVBoxLayout(body);
    root->setContentsMargins(10, 6, 10, 8);
    root->setSpacing(4);
    scroll->setWidget(body);
    controls::fitScrollWidth(scroll);

    auto add = [&](const char* title, QWidget* content, bool open = true) {
        root->addWidget(collapsibleSection(title, content, body, kVertexColorCollapsedPref, open));
    };

    mInfo = new QLabel(body);
    mInfo->setContentsMargins(2, 2, 2, 2);
    controls::setRole(mInfo, "hint");
    root->addWidget(mInfo);

    // Color sets of the selected mesh.
    auto* setsBox = new QWidget(body);
    auto* setRow = new QHBoxLayout(setsBox);
    setRow->setContentsMargins(0, 0, 0, 4);
    setRow->setSpacing(4);
    mSets = new QComboBox(setsBox);
    mSets->setToolTip("Current color set: the one shown and painted. The first set is the vertex color Unreal imports.");
    setRow->addWidget(mSets, 1);
    mSetMenu = new QToolButton(setsBox);
    mSetMenu->setIcon(icon("dots-vertical"));
    mSetMenu->setToolTip("New, rename, duplicate, delete, reorder and precision of color sets");
    mSetMenu->setPopupMode(QToolButton::InstantPopup);
    auto* menu = new QMenu(mSetMenu);
    menu->addAction(icon("plus"), "New Color Set", this, [this] { setOp("create"); });
    menu->addAction(icon("pencil"), "Rename", this, [this] { setOp("rename"); });
    menu->addAction(icon("copy"), "Duplicate", this, [this] { setOp("copy"); });
    menu->addAction(icon("arrow-bar-to-up"), "Make Primary", this, [this] { setOp("primary"); })
        ->setToolTip("Move the set first, where exporters and Unreal read vertex color");
    menu->addAction(icon("trash"), "Delete", this, [this] { setOp("delete"); });
    menu->addSeparator();
    mHalf = menu->addAction("Half Precision");
    mHalf->setCheckable(true);
    connect(mHalf, &QAction::triggered, this, [this](bool on) { setOp(on ? "half" : "float"); });
    mSetMenu->setMenu(menu);
    setRow->addWidget(mSetMenu);
    connect(mSets, &QComboBox::activated, this, [this](int) { setOp("current"); });
    add("Color Set", setsBox);

    // The paint tool's brush settings, shown only while it is active.
    mPaintHost = new QWidget(body);
    auto* paintLayout = new QVBoxLayout(mPaintHost);
    paintLayout->setContentsMargins(0, 0, 0, 0);
    mPaintSection = collapsibleSection("Brush", mPaintHost, body, kVertexColorCollapsedPref);
    mPaintSection->hide();
    root->addWidget(mPaintSection);

    mAdjustSection = collapsibleSection("Levels and Curves", buildAdjust(body), body, kVertexColorCollapsedPref);
    mAdjustSection->hide();
    root->addWidget(mAdjustSection);

    // How the viewport shows them.
    auto* viewBox = new QWidget(body);
    QFormLayout* view = vcolorForm(viewBox);
    mView = new controls::Segmented(viewBox);
    mView->add("Shaded", {}, "Current color set multiplied into the lit base color", 0);
    mView->add("Unlit", {}, "Current color set shown flat, without lighting", 1);
    mView->add("Off", {}, "Meshes draw without their vertex colors", 2);
    connect(mView, &controls::Segmented::picked, this, [](int i) { actions::run(json(std::string("viewport.vertexColors.") + kViewModes[size_t(i)])); });
    view->addRow("View", mView);
    mChannel = new controls::Segmented(viewBox);
    mChannel->add("RGB", {}, "All channels in full color", 0);
    for (int k = 1; k < 5; ++k)
        mChannel->add(QString(kChannels[size_t(k)]).toUpper(), {}, QString("Only the %1 channel, as grayscale, the way a material reads a mask").arg(QString(kChannels[size_t(k)]).toUpper()), k);
    connect(mChannel, &controls::Segmented::picked, this, [](int i) { actions::run(json(std::string("viewport.colorChannel.") + kChannels[size_t(i)])); });
    view->addRow("Channel", mChannel);
    add("Display", viewBox);

    add("Paint and Adjust", vcolorGroup({row("vcolor.paint", "Paint", body), row("vcolor.fill", "Fill", body), row("vcolor.gradient", "Gradient", body),
                                   row("vcolor.levels", "Levels/Curves", body), row("vcolor.blur", "Blur", body), row("vcolor.invert", "Invert", body)},
                                  {}, body));
    add("Bake", vcolorGroup({row("vcolor.bakeAO", "Occlusion", body), row("vcolor.bakeCavity", "Cavity", body), row("vcolor.bakeCurvature", "Curvature", body),
                       row("vcolor.bakeHeight", "Height", body), row("vcolor.bakeMaterial", "Material", body), row("vcolor.masks", "Masks", body)},
                      {"viewport.bakeRandomColors"}, body));

    auto* optionsBox = new QWidget(body);
    auto* optionsLayout = new QVBoxLayout(optionsBox);
    optionsLayout->setContentsMargins(0, 0, 0, 4);
    optionsLayout->addWidget(new LastOpEditor(optionsBox));
    add("Tool Options", optionsBox, false);
    root->addStretch(1);

    mRefresh = new QTimer(this);
    mRefresh->setSingleShot(true);
    mRefresh->setInterval(30);
    connect(mRefresh, &QTimer::timeout, this, [this] { refreshState(); });
    mGraphListener = scene::Graph::current().addListener([this](scene::Change, scene::NodeId) { mRefresh->start(); });
    mPrefListener = PrefStore::get().onChanged([this](const std::string& file) {
        if (file == "general")
            QMetaObject::invokeMethod(mRefresh, qOverload<>(&QTimer::start), Qt::QueuedConnection);
    });
    refreshState();
}

VertexColorToolkit::~VertexColorToolkit()
{
    if (mAdjusting)
        restoreAdjust();
    scene::Graph::current().removeListener(mGraphListener);
    PrefStore::get().removeOnChanged(mPrefListener);
}

QToolButton* VertexColorToolkit::row(const std::string& id, const QString& label, QWidget* parent)
{
    if (!actions::find(id))
        return nullptr;
    QToolButton* b = controls::row(id, nullptr, parent, label);
    b->setProperty("lilaAction", QString::fromStdString(id));
    connect(b, &QToolButton::clicked, this, [this] { mRefresh->start(); });
    mButtons.push_back(b);
    return b;
}

void VertexColorToolkit::hostPaintSettings(QWidget* settings)
{
    settings->setParent(mPaintHost);
    mPaintHost->layout()->addWidget(settings);
    settings->show();
    mPaintSection->show();
    connect(settings, &QObject::destroyed, this, [this] {
        mPaintSection->hide();
        mRefresh->start();
    });
    mRefresh->start();
}

QWidget* VertexColorToolkit::buildAdjust(QWidget* parent)
{
    auto* box = new QWidget(parent);
    auto* v = new QVBoxLayout(box);
    v->setContentsMargins(0, 0, 0, 4);
    v->setSpacing(6);
    mAdjustInfo = new QLabel(box);
    controls::setRole(mAdjustInfo, "hint");
    mAdjustInfo->setWordWrap(true);
    v->addWidget(mAdjustInfo);

    mAdjustChannel = new controls::Segmented(box);
    mAdjustChannel->add("RGB", {}, "Red, green and blue together, before their own adjustments", 0);
    for (int k = 1; k < 5; ++k)
        mAdjustChannel->add(QString("RGBA"[k - 1]), {}, QString("%1 channel only").arg(QString("RGBA"[k - 1])), k);
    connect(mAdjustChannel, &controls::Segmented::picked, this, [this](int) { showAdjustChannel(); });
    v->addWidget(mAdjustChannel);

    mLevels = new controls::LevelsEditor(box);
    mLevels->setToolTip("Drag the handles: black, midtone and white points of the input above, output range below. Double-click a handle to reset it.");
    connect(mLevels, &controls::LevelsEditor::levelsChanged, this, [this](controls::LevelValues l, bool) {
        vcolor::Levels& dst = mGrade[size_t(mAdjustChannel->current())].levels;
        dst = {l.inBlack, l.inWhite, l.gamma, l.outBlack, l.outWhite};
        syncAdjustFields();
        previewAdjust();
    });
    v->addWidget(mLevels);

    // Input black, gamma, white on one row; output black and white on the next.
    auto* form = new QFormLayout;
    form->setLabelAlignment(Qt::AlignRight | Qt::AlignVCenter);
    form->setHorizontalSpacing(8);
    form->setVerticalSpacing(4);
    auto field = [&](int i, double lo, double hi, const char* tip) {
        auto* f = controls::valueField(lo, hi, i == 1 ? 2 : 3, {}, box);
        f->setSingleStep(i == 1 ? 0.05 : 0.01);
        const vcolor::Levels neutral;
        setSpinDefault(f, std::array{neutral.inBlack, neutral.gamma, neutral.inWhite, neutral.outBlack, neutral.outWhite}[size_t(i)]);
        f->setToolTip(tip);
        connect(f, &QDoubleSpinBox::valueChanged, this, [this, i](double value) {
            vcolor::Levels& l = mGrade[size_t(mAdjustChannel->current())].levels;
            float* slots[] = {&l.inBlack, &l.gamma, &l.inWhite, &l.outBlack, &l.outWhite};
            *slots[i] = float(value);
            mLevels->setLevels({l.inBlack, l.inWhite, l.gamma, l.outBlack, l.outWhite});
            previewAdjust();
        });
        mLevelFields[i] = f;
        return f;
    };
    auto* inRow = new QHBoxLayout;
    inRow->setSpacing(4);
    inRow->addWidget(field(0, 0.0, 1.0, "Input black point"));
    inRow->addWidget(field(1, 0.01, 9.99, "Midtone gamma: above 1 brightens"));
    inRow->addWidget(field(2, 0.0, 1.0, "Input white point"));
    form->addRow("Input", inRow);
    auto* outRow = new QHBoxLayout;
    outRow->setSpacing(4);
    outRow->addWidget(field(3, 0.0, 1.0, "Output black"));
    outRow->addWidget(field(4, 0.0, 1.0, "Output white"));
    form->addRow("Output", outRow);
    v->addLayout(form);

    mCurve = new controls::CurveEditor(box);
    mCurve->setToolTip("Click to add a point, drag to move it, double-click it to remove it");
    mCurve->setEvaluator([](const std::vector<glm::vec2>& p, float x) { return vcolor::toneCurve(p, x); });
    connect(mCurve, &controls::CurveEditor::pointsChanged, this, [this](std::vector<glm::vec2> pts, bool) {
        mGrade[size_t(mAdjustChannel->current())].curve = std::move(pts);
        previewAdjust();
    });
    v->addWidget(mCurve);

    auto* buttons = new QHBoxLayout;
    buttons->setSpacing(4);
    auto* reset = new QPushButton("Reset", box);
    reset->setToolTip("Put this channel's levels and curve back");
    connect(reset, &QPushButton::clicked, this, [this] {
        mGrade[size_t(mAdjustChannel->current())] = {};
        showAdjustChannel();
        previewAdjust();
    });
    auto* cancel = new QPushButton("Cancel", box);
    connect(cancel, &QPushButton::clicked, this, [this] { closeAdjust(false); });
    auto* apply = new QPushButton("Apply", box);
    apply->setDefault(true);
    connect(apply, &QPushButton::clicked, this, [this] { closeAdjust(true); });
    buttons->addWidget(reset);
    buttons->addStretch(1);
    buttons->addWidget(cancel);
    buttons->addWidget(apply);
    v->addLayout(buttons);
    return box;
}

bool VertexColorToolkit::snapshotAdjust()
{
    mAdjustTargets.clear();
    mAdjustSelection.clear();
    scene::Graph& g = scene::Graph::current();
    for (scene::NodeId id : g.selection())
    {
        scene::Node* n = g.node(id);
        if (!n || !n->type().isA("mesh"))
            continue;
        mAdjustSelection.push_back(id);
        const scene::MeshPtr* stored = editableMesh(g, id);
        if (!stored)
            continue;
        const geo::Mesh& m = **stored;
        const std::string set = geo::colors::current(m);
        if (set.empty())
            continue;
        AdjustTarget t{id, n->path(), set, {}, {}};
        std::span<const glm::vec4> values = geo::colors::values(m, set);
        t.original.assign(values.begin(), values.end());
        // The command's auto target: the selected components' points, else every point.
        std::vector<geo::Index> points;
        if (scene::components::mode() != scene::ComponentMode::Object)
            points = scene::components::pointsOf(id);
        if (points.empty())
        {
            for (geo::Index c = 0; c < m.cornerCapacity(); ++c)
                if (m.cornerValid(c))
                    t.corners.push_back(c);
        }
        else
            for (geo::Index p : points)
                if (m.pointValid(p))
                    m.forEachPointCorner(p, [&](geo::Index c) { t.corners.push_back(c); });
        mAdjustTargets.push_back(std::move(t));
    }
    return !mAdjustTargets.empty();
}

void VertexColorToolkit::restoreAdjust()
{
    for (const AdjustTarget& t : mAdjustTargets)
        if (scene::Graph::current().node(t.mesh))
            vcolor::preview(t.mesh, t.set, t.original);
}

void VertexColorToolkit::previewAdjust()
{
    if (!mAdjusting)
        return;
    for (const AdjustTarget& t : mAdjustTargets)
    {
        if (!scene::Graph::current().node(t.mesh))
            continue;
        std::vector<glm::vec4> colors = t.original;
        for (geo::Index c : t.corners)
            if (c < colors.size())
                colors[c] = vcolor::applyGrade(mGrade, t.original[c]);
        vcolor::preview(t.mesh, t.set, colors);
    }
}

void VertexColorToolkit::syncAdjustFields()
{
    const vcolor::Levels& l = mGrade[size_t(mAdjustChannel->current())].levels;
    const float values[] = {l.inBlack, l.gamma, l.inWhite, l.outBlack, l.outWhite};
    for (int i = 0; i < 5; ++i)
    {
        QSignalBlocker block(mLevelFields[i]);
        mLevelFields[i]->setValue(values[i]);
    }
}

void VertexColorToolkit::showAdjustChannel()
{
    const int ch = std::max(0, mAdjustChannel->current());
    // Histogram of the colors as they were, over the corners the adjustment changes.
    constexpr int kBins = 64;
    std::vector<float> bins(kBins, 0.0f);
    auto add = [&](float v) { bins[size_t(std::clamp(int(v * kBins), 0, kBins - 1))] += 1.0f; };
    for (const AdjustTarget& t : mAdjustTargets)
        for (geo::Index c : t.corners)
        {
            if (c >= t.original.size())
                continue;
            const glm::vec4& v = t.original[c];
            if (ch == 0)
                for (int k = 0; k < 3; ++k)
                    add(v[k]);
            else
                add(v[ch - 1]);
        }
    static const char* tokens[] = {"text", "axisX", "axisY", "axisZ", "dimText"};
    const QColor color = themeColor(tokens[ch]);
    mLevels->setHistogram(bins, color);
    const vcolor::Levels& l = mGrade[size_t(ch)].levels;
    mLevels->setLevels({l.inBlack, l.inWhite, l.gamma, l.outBlack, l.outWhite});
    mCurve->setHistogram(bins, color);
    mCurve->setPoints(mGrade[size_t(ch)].curve, false, -1.0f, color, false);
    syncAdjustFields();
}

void VertexColorToolkit::openAdjust()
{
    if (mAdjusting)
        restoreAdjust();
    mGrade = {};
    mAdjusting = snapshotAdjust();
    {
        QSignalBlocker block(mAdjustChannel);
        mAdjustChannel->setCurrent(0);
    }
    if (mAdjusting)
    {
        size_t corners = 0;
        for (const AdjustTarget& t : mAdjustTargets)
            corners += t.corners.size();
        mAdjustInfo->setText(mAdjustTargets.size() == 1
                                 ? QString("%1, set %2").arg(QString::fromStdString(scene::Graph::current().node(mAdjustTargets[0].mesh)->name()),
                                                             QString::fromStdString(mAdjustTargets[0].set))
                                 : QString("%1 meshes, each in its current set").arg(mAdjustTargets.size()));
    }
    else
        mAdjustInfo->setText("Select a mesh with a color set");
    showAdjustChannel();
    mAdjustSection->show();
}

void VertexColorToolkit::closeAdjust(bool apply)
{
    if (mAdjusting)
    {
        restoreAdjust();
        mAdjusting = false;
        const bool changed = std::ranges::any_of(mGrade, [](const vcolor::ChannelGrade& c) { return !c.identity(); });
        if (apply && changed)
        {
            json call = {{"target", "auto"}};
            json names = json::array();
            for (const AdjustTarget& t : mAdjustTargets)
                names.push_back(t.name);
            call["args"] = names;
            const char* keys[] = {"rgb", "r", "g", "b", "a"};
            for (size_t k = 0; k < 5; ++k)
            {
                const vcolor::ChannelGrade& c = mGrade[k];
                if (c.identity())
                    continue;
                json pts = json::array();
                for (const glm::vec2& p : c.curve)
                    pts.push_back({p.x, p.y});
                call[keys[k]] = {{"levels", {c.levels.inBlack, c.levels.inWhite, c.levels.gamma, c.levels.outBlack, c.levels.outWhite}},
                                 {"curve", pts}};
            }
            runUi("vertexColorGrade", call);
        }
    }
    mAdjustTargets.clear();
    mAdjustSelection.clear();
    mGrade = {};
    mAdjustSection->hide();
    mRefresh->start();
}

void VertexColorToolkit::showEvent(QShowEvent* e)
{
    QWidget::showEvent(e);
    refreshState();
}

std::string VertexColorToolkit::meshName() const
{
    scene::Graph& g = scene::Graph::current();
    const std::vector<scene::NodeId> meshes = scene::selectedMeshes(g);
    return meshes.empty() ? std::string() : g.path(meshes.front());
}

void VertexColorToolkit::setOp(const std::string& op)
{
    const std::string mesh = meshName();
    if (mesh.empty())
        return;
    const std::string cur = mSets->currentText().toStdString();
    json c = {{"args", {mesh}}};
    if (op == "create")
        c["create"] = true;
    else if (op == "current")
        c.update({{"colorSet", cur}, {"current", true}});
    else if (op == "delete")
        c.update({{"colorSet", cur}, {"delete", true}});
    else if (op == "copy")
        c.update({{"colorSet", cur}, {"copy", true}});
    else if (op == "primary")
        c.update({{"colorSet", cur}, {"moveTo", 0}});
    else if (op == "half" || op == "float")
        c.update({{"colorSet", cur}, {"precision", op}});
    else if (op == "rename")
    {
        controls::editInPlace(mSets, QString::fromStdString(cur), [this, mesh, cur](const QString& to) {
            runUi("polyColorSet", {{"args", {mesh}}, {"colorSet", cur}, {"rename", true}, {"newColorSet", to.toStdString()}});
            mRefresh->start();
        });
        return;
    }
    runUi("polyColorSet", c);
    mRefresh->start();
}

void VertexColorToolkit::refreshState()
{
    for (QToolButton* b : mButtons)
    {
        const std::string id = b->property("lilaAction").toString().toStdString();
        QString tip = QString::fromStdString(actions::tooltip(id));
        // An option box registered after the panel was built gets its corner here.
        if (optionBox::available(id) && optionBox::withOptionBox(b, id, nullptr) && b->property("lilaOptionBox").toBool())
            tip += "\nClick corner, right-click or Shift+click for options";
        b->setToolTip(tip);
        if (const Action* a = actions::find(id); a && a->checked && b->isCheckable())
            b->setChecked(a->checked());
    }

    PrefStore& p = PrefStore::get();
    namespace vd = viewportDisplay;
    {
        QSignalBlocker block(mView);
        const std::string mode = p.value<std::string>("general", vd::kVertexColors, "off");
        for (size_t i = 0; i < kViewModes.size(); ++i)
            if (mode == kViewModes[i])
                mView->setCurrent(int(i));
    }
    {
        QSignalBlocker block(mChannel);
        const std::string ch = p.value<std::string>("general", vd::kColorChannel, "rgb");
        for (size_t i = 0; i < kChannels.size(); ++i)
            if (ch == kChannels[i])
                mChannel->setCurrent(int(i));
    }

    if (mAdjusting)
    {
        const std::vector<scene::NodeId> selected = scene::selectedMeshes(scene::Graph::current());
        if (selected != mAdjustSelection)
        {
            // The adjustment follows the selection, its settings kept.
            restoreAdjust();
            const vcolor::Grade keep = mGrade;
            openAdjust();
            mGrade = keep;
            showAdjustChannel();
            previewAdjust();
        }
    }

    // The color sets of the first selected mesh, as its editable base holds them.
    scene::Graph& g = scene::Graph::current();
    const std::string mesh = meshName();
    std::vector<std::string> sets;
    std::string current;
    bool half = false;
    scene::Node* meshNode = mesh.empty() ? nullptr : g.find(mesh);
    if (scene::Node* n = meshNode)
        if (const scene::MeshPtr* v = editableMesh(g, n->id()))
        {
            sets = geo::colors::sets(**v);
            current = geo::colors::current(**v);
            half = !current.empty() && geo::colors::isHalf(**v, current);
        }
    {
        QSignalBlocker block(mSets);
        mSets->clear();
        for (const std::string& s : sets)
            mSets->addItem(QString::fromStdString(s));
        mSets->setCurrentText(QString::fromStdString(current));
    }
    mSets->setEnabled(!sets.empty());
    mSetMenu->setEnabled(!mesh.empty());
    for (QAction* a : mSetMenu->menu()->actions())
        if (!a->isSeparator() && a->text() != "New Color Set")
            a->setEnabled(!sets.empty());
    {
        QSignalBlocker block(mHalf);
        mHalf->setChecked(half);
    }
    if (mesh.empty())
        mInfo->setText("No mesh selected");
    else if (sets.empty())
        mInfo->setText(QString::fromStdString(meshNode->name()) + ": no color sets. Paint, fill or bake to make one.");
    else
        mInfo->setText(QString("%1: %2 color set%3").arg(QString::fromStdString(meshNode->name())).arg(sets.size()).arg(sets.size() == 1 ? "" : "s"));
}

void openVertexColorAdjust()
{
    QDockWidget* dock = findVertexColorDock();
    auto* toolkit = dock ? dock->findChild<VertexColorToolkit*>() : nullptr;
    if (!toolkit)
        return;
    dock->show();
    dock->raise();
    toolkit->openAdjust();
}

bool hostVertexPaintSettings(QWidget* settings)
{
    QDockWidget* dock = findVertexColorDock();
    auto* toolkit = dock ? dock->findChild<VertexColorToolkit*>() : nullptr;
    if (!toolkit)
        return false;
    dock->show();
    dock->raise();
    toolkit->hostPaintSettings(settings);
    return true;
}

void registerVertexColorToolkitActions()
{
    actions::add({.id = "window.vertexColorToolkit", .label = "Vertex Color Toolkit", .category = "Windows",
                  .run = [] { toggleDock(findVertexColorDock()); },
                  .doc = "One panel for vertex colors: the selected mesh's color sets, how the viewport shows them, painting and adjusting, and bakes into channels.",
                  .python = "lila.ui.run_action(\"window.vertexColorToolkit\")",
                  .keywords = {"vertex paint", "polypaint", "color sets", "vertex colour"}});
}
} // namespace lila::ui
