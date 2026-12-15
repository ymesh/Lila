// The Plume toolkit: presets, the domain's sources, the settings that shape the look, simulation and output in one panel.

#include "Plume.h"

#include <lila/Anim.h>
#include <lila/Command.h>
#include <lila/Controls.h>
#include <lila/Events.h>
#include <lila/Extension.h>
#include <lila/FileDialog.h>
#include <lila/Graph.h>
#include <lila/Icons.h>
#include <lila/Log.h>
#include <lila/UI.h>
#include <lila/Prefs.h>
#include <lila/Transform.h>
#include <lila/Undo.h>
#include <lila/Viewport.h>

#include <QApplication>
#include <QCheckBox>
#include <QDir>
#include <QDrag>
#include <QFile>
#include <QFormLayout>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QImage>
#include <QLabel>
#include <QListWidget>
#include <QMenu>
#include <QMimeData>
#include <QMouseEvent>
#include <QPainter>
#include <QPointer>
#include <QScrollArea>
#include <QTemporaryDir>
#include <QTimer>
#include <QToolButton>
#include <QVBoxLayout>

#include <chrono>
#include <cmath>

using namespace lila;
using namespace lila::scene;
using namespace lila::ui;

namespace plume
{
namespace
{
constexpr const char* kCollapsed = "/plumeToolkit/collapsed";
std::filesystem::path gResources;

struct Field
{
    const char* attr;
    const char* label;
    double lo, hi; // the drag range; typing goes past it where the attribute allows
    int decimals;
    const char* unit;
};
// The settings that shape the look. The rest stay in the Attribute Editor.
constexpr Field kMotion[] = {{"buoyancy", "Buoyancy", 0, 1000, 0, ""},       {"smokeWeight", "Smoke Weight", 0, 200, 1, ""}, {"turbulence", "Turbulence", 0, 600, 0, ""},
                             {"turbulenceScale", "Turbulence Size", 1, 150, 1, " cm"}, {"vorticity", "Swirl", 0, 1, 2, ""},   {"expansion", "Expansion", 0, 10, 2, ""}};
constexpr Field kFire[] = {{"burnRate", "Burn Rate", 0, 20, 2, ""},       {"burnHeat", "Heat", 0, 10, 2, ""},           {"burnSmoke", "Soot", 0, 4, 2, ""},
                           {"cooling", "Cooling", 0, 4, 2, ""},           {"flameDecay", "Flame Decay", 0, 20, 2, ""}, {"fireIntensity", "Brightness", 0, 10, 2, ""},
                           {"fireTemperature", "Colour Temperature", 1000, 6500, 0, " K"}};
constexpr Field kSmoke[] = {{"smokeDensity", "Thickness", 0, 40, 1, ""}, {"smokeAbsorption", "Darkness", 0, 1, 2, ""}, {"smokeDissipation", "Fade", 0, 2, 2, ""}, {"anisotropy", "Glow Through", -0.95, 0.95, 2, ""}};

void run(const char* name, const json& call)
{
    try
    {
        ops::execute(name, call, CallSource::UI);
    }
    catch (const std::exception& e)
    {
        log::error("{}", e.what());
    }
}

constexpr const char* kPresetMime = "application/x-lila-plume-preset";

/** Drags a preset tile's effect out; a press that doesn't travel stays a click. */
class TileDrag : public QObject
{
public:
    TileDrag(QToolButton* tile, std::string preset, std::function<bool()> onMesh) : QObject(tile), mTile(tile), mPreset(std::move(preset)), mOnMesh(std::move(onMesh)) {}

