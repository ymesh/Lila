#include "ui/ModifierStack.h"

#include "ops/Command.h"
#include "ops/Undo.h"
#include "core/Log.h"
#include "core/Profile.h"
#include "geo/Mesh.h"
#include "scene/Anim.h"
#include "scene/Graph.h"
#include "scene/Instancing.h"
#include "scene/MeshNodes.h"
#include "scene/Modifiers.h"
#include "ui/Actions.h"
#include "ui/ChoiceTips.h"
#include "ui/LocateFlash.h"
#include "ui/AttributeEditor.h"
#include "ui/Controls.h"
#include "ui/Deletion.h"
#include "ui/NodeLookup.h"
#include "ui/DockSidebar.h"
#include "ui/Icons.h"
#include "ui/MenuColumns.h"
#include "ui/NumberExpr.h"
#include "ui/ScrubGesture.h"
#include "ui/SpinScrub.h"
#include "ui/Theme.h"
#include "ui/UiCommands.h"
#include "ui/UiCommon.h"
#include "ui/ValueReset.h"

#include <QApplication>
#include <QCheckBox>
#include <QClipboard>
#include <QComboBox>
#include <QCursor>
#include <QDockWidget>
#include <QDrag>
#include <QElapsedTimer>
#include <QDragEnterEvent>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMimeData>
#include <QMouseEvent>
#include <QPainter>
#include <QPointer>
#include <QScrollArea>
#include <QScrollBar>
#include <QTimer>
#include <QToolButton>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>
#include <optional>
#include <set>

