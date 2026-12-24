#include "ui/UvSeamOverride.h"

#include "core/Log.h"
#include "ops/Command.h"
#include "scene/Graph.h"
#include "scene/Node.h"
#include "scene/RenderSettings.h"
#include "ui/Actions.h"
#include "ui/Controls.h"
#include "ui/Icons.h"
#include "ui/Theme.h"
#include "ui/UvProjectTool.h"

#include <QHBoxLayout>
#include <QLabel>
#include <QMenu>
#include <QTimer>
#include <QToolButton>

#include <algorithm>

namespace lila::ui
{
namespace
{
constexpr const char* kOverrideAttr = "seamViewOverride";

scene::Graph& currentGraph() { return scene::Graph::current(); }

const scene::Node* overrideNode()
{
    scene::Graph& g = currentGraph();
    for (scene::NodeId id : g.nodes())
        if (const scene::Node* n = g.node(id); n && n->type().isA("transform"))
            if (int i = n->type().attrIndex(kOverrideAttr); i >= 0)
                if (const bool* on = std::get_if<bool>(&n->value(i)); on && *on)
                    return n;
    return nullptr;
}

void runCommand(const char* command, const json& call)
{
    try
    {
        ops::execute(command, call, CallSource::UI);
    }
    catch (const CommandError& e)
    {
        log::warn("{}", e.what());
    }
}

void setOverride(const std::string& path) { runCommand("uvSeamViewOverride", path.empty() ? json::object() : json{{"args", {path}}}); }

void setBuiltIn(const char* view) { runCommand("uvSeamViewOverride", {{"view", view}}); }

QString seamViewLabel(const std::string& view)
{
    if (view == "persp")
        return "Perspective";
    QString s = QString::fromStdString(view);
    s[0] = s[0].toUpper();
    return s;
}

bool isSeamView(const scene::Node& n) { return n.type().isA("transform") && n.type().attrIndex("seamView") >= 0; }

/** What the seam commands hide from without an override. */
QString noOverrideText()
{
    scene::Graph& g = currentGraph();
    for (scene::NodeId id : g.nodes())
        if (const scene::Node* n = g.node(id); n && isSeamView(*n))
            return "All Seam Views";
    return "None";
}

void newViewAtCamera(bool plane)
{
    json call = seamViewAtCamera(plane);
    call["override"] = true;
    runCommand("uvSeamView", call);
}
} // namespace

SeamOverrideRow::SeamOverrideRow(QWidget* parent, bool field)
    : QFrame(parent)
    , mField(field)
{
    setObjectName("seamOverride");
    setProperty("lilaRawColors", true);
    auto* h = new QHBoxLayout(this);
    h->setSpacing(6);
    mLabel = new QLabel(this);
    h->addWidget(mLabel);
    mLabel->setVisible(!mField);
    mPick = new QToolButton(this);
    mPick->setObjectName("seamOverridePick");
    mPick->setPopupMode(QToolButton::InstantPopup);
    mPick->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    mPick->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    mPick->setAccessibleName("Seam View Override");
    controls::setRole(mPick, "push");
    auto* menu = new QMenu(mPick);
    menu->setToolTipsVisible(true);
    connect(menu, &QMenu::aboutToShow, this, [this] { fillMenu(); });
    mPick->setMenu(menu);
    h->addWidget(mPick, 1);
    mClear = new QToolButton(this);
    mClear->setObjectName("seamOverrideClear");
    mClear->setIcon(icon("x"));
    mClear->setAccessibleName("Clear Seam View Override");
    mClear->setToolTip("Clear the override: Auto UV, Auto Seams and Hose UVs use every seam view in the scene again");
    controls::setRole(mClear, "push");
    connect(mClear, &QToolButton::clicked, this, [] { setOverride({}); });
    h->addWidget(mClear);

    mListener = currentGraph().addListener([this](scene::Change c, scene::NodeId) {
        if (c != scene::Change::Selection)
            queueRefresh();
    });
    mSettingsListener = scene::addRenderSettingsListener([this] { queueRefresh(); });
    refresh();
}

SeamOverrideRow::~SeamOverrideRow()
{
    currentGraph().removeListener(mListener);
    scene::removeRenderSettingsListener(mSettingsListener);
}

void SeamOverrideRow::queueRefresh()
{
    if (mQueued)
        return;
    mQueued = true;
    QTimer::singleShot(0, this, [this] {
        mQueued = false;
        refresh();
    });
}

void SeamOverrideRow::refresh()
{
    const scene::Node* n = overrideNode();
    const std::string& view = scene::renderSettings().seamView;
    const bool on = n || !view.empty();
    const bool plate = on && !mField;
    const QColor warn = themeColor("issueWarning");
    setStyleSheet(plate ? QString("QFrame#seamOverride { background: rgba(%1, %2, %3, 40); border-left: 3px solid %4; }"
                               "QFrame#seamOverride > QLabel { color: %4; font-weight: 600; background: transparent; }")
                           .arg(warn.red())
                           .arg(warn.green())
                           .arg(warn.blue())
                           .arg(warn.name())
                     : QString());
    layout()->setContentsMargins(plate ? 8 : 0, plate ? 4 : mField ? 0 : 2, plate ? 4 : 0, plate ? 4 : mField ? 0 : 2);
    mLabel->setText(on ? "Override" : "Seam View");
    const QString name = !view.empty() ? seamViewLabel(view) : n ? QString::fromStdString(n->name()) : QString();
    mPick->setText(on ? name : noOverrideText());
    mPick->setIcon(on ? controls::tintedIcon("alert-triangle", "issueWarning") : icon("eye"));
    mClear->setVisible(on);
    const QString tip = on ? QString("Seam view override: Auto UV, Auto Seams and Hose UVs hide seams from %1 alone, whatever their "
                                     "options say")
                                 .arg(name)
                           : QString("Seam View: a camera, built-in view, locator or plane that Auto UV, Auto Seams and Hose UVs hide "
                                     "seams from. Without one they hide them from every seam view in the scene");
    mLabel->setToolTip(tip);
    mPick->setToolTip(tip);
}

void SeamOverrideRow::fillMenu()
{
    QMenu* m = mPick->menu();
    m->clear();
    const scene::Node* current = overrideNode();
    const std::string currentView = scene::renderSettings().seamView;
    QAction* none = m->addAction(noOverrideText(), [] { setOverride({}); });
    none->setCheckable(true);
    none->setChecked(!current && currentView.empty());

    // Seam views and cameras, by name.
    scene::Graph& g = currentGraph();
    std::vector<const scene::Node*> views;
    for (scene::NodeId id : g.nodes())
        if (const scene::Node* n = g.node(id); n && n->type().isA("transform"))
            if (n->type().isA("camera") || isSeamView(*n))
                views.push_back(n);
    std::sort(views.begin(), views.end(), [](const scene::Node* a, const scene::Node* b) { return a->name() < b->name(); });
    if (!views.empty())
        m->addSeparator();
    for (const scene::Node* n : views)
    {
        const std::string path = n->path();
        QAction* a = m->addAction(icon(n->type().isA("camera") ? "camera" : n->type().attrIndex("seamViewNormal") >= 0 ? "border-horizontal" : "eye"),
                                  QString::fromStdString(n->name()), [path] { setOverride(path); });
        a->setCheckable(true);
        a->setChecked(n == current);
    }

    m->addSeparator();
    for (const char* view : {"persp", "top", "bottom", "front", "back", "left", "right"})
    {
        const bool persp = std::string_view(view) == "persp";
        QAction* a = m->addAction(icon(persp ? "camera" : "border-horizontal"), seamViewLabel(view), [view] { setBuiltIn(view); });
        a->setCheckable(true);
        a->setChecked(currentView == view);
        a->setToolTip(persp ? QString("Where the viewport camera is each time the seams are made")
                            : QString("The whole %1 side, as its orthographic view sees it").arg(QString(view)));
    }

    m->addSeparator();
    m->addAction(icon("eye"), "New Point at Camera", [] { newViewAtCamera(false); })
        ->setToolTip("A seam view where the viewport camera is now, made the override");
    m->addAction(icon("border-horizontal"), "New Plane Facing Camera", [] { newViewAtCamera(true); })
        ->setToolTip("A plane facing the viewport camera, made the override: seams hide from that whole side, like a fixed game view");
    m->addAction(icon("pointer"), "Selected", [] { actions::run("uv.seamViewOverride"); })
        ->setToolTip("The selected camera, locator or plane");
}
} // namespace lila::ui