    bool eventFilter(QObject*, QEvent* e) override
    {
        if (e->type() != QEvent::MouseButtonPress && e->type() != QEvent::MouseMove)
            return false;
        auto* m = static_cast<QMouseEvent*>(e);
        const QPoint at = m->position().toPoint();
        if (e->type() == QEvent::MouseButtonPress)
        {
            mFrom = at;
            return false;
        }
        if (!(m->buttons() & Qt::LeftButton) || (at - mFrom).manhattanLength() < QApplication::startDragDistance())
            return false;
        mTile->setDown(false);
        auto* mime = new QMimeData;
        mime->setData(kPresetMime, QByteArray::fromStdString(json{{"preset", mPreset}, {"mesh", mOnMesh()}}.dump()));
        auto* drag = new QDrag(mTile);
        drag->setMimeData(mime);
        if (!mTile->icon().isNull())
        {
            drag->setPixmap(mTile->icon().pixmap(48, 48));
            drag->setHotSpot({24, 24});
        }
        drag->exec(Qt::CopyAction);
        return true;
    }

private:
    QToolButton* mTile;
    std::string mPreset;
    std::function<bool()> mOnMesh;
    QPoint mFrom;
};

/** The box a dragged preset would make, where the cursor is. */
struct Ghost
{
    glm::dvec3 at{0.0}, size{0.0};
    bool shown = false;
};
Ghost gGhost;

glm::dvec3 presetSize(const Preset& p)
{
    glm::dvec3 s(100.0);
    if (const auto it = p.domain.find("size"); it != p.domain.end())
        for (int i = 0; i < 3; ++i)
            s[i] = (*it)[size_t(i)].get<double>();
    return s;
}

/** Under the cursor: the surface there, else the ground plane, else the world origin. */
glm::dvec3 dropPoint(const viewportHooks::DropTarget& t)
{
    if (t.face != UINT32_MAX)
        return t.position;
    glm::dvec3 o, d;
    t.view.ray(t.px, o, d);
    const double along = std::abs(d.y) > 1e-6 ? -o.y / d.y : -1.0;
    // A ray near the horizon reaches the ground too far out to be meant.
    return along > 0.0 && along < 1e5 ? o + d * along : glm::dvec3(0.0);
}

bool dropPreset(const QMimeData& mime, const viewportHooks::DropTarget& t, bool commit)
{
    gGhost.shown = false;
    if (t.left || !mime.hasFormat(kPresetMime))
        return false;
    const json data = json::parse(mime.data(kPresetMime).toStdString());
    const Preset* p = findPreset(data["preset"].get<std::string>());
    if (!p)
        return false;
    const bool onMesh = data["mesh"].get<bool>();
    const Node* mesh = onMesh && t.node != kNoNode ? Graph::current().node(t.node) : nullptr;
    if (mesh && !mesh->type().isA("mesh"))
        mesh = nullptr;
    if (!commit)
    {
        if (!onMesh)
            gGhost = {dropPoint(t), presetSize(*p), true};
        return true;
    }
    json call = {{"preset", p->id}};
    if (onMesh && !mesh)
    {
        viewportToast::showActive("Drop it on a mesh, or pick Preset Shape", 4000, viewportToast::Kind::Warning, "plumeDrop");
        return true;
    }
    if (mesh)
    {
        call["fromSelection"] = true;
        run("select", {{"args", {mesh->path()}}});
    }
    else
    {
        const glm::dvec3 at = dropPoint(t);
        call["position"] = {at.x, at.y, at.z};
    }
    addEffect(std::move(call), &t.view);
    return true;
}

void drawGhost(OverlayPainter& p, const ViewInfo& view)
{
    const glm::dvec3 lo = gGhost.at - glm::dvec3(gGhost.size.x, 0.0, gGhost.size.z) * 0.5, hi = lo + gGhost.size;
    const auto corner = [&](int i) { return view.project({i & 1 ? hi.x : lo.x, i & 2 ? hi.y : lo.y, i & 4 ? hi.z : lo.z}); };
    for (int i = 0; i < 8; ++i)
        for (int bit : {1, 2, 4})
            if (!(i & bit))
                if (const auto a = corner(i), b = corner(i | bit); a && b)
                    p.line(*a, *b, 1.5, glm::vec4(1.0f, 1.0f, 1.0f, 0.9f));
}

/** Why a domain draws nothing in the viewports though it simulates; empty when nothing hides it. */
QString hiddenBy(const Node& d)
{
    Graph& g = Graph::current();
    if (!flag(d, "enabled"))
        return "Enabled is off in the Attribute Editor";
    if (!flag(d, "display") || !effectivelyVisible(g, d.id()))
        return "Hidden: the domain or its group is not visible";
    if (PrefStore::get().value<bool>("general", viewportDisplay::kXray, false))
        return "Hidden: X-Ray draws no volumes";
    if (g.time() * fps() < double(whole(d, "startFrame")) - 0.5)
        return QString("Starts at frame %1").arg(whole(d, "startFrame"));
    return {};
}

/** The frames a one-shot's emitters fire in, as the panel words it; empty for one that keeps emitting. */
QString burstFrames(Graph& g, NodeId domain)
{
    int64_t from = INT64_MAX, to = INT64_MIN;
    for (NodeId id : connected(g, domain, "emitters"))
        if (const Node* n = g.node(id))
        {
            if (!flag(*n, "useFrameRange"))
                return {};
            from = std::min(from, whole(*n, "emitStart"));
            to = std::max(to, whole(*n, "emitEnd"));
        }
    return to < from ? QString() : QString("\nOne burst, frames %1 to %2").arg(from).arg(to);
}

/** A filled push button that runs fn. */
QToolButton* push(QWidget* parent, const QString& text, const QString& tip, std::function<void()> fn)
{
    auto* b = new QToolButton(parent);
    b->setText(text);
    b->setToolTip(tip);
    controls::setRole(b, "push");
    b->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    QObject::connect(b, &QToolButton::clicked, b, std::move(fn));
    return b;
}

/** A row label as wide as the longest in the panel, so every section's fields line up. */
QLabel* formLabel(const QString& text, QWidget* parent)
{
    auto* l = new QLabel(text, parent);
    l->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    l->setFixedWidth(l->fontMetrics().horizontalAdvance("Colour Temperature") + 4);
    return l;
}

const AttrDef& domainAttr(const char* attr)
{
    const NodeType* type = types::find(kDomainType);
    return type->attrs[size_t(type->attrIndex(attr))];
}

/** A middle click on the field (or its form label) restores the attribute's default. */
void resetsToDefault(QAbstractSpinBox* field, const AttrDef& def)
{
    if (const double* d = std::get_if<double>(&def.defaultValue))
        setSpinDefault(field, *d);
}

class Toolkit : public QWidget
{
public:
    explicit Toolkit(QWidget* parent) : QWidget(parent)
    {
        auto* outer = new QVBoxLayout(this);
        outer->setContentsMargins(0, 0, 0, 0);
        auto* scroll = new QScrollArea(this);
        scroll->setWidgetResizable(true);
        scroll->setFrameShape(QFrame::NoFrame);
        scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        auto* body = new QWidget(scroll);
        mLayout = new QVBoxLayout(body);
        mLayout->setContentsMargins(10, 4, 10, 8);
        mLayout->setSpacing(4);
        mTitle = new QLabel(body);
        mTitle->setWordWrap(true);
        mLayout->addWidget(controls::section("New", makePresets(body), body, kCollapsed, true));
        mLayout->addWidget(mTitle);
        mTransport = new QWidget(body);
        auto* t = new QHBoxLayout(mTransport);
        t->setContentsMargins(0, 0, 0, 0);
        t->setSpacing(2);
        t->addWidget(mPlayButton = push(mTransport, "Play", "Play or stop the timeline", [] { run(anim::playDirection() ? "stop" : "play", json::object()); }));
        t->addWidget(push(mTransport, "Restart", "Play from the domain's first frame", [this] {
            if (const Node* d = domain())
                playFromStart(*d);
        }));
        t->addWidget(push(mTransport, "Frame", "Frame the domain in the view", [this] {
            run("select", {{"args", {path()}}});
            actions::run(json("viewport.frameSelected"));
        }));
        mGuides = new QToolButton(mTransport);
        mGuides->setText("Guides");
        mGuides->setCheckable(true);
        mGuides->setToolTip("Guides\nBoxes and source shapes in the active view. Off leaves only the effects");
        controls::setRole(mGuides, "toggle");
        mGuides->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
        QObject::connect(mGuides, &QToolButton::clicked, mTransport, [this] {
            actions::run(json(viewOverlays::actionId(kGuidesOverlay)));
            refresh();
        });
        t->addWidget(mGuides);
        mLayout->addWidget(mTransport);
        mHidden = controls::warningBanner(body);
        mLayout->addWidget(mHidden);
        mDomainBox = new QWidget(body);
        auto* v = new QVBoxLayout(mDomainBox);
        v->setContentsMargins(0, 0, 0, 0);
        v->setSpacing(4);
        v->addWidget(controls::section("Sources", makeSources(mDomainBox), mDomainBox, kCollapsed, true));
        v->addWidget(controls::section("Motion", makeFields(mDomainBox, kMotion), mDomainBox, kCollapsed, true));
        v->addWidget(controls::section("Fire", makeFields(mDomainBox, kFire), mDomainBox, kCollapsed, true));
        v->addWidget(controls::section("Smoke", makeFields(mDomainBox, kSmoke), mDomainBox, kCollapsed, true));
        v->addWidget(controls::section("Simulation", makeSimulation(mDomainBox), mDomainBox, kCollapsed, true));
        v->addWidget(controls::section("Output", makeOutput(mDomainBox), mDomainBox, kCollapsed, true));
        mLayout->addWidget(mDomainBox);
        mLayout->addStretch(1);
        scroll->setWidget(body);
        controls::fitScrollWidth(scroll);
        outer->addWidget(scroll);

        mTimer = new QTimer(this);
        QObject::connect(mTimer, &QTimer::timeout, this, [this] { refresh(); });
        mTimer->start(150);
        refresh();
    }

private:
    Node* domain() const { return mDomain ? Graph::current().node(mDomain) : nullptr; }
    std::string path() const { return mDomain ? Graph::current().path(mDomain) : std::string(); }

