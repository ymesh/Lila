#include "ui/SkinToolkit.h"

#include "core/PrefStore.h"
#include "ops/Command.h"
#include "scene/Graph.h"
#include "scene/MeshNodes.h"
#include "scene/Skin.h"
#include "ui/Actions.h"
#include "ui/AdjustLastOp.h"
#include "ui/AttrView.h"
#include "ui/ChoiceTips.h"
#include "ui/Controls.h"
#include "ui/DockSidebar.h"
#include "ui/DocsUi.h"
#include "ui/OptionBox.h"
#include "ui/ToolkitLayout.h"

#include <QApplication>
#include <QAbstractItemView>
#include <QComboBox>
#include <QDockWidget>
#include <QHBoxLayout>
#include <QLabel>
#include <QScrollArea>
#include <QTimer>
#include <QToolButton>
#include <QVBoxLayout>

#include <optional>

namespace lila::ui
{
namespace
{
constexpr const char* kSkinCollapsedPref = "/skinToolkit/collapsed";

QDockWidget* findSkinDock()
{
    for (QWidget* w : QApplication::topLevelWidgets())
        if (auto* d = w->findChild<QDockWidget*>(kSkinToolkitDock))
            return d;
    return nullptr;
}

QWidget* skinGroup(const std::vector<QToolButton*>& buttons, const std::vector<std::string>& more, QWidget* parent)
{
    std::vector<QWidget*> items;
    for (QToolButton* b : buttons)
        if (b)
            items.push_back(b);
    if (!more.empty())
        items.push_back(controls::overflow(more, parent));
    return controls::grid(items, kToolkitColumns, parent);
}
} // namespace

SkinToolkit::SkinToolkit(QWidget* parent) : QWidget(parent)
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
        root->addWidget(collapsibleSection(title, content, body, kSkinCollapsedPref, open));
    };

    auto* infoRow = new QHBoxLayout;
    infoRow->setContentsMargins(0, 0, 0, 0);
    mInfo = new QLabel(body);
    mInfo->setContentsMargins(2, 2, 2, 2);
    mInfo->setWordWrap(true);
    controls::setRole(mInfo, "hint");
    infoRow->addWidget(mInfo, 1);
    // Tabbed docks hide their title bar and its docs button, so the toolkit carries its own.
    infoRow->addWidget(docs::helpButton(kSkinDocs, body), 0, Qt::AlignTop);
    root->addLayout(infoRow);

    mMethodRow = new QWidget(body);
    auto* methodLayout = new QHBoxLayout(mMethodRow);
    methodLayout->setContentsMargins(2, 0, 0, 4);
    methodLayout->setSpacing(6);
    methodLayout->addWidget(new QLabel("Method", mMethodRow));
    mMethod = new QComboBox(mMethodRow);
    const scene::AttrDef& methodDef = scene::types::find("skinCluster")->attrs[scene::SkinClusterNode::kSkinningMethod];
    for (const std::string& e : methodDef.enumNames)
        mMethod->addItem(attrView::enumLabel(e));
    choiceTips::apply(mMethod, choiceTips::forAttr(methodDef));
    mMethod->setToolTip(QString::fromStdString(methodDef.doc));
    connect(mMethod, &QComboBox::activated, this, [this](int i) { setMethod(i); });
    methodLayout->addWidget(mMethod, 1);
    root->addWidget(mMethodRow);

    // The weight paint tool's palette, shown only while it is active.
    mPaintHost = new QWidget(body);
    auto* paintLayout = new QVBoxLayout(mPaintHost);
    paintLayout->setContentsMargins(0, 0, 0, 0);
    mPaintSection = collapsibleSection("Paint", mPaintHost, body, kSkinCollapsedPref);
    mPaintSection->hide();
    root->addWidget(mPaintSection);

    add("Skeleton", skinGroup({row("rig.jointTool", "Joint Tool", body), row("window.rigTemplatesPanel", "Templates", body),
                           row("rigTemplates.orient", "Match Axes", body), row("rigTemplates.rig", "Add IK", body)},
                          {"rig.orientJoint", "rig.mirrorJoints", "rigTemplates.fromSkeleton"}, body));
    QToolButton* influences = controls::splitRow("rig.addInfluence", {"rig.addInfluence", "rig.removeInfluence"}, "square-plus", body, "Influences");
    add("Bind", skinGroup({row("rig.bindSkin", "Bind", body), row("rig.bindSkinHeatmap", "Heatmap Bind", body), row("rig.unbindSkin", "Unbind", body),
                       influences,
                       row("rig.goToBindPose", "Bind Pose", body), row("rig.editSkeleton", "Edit Skeleton", body)},
                      {"deform.rigidBindToSkin"}, body));
    add("Weights", skinGroup({row("rig.paintWeights", "Paint", body), row("rig.mirrorSkinWeights", "Mirror", body), row("rig.copySkinWeights", "Copy", body),
                          row("rig.relaxWeights", "Relax", body), row("rig.settleWeights", "Settle", body), row("rig.normalizeWeights", "Normalize", body),
                          row("rig.pruneWeights", "Prune", body)},
                         {"rig.settleWeightsSimulate", "rig.copySkinWeightsClipboard", "rig.pasteSkinWeights", "rig.exportSkinWeights", "rig.importSkinWeights"},
                         body));
    add("Automatic Weights", skinGroup({row("rig.selectAutomaticWeights", "Select", body), row("rig.acceptWeights", "Accept", body)}, {}, body));
    add("Weight Proxy",
        skinGroup({row("rig.createWeightProxy", "Create", body), row("rig.pushProxyWeights", "Push", body), row("rig.pullProxyWeights", "Pull", body)}, {}, body),
        false);
    add("Display", skinGroup({row("viewport.show.joint", "Joints", body), row("rig.xrayJoints", "X-Ray Joints", body),
                          row("rig.showIkLimits", "IK Limits", body), row("viewport.grayscaleWeights", "Grayscale", body)},
                         {}, body));

    auto* optionsBox = new QWidget(body);
    auto* optionsLayout = new QVBoxLayout(optionsBox);
    optionsLayout->setContentsMargins(0, 0, 0, 4);
    optionsLayout->addWidget(new LastOpEditor(optionsBox));
    add("Tool Options", optionsBox, false);
    root->addStretch(1);

    mRefresh = new QTimer(this);
    mRefresh->setSingleShot(true);
    // Weight strokes change the graph many times a second; the summary only needs to keep up loosely.
    mRefresh->setInterval(150);
    connect(mRefresh, &QTimer::timeout, this, [this] { refreshState(); });
    mGraphListener = scene::Graph::current().addListener([this](scene::Change, scene::NodeId) {
        if (isVisible())
            mRefresh->start();
    });
    mPrefListener = PrefStore::get().onChanged([this](const std::string& file) {
        if (file == "general")
            QMetaObject::invokeMethod(mRefresh, qOverload<>(&QTimer::start), Qt::QueuedConnection);
    });
    refreshState();
}