namespace lila::ui
{
namespace
{
using scene::Graph;
using scene::NodeId;
using scene::PlugRef;
using scene::PlugType;

constexpr const char* kMime = "application/x-lila-modifier";
constexpr std::string_view kSuffix = "Modifier";
constexpr const char* kStackMime = "application/x-lila-modifier-stack";

/** Copies modifiers (or a mesh's whole stack) to the system clipboard, so they paste into another scene or Lila too. */
void copyModifiers(const json& names)
{
    json copied;
    if (!tryRunUi("copyModifiers", {{"args", names}}, &copied))
        return;
    const QByteArray bytes = QByteArray::fromStdString(copied.dump());
    auto* data = new QMimeData;
    data->setData(kStackMime, bytes);
    data->setText(QString::fromUtf8(bytes));
    QApplication::clipboard()->setMimeData(data);
    log::info("copied {} modifier(s)", copied["modifiers"].size());
}

json clipboardModifiers()
{
    const QMimeData* data = QApplication::clipboard()->mimeData();
    if (!data)
        return nullptr;
    const QByteArray bytes = data->hasFormat(kStackMime) ? data->data(kStackMime) : data->text().toUtf8();
    json j = json::parse(bytes.toStdString(), nullptr, false);
    return j.is_object() && j.contains("lilaModifiers") && !j.value("modifiers", json::array()).empty() ? j : json(nullptr);
}

void pasteModifiers(const json& meshes, bool replace)
{
    const json data = clipboardModifiers();
    if (data.is_null())
        log::error("no modifiers on the clipboard: copy a stack first");
    else if (!meshes.empty())
        runUi("pasteModifiers", {{"args", meshes}, {"data", data}, {"replace", replace}});
}

json selectedStackMeshes()
{
    json meshes = json::array();
    Graph& g = Graph::current();
    for (NodeId id : scene::selectedMeshes(g))
        meshes.push_back(g.path(id));
    return meshes;
}

/** The selected meshes that own a modifier stack: an instance gives its root, whose stack it shares. */
json selectedStackOwners()
{
    json owners = json::array();
    Graph& g = Graph::current();
    std::set<NodeId> seen;
    for (NodeId id : scene::selectedMeshes(g))
        if (const NodeId root = scene::instancing::root(g, id); seen.insert(root).second)
            owners.push_back(g.path(root));
    return owners;
}

std::map<std::string, QString>& iconTable()
{
    static std::map<std::string, QString> t = {
        {"mirror", "flip-vertical"},   {"subdivision", "cube-3d-sphere"}, {"bevel", "border-corners"},
        {"array", "box-multiple"},     {"triangulate", "triangles"},      {"weightedNormals", "arrows-diagonal"},
        {"solidify", "stack-2"},       {"splitRings", "columns-3"},       {"decimate", "chart-dots-3"},      {"autoBevel", "sparkles"}, {"debevel", "border-corner-square"},
        {"skinCluster", "bone"},       {"meshSource", "box"},             {"morph", "mood-smile"},
        {"ffd", "grid-dots"},          {"deltaMush", "droplet"},          {"wrap", "layers-intersect"},
        {"cage", "box"},               {"softMod", "focus-2"},            {"bendDeformer", "rainbow"},
        {"twistDeformer", "rotate-clockwise"}, {"taperDeformer", "triangle-inverted"}, {"squashDeformer", "arrows-vertical"},
        {"sineDeformer", "wave-sine"}, {"waveDeformer", "ripple"}, {"transferAttributes", "transfer"},
        {"boolean", "layers-subtract"}, {"curveArray", "route-2"},     {"curveDeform", "route"},          {"extrude", "arrow-bar-up"},
        {"surfaceFlow", "ripple"},     {"outline", "circle-dashed"},  {"blockBevel", "box-model-2"},     {"channel", "chisel"},
        {"panelLayout", "layout-grid"}, {"plates", "layout-board-split"}, {"fasteners", "bolt"},        {"pattern", "texture"},
        {"seamField", "needle-thread"}, {"edgeChip", "hammer"},       {"grunge", "spray"},               {"groundTint", "plant"},
        {"hairUvs", "brush"},          {"proxyNormals", "sphere"},    {"textureLock", "lock"},           {"trimHotspot", "layout-board"},
    };
    return t;
}

/** Add Modifier menu sections, in menu order, each with its kinds. A kind in none of them goes under Other. */
std::vector<std::pair<QString, std::vector<std::string>>>& categoryTable()
{
    static std::vector<std::pair<QString, std::vector<std::string>>> t = {
        {"Edges", {"bevel", "autoBevel", "blockBevel", "debevel"}},
        {"Shape", {"mirror", "array", "curveArray", "curveDeform", "surfaceFlow", "extrude", "solidify", "boolean", "outline"}},
        {"Topology", {"subdivision", "decimate", "triangulate", "splitRings"}},
        {"Detail", {"panelLayout", "plates", "fasteners", "pattern", "channel", "seamField"}},
        {"Weathering", {"edgeChip", "grunge", "groundTint"}},
        {"Normals and UVs", {"weightedNormals", "proxyNormals", "transferAttributes", "hairUvs", "textureLock", "trimHotspot"}},
    };
    return t;
}

/** "bevelModifier" -> "bevel"; anything else unchanged. */
std::string kindOf(const std::string& typeName)
{
    if (typeName.size() > kSuffix.size() && typeName.ends_with(kSuffix))
        return typeName.substr(0, typeName.size() - kSuffix.size());
    return typeName;
}

/** "weightedNormals" -> "Weighted Normals". */
QString spacedName(const std::string& name)
{
    QString out;
    for (size_t i = 0; i < name.size(); ++i)
    {
        char c = name[i];
        if (i == 0)
            out += QChar(c).toUpper();
        else if (std::isupper(static_cast<unsigned char>(c)) && !std::isupper(static_cast<unsigned char>(name[i - 1])))
            out += QString(' ') + QChar(c);
        else
            out += QChar(c);
    }
    return out;
}

QString formatPlugNumber(double v, bool integer)
{
    if (integer)
        return QString::number(std::llround(v));
    if (std::abs(v) < 5e-7)
        v = 0.0;
    QString s = QString::number(v, 'f', 3);
    while (s.contains('.') && (s.endsWith('0') || s.endsWith('.')))
        s.chop(1);
    return s;
}

double scalarOf(const scene::PlugValue& v)
{
    if (auto* d = std::get_if<double>(&v))
        return *d;
    if (auto* i = std::get_if<int64_t>(&v))
        return double(*i);
    if (auto* b = std::get_if<bool>(&v))
        return *b ? 1.0 : 0.0;
    return 0.0;
}

/** A mesh's stack source then its modifiers, bottom up. */
std::vector<NodeId> stackNodes(Graph& g, NodeId mesh)
{
    std::vector<NodeId> out;
    if (NodeId src = scene::modifiers::stackSource(g, mesh))
        out.push_back(src);
    for (NodeId id : scene::modifiers::stack(g, mesh))
        out.push_back(id);
    return out;
}

/**
 * The plug on p's node plus the same plug on the matching node of every other selected mesh's stack: the same type at
 * the same place among that type's nodes. Only while p's mesh is itself selected, so a pinned stack edits just itself.
 */
std::vector<PlugRef> matchingPlugs(Graph& g, const PlugRef& p)
{
    std::vector<PlugRef> out{p};
    scene::Node* n = g.node(p.node);
    const NodeId mesh = n ? scene::modifiers::meshOf(g, p.node) : scene::kNoNode;
    if (!mesh)
        return out;
    auto meshOfSelected = [&](NodeId id) {
        scene::Node* s = g.node(id);
        return s && s->type().isA("mesh") ? scene::instancing::root(g, id) : scene::kNoNode;
    };
    const auto& sel = g.selection();
    if (std::none_of(sel.begin(), sel.end(), [&](NodeId id) { return meshOfSelected(id) == mesh; }))
        return out;
    const std::string& type = n->type().name;
    int ordinal = 0;
    for (NodeId id : stackNodes(g, mesh))
    {
        if (id == p.node)
            break;
        ordinal += g.node(id)->type().name == type;
    }
    std::set<NodeId> done{mesh};
    for (NodeId id : sel)
    {
        const NodeId other = meshOfSelected(id);
        if (!other || !done.insert(other).second)
            continue;
        int k = 0;
        for (NodeId m : stackNodes(g, other))
            if (g.node(m)->type().name == type && k++ == ordinal)
            {
                PlugRef q = p;
                q.node = m;
                out.push_back(q);
                break;
            }
    }
    return out;
}

void setAttr(const PlugRef& p, const json& value)
{
    Graph& g = Graph::current();
    if (!g.node(p.node))
        return;
    const std::vector<PlugRef> plugs = matchingPlugs(g, p);
    json v = value;
    if (v.is_number() && p.attr >= 0)
    {
        // Typed and dragged values stay inside the attr's hard limits.
        const scene::AttrDef& def = g.attr(p);
        double d = v.get<double>();
        double c = std::clamp(d, def.minValue.value_or(-HUGE_VAL), def.maxValue.value_or(HUGE_VAL));
        if (c != d)
            v = v.is_number_integer() ? json(int64_t(std::llround(c))) : json(c);
    }
    if (plugs.size() == 1)
    {
        runUi("setAttr", {{"args", {g.plugName(p), v}}});
        return;
    }
    UndoChunk chunk("Set " + g.plugName(p));
    for (const PlugRef& q : plugs)
        runUi("setAttr", {{"args", {g.plugName(q), v}}});
}

struct Counts
{
    int points = 0;
    int faces = 0;
};

Counts countsOf(const scene::MeshPtr& m)
{
    Counts c;
    if (!m)
        return c;
    c.points = int(m->numPoints());
    c.faces = int(m->numFaces());
    return c;
}

QToolButton* stackButton(const QString& iconName, const QString& tip, QWidget* parent, bool checkable = false)
{
    auto* b = new QToolButton(parent);
    b->setIcon(icon(iconName));
    b->setToolTip(tip);
    b->setAutoRaise(true);
    b->setCheckable(checkable);
    b->setIconSize(QSize(16, 16));
    return b;
}

/** Keyed (or driven) look of a field, shared by every field type. */
enum class PlugState
{
    Free,
    Keyed,
    OnKey,
    Driven,
};

PlugState stateOf(Graph& g, const PlugRef& ref)
{
    NodeId curve = scene::anim::curveFor(g, ref);
    if (curve)
        return scene::anim::hasKeyAt(*g.node(curve), g.time()) ? PlugState::OnKey : PlugState::Keyed;
    if (g.source(ref) || (ref.component >= 0 && g.source(PlugRef{ref.node, ref.attr, -1})))
        return PlugState::Driven;
    return PlugState::Free;
}

/** The setAttr value that restores a plug to its default, or nullopt for one that doesn't reset. */
std::optional<json> defaultOf(const PlugRef& ref)
{
    Graph& g = Graph::current();
    if (!g.node(ref.node))
        return std::nullopt;
    return valueReset::plugDefault(g.attr(ref), ref.component);
}

QString plugDefaultText(const PlugRef& ref)
{
    std::optional<json> def = defaultOf(ref);
    return def ? QString::fromStdString(valueReset::describe(*def, Graph::current().attr(ref).enumNames)) : QString();
}

/** Restores a plug's default through setAttr, unless it is driven. False when nothing was reset. */
bool resetPlug(const PlugRef& ref)
{
    Graph& g = Graph::current();
    std::optional<json> def = defaultOf(ref);
    if (!def || stateOf(g, ref) == PlugState::Driven)
        return false;
    setAttr(ref, *def);
    return true;
}

void addResetAction(QMenu* menu, const PlugRef& ref, QWidget* flash)
{
    if (!defaultOf(ref))
        return;
    menu->addSeparator();
    QPointer<QWidget> target = flash;
    menu->addAction("Reset to Default", [ref, target] {
        if (resetPlug(ref) && target)
            flashReset(target);
    })->setEnabled(stateOf(Graph::current(), ref) != PlugState::Driven);
}

/** A middle click on a row label resets its plug; the field it labels flashes. */
void resetOnMiddleClick(QLabel* label, const PlugRef& ref, QWidget* field)
{
    if (defaultOf(ref))
        onMiddleClickReset(label, [ref] { resetPlug(ref); }, plugDefaultText(ref), field);
}

void addKeyActions(QMenu* menu, const PlugRef& ref)
{
    Graph& g = Graph::current();
    if (!g.node(ref.node) || !(g.attr(ref).flags & scene::AttrKeyable))
        return;
    std::string plug = g.plugName(ref);
    menu->addSeparator();
    menu->addAction(icon("keyframe"), "Set Key", [plug] { runUi("setKeyframe", {{"args", {plug}}}); });
    if (scene::anim::curveFor(g, ref))
        menu->addAction("Delete Keys", [plug] { runUi("cutKey", {{"args", {plug}}, {"clear", true}}); });
}

/**
 * A number field bound to a plug, on the shared number-field drag (ScrubGesture). Click to type (expressions like `+=5`
 * work, as in the channel box); drag sideways with the left or middle button to scrub. A middle click restores the
 * default. Its row label drags and resets it too.
 */
constexpr const char* kScrubHint = "Drag to scrub (Ctrl slow, Shift fast). Middle-drag up or down to pick the step";

class ScrubEdit : public QLineEdit
{
public:
    ScrubEdit(PlugRef plug, bool integer, QWidget* parent) : QLineEdit(parent), mPlug(plug), mInt(integer)
    {
        mGesture = std::make_unique<ScrubGesture>(target(false));
        mLabelGesture = std::make_unique<ScrubGesture>(target(true));
        setAlignment(Qt::AlignRight);
        setMinimumWidth(40);
        setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
        setCursor(Qt::SizeHorCursor);
        // Not click focus: Qt would focus on press, so the press would place the caret instead of starting a scrub,
        // and the release would never select the text for typing over.
        setFocusPolicy(Qt::TabFocus);
        setAcceptDrops(false);
        setDoc({});
        setContextMenuPolicy(Qt::CustomContextMenu);
        connect(this, &QLineEdit::editingFinished, this, [this] { commitText(); });
        connect(this, &QWidget::customContextMenuRequested, this, [this](const QPoint& at) {
            QMenu* menu = createStandardContextMenu();
            addResetAction(menu, mPlug, this);
            addKeyActions(menu, mPlug);
            menu->exec(mapToGlobal(at));
            delete menu;
        });
    }

    void attachLabel(QLabel* label)
    {
        label->setCursor(Qt::SizeHorCursor);
        label->installEventFilter(this);
        QString hints = kScrubHint;
        if (defaultOf(mPlug))
            hints += "\n" + resetHint(plugDefaultText(mPlug));
        label->setToolTip(hintedTip(label->toolTip(), hints));
    }

    bool busy() const { return hasFocus() || mScrubbing; }

    void setDoc(const QString& doc, const QString& note = {})
    {
        mDoc = doc;
        QString tip = doc;
        if (!note.isEmpty())
            tip += (tip.isEmpty() ? "" : "\n") + note;
        QString hints = QString(kScrubHint) + "; click to type, +=5 works";
        if (defaultOf(mPlug))
            hints += "\n" + resetHint(plugDefaultText(mPlug));
        setToolTip(hintedTip(tip, hints));
    }