    /** The domain the panel edits: the selected one, the one a selected source feeds or a selected group holds, else the last. */
    NodeId pick() const
    {
        Graph& g = Graph::current();
        for (NodeId id : g.selection())
        {
            const Node* n = g.node(id);
            if (!n)
                continue;
            if (isDomain(*n))
                return id;
            if (const std::vector<NodeId> ds = domainsOf(g, id); !ds.empty())
                return ds.front();
            for (NodeId c : g.children(id))
                if (const Node* child = g.node(c); child && isDomain(*child))
                    return c;
        }
        if (const Node* kept = g.node(mDomain); kept && isDomain(*kept))
            return mDomain;
        for (NodeId id : g.nodes())
            if (const Node* n = g.node(id); n && isDomain(*n))
                return id;
        return kNoNode;
    }

    // Presets ------------------------------------------------------------------------------------------------------

    QWidget* makePresets(QWidget* parent)
    {
        auto* w = new QWidget(parent);
        auto* v = new QVBoxLayout(w);
        v->setContentsMargins(0, 0, 0, 4);
        v->setSpacing(4);
        mFrom = new controls::Segmented(w);
        mFrom->add("Preset Shape", {}, "Emit from the preset's own shape: at the world origin, or where you drop it", 0);
        mFrom->add("Selected Meshes", {}, "Emit from the selected meshes, or the mesh you drop it on", 1);
        mFrom->setCurrent(0);
        QObject::connect(mFrom, &controls::Segmented::picked, w, [this](int id) { mFrom->setCurrent(id); });
        v->addWidget(mFrom);
        std::vector<QWidget*> tiles;
        for (const Preset& p : presets())
        {
            QToolButton* b = controls::tile("plume.create." + p.id, nullptr, w, QString::fromStdString(p.label));
            const QString file = QString::fromStdString((gResources / "presets" / (p.id + ".png")).string());
            if (QFile::exists(file))
            {
                b->setIcon(QIcon(file));
                b->setIconSize(QSize(56, 56));
                // The tile role sizes a button for a small icon; the picture needs its label's height on top.
                b->setToolButtonStyle(Qt::ToolButtonTextUnderIcon);
                b->setMinimumHeight(56 + b->fontMetrics().height() + 14);
                b->setMaximumHeight(QWIDGETSIZE_MAX);
            }
            b->setToolTip(QString::fromStdString(p.label + "\n" + p.doc + "\nClick to add and play it, or drag it into a viewport\nRight-click to set the current domain to it"));
            b->disconnect(SIGNAL(clicked(bool)));
            QObject::connect(b, &QToolButton::clicked, w, [this, id = p.id] {
                addEffect({{"preset", id}, {"fromSelection", mFrom->current() == 1}});
                refresh();
            });
            b->installEventFilter(new TileDrag(b, p.id, [this] { return mFrom->current() == 1; }));
            b->setContextMenuPolicy(Qt::CustomContextMenu);
            QObject::connect(b, &QWidget::customContextMenuRequested, w, [this, b, id = p.id](const QPoint& at) {
                QMenu menu(b);
                QAction* apply = menu.addAction("Apply to Current Domain");
                apply->setEnabled(domain() != nullptr);
                if (menu.exec(b->mapToGlobal(at)) == apply)
                    run("plumeApplyPreset", {{"args", {path()}}, {"preset", id}});
            });
            tiles.push_back(b);
        }
        v->addWidget(controls::grid(tiles, 3, w));
        auto* how = new QLabel("Click to add and play, or drag into a viewport", w);
        how->setWordWrap(true);
        how->setForegroundRole(QPalette::PlaceholderText);
        v->addWidget(how);
        return w;
    }