SkinToolkit::~SkinToolkit()
{
    scene::Graph::current().removeListener(mGraphListener);
    PrefStore::get().removeOnChanged(mPrefListener);
}

QToolButton* SkinToolkit::row(const std::string& id, const QString& label, QWidget* parent)
{
    if (!actions::find(id))
        return nullptr;
    QToolButton* b = controls::row(id, nullptr, parent, label);
    b->setProperty("lilaAction", QString::fromStdString(id));
    connect(b, &QToolButton::clicked, this, [this] { mRefresh->start(); });
    mButtons.push_back(b);
    return b;
}

void SkinToolkit::hostPaintSettings(QWidget* settings)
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

void SkinToolkit::showEvent(QShowEvent* e)
{
    QWidget::showEvent(e);
    refreshState();
}

void SkinToolkit::refreshState()
{
    for (QToolButton* b : mButtons)
    {
        const std::string id = b->property("lilaAction").toString().toStdString();
        const Action* a = actions::find(id);
        if (!a)
            continue;
        QString tip = QString::fromStdString(actions::tooltip(id));
        // An option box registered after the panel was built gets its corner here.
        if (optionBox::available(id) && optionBox::withOptionBox(b, id, nullptr) && b->property("lilaOptionBox").toBool())
            tip += "\nClick corner, right-click or Shift+click for options";
        b->setToolTip(tip);
        if (a->checked && b->isCheckable())
            b->setChecked(a->checked());
    }

    scene::Graph& g = scene::Graph::current();
    scene::Node* mesh = nullptr;
    std::optional<int64_t> method;
    bool mixed = false, anySkin = false;
    for (scene::NodeId id : scene::selectedMeshes(g))
        if (scene::Node* n = g.node(id); n)
        {
            if (!mesh)
                mesh = n;
            if (const scene::NodeId s = scene::skin::find(g, id); s != scene::kNoNode)
            {
                const int64_t m = g.node(s)->as<int64_t>(scene::SkinClusterNode::kSkinningMethod);
                mixed |= anySkin && method != m;
                method = m;
                anySkin = true;
            }
        }
    mMethodRow->setVisible(anySkin);
    if (anySkin && !mMethod->view()->isVisible())
        mMethod->setCurrentIndex(mixed ? -1 : int(*method));
    if (!mesh)
    {
        mInfo->setText("No mesh selected");
        return;
    }
    const QString name = QString::fromStdString(mesh->name());
    const scene::NodeId skin = scene::skin::find(g, mesh->id());
    if (skin == scene::kNoNode)
    {
        mInfo->setText(name + ": not skinned");
        return;
    }
    const auto infs = scene::skin::influences(g, skin);
    int locked = 0;
    for (const auto& i : infs)
        locked += i.locked ? 1 : 0;
    QString text = QString("%1: %2 joint%3, up to %4 per point").arg(name).arg(infs.size()).arg(infs.size() == 1 ? "" : "s")
                       .arg(scene::skin::maxInfluencesOf(g, skin));
    if (locked)
        text += QString(", %1 locked").arg(locked);
    mInfo->setText(text);
}