    void refresh(Graph& g)
    {
        PlugState state = stateOf(g, mPlug);
        mReadOnly = state == PlugState::Driven;
        setReadOnly(mReadOnly);
        if (state != mState)
        {
            mState = state;
            QPalette pal = palette();
            pal.setColor(QPalette::Base, state == PlugState::OnKey ? gray(84) : state == PlugState::Keyed ? gray(60) : gray(36));
            pal.setColor(QPalette::Text, mReadOnly ? gray(130) : gray(212));
            setPalette(pal);
            QFont f = font();
            f.setItalic(mReadOnly);
            setFont(f);
            const char* note = state == PlugState::Driven ? "Driven by a connection"
                               : state == PlugState::Keyed ? "Keyed"
                               : state == PlugState::OnKey ? "Key on this frame"
                                                           : "";
            setDoc(mDoc, note);
        }
        if (!busy())
            setText(formatPlugNumber(scalarOf(g.value(mPlug)), mInt));
    }

protected:
    bool eventFilter(QObject* obj, QEvent* e) override
    {
        if (!qobject_cast<QLabel*>(obj))
            return QLineEdit::eventFilter(obj, e);
        auto* me = static_cast<QMouseEvent*>(e);
        switch (e->type())
        {
        case QEvent::MouseButtonPress:
            if (mLabelGesture->press(me))
                return true;
            break;
        case QEvent::MouseMove:
            if (mLabelGesture->move(me))
                return true;
            break;
        case QEvent::MouseButtonRelease:
            if (mLabelGesture->release(me))
                return true;
            break;
        default: break;
        }
        return QLineEdit::eventFilter(obj, e);
    }

    void mousePressEvent(QMouseEvent* e) override
    {
        if (mGesture->press(e))
            e->accept();
        else
            QLineEdit::mousePressEvent(e);
    }

    void mouseMoveEvent(QMouseEvent* e) override
    {
        if (!mGesture->move(e))
            QLineEdit::mouseMoveEvent(e);
    }

    void mouseReleaseEvent(QMouseEvent* e) override
    {
        if (!mGesture->release(e))
            QLineEdit::mouseReleaseEvent(e);
    }

    void keyPressEvent(QKeyEvent* e) override
    {
        if (mGesture->key(e) || mLabelGesture->key(e))
            return;
        if (e->key() == Qt::Key_Escape)
        {
            setModified(false);
            clearFocus();
            refresh(Graph::current());
            return;
        }
        QLineEdit::keyPressEvent(e);
        if (e->key() == Qt::Key_Return || e->key() == Qt::Key_Enter)
            clearFocus();
    }

    void focusInEvent(QFocusEvent* e) override
    {
        QLineEdit::focusInEvent(e);
        setCursor(Qt::IBeamCursor);
    }

    void focusOutEvent(QFocusEvent* e) override
    {
        QLineEdit::focusOutEvent(e);
        setCursor(Qt::SizeHorCursor);
        refresh(Graph::current());
    }

private:
    ScrubGesture::Target target(bool label)
    {
        ScrubGesture::Target t;
        t.field = this;
        t.step = [] { return 1.0; };
        t.integer = mInt;
        t.decimals = 4;
        t.begin = [this] {
            Graph& g = Graph::current();
            if (mReadOnly || !g.node(mPlug.node))
                return false;
            mScrubbing = true;
            mSaved = g.value(mPlug);
            mAccum = 0.0;
            return true;
        };
        t.drag = [this](double total, double) { drag(total); };
        t.end = [this](bool commit) { endScrub(commit); };
        t.reset = [this] {
            if (!mReadOnly && resetPlug(mPlug))
                flashReset(this);
        };
        if (!label)
        {
            t.click = [this] {
                if (mReadOnly)
                    return;
                setFocus(Qt::MouseFocusReason);
                selectAll();
            };
            t.editing = [this] { return hasFocus(); };
        }
        return t;
    }

    void drag(double total)
    {
        const scene::AttrDef& def = Graph::current().attr(mPlug);
        const double base = scalarOf(mSaved);
        mAccum = std::clamp(base + total, def.minValue.value_or(-HUGE_VAL), def.maxValue.value_or(HUGE_VAL)) - base;
        // Live preview without undo; endScrub records the one real setAttr.
        withoutUndo([this](Graph& g) { g.setValue(mPlug, scrubbed()); });
        setText(formatPlugNumber(scalarOf(scrubbed()), mInt));
    }

    void endScrub(bool commit)
    {
        mScrubbing = false;
        scene::PlugValue final = scrubbed();
        withoutUndo([this](Graph& g) { g.setValue(mPlug, mSaved); });
        if (commit && mAccum != 0.0)
        {
            double v = scalarOf(final);
            setAttr(mPlug, mInt ? json(int64_t(std::llround(v))) : json(std::round(v * 1e4) / 1e4));
        }
        refresh(Graph::current());
    }

    scene::PlugValue scrubbed() const
    {
        double v = scalarOf(mSaved) + mAccum;
        if (std::holds_alternative<int64_t>(mSaved))
            return int64_t(std::llround(v));
        return v;
    }

    template <class F> void withoutUndo(F&& fn)
    {
        UndoStack& u = UndoStack::get();
        bool was = u.enabled();
        u.setEnabled(false);
        try
        {
            fn(Graph::current());
        }
        catch (const std::exception&)
        {
        }
        u.setEnabled(was);
    }

    void commitText()
    {
        if (!isModified())
            return;
        setModified(false);
        Graph& g = Graph::current();
        if (!g.node(mPlug.node))
            return;
        std::optional<double> v = evalExpression(text(), scalarOf(g.value(mPlug)));
        if (!v)
        {
            log::warn("modifier stack: can't read '{}'", text().toStdString());
            refresh(g);
            return;
        }
        setAttr(mPlug, mInt ? json(int64_t(std::llround(*v))) : json(*v));
    }

    PlugRef mPlug;
    QString mDoc;
    bool mInt = false;
    bool mReadOnly = false;
    PlugState mState = PlugState::Free;
    bool mScrubbing = false;
    double mAccum = 0.0;
    scene::PlugValue mSaved;
    std::unique_ptr<ScrubGesture> mGesture;
    std::unique_ptr<ScrubGesture> mLabelGesture;
};

/** Starts a drag of the modifier when its grip is pulled. */
class GripFilter : public QObject
{
public:
    GripFilter(QWidget* card, std::string name, QObject* parent) : QObject(parent), mCard(card), mName(std::move(name)) {}

protected:
    bool eventFilter(QObject*, QEvent* e) override
    {
        auto* me = static_cast<QMouseEvent*>(e);
        if (e->type() == QEvent::MouseButtonPress && me->button() == Qt::LeftButton)
        {
            mPress = me->globalPosition().toPoint();
            return true;
        }
        if (e->type() == QEvent::MouseButtonRelease)
            mPress.reset();
        else if (e->type() == QEvent::MouseMove && mPress &&
                 (me->globalPosition().toPoint() - *mPress).manhattanLength() >= QApplication::startDragDistance())
        {
            mPress.reset();
            auto* drag = new QDrag(mCard);
            auto* data = new QMimeData;
            data->setData(kMime, QByteArray::fromStdString(mName));
            drag->setMimeData(data);
            QPixmap pm = mCard->grab();
            if (pm.height() > 120)
                pm = pm.copy(0, 0, pm.width(), 120);
            drag->setPixmap(pm);
            drag->setHotSpot(QPoint(12, 12));
            drag->exec(Qt::MoveAction);
            return true;
        }
        return false;
    }

private:
    QWidget* mCard;
    std::string mName;
    std::optional<QPoint> mPress;
};
} // namespace

/** The column of cards; takes modifier drops and draws where one would land. */
class ModifierCardList : public QWidget
{
public:
    explicit ModifierCardList(ModifierStackWidget* owner) : QWidget(owner), mOwner(owner) { setAcceptDrops(true); }

    /** Modifier cards in stack order, for working out drop positions. */
    std::vector<QWidget*> modCards;

protected:
    void dragEnterEvent(QDragEnterEvent* e) override
    {
        if (e->mimeData()->hasFormat(kMime))
            e->acceptProposedAction();
    }

    void dragMoveEvent(QDragMoveEvent* e) override
    {
        if (!e->mimeData()->hasFormat(kMime))
            return;
        e->acceptProposedAction();
        int index = indexAt(e->position().toPoint().y());
        if (index != mDrop)
        {
            mDrop = index;
            update();
        }
    }

    void dragLeaveEvent(QDragLeaveEvent*) override
    {
        mDrop = -1;
        update();
    }

    void dropEvent(QDropEvent* e) override
    {
        int to = indexAt(e->position().toPoint().y());
        mDrop = -1;
        update();
        if (!e->mimeData()->hasFormat(kMime))
            return;
        e->acceptProposedAction();
        std::string name = e->mimeData()->data(kMime).toStdString();
        // Defer so the drag finishes before the cards are rebuilt under it.
        QTimer::singleShot(0, mOwner, [owner = mOwner, name, to] { owner->dropModifier(name, to); });
    }