    // Sources ------------------------------------------------------------------------------------------------------

    QWidget* makeSources(QWidget* parent)
    {
        auto* w = new QWidget(parent);
        auto* v = new QVBoxLayout(w);
        v->setContentsMargins(0, 0, 0, 4);
        v->setSpacing(4);
        mSources = new QListWidget(w);
        mSources->setObjectName("plumeSources");
        mSources->setSelectionMode(QAbstractItemView::ExtendedSelection);
        mSources->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        QObject::connect(mSources, &QListWidget::itemSelectionChanged, w, [this] {
            if (mFilling)
                return;
            json names = json::array();
            for (QListWidgetItem* i : mSources->selectedItems())
                if (const Node* n = Graph::current().node(NodeId(i->data(Qt::UserRole).toULongLong())))
                    names.push_back(n->path());
            if (!names.empty())
                run("select", {{"args", names}});
        });
        deletion::claim(mSources, [this] {
            json names = json::array();
            for (QListWidgetItem* i : mSources->selectedItems())
                if (const Node* n = Graph::current().node(NodeId(i->data(Qt::UserRole).toULongLong())))
                    names.push_back(n->path());
            if (!names.empty())
                run("delete", {{"args", names}});
        });
        v->addWidget(mSources);
        mNoSources = new QLabel("No sources. Add an emitter below.", w);
        mNoSources->setWordWrap(true);
        mNoSources->setForegroundRole(QPalette::PlaceholderText);
        v->addWidget(mNoSources);
        auto* row = new QHBoxLayout;
        row->setSpacing(2);
        const auto add = [&](const char* text, const char* command, const char* tip) {
            row->addWidget(push(w, text, tip, [this, command] { run(command, {{"args", {path()}}}); }));
        };
        add("Emitter", "plumeAddEmitter", "Add an emitter, shaped like the selected meshes if any");
        add("Collider", "plumeAddCollider", "Add a collider, shaped like the selected meshes if any");
        add("Force", "plumeAddForce", "Add a force");
        v->addLayout(row);
        mGraphButton = push(w, "Create Graph", "A node graph for this domain, in the Node Editor", [this] { editGraph(); });
        v->addWidget(mGraphButton);
        return w;
    }