void SkinToolkit::setMethod(int method)
{
    scene::Graph& g = scene::Graph::current();
    const auto& names = scene::types::find("skinCluster")->attrs[scene::SkinClusterNode::kSkinningMethod].enumNames;
    if (method < 0 || method >= int(names.size()))
        return;
    json meshes = json::array();
    for (scene::NodeId id : scene::selectedMeshes(g))
        if (scene::Node* n = g.node(id); n && scene::skin::find(g, id) != scene::kNoNode)
            meshes.push_back(n->path());
    if (meshes.empty())
        return;
    ops::execute("skinningMethod", {{"args", meshes}, {"method", names[size_t(method)]}}, CallSource::UI);
    mRefresh->start();
}

bool hostSkinPaintSettings(QWidget* settings)
{
    QDockWidget* dock = findSkinDock();
    auto* toolkit = dock ? dock->findChild<SkinToolkit*>() : nullptr;
    if (!toolkit)
        return false;
    dock->show();
    dock->raise();
    toolkit->hostPaintSettings(settings);
    return true;
}

void registerSkinToolkitActions()
{
    actions::add({.id = "window.skinToolkit", .label = "Skin Toolkit", .category = "Windows", .run = [] { toggleDock(findSkinDock()); },
                  .doc = "One panel for skinning: bind and unbind, weight commands, automatic weights, the weight proxy and weight display.",
                  .python = "lila.ui.run_action(\"window.skinToolkit\")",
                  .keywords = {"weights", "weight painting", "skin weights", "skinning", "bind skin"}});
}
} // namespace lila::ui