    void paintEvent(QPaintEvent*) override
    {
        if (mDrop < 0 || modCards.empty())
            return;
        int y = mDrop < int(modCards.size()) ? modCards[mDrop]->geometry().top() - 3 : modCards.back()->geometry().bottom() + 3;
        QPainter p(this);
        p.fillRect(QRect(4, y - 1, width() - 8, 2), gray(200));
    }

private:
    /** Insertion slot for a y: 0 above the first modifier card, size() below the last. */
    int indexAt(int y) const
    {
        for (int i = 0; i < int(modCards.size()); ++i)
            if (y < modCards[i]->geometry().center().y())
                return i;
        return int(modCards.size());
    }

    ModifierStackWidget* mOwner;
    int mDrop = -1;
};

void setModifierIcon(const std::string& kindOrType, const QString& tablerName)
{
    iconTable()[kindOf(kindOrType)] = tablerName;
}

void setModifierCategory(const std::string& kindOrType, const QString& category)
{
    const std::string kind = kindOf(kindOrType);
    auto& t = categoryTable();
    for (auto& [title, kinds] : t)
        std::erase(kinds, kind);
    auto it = std::find_if(t.begin(), t.end(), [&](const auto& c) { return c.first == category; });
    if (it == t.end())
        it = t.insert(t.end(), {category, {}});
    it->second.push_back(kind);
}

QString modifierCategory(const std::string& kindOrType)
{
    const std::string kind = kindOf(kindOrType);
    for (const auto& [title, kinds] : categoryTable())
        if (std::find(kinds.begin(), kinds.end(), kind) != kinds.end())
            return title;
    return "Other";
}

QString modifierIconName(const std::string& kindOrType)
{
    auto& t = iconTable();
    auto it = t.find(kindOf(kindOrType));
    if (it != t.end())
        return it->second;
    if (const scene::NodeType* type = scene::types::find(kindOf(kindOrType) + std::string(kSuffix)); type && !type->icon.empty())
        return QString::fromStdString(type->icon);
    if (kindOrType.rfind("gn_", 0) == 0)
        return "topology-star-3";
    if (kindOrType.rfind("poly", 0) == 0)
        return "cube";
    return "adjustments";
}

ModifierStackWidget::ModifierStackWidget(QWidget* parent) : QWidget(parent)
{
    auto* outer = new QVBoxLayout(this);
    outer->setContentsMargins(4, 4, 4, 4);
    outer->setSpacing(4);

    mHeader = new QWidget(this);
    auto* top = new QHBoxLayout(mHeader);
    top->setContentsMargins(0, 0, 0, 0);
    top->setSpacing(4);
    mAdd = new QToolButton(mHeader);
    mAdd->setText("Add Modifier");
    mAdd->setToolTip("Add a modifier to the top of the selected meshes' stacks. Hover a kind to see what it does.");
    mAdd->setIcon(icon("plus"));
    mAdd->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    mAdd->setPopupMode(QToolButton::InstantPopup);
    mAdd->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    controls::setRole(mAdd, "push");
    auto* addMenu = new QMenu(mAdd);
    fillAddModifierMenu(addMenu);
    mAdd->setMenu(addMenu);
    top->addWidget(mAdd, 1);
    mViewportAll = stackButton("device-desktop", "<b>Show All in Viewport</b><br>Turn every modifier in the stack on or off in the viewport.", mHeader, true);
    connect(mViewportAll, &QToolButton::clicked, this, [this] { setAllInViewport(!allInViewport()); });
    top->addWidget(mViewportAll);
    auto* graph = stackButton("node-editor", "<b>Show in Node Editor</b><br>The stack as nodes, with every connection.", mHeader);
    connect(graph, &QToolButton::clicked, this, [] { actions::run("nodeEditor.showHistory"); });
    top->addWidget(graph);
    mMore = stackButton("dots","<b>Stack Actions</b><br>Apply, bake or delete the whole stack, expand or collapse every card.", mHeader);
    mMore->setPopupMode(QToolButton::InstantPopup);
    auto* more = new QMenu(mMore);
    more->addAction(icon("check"), "Apply All", this, [this] {
        runOnStacks("applyAllModifiers");
    })->setToolTip("Bake every modifier of the selected meshes into their base meshes");
    more->addAction(icon("stack-pop"), "Bake Modifier Stack", this, [this] {
        runOnStacks("bakeModifierStack");
    })->setToolTip("Bake the generator and every modifier into each selected mesh");
    more->addAction(icon("trash"), "Delete All", this, [this] {
        runOnStacks("removeAllModifiers");
    })->setToolTip("Delete every modifier of the selected meshes, keeping each mesh as its source makes it");
    more->addSeparator();
    more->addAction(icon("clipboard-copy"), "Copy Stack", this, [this] {
        if (mMesh)
            copyModifiers({nameOf(mMesh)});
    })->setToolTip("Copy every modifier with its settings");
    QAction* paste = more->addAction(icon("clipboard"), "Paste Modifiers", this, [this] {
        json meshes = selectedStackMeshes();
        pasteModifiers(meshes.empty() && mMesh ? json::array({nameOf(mMesh)}) : meshes, false);
    });
    paste->setToolTip("Add the copied modifiers on top of each selected mesh's stack");
    QAction* replace = more->addAction("Paste, Replacing Stack", this, [this] {
        json meshes = selectedStackMeshes();
        pasteModifiers(meshes.empty() && mMesh ? json::array({nameOf(mMesh)}) : meshes, true);
    });
    replace->setToolTip("Delete each selected mesh's modifiers, then paste the copied ones");
    connect(more, &QMenu::aboutToShow, more, [paste, replace] {
        const bool any = !clipboardModifiers().is_null();
        paste->setEnabled(any);
        replace->setEnabled(any);
    });
    more->addSeparator();
    more->addAction(icon("chevron-down"), "Expand All", this, [this] { setCollapsed(scene::kNoNode, false, true); });
    more->addAction(icon("chevron-right"), "Collapse All", this, [this] { setCollapsed(scene::kNoNode, true, true); });
    more->setToolTipsVisible(true);
    mMore->setMenu(more);
    top->addWidget(mMore);
    outer->addWidget(mHeader);

    mTitle = new QLabel(this);
    QFont tf = mTitle->font();
    tf.setWeight(QFont::DemiBold);
    mTitle->setFont(tf);
    outer->addWidget(mTitle);

    mScroll = new QScrollArea(this);
    mScroll->setWidgetResizable(true);
    mScroll->setFrameShape(QFrame::NoFrame);
    mList = new ModifierCardList(this);
    mListLayout = new QVBoxLayout(mList);
    mListLayout->setContentsMargins(0, 0, 0, 0);
    mListLayout->setSpacing(0);
    mScroll->setWidget(mList);
    outer->addWidget(mScroll, 1);

    mFooter = new QLabel(this);
    mFooter->setWordWrap(true);
    QPalette fp = mFooter->palette();
    fp.setColor(QPalette::WindowText, gray(150));
    mFooter->setPalette(fp);
    outer->addWidget(mFooter);

    mRefresh = new QTimer(this);
    mRefresh->setSingleShot(true);
    mRefresh->setInterval(0);
    connect(mRefresh, &QTimer::timeout, this, &ModifierStackWidget::refresh);
    mListener = Graph::current().addListener([this](scene::Change, NodeId) { scheduleRefresh(); });
    // Clicking a card focuses the panel, so Delete then goes to the card rather than the viewport.
    setFocusPolicy(Qt::ClickFocus);
    deletion::claim(this, [this] { removeCardModifier(); });
    refresh();
}

void ModifierStackWidget::removeCardModifier()
{
    for (QWidget* from : {QApplication::focusWidget(), QApplication::widgetAt(QCursor::pos())})
        for (QWidget* w = from; w && w != this; w = w->parentWidget())
            for (auto& [id, card] : mCards)
                if (card.first == w)
                {
                    if (scene::Node* n = Graph::current().node(id); n && scene::modifiers::isModifier(*n))
                        runUi("removeModifier", {{"args", {nameOf(id)}}});
                    return;
                }
}

ModifierStackWidget::~ModifierStackWidget()
{
    Graph::current().removeListener(mListener);
}

void ModifierStackWidget::setMesh(NodeId mesh)
{
    mPinned = mesh;
    refresh();
}

void ModifierStackWidget::setHeaderVisible(bool on)
{
    mHeader->setVisible(on);
}

void ModifierStackWidget::showEvent(QShowEvent* e)
{
    QWidget::showEvent(e);
    scheduleRefresh();
}

void ModifierStackWidget::scheduleRefresh()
{
    if (!mRefresh->isActive())
        mRefresh->start();
}

NodeId ModifierStackWidget::resolveMesh() const
{
    Graph& g = Graph::current();
    if (mPinned)
        return g.node(mPinned) ? mPinned : scene::kNoNode;
    const auto& sel = g.selection();
    for (auto it = sel.rbegin(); it != sel.rend(); ++it)
    {
        scene::Node* n = g.node(*it);
        if (!n)
            continue;
        // An instance's stack is its root's, which every member shares.
        if (n->type().isA("mesh"))
            return scene::instancing::root(g, n->id());
        if (scene::modifiers::isModifier(*n) || dynamic_cast<scene::GeneratorNode*>(n) || dynamic_cast<scene::MeshSourceNode*>(n))
            if (NodeId m = scene::modifiers::meshOf(g, n->id()))
                return m;
    }
    return scene::kNoNode;
}

std::vector<uint64_t> ModifierStackWidget::signature(NodeId mesh) const
{
    Graph& g = Graph::current();
    std::vector<uint64_t> sig{mesh};
    if (!mesh)
        return sig;
    NodeId src = scene::modifiers::stackSource(g, mesh);
    auto add = [&](NodeId id) {
        sig.push_back(id);
        // A geometry-node modifier's type changes when its group's interface does.
        if (scene::Node* n = g.node(id))
            sig.push_back(uint64_t(reinterpret_cast<uintptr_t>(&n->type())));
    };
    add(src);
    for (NodeId id : scene::modifiers::stack(g, mesh))
        add(id);
    return sig;
}

void ModifierStackWidget::refresh()
{
    LILA_ZONE();

    // Hidden (closed, or a tab behind another): showEvent catches up.
    if (!isVisible())
        return;
    NodeId mesh = resolveMesh();
    std::vector<uint64_t> sig = signature(mesh);
    if (mBuilt && mesh == mMesh && sig == mSignature)
    {
        updateValues();
        return;
    }
    bool changedMesh = mesh != mMesh;
    mMesh = mesh;
    mSignature = std::move(sig);
    rebuild();
    if (changedMesh)
        Q_EMIT meshChanged(mMesh);
}

void ModifierStackWidget::rebuild()
{
    LILA_ZONE();

    int scroll = mScroll->verticalScrollBar()->value();
    mBuilt = true;
    mUpdaters.clear();
    mCards.clear();
    mList->modCards.clear();
    while (QLayoutItem* item = mListLayout->takeAt(0))
    {
        if (QWidget* w = item->widget())
        {
            w->hide();
            w->deleteLater();
        }
        delete item;
    }

    Graph& g = Graph::current();
    g.evaluate();
    mAdd->setEnabled(mMesh != scene::kNoNode);
    mMore->setEnabled(mMesh != scene::kNoNode);
    mUpdaters.push_back([this] {
        bool any = mMesh && !scene::modifiers::stack(Graph::current(), mMesh).empty();
        bool on = any && allInViewport();
        mViewportAll->setEnabled(any);
        mViewportAll->setChecked(on);
        mViewportAll->setIcon(icon(on || !any ? "device-desktop" : "device-desktop-off"));
    });
    if (!mMesh)
    {
        mTitle->hide();
        mFooter->clear();
        QLabel* empty = emptyStateLabel("No mesh selected. Select a mesh to see its modifiers.", this);
        empty->setAlignment(Qt::AlignLeft | Qt::AlignTop);
        empty->setContentsMargins(8, 8, 8, 8);
        mListLayout->addWidget(empty);
        mListLayout->addStretch(1);
        return;
    }
    mTitle->show();
    mTitle->setText(QString::fromStdString(nameOf(mMesh)));
    mUpdaters.push_back([this] { mTitle->setText(QString::fromStdString(nameOf(mMesh))); });

    mListLayout->addWidget(buildSourceCard(scene::modifiers::stackSource(g, mMesh)));
    std::vector<NodeId> mods = scene::modifiers::stack(g, mMesh);
    for (int i = 0; i < int(mods.size()); ++i)
    {
        QWidget* card = buildModifierCard(mods[i], i, int(mods.size()));
        mList->modCards.push_back(card);
        mListLayout->addWidget(card);
    }
    if (mods.empty())
    {
        QLabel* hint = emptyStateLabel("No modifiers. Click Add Modifier to add one.", mList);
        hint->setAlignment(Qt::AlignLeft | Qt::AlignTop);
        hint->setContentsMargins(8, 8, 8, 8);
        mListLayout->addWidget(hint);
    }
    mListLayout->addStretch(1);

    mUpdaters.push_back([this] {
        Graph& gr = Graph::current();
        scene::Node* m = gr.node(mMesh);
        if (!m)
            return;
        Counts base = countsOf(scene::modifiers::cage(gr, mMesh));
        Counts result = countsOf(m->as<scene::MeshPtr>(scene::MeshNode::kOutMesh));
        mFooter->setText(QString("Base %1 verts, %2 faces    Result %3 verts, %4 faces")
                             .arg(base.points).arg(base.faces).arg(result.points).arg(result.faces));
    });
    updateValues();
    QTimer::singleShot(0, this, [this, scroll] { mScroll->verticalScrollBar()->setValue(scroll); });
}

bool ModifierStackWidget::allInViewport() const
{
    Graph& g = Graph::current();
    for (NodeId id : scene::modifiers::stack(g, mMesh))
        if (auto* m = dynamic_cast<scene::ModifierNode*>(g.node(id)); m && !m->as<bool>(m->enabledAttr))
            return false;
    return true;
}

void ModifierStackWidget::runOnStacks(const char* command)
{
    json meshes = mPinned ? json::array() : selectedStackOwners();
    if (meshes.empty() && mMesh)
        meshes.push_back(nameOf(mMesh));
    if (!meshes.empty())
        runUi(command, {{"args", meshes}});
}

void ModifierStackWidget::setAllInViewport(bool on)
{
    Graph& g = Graph::current();
    UndoChunk chunk(on ? "Show Modifiers in Viewport" : "Hide Modifiers in Viewport");
    for (NodeId id : scene::modifiers::stack(g, mMesh))
        if (auto* m = dynamic_cast<scene::ModifierNode*>(g.node(id)); m && m->as<bool>(m->enabledAttr) != on)
            runUi("setAttr", {{"args", {g.plugName({id, m->enabledAttr, -1}), on}}});
}

void ModifierStackWidget::updateValues()
{
    LILA_ZONE();

    Graph::current().evaluate();
    for (auto& fn : mUpdaters)
        fn();
}

void ModifierStackWidget::setCollapsed(NodeId id, bool collapsed, bool all)
{
    for (auto& [cid, card] : mCards)
    {
        if (!all && cid != id)
            continue;
        if (collapsed)
            mCollapsed.insert(cid);
        else
            mCollapsed.erase(cid);
        card.second->setVisible(!collapsed);
        if (auto* chevron = card.first->findChild<QToolButton*>("chevron"))
            chevron->setIcon(icon(collapsed ? "chevron-right" : "chevron-down"));
    }
}

QWidget* ModifierStackWidget::buildHeaderFor(QWidget* card, QWidget* body, NodeId id, bool isModifier, int index, int count)
{
    Graph& g = Graph::current();
    scene::Node* n = g.node(id);
    auto* header = new QWidget(card);
    auto* h = new QHBoxLayout(header);
    h->setContentsMargins(2, 2, 2, 2);
    h->setSpacing(2);

    auto* chevron = stackButton(mCollapsed.contains(id) ? "chevron-right" : "chevron-down",
                                "<b>Show Settings</b><br>Show or hide this card's settings. Ctrl+click for every card.", header);
    chevron->setObjectName("chevron");
    connect(chevron, &QToolButton::clicked, this, [this, id] {
        bool collapse = !mCollapsed.contains(id);
        setCollapsed(id, collapse, QApplication::keyboardModifiers() & Qt::ControlModifier);
    });
    h->addWidget(chevron);

    if (isModifier)
    {
        auto* grip = new QLabel(header);
        grip->setPixmap(icon("grip-vertical").pixmap(14, 14));
        grip->setCursor(Qt::OpenHandCursor);
        grip->setToolTip("Drag to reorder");
        grip->installEventFilter(new GripFilter(card, n->path(), grip));
        h->addWidget(grip);
    }

    auto* typeIcon = new QLabel(header);
    typeIcon->setPixmap(icon(modifierIconName(n->type().name)).pixmap(16, 16));
    QString typeDoc = QString::fromStdString(n->type().doc);
    QString kindName = spacedName(kindOf(n->type().name));
    typeIcon->setToolTip(kindName + "  (" + QString::fromStdString(n->type().name) + ")" + (typeDoc.isEmpty() ? "" : "\n" + typeDoc));
    h->addWidget(typeIcon);

    auto* name = new QLineEdit(QString::fromStdString(n->name()), header);
    name->setFrame(false);
    name->setAcceptDrops(false);
    name->setToolTip(kindName + (typeDoc.isEmpty() ? "" : "\n" + typeDoc) + "\nClick to rename.");
    QPalette np = name->palette();
    np.setColor(QPalette::Base, QColor(0, 0, 0, 0));
    name->setPalette(np);
    QFont nf = name->font();
    nf.setWeight(QFont::DemiBold);
    name->setFont(nf);
    connect(name, &QLineEdit::editingFinished, this, [name, id] {
        std::string now = nameOf(id);
        std::string wanted = name->text().trimmed().toStdString();
        if (!wanted.empty() && wanted != now)
            runUi("rename", {{"args", {now, wanted}}});
        name->setText(QString::fromStdString(nameOf(id)));
    });
    h->addWidget(name, 1);
    mUpdaters.push_back([name, id] {
        if (!name->hasFocus())
            name->setText(QString::fromStdString(nameOf(id)));
    });

    if (!isModifier)
        return header;

    auto* mn = static_cast<scene::ModifierNode*>(n);
    auto* error = new QLabel(header);
    error->setPixmap(icon("alert-triangle").pixmap(16, 16));
    error->hide();
    h->addWidget(error);

    h->addSpacing(4);
    auto* viewport = stackButton("device-desktop", "<b>Show in Viewport</b><br>Evaluate this modifier in the viewport.", header, true);
    PlugRef enabledPlug{id, mn->enabledAttr, -1};
    connect(viewport, &QToolButton::clicked, this, [enabledPlug](bool on) { setAttr(enabledPlug, on); });
    h->addWidget(viewport);

    int exportAttr = n->type().attrIndex("exportEnabled");
    QToolButton* exporter = nullptr;
    if (exportAttr >= 0)
    {
        exporter = stackButton("file-export", "<b>Apply on Export</b><br>Bake this modifier into exported meshes.", header, true);
        connect(exporter, &QToolButton::clicked, this, [id, exportAttr](bool on) { setAttr({id, exportAttr, -1}, on); });
        h->addWidget(exporter);
    }

    h->addSpacing(8);
    auto* apply = stackButton("check", "<b>Apply</b><br>Bake this modifier, and those before it, into the base mesh.", header);
    connect(apply, &QToolButton::clicked, this, [id] { runUi("applyModifier", {{"args", {nameOf(id)}}}); });
    h->addWidget(apply);

    auto* menuButton = stackButton("dots", "<b>More</b><br>Duplicate, reorder, select or delete this modifier.", header);
    menuButton->setPopupMode(QToolButton::InstantPopup);
    auto* menu = new QMenu(menuButton);
    menu->addAction(icon("check"), "Apply", this, [id] { runUi("applyModifier", {{"args", {nameOf(id)}}}); });
    menu->addAction(icon("copy"), "Duplicate", this, [id] { runUi("duplicateModifier", {{"args", {nameOf(id)}}}); });
    menu->addAction(icon("clipboard-copy"), "Copy", this, [id] { copyModifiers({nameOf(id)}); });
    menu->addSeparator();
    QAction* up = menu->addAction(icon("arrow-up"), "Move Up", this, [id] { runUi("moveModifier", {{"args", {nameOf(id)}}, {"by", -1}}); });
    QAction* down = menu->addAction(icon("arrow-down"), "Move Down", this, [id] { runUi("moveModifier", {{"args", {nameOf(id)}}, {"by", 1}}); });
    QAction* first = menu->addAction("Move to First", this, [id, index] { runUi("moveModifier", {{"args", {nameOf(id)}}, {"by", -index}}); });
    QAction* last = menu->addAction("Move to Last", this, [id, index, count] { runUi("moveModifier", {{"args", {nameOf(id)}}, {"by", count - 1 - index}}); });
    up->setEnabled(index > 0);
    first->setEnabled(index > 0);
    down->setEnabled(index < count - 1);
    last->setEnabled(index < count - 1);
    menu->addSeparator();
    menu->addAction(icon("focus-2"), "Select Node", this, [id] { runUi("select", {{"args", {nameOf(id)}}}); });
    menu->addAction(icon("trash"), "Delete", this, [id] { runUi("removeModifier", {{"args", {nameOf(id)}}}); });
    menuButton->setMenu(menu);
    h->addWidget(menuButton);

    auto* errorText = body->findChild<QLabel*>("errorText");
    mUpdaters.push_back([id, viewport, exporter, exportAttr, error, errorText, name] {
        scene::Node* node = Graph::current().node(id);
        auto* m = dynamic_cast<scene::ModifierNode*>(node);
        if (!m)
            return;
        bool on = m->as<bool>(m->enabledAttr);
        viewport->setChecked(on);
        viewport->setIcon(icon(on ? "device-desktop" : "device-desktop-off"));
        if (exporter)
        {
            bool ex = m->as<bool>(exportAttr);
            exporter->setChecked(ex);
        }
        QPalette p = name->palette();
        p.setColor(QPalette::Text, on ? gray(220) : gray(120));
        name->setPalette(p);
        QString msg = QString::fromStdString(m->error());
        error->setVisible(!msg.isEmpty());
        error->setToolTip(msg);
        if (errorText)
        {
            errorText->setVisible(!msg.isEmpty());
            errorText->setText("Failed, passing its input through: " + msg);
        }
    });
    return header;
}

QWidget* ModifierStackWidget::buildMeshInputRow(const PlugRef& ref, QWidget* parent)
{
    // Only the transfer modifier's source is picked here; other mesh inputs are wired by their own tools.
    if (Graph::current().node(ref.node)->type().name != "transferAttributesModifier")
        return nullptr;
    auto* row = new QWidget(parent);
    auto* h = new QHBoxLayout(row);
    h->setContentsMargins(0, 0, 0, 0);
    h->setSpacing(3);
    auto* name = new QLabel(row);
    h->addWidget(name, 1);
    auto* pick = stackButton("arrow-big-left-lines", "<b>Use Selected</b><br>Make the selected mesh the transfer source.", row);
    h->addWidget(pick);
    NodeId mod = ref.node;
    connect(pick, &QToolButton::clicked, this, [mod] {
        Graph& g = Graph::current();
        NodeId target = scene::modifiers::meshOf(g, mod);
        for (auto it = g.selection().rbegin(); it != g.selection().rend(); ++it)
            if (scene::Node* n = g.node(*it); n && n->type().isA("mesh") && n->id() != target)
            {
                runUi("transferSource", {{"args", {nameOf(mod), n->path()}}});
                return;
            }
        log::error("Transfer source: select the source mesh (not the one being modified), then click again");
    });
    mUpdaters.push_back([name, ref] {
        Graph& g = Graph::current();
        auto src = g.source(ref);
        scene::Node* n = src ? g.node(src->node) : nullptr;
        name->setText(n ? QString::fromStdString(n->name()) : QString("None"));
        name->setToolTip(n ? QString::fromStdString(n->fullPath()) : QString());
    });
    return row;
}

QWidget* ModifierStackWidget::buildArrayCenterRow(NodeId mod, QWidget* parent)
{
    auto* row = new QWidget(parent);
    auto* h = new QHBoxLayout(row);
    h->setContentsMargins(0, 0, 0, 0);
    h->setSpacing(3);
    auto* name = new QLabel(row);
    h->addWidget(name, 1);
    auto* pick = stackButton("arrow-big-left-lines", "<b>Use Selected</b><br>Turn the copies about the selected object's transform.", row);
    auto* pivot = stackButton("focus-centered", "<b>Use Pivot</b><br>Turn the copies about this mesh's pivot.", row);
    auto* clear = stackButton("unlink", "<b>Clear</b><br>Turn the copies about the object's origin.", row);
    h->addWidget(pick);
    h->addWidget(pivot);
    h->addWidget(clear);
    connect(pick, &QToolButton::clicked, this, [mod] {
        Graph& g = Graph::current();
        NodeId target = scene::modifiers::meshOf(g, mod);
        for (auto it = g.selection().rbegin(); it != g.selection().rend(); ++it)
            if (scene::Node* n = g.node(*it); n && n->type().isA("transform") && n->id() != target)
            {
                runUi("arrayCenter", {{"args", {nameOf(mod), n->path()}}});
                return;
            }
        log::error("Array centre: select the object to centre on (not the arrayed mesh), then click again");
    });
    connect(pivot, &QToolButton::clicked, this, [mod] { runUi("arrayCenter", {{"args", {nameOf(mod)}}, {"pivot", true}}); });
    connect(clear, &QToolButton::clicked, this, [mod] { runUi("arrayCenter", {{"args", {nameOf(mod)}}}); });
    mUpdaters.push_back([name, mod] {
        Graph& g = Graph::current();
        scene::Node* m = g.node(mod);
        if (!m)
            return;
        auto src = g.source({mod, m->type().attrIndex("centerMatrix"), -1});
        scene::Node* n = src ? g.node(src->node) : nullptr;
        name->setText(n ? QString::fromStdString(n->name()) : QString("None"));
        name->setToolTip(n ? QString::fromStdString(n->fullPath()) : QString());
    });
    return row;
}

QWidget* ModifierStackWidget::buildParams(NodeId id, bool isModifier)
{
    Graph& g = Graph::current();
    scene::Node* n = g.node(id);
    auto* box = new QWidget;
    auto* form = new QFormLayout(box);
    form->setLabelAlignment(Qt::AlignRight);
    form->setContentsMargins(8, 2, 6, 4);
    form->setSpacing(3);
    form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    int rows = 0;
    const auto& attrs = n->type().attrs;
    // Attrs keep their order; a category gets its heading the first time one of its attrs shows.
    std::vector<int> order;
    std::vector<std::string> categories{""};
    for (int i = 0; i < int(attrs.size()); ++i)
        if (std::find(categories.begin(), categories.end(), attrs[i].category) == categories.end())
            categories.push_back(attrs[i].category);
    for (const std::string& c : categories)
        for (int i = 0; i < int(attrs.size()); ++i)
            if (attrs[i].category == c)
                order.push_back(i);
    std::string heading;
    for (int i : order)
    {
        const scene::AttrDef& def = attrs[i];
        if ((def.flags & (scene::AttrHidden | scene::AttrArray)) || !(def.flags & scene::AttrInput))
            continue;
        if (!attributeEditor::showsAttr(*n, def.name))
            continue;
        if (def.category != heading)
        {
            heading = def.category;
            auto* h = new QLabel(QString::fromStdString(heading), box);
            QFont hf = h->font();
            hf.setWeight(QFont::DemiBold);
            h->setFont(hf);
            h->setContentsMargins(0, 6, 0, 0);
            form->addRow(h);
        }
        if (def.type == PlugType::Mesh)
        {
            if (QWidget* row = buildMeshInputRow({id, i, -1}, box))
            {
                auto* label = new QLabel(spacedName(def.name == "sourceMesh" ? "source" : def.name));
                label->setToolTip(QString::fromStdString(def.doc));
                form->addRow(label, row);
                ++rows;
            }
            continue;
        }
        if (def.type == PlugType::Data || def.type == PlugType::Matrix)
            continue;
        if (isModifier && (def.name == "enabled" || def.name == "exportEnabled"))
            continue;
        QString doc = QString::fromStdString(def.doc);
        auto* label = new QLabel(def.niceName.empty() ? spacedName(def.name) : QString::fromStdString(def.niceName));
        label->setToolTip(QString::fromStdString(def.name + (def.doc.empty() ? "" : "\n" + def.doc)));
        QWidget* field = nullptr;
        PlugRef ref{id, i, -1};
        switch (def.type)
        {
        case PlugType::Float:
        case PlugType::Int:
        {
            auto* e = new ScrubEdit(ref, def.type == PlugType::Int, box);
            e->setDoc(doc);
            e->attachLabel(label);
            mUpdaters.push_back([e] { e->refresh(Graph::current()); });
            field = e;
            break;
        }
        case PlugType::Vec3:
        {
            field = new QWidget(box);
            auto* h = new QHBoxLayout(field);
            h->setContentsMargins(0, 0, 0, 0);
            h->setSpacing(3);
            for (int c = 0; c < 3; ++c)
            {
                auto* e = new ScrubEdit({id, i, c}, false, field);
                e->setDoc(QString::fromStdString(def.childNames[c]) + (doc.isEmpty() ? "" : ": " + doc));
                h->addWidget(e);
                mUpdaters.push_back([e] { e->refresh(Graph::current()); });
            }
            resetOnMiddleClick(label, ref, field);
            break;
        }
        case PlugType::Bool:
        {
            auto* cb = new QCheckBox(box);
            connect(cb, &QCheckBox::clicked, this, [ref](bool on) { setAttr(ref, on); });
            cb->setContextMenuPolicy(Qt::CustomContextMenu);
            connect(cb, &QWidget::customContextMenuRequested, cb, [cb, ref](const QPoint& at) {
                QMenu menu;
                addResetAction(&menu, ref, cb);
                addKeyActions(&menu, ref);
                if (!menu.isEmpty())
                    menu.exec(cb->mapToGlobal(at));
            });
            mUpdaters.push_back([cb, ref] {
                Graph& gr = Graph::current();
                QSignalBlocker block(cb);
                cb->setChecked(std::get<bool>(gr.value(ref)));
                cb->setEnabled(stateOf(gr, ref) != PlugState::Driven);
            });
            field = cb;
            resetOnMiddleClick(label, ref, field);
            break;
        }
        case PlugType::Enum:
        {
            auto* combo = new QComboBox(box);
            for (const std::string& e : def.enumNames)
                combo->addItem(spacedName(e));
            connect(combo, &QComboBox::activated, this, [ref](int k) { setAttr(ref, int64_t(k)); });
            mUpdaters.push_back([combo, ref] {
                Graph& gr = Graph::current();
                QSignalBlocker block(combo);
                combo->setCurrentIndex(int(std::get<int64_t>(gr.value(ref))));
                combo->setEnabled(stateOf(gr, ref) != PlugState::Driven);
                choiceTips::refresh(combo);
            });
            field = combo;
            resetOnMiddleClick(label, ref, field);
            break;
        }
        case PlugType::String:
        {
            auto* e = new QLineEdit(box);
            e->setAcceptDrops(false);
            connect(e, &QLineEdit::editingFinished, this, [e, ref] {
                if (!e->isModified())
                    return;
                e->setModified(false);
                setAttr(ref, e->text().toStdString());
            });
            mUpdaters.push_back([e, ref] {
                if (!e->hasFocus())
                    e->setText(QString::fromStdString(std::get<std::string>(Graph::current().value(ref))));
            });
            field = e;
            resetOnMiddleClick(label, ref, field);
            break;
        }
        default: break;
        }
        if (!field)
        {
            delete label;
            continue;
        }
        if (!doc.isEmpty() && field->toolTip().isEmpty())
            field->setToolTip(doc);
        if (def.type == PlugType::Enum)
            if (auto* combo = qobject_cast<QComboBox*>(field))
                choiceTips::apply(combo, choiceTips::forAttr(def));
        form->addRow(label, field);
        ++rows;
        if (n->type().name == "arrayModifier" && def.name == "center")
        {
            auto* objectLabel = new QLabel("Center Object");
            objectLabel->setToolTip("The object whose transform the copies turn about when center is object.");
            form->addRow(objectLabel, buildArrayCenterRow(id, box));
            ++rows;
        }
    }
    if (!rows)
    {
        delete box;
        return nullptr;
    }
    return box;
}

QWidget* ModifierStackWidget::buildSourceCard(NodeId source)
{
    Graph& g = Graph::current();
    auto* card = new QFrame(mList);
    card->setObjectName("modCard");
    card->setAttribute(Qt::WA_StyledBackground);
    controls::setRole(card, "section");
    auto* v = new QVBoxLayout(card);
    v->setContentsMargins(0, 0, 0, 0);
    v->setSpacing(0);
    auto* body = new QWidget(card);
    auto* bv = new QVBoxLayout(body);
    bv->setContentsMargins(0, 0, 0, 0);
    bv->setSpacing(2);

    scene::Node* src = g.node(source);
    bool generator = src && dynamic_cast<scene::GeneratorNode*>(src);
    if (generator)
    {
        v->addWidget(buildHeaderFor(card, body, source, false, 0, 0));
        if (QWidget* params = buildParams(source, false))
            bv->addWidget(params);
    }
    else
    {
        // The base mesh: a meshSource under the stack, or the mesh's own stored inMesh.
        auto* header = new QWidget(card);
        auto* h = new QHBoxLayout(header);
        h->setContentsMargins(8, 4, 4, 4);
        h->setSpacing(6);
        auto* ic = new QLabel(header);
        ic->setPixmap(icon("box").pixmap(16, 16));
        h->addWidget(ic);
        auto* title = new QLabel(src ? "Base Mesh" : "Base Mesh (stored on the mesh)", header);
        QFont f = title->font();
        f.setWeight(QFont::DemiBold);
        title->setFont(f);
        title->setToolTip("Direct component edits land here, under every modifier.");
        h->addWidget(title, 1);
        v->addWidget(header);
    }
    v->addWidget(body);
    body->setVisible(!mCollapsed.contains(source));
    mCards[source] = {card, body};
    return card;
}

QWidget* ModifierStackWidget::buildModifierCard(NodeId mod, int index, int count)
{
    auto* card = new QFrame(mList);
    card->setObjectName("modCard");
    card->setAttribute(Qt::WA_StyledBackground);
    controls::setRole(card, "section");
    auto* v = new QVBoxLayout(card);
    v->setContentsMargins(0, 0, 0, 0);
    v->setSpacing(0);

    auto* body = new QWidget(card);
    auto* bv = new QVBoxLayout(body);
    bv->setContentsMargins(0, 0, 0, 4);
    bv->setSpacing(2);
    auto* errorText = new QLabel(body);
    errorText->setObjectName("errorText");
    errorText->setWordWrap(true);
    errorText->setContentsMargins(10, 2, 8, 2);
    QFont ef = errorText->font();
    ef.setWeight(QFont::DemiBold);
    errorText->setFont(ef);
    errorText->hide();
    bv->addWidget(errorText);
    if (QWidget* params = buildParams(mod, true))
        bv->addWidget(params);
    for (auto& [title, w] : attributeEditor::buildSections(mod))
    {
        auto* caption = new QLabel(QString::fromStdString(title), body);
        caption->setContentsMargins(10, 4, 4, 0);
        QPalette cp = caption->palette();
        cp.setColor(QPalette::WindowText, gray(150));
        caption->setPalette(cp);
        bv->addWidget(caption);
        w->setParent(body);
        w->setContentsMargins(6, 0, 6, 0);
        bv->addWidget(w);
    }

    v->addWidget(buildHeaderFor(card, body, mod, true, index, count));
    v->addWidget(body);
    body->setVisible(!mCollapsed.contains(mod));
    mCards[mod] = {card, body};
    return card;
}

void ModifierStackWidget::dropModifier(const std::string& name, int to)
{
    Graph& g = Graph::current();
    scene::Node* n = findNode(name);
    if (!n || !mMesh)
        return;
    std::vector<NodeId> mods = scene::modifiers::stack(g, mMesh);
    auto it = std::find(mods.begin(), mods.end(), n->id());
    if (it == mods.end())
        return;
    int from = int(it - mods.begin());
    if (to > from)
        --to;
    if (to != from)
        runUi("moveModifier", {{"args", {name}}, {"by", to - from}});
}

void fillAddModifierMenu(QMenu* menu, bool stackRow)
{
    constexpr const char* kRow = "lilaModifierRow";
    menu->setToolTipsVisible(true);
    menu->setProperty(menuColumns::kMaxRowsProperty, 16);
    QObject::connect(menu, &QMenu::aboutToShow, menu, [menu, stackRow] {
        for (QAction* a : menu->actions())
            if (a->property(kRow).toBool())
                delete a;
        QAction* anchor = menu->actions().value(0);
        auto add = [&](QAction* a) {
            a->setProperty(kRow, true);
            menu->insertAction(anchor, a);
            return a;
        };
        const std::vector<std::string> all = scene::modifiers::kinds();
        std::vector<std::pair<QString, std::vector<std::string>>> sections;
        for (const auto& [title, kinds] : categoryTable())
            sections.push_back({title, {}});
        sections.push_back({"Other", {}});
        for (const std::string& kind : all)
        {
            const QString title = modifierCategory(kind);
            auto it = std::find_if(sections.begin(), sections.end(), [&](const auto& c) { return c.first == title; });
            it->second.push_back(kind);
        }
        bool any = false;
        for (const auto& [title, kinds] : sections)
        for (const std::string& kind : kinds)
        {
            if (&kind == &kinds.front())
                add(new QAction(title, menu))->setSeparator(true);
            QAction* a = add(new QAction(icon(modifierIconName(kind)), spacedName(kind), menu));
            any = true;
            std::string id = "modifier." + kind;
            a->setData(QString::fromStdString(id));
            std::string doc = scene::modifiers::kindDoc(kind);
            std::string tip = actions::find(id) ? actions::tooltip(id) : spacedName(kind).toStdString() + (doc.empty() ? "" : "\n" + doc);
            if (const scene::NodeType* t = scene::types::find(kind + std::string(kSuffix)); t && !t->owner.empty())
                tip += "\nFrom " + t->owner;
            a->setToolTip(QString::fromStdString(tip));
            a->setStatusTip(QString::fromStdString(doc));
            QObject::connect(a, &QAction::triggered, menu, [kind] {
                const json meshes = selectedStackMeshes();
                if (meshes.empty())
                {
                    log::error("Add Modifier: select a mesh");
                    return;
                }
                UndoChunk chunk("Add " + kind + " Modifier");
                for (const json& m : meshes)
                    runUi("addModifier", {{"args", {m}}, {"kind", kind}});
                showModifierStack();
            });
        }
        if (!any)
            add(new QAction("No modifier kinds registered", menu))->setEnabled(false);
        else if (!stackRow && anchor && !anchor->isSeparator())
            add(new QAction(menu))->setSeparator(true);
        if (stackRow)
        {
            QAction* sep = add(new QAction(menu));
            sep->setSeparator(true);
            QAction* stack = add(new QAction(icon("stack-2"), "Modifier Stack...", menu));
            QObject::connect(stack, &QAction::triggered, menu, [] { showModifierStack(); });
        }
    });
}

void showModifierStack()
{
    for (QWidget* w : QApplication::topLevelWidgets())
        if (auto* d = w->findChild<QDockWidget*>(kModifierStackDock))
        {
            d->show();
            d->raise();
            flashLocate(d);
            return;
        }
}

void registerModifierStackActions()
{
    actions::add({.id = "window.modifierStack", .label = "Modifier Stack", .category = "Windows", .run = [] {
                      for (QWidget* w : QApplication::topLevelWidgets())
                          if (auto* d = w->findChild<QDockWidget*>(kModifierStackDock))
                          {
                              toggleDock(d);
                              return;
                          }
                  },
                  .doc = "The selected mesh's modifiers as cards: add, reorder, toggle, apply and edit them.",
                  .python = "lila.ui.run_action(\"window.modifierStack\")"});
    auto onMeshes = [](const char* command) {
        return [command] {
            json meshes = selectedStackOwners();
            if (meshes.empty())
                log::error("select a mesh");
            else
                runUi(command, {{"args", meshes}});
        };
    };
    actions::add({.id = "modifier.applyAll", .label = "Apply All Modifiers", .category = "Modifiers", .run = onMeshes("applyAllModifiers"),
                  .doc = "Bake every modifier of the selected meshes into their base mesh.", .python = "applyAllModifiers()"});
    actions::add({.id = "modifier.deleteAll", .label = "Delete All Modifiers", .category = "Modifiers", .run = onMeshes("removeAllModifiers"),
                  .doc = "Delete every modifier of the selected meshes, keeping their source.", .python = "removeAllModifiers()",
                  .keywords = {"remove", "clear", "strip", "modifier", "stack"}});
    actions::add({.id = "modifier.copyStack", .label = "Copy Modifier Stack", .category = "Modifiers",
                  .run = [] {
                      json meshes = selectedStackMeshes();
                      if (meshes.empty())
                          log::error("select a mesh");
                      else
                          copyModifiers({meshes.back()});
                  },
                  .doc = "Copy the selected mesh's modifiers with their settings, to paste onto other meshes.", .python = "copyModifiers()",
                  .keywords = {"copy", "modifier", "stack", "clipboard", "transfer"}});
    actions::add({.id = "modifier.paste", .label = "Paste Modifiers", .category = "Modifiers",
                  .run = [] {
                      json meshes = selectedStackMeshes();
                      if (meshes.empty())
                          log::error("select a mesh");
                      else
                          pasteModifiers(meshes, false);
                  },
                  .doc = "Add the copied modifiers on top of each selected mesh's stack.", .python = "pasteModifiers()",
                  .keywords = {"paste", "modifier", "stack", "clipboard", "transfer"}});
    actions::add({.id = "modifier.showExportMesh", .label = "Show Export Mesh", .category = "Modifiers", .run = onMeshes("showExportMesh"),
                  .doc = "Shows the selected meshes as they export: each modifier's viewport switch takes its export switch, so baked maps "
                         "preview on the mesh they were baked for.",
                  .python = "showExportMesh()",
                  .keywords = {"export", "preview", "final", "render", "bake", "subdivision", "viewport", "cage"}});
}
} // namespace lila::ui