    QWidget* sourceRow(const Node& n)
    {
        auto* w = new QWidget;
        auto* h = new QHBoxLayout(w);
        h->setContentsMargins(4, 0, 2, 0);
        h->setSpacing(2);
        auto* iconLabel = new QLabel(w);
        const char* iconName = n.type().isA(kEmitterType) ? "flame" : n.type().isA(kColliderType) ? "wall" : "wind";
        iconLabel->setPixmap(icon(iconName).pixmap(16, 16));
        h->addWidget(iconLabel);
        auto* label = new QLabel(QString::fromStdString(n.name()), w);
        label->setEnabled(flag(n, "enabled"));
        iconLabel->setEnabled(flag(n, "enabled"));
        h->addWidget(label, 1);
        const auto toggle = [&](const char* text, const char* attr, const char* tip, bool inverted) {
            auto* b = new QToolButton(w);
            b->setText(text);
            b->setCheckable(true);
            b->setChecked(flag(n, attr) != inverted);
            b->setToolTip(tip);
            b->setFixedWidth(24);
            controls::setRole(b, "toggle");
            QObject::connect(b, &QToolButton::clicked, w, [id = n.id(), attr, inverted](bool on) {
                if (Node* node = Graph::current().node(id))
                    run("setAttr", {{"args", {node->path() + "." + attr, on != inverted}}});
            });
            h->addWidget(b);
        };
        toggle("M", "enabled", "Mute", true);
        toggle("S", "solo", "Solo: only soloed sources of its kind act", false);
        return w;
    }

    void fillSources()
    {
        Graph& g = Graph::current();
        std::string stamp;
        std::vector<NodeId> ids;
        if (domain())
            for (const char* array : {"emitters", "colliders", "forces"})
                for (NodeId id : connected(g, mDomain, array))
                    if (const Node* n = g.node(id))
                    {
                        ids.push_back(id);
                        stamp += std::to_string(uint64_t(id)) + n->name() + (flag(*n, "enabled") ? "1" : "0") + (flag(*n, "solo") ? "1" : "0") + (g.isSelected(id) ? "1;" : "0;");
                    }
        if (stamp == mSourceStamp)
            return;
        mSourceStamp = stamp;
        mFilling = true;
        mSources->clear();
        for (NodeId id : ids)
        {
            auto* item = new QListWidgetItem(mSources);
            item->setData(Qt::UserRole, qulonglong(id));
            item->setSizeHint(QSize(0, 24));
            mSources->setItemWidget(item, sourceRow(*g.node(id)));
            item->setSelected(g.isSelected(id));
        }
        mFilling = false;
        mSources->setFixedHeight(int(ids.size()) * 24 + 4);
        mSources->setVisible(!ids.empty());
        mNoSources->setVisible(ids.empty());
    }

    static NodeEditor* shownEditor()
    {
        for (NodeEditor* e : NodeEditor::all())
            if (e->isVisible())
                return e;
        return nullptr;
    }

    void editGraph()
    {
        const Node* d = domain();
        if (!d)
            return;
        if (str(*d, "graph").empty())
            run("plumeCreateGraph", {{"args", {path()}}});
        d = domain();
        const QString group = d ? QString::fromStdString(str(*d, "graph")) : QString();
        if (group.isEmpty())
            return;
        // Its action would tuck a showing editor away.
        if (!shownEditor())
            actions::run(json("window.nodeEditor"));
        QTimer::singleShot(0, this, [group] {
            NodeEditor* e = shownEditor();
            if (!e)
                return;
            e->setBackend(kGeometryNodesBackend);
            e->setGroup(group);
            e->frameAll();
        });
    }

    // Settings -----------------------------------------------------------------------------------------------------

    /** Sets a domain attribute; changes in quick succession, as a drag makes, stay one undo step. */
    void setAttr(const std::string& attr, const json& value, const char* label)
    {
        if (!domain())
            return;
        UndoStack& undo = UndoStack::get();
        const auto now = std::chrono::steady_clock::now();
        const bool merge = mEditAttr == attr && mEditId != 0 && undo.newestId() == mEditId && now - mEditAt < std::chrono::milliseconds(700);
        const std::string title = std::string("Set ") + label;
        if (!merge || !undo.reopenNewest(title))
            undo.openChunk(title);
        run("setAttr", {{"args", {path() + "." + attr, value}}});
        undo.closeChunk();
        mEditAttr = attr;
        mEditAt = now;
        mEditId = undo.newestId();
    }

    template <size_t N> QWidget* makeFields(QWidget* parent, const Field (&fields)[N])
    {
        auto* w = new QWidget(parent);
        auto* form = new QFormLayout(w);
        form->setContentsMargins(0, 0, 0, 4);
        form->setSpacing(3);
        form->setLabelAlignment(Qt::AlignRight | Qt::AlignVCenter);
        form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
        for (const Field& f : fields)
        {
            const AttrDef& def = domainAttr(f.attr);
            auto* s = new controls::SliderField(w);
            s->setObjectName(QString("plume.") + f.attr);
            s->setDecimals(f.decimals);
            s->setRange(def.minValue.value_or(-1e6), def.maxValue.value_or(1e6));
            s->setFillRange(f.lo, f.hi);
            s->setSingleStep((f.hi - f.lo) / 100.0);
            s->setSuffix(f.unit);
            s->setAlignment(Qt::AlignRight);
            s->setToolTip(QString::fromStdString(std::string(f.label) + "\n" + def.doc));
            resetsToDefault(s, def);
            QObject::connect(s, &QDoubleSpinBox::valueChanged, w, [this, f](double v) {
                if (!mFilling)
                    setAttr(f.attr, v, f.label);
            });
            form->addRow(formLabel(f.label, w), s);
            mFields.push_back({f.attr, s});
        }
        return w;
    }

    void fillFields()
    {
        const Node* d = domain();
        if (!d)
            return;
        mFilling = true;
        for (const auto& [attr, field] : mFields)
        {
            const double v = num(*d, attr);
            // Not under the hand that is typing in it.
            if (!field->hasFocus() && std::abs(field->value() - v) > std::pow(10.0, -field->decimals()) * 0.5)
                field->setValue(v);
            field->setEnabled(!Graph::current().source({mDomain, attrIndex(*d, attr)}).has_value());
        }
        mFilling = false;
    }

    // Simulation ---------------------------------------------------------------------------------------------------

    QWidget* makeSimulation(QWidget* parent)
    {
        auto* w = new QWidget(parent);
        auto* v = new QVBoxLayout(w);
        v->setContentsMargins(0, 0, 0, 4);
        v->setSpacing(4);
        auto* form = new QFormLayout;
        form->setSpacing(3);
        form->setLabelAlignment(Qt::AlignRight | Qt::AlignVCenter);
        mVoxel = controls::valueField(0.1, 100.0, 2, " cm", w);
        mVoxel->setObjectName("plume.voxelSize");
        mVoxel->setToolTip("Voxel Size\nHalving it is eight times the voxels");
        resetsToDefault(mVoxel, domainAttr("voxelSize"));
        QObject::connect(mVoxel, &QDoubleSpinBox::valueChanged, w, [this](double x) {
            if (!mFilling)
                setAttr("voxelSize", x, "Voxel Size");
        });
        form->addRow(formLabel("Voxel Size", w), mVoxel);
        mDevice = new controls::Segmented(w);
        mDevice->add("Auto", {}, "The GPU when Lila draws, the CPU in batch", 0);
        mDevice->add("GPU", {}, "Simulate on the GPU", 1);
        mDevice->add("CPU", {}, "Simulate on the CPU", 2);
        QObject::connect(mDevice, &controls::Segmented::picked, w, [this](int id) { setAttr("device", id, "Device"); });
        form->addRow(formLabel("Device", w), mDevice);
        v->addLayout(form);
        mStatus = new QLabel(w);
        mStatus->setWordWrap(true);
        mStatus->setForegroundRole(QPalette::PlaceholderText);
        v->addWidget(mStatus);
        mWarning = controls::warningBanner(w);
        v->addWidget(mWarning);
        auto* row = new QHBoxLayout;
        row->setSpacing(2);
        row->addWidget(push(w, "Simulate", "Simulate to the end of the playback range", [this] {
            run("plumeSimulate", {{"args", {path()}}, {"frame", int64_t(std::llround(anim::playback().maxTime * fps()))}});
        }));
        mBake = push(w, "Bake", "Write a VDB sequence and play it from disk", [this] {
            const Node* d = domain();
            if (d && Source(whole(*d, "source")) == Source::Files)
                setAttr("source", 0, "Source");
            else
                run("plumeBake", {{"args", {path()}}});
        });
        row->addWidget(mBake);
        row->addWidget(push(w, "Clear Cache", "Simulate again from the start frame", [this] { run("plumeClearCache", {{"args", {path()}}}); }));
        v->addLayout(row);
        return w;
    }

    void fillSimulation()
    {
        const Node* d = domain();
        if (!d)
            return;
        mFilling = true;
        if (!mVoxel->hasFocus())
            mVoxel->setValue(num(*d, "voxelSize"));
        mDevice->setCurrent(int(whole(*d, "device")));
        mFilling = false;
        const bool files = Source(whole(*d, "source")) == Source::Files;
        mBake->setText(files ? "Simulate Live" : "Bake");
        mBake->setToolTip(files ? "Stop playing the files and simulate here" : "Write a VDB sequence and play it from disk");
        const Status s = status(Graph::current(), mDomain);
        const Box b = domainBox(*d);
        QString t = QString("%1 x %2 x %3 voxels").arg(b.dims.x).arg(b.dims.y).arg(b.dims.z);
        if (files)
            t += "\nPlaying files";
        else
        {
            if (!s.device.empty())
                t += QString(", %1 at %2 ms per step").arg(QString::fromStdString(s.device)).arg(s.msPerStep, 0, 'f', 1);
            // The cache line is always present and carries "simulating", so playback never changes the label's height.
            t += s.cachedTo >= s.cachedFrom
                     ? QString("\nFrames %1 to %2, %3 MB").arg(s.cachedFrom).arg(s.cachedTo).arg(double(s.cacheBytes) / 1048576.0, 0, 'f', 0)
                     : QString("\nNothing cached");
            if (s.simulating)
                t += ", simulating";
            t += burstFrames(Graph::current(), mDomain);
        }
        if (mStatus->text() != t)
            mStatus->setText(t);
        controls::setWarning(mWarning, QString::fromStdString(!s.error.empty() ? s.error : s.deviceNote));
        mGraphButton->setText(str(*d, "graph").empty() ? "Create Graph" : "Edit Graph");
    }

    // Output -------------------------------------------------------------------------------------------------------

    QWidget* makeOutput(QWidget* parent)
    {
        auto* w = new QWidget(parent);
        auto* v = new QVBoxLayout(w);
        v->setContentsMargins(0, 0, 0, 4);
        v->setSpacing(4);
        mPreview = new QLabel(w);
        mPreview->setObjectName("plumePreview");
        mPreview->setAlignment(Qt::AlignCenter);
        mPreview->setFixedHeight(160);
        mPreview->hide();
        v->addWidget(mPreview);
        auto* form = new QFormLayout;
        form->setSpacing(3);
        form->setLabelAlignment(Qt::AlignRight | Qt::AlignVCenter);
        const auto field = [&](const char* label, double lo, double hi, double value, const char* tip) {
            QDoubleSpinBox* f = controls::valueField(lo, hi, 0, "", w);
            f->setValue(value);
            setSpinDefault(f, value);
            f->setToolTip(QString(label) + "\n" + tip);
            form->addRow(formLabel(label, w), f);
            return f;
        };
        mFrames = field("Frames", 1, 256, 32, "Frames sent or exported, from the start frame");
        mCell = field("Cell Size", 16, 2048, 256, "Pixels per flipbook frame");
        controls::setPresets(mCell, {64, 128, 256, 512, 1024});
        mLoop = field("Loop", 0, 128, 0, "Last frames faded into the first, so the flipbook loops");
        v->addLayout(form);
        const auto row = [&](std::initializer_list<QToolButton*> buttons) {
            auto* h = new QHBoxLayout;
            h->setSpacing(2);
            for (QToolButton* b : buttons)
                h->addWidget(b);
            v->addLayout(h);
        };
        row({push(w, "Preview", "Play the flipbook here", [this] { preview(); }),
             push(w, "Export Flipbook", "Write the colour, emissive, normal and motion sheets",
                  [this] {
                      const QString file = fileDialog::getSaveFileName(this, "Export Flipbook", {}, "Flipbook (*.png)");
                      if (!file.isEmpty())
                          run("plumeExportFlipbook", flipbookCall(QDir::cleanPath(file.endsWith(".png") ? file.chopped(4) : file)));
                  })});
        row({push(w, "Export VDB", "Write the frames as a VDB sequence",
                  [this] {
                      const QString file = fileDialog::getSaveFileName(this, "Export VDB Sequence", {}, "OpenVDB (*.vdb)");
                      if (!file.isEmpty())
                          run("plumeExportVDB", {{"args", {path()}}, {"path", file.toStdString()}, {"start", start()}, {"end", end()}});
                  }),
             push(w, "Volume to Unreal", "Place the animated volume in the open level: a Heterogeneous Volume, or a ray-marched box where the project can't draw those",
                  [this] { run("unrealSendPlume", {{"args", {path()}}, {"start", start()}, {"end", end()}}); }),
             push(w, "Flipbook to Unreal", "Make a flipbook material and a Niagara system", [this] {
                 json call = flipbookCall({});
                 call.erase("path");
                 run("unrealSendPlumeFlipbook", call);
             })});
        mPlay = new QTimer(this);
        QObject::connect(mPlay, &QTimer::timeout, this, [this] {
            if (mSheetFrames.empty() || !mPreview->isVisible())
                return;
            mAt = (mAt + 1) % int(mSheetFrames.size());
            mPreview->setPixmap(mSheetFrames[size_t(mAt)]);
        });
        return w;
    }

    int64_t start() const { return domain() ? whole(*domain(), "startFrame") : 1; }
    int64_t end() const { return start() + int64_t(mFrames->value()) - 1; }
    json flipbookCall(const QString& base) const
    {
        return {{"args", {path()}}, {"path", base.toStdString()}, {"start", start()}, {"end", end()}, {"cellSize", int(mCell->value())}, {"loop", int(mLoop->value())}};
    }

    void preview()
    {
        if (!domain())
            return;
        QTemporaryDir dir;
        json call = flipbookCall(dir.filePath("preview"));
        call["cellSize"] = 160;
        call["channels"] = "colorEmissive";
        json made;
        try
        {
            made = ops::execute("plumeExportFlipbook", call);
        }
        catch (const std::exception& e)
        {
            log::error("{}", e.what());
            return;
        }
        const QImage color(QString::fromStdString(made["textures"]["color"])), glow(QString::fromStdString(made["textures"]["emissive"]));
        mSheetFrames.clear();
        const int columns = made["columns"], frames = made["frames"];
        for (int f = 0; f < frames; ++f)
        {
            const QRect cell(f % columns * 160, f / columns * 160, 160, 160);
            QPixmap pm(160, 160);
            pm.fill(QColor(48, 48, 48));
            QPainter p(&pm);
            p.drawImage(QPoint(0, 0), color, cell);
            p.setCompositionMode(QPainter::CompositionMode_Plus);
            p.drawImage(QPoint(0, 0), glow, cell);
            p.end();
            mSheetFrames.push_back(pm);
        }
        mAt = -1;
        mPreview->show();
        mPlay->start(int(1000.0 / fps()));
    }

    void refresh()
    {
        if (!isVisible() && mDomain)
            return;
        const NodeId now = pick();
        if (now != mDomain)
        {
            mDomain = now;
            mSourceStamp = "?";
            mSheetFrames.clear();
            mPreview->hide();
        }
        const Node* d = domain();
        mDomainBox->setVisible(d != nullptr);
        mTransport->setVisible(d != nullptr);
        mPlayButton->setText(anim::playDirection() ? "Stop" : "Play");
        if (const Action* guides = actions::find(viewOverlays::actionId(kGuidesOverlay)); guides && guides->checked)
            mGuides->setChecked(guides->checked());
        controls::setWarning(mHidden, d ? hiddenBy(*d) : QString());
        const QString title = d ? QString::fromStdString(d->name()) : QString("No Plume domain");
        if (mTitle->text() != title)
            mTitle->setText(title);
        mTitle->setForegroundRole(d ? QPalette::Text : QPalette::PlaceholderText);
        fillSources();
        fillFields();
        fillSimulation();
    }

    NodeId mDomain = kNoNode;
    QVBoxLayout* mLayout = nullptr;
    QLabel *mTitle = nullptr, *mStatus = nullptr, *mNoSources = nullptr, *mPreview = nullptr;
    QWidget *mDomainBox = nullptr, *mWarning = nullptr, *mTransport = nullptr, *mHidden = nullptr;
    controls::Segmented *mFrom = nullptr, *mDevice = nullptr;
    QListWidget* mSources = nullptr;
    QToolButton *mPlayButton = nullptr, *mGuides = nullptr, *mGraphButton = nullptr, *mBake = nullptr;
    QDoubleSpinBox *mVoxel = nullptr, *mFrames = nullptr, *mCell = nullptr, *mLoop = nullptr;
    std::vector<std::pair<const char*, controls::SliderField*>> mFields;
    std::vector<QPixmap> mSheetFrames;
    int mAt = 0;
    QTimer *mTimer = nullptr, *mPlay = nullptr;
    std::string mSourceStamp = "?";
    bool mFilling = false;
    std::string mEditAttr;
    uint64_t mEditId = 0;
    std::chrono::steady_clock::time_point mEditAt;
};
} // namespace

void playFromStart(const Node& domain)
{
    run("currentTime", {{"args", {double(whole(domain, "startFrame")) / fps()}}});
    run("play", json::object());
}

void addEffect(json call, const ViewInfo* dropView)
{
    try
    {
        ops::execute("plumeCreate", call, CallSource::UI);
    }
    catch (const std::exception& e)
    {
        viewportToast::showActive(QString(e.what()).remove("plumeCreate: "), 4000, viewportToast::Kind::Warning, "plumeDrop");
        return;
    }
    Graph& g = Graph::current();
    const std::vector<NodeId> picked(g.selection().begin(), g.selection().end());
    const Node* d = picked.empty() ? nullptr : g.node(picked.front());
    if (!d || !isDomain(*d))
        return;
    g.evaluate();
    bool inView = dropView != nullptr;
    if (dropView)
    {
        const Box b = domainBox(*d);
        const glm::dmat4 world = d->as<glm::dmat4>(Transform::kWorldMatrix);
        QRectF covered;
        for (int i = 0; i < 8 && inView; ++i)
        {
            const auto px = dropView->project(glm::dvec3(world * glm::dvec4(i & 1 ? b.hi.x : b.lo.x, i & 2 ? b.hi.y : b.lo.y, i & 4 ? b.hi.z : b.lo.z, 1.0)));
            inView = px && px->x() >= 0 && px->y() >= 0 && px->x() <= dropView->width && px->y() <= dropView->height;
            if (inView)
                covered = i ? covered.united(QRectF(*px, QSizeF(0.01, 0.01))) : QRectF(*px, QSizeF(0.01, 0.01));
        }
        // Too small on screen to see is out of view too.
        inView = inView && std::max(covered.width() / dropView->width, covered.height() / dropView->height) > 0.12;
    }
    if (!inView)
        actions::run(json("viewport.frameSelected"));
    playFromStart(*d);
}

void registerToolkit(ext::Context& ctx)
{
    viewportHooks::setDropHandler("plume.preset", dropPreset);
    ctx.track("drop:plume.preset", [] { viewportHooks::removeDropHandler("plume.preset"); });
    viewportHooks::addDrawer(ctx, "plume.dropGhost", [](render::FrameState&, OverlayPainter& p, const ViewInfo& view) {
        if (gGhost.shown)
            drawGhost(p, view);
    });
    gResources = ctx.resources();
    panels::add(ctx, {.id = "plumeToolkit",
                      .title = "Plume",
                      .create = [](QWidget* parent) -> QWidget* { return new Toolkit(parent); },
                      .area = Qt::LeftDockWidgetArea,
                      .icon = "flame",
                      .open = false,
                      .keywords = {"smoke", "fire", "explosion", "fluid", "gas", "pyro", "vfx", "flipbook", "simulation"},
                      .docs = "plume"});
}
} // namespace plume
