#include "ui/Outliner.h"

#include "ops/Command.h"
#include "core/Events.h"
#include "core/Log.h"
#include "core/PrefStore.h"
#include "core/Profile.h"
#include "io/ReferenceStates.h"
#include "io/References.h"
#include "io/UndoRecord.h"
#include "scene/Diagnostics.h"
#include "scene/DisplayLayers.h"
#include "scene/Graph.h"
#include "scene/Instancing.h"
#include "scene/Isolation.h"
#include "scene/Light.h"
#include "scene/ObjectNotes.h"
#include "scene/ObjectSets.h"
#include "scene/StandIns.h"
#include "ui/AchievementRules.h"
#include "ui/Actions.h"
#include "ui/BringBack.h"
#include "ui/Deletion.h"
#include "ui/DragWheel.h"
#include "ui/GripSplitter.h"
#include "ui/Hotkeys.h"
#include "ui/IconBars.h"
#include "ui/Icons.h"
#include "ui/Issues.h"
#include "ui/OutlinerLogic.h"
#include "ui/OutlinerStates.h"
#include "ui/ReferenceStatesUi.h"
#include "ui/Theme.h"
#include "ui/TokenCompleter.h"
#include "ui/UiCommands.h"
#include "ui/ViewportTool.h"
#include "ui/ViewportToolbar.h"

#include <QApplication>
#include <QClipboard>
#include <QCursor>
#include <QDrag>
#include <QMimeData>
#include <QDropEvent>
#include <QHash>
#include <QHelpEvent>
#include <QHeaderView>
#include <QKeySequence>
#include <QInputDialog>
#include <QLineEdit>
#include <QMenu>
#include <QMouseEvent>
#include <QPainter>
#include <QScrollBar>
#include <QPushButton>
#include <QSplitter>
#include <QStyledItemDelegate>
#include <QTimer>
#include <QToolButton>
#include <QToolTip>
#include <QVBoxLayout>
#include <QWheelEvent>

#include <algorithm>
#include <functional>

namespace lila::ui
{
namespace
{
constexpr int kIdRole = Qt::UserRole + 1;
constexpr int kStyleRole = Qt::UserRole + 2; // last applied style, so restyle only touches rows that changed
constexpr int kUnloadedRefRole = Qt::UserRole + 3; // namespace of an unloaded reference's placeholder row
// Set rows carry the set's id here rather than in kIdRole, so clicking one selects its members, not the set node.
constexpr int kSetRole = Qt::UserRole + 4;
constexpr int kSetMemberRole = Qt::UserRole + 5; // a member row's member string, as setMembers lists it
constexpr int kSourceRole = Qt::UserRole + 6;    // the outliner::RowSource id of a group row and its rows
constexpr int kSourceRowRole = Qt::UserRole + 7; // the ExtraRow id of a source's row
constexpr int kStatesRole = Qt::UserRole + 8;    // outlinerStates::packed
constexpr int kIssueRole = Qt::UserRole + 9;     // worst own issue: severity * 2 + blocking, -1 for none
constexpr int kIssueCountRole = Qt::UserRole + 10;
constexpr int kLeftOutRole = Qt::UserRole + 11; // visible, but outside the active view's isolation

constexpr int kNoteRole = Qt::UserRole + 12;    // the object's note
constexpr int kLoadRole = Qt::UserRole + 13;    // "Proxy", "Unloaded", or how many of them a collapsed row holds

constexpr int kOutlinerRowHeight = 24;
constexpr int kStateIcon = 16;
constexpr int kStatePad = 6;
constexpr int kStateStep = kStateIcon + 4;

/** The draw area of a row's slot-th state icon, counted from the right. */
QRect stateIconRect(const QRect& row, int slot)
{
    return QRect(row.right() - kStatePad - kStateIcon + 1 - slot * kStateStep, row.top() + (row.height() - kStateIcon) / 2, kStateIcon, kStateIcon);
}

const QString kProxyText = QStringLiteral("Proxy");
const QString kUnloadedText = QStringLiteral("Unloaded");

/** Rows 24 px tall; the note after the name, then what isn't loaded in full, the issue badge with its count and the state icons at the right edge. */
class OutlinerRowDelegate : public QStyledItemDelegate
{
public:
    using QStyledItemDelegate::QStyledItemDelegate;

    QSize sizeHint(const QStyleOptionViewItem& option, const QModelIndex& index) const override
    {
        QSize s = QStyledItemDelegate::sizeHint(option, index);
        s.setHeight(kOutlinerRowHeight);
        return s;
    }

    void paint(QPainter* painter, const QStyleOptionViewItem& option, const QModelIndex& index) const override
    {
        const uint32_t states = index.data(kStatesRole).toUInt();
        const int issue = index.data(kIssueRole).isValid() ? index.data(kIssueRole).toInt() : -1;
        const QString note = index.data(kNoteRole).toString().simplified();
        const QString load = index.data(kLoadRole).toString();
        if (states == 0 && issue < 0 && note.isEmpty() && load.isEmpty())
            return QStyledItemDelegate::paint(painter, option, index);

        QStyleOptionViewItem full(option);
        initStyleOption(&full, index);
        const QWidget* w = option.widget;
        QStyle* style = w ? w->style() : QApplication::style();
        // The row's fill spans the trailing marks too; the name is laid out short of them so it elides first.
        style->drawPrimitive(QStyle::PE_PanelItemViewItem, &full, painter, w);
        const std::vector<int> slots = states ? outlinerStates::slots(states) : std::vector<int>();
        const Marks at = marksOf(full, index, slots);
        const int right = at.right;
        QStyleOptionViewItem opt(option);
        opt.rect.setRight(right);
        QStyledItemDelegate::paint(painter, opt, index);

        painter->save();
        if (!note.isEmpty())
            paintNote(painter, full, right, note);
        if (at.load.isValid())
        {
            const bool over = option.state & QStyle::State_MouseOver;
            painter->setFont(option.font);
            painter->setPen(over ? full.palette.color(full.state & QStyle::State_Selected ? QPalette::HighlightedText : QPalette::Text) : dimTextOf(full));
            painter->drawText(at.load, Qt::AlignLeft | Qt::AlignVCenter, load);
            if (over && at.arrow)
                icon("chevron-down").paint(painter, QRect(at.load.right() - kChevron + 1, at.load.center().y() - kChevron / 2, kChevron, kChevron));
        }
        if (issue >= 0)
        {
            const auto sev = scene::diagnostics::Severity(issue / 2);
            const qreal dpr = painter->device()->devicePixelRatioF();
            QPixmap pm = issues::badge(sev, issue % 2 != 0, int(std::lround(12 * dpr)));
            pm.setDevicePixelRatio(dpr);
            painter->drawPixmap(at.badge.topLeft(), pm);
            if (!at.count.isEmpty())
            {
                painter->setPen(issues::color(sev));
                painter->setFont(option.font);
                painter->drawText(QRect(at.badge.right() + 4, option.rect.top(), QFontMetrics(option.font).horizontalAdvance(at.count) + 2, option.rect.height()),
                                  Qt::AlignLeft | Qt::AlignVCenter, at.count);
            }
        }
        paintStates(painter, option, states, slots, index.data(kLeftOutRole).toBool());
        painter->restore();
    }

    /** Where the row's Proxy or Unloaded shows, invalid when it doesn't. */
    QRect loadRect(const QStyleOptionViewItem& option, const QModelIndex& index) const
    {
        QStyleOptionViewItem full(option);
        initStyleOption(&full, index);
        const uint32_t states = index.data(kStatesRole).toUInt();
        return marksOf(full, index, states ? outlinerStates::slots(states) : std::vector<int>()).load;
    }

private:
    static constexpr int kChevron = 12;

    /** What stands between the name and the state icons, laid out from the right. */
    struct Marks
    {
        QRect badge;
        QString count;
        QRect load;
        bool arrow = false;
        int right = 0; // where the name and note end
    };

    static Marks marksOf(const QStyleOptionViewItem& full, const QModelIndex& index, const std::vector<int>& slots)
    {
        const QRect& row = full.rect;
        const QFontMetrics fm(full.font);
        Marks m;
        m.right = slots.empty() ? row.right() - kStatePad : stateIconRect(row, int(slots.size()) - 1).left() - 4;
        if (index.data(kIssueRole).isValid())
        {
            const int n = index.data(kIssueCountRole).toInt();
            m.count = n > 1 ? QString::number(n) : QString();
            const int textW = m.count.isEmpty() ? 0 : fm.horizontalAdvance(m.count) + 3;
            m.badge = QRect(m.right - textW - 12 + 1, row.top() + (row.height() - 12) / 2, 12, 12);
            m.right = m.badge.left() - 6;
        }
        const QString load = index.data(kLoadRole).toString();
        if (load.isEmpty())
            return m;
        // The name elides for it down to a few letters; past that only the tooltip says it.
        const QStyle* style = full.widget ? full.widget->style() : QApplication::style();
        const int nameLeft = style->subElementRect(QStyle::SE_ItemViewItemText, &full, full.widget).left();
        const int nameRoom = std::min(fm.horizontalAdvance(full.text) + 8, 48);
        const auto fits = [&](int w) { return m.right - w - 8 - nameLeft >= nameRoom; };
        int width = fm.horizontalAdvance(load) + 2;
        if (!fits(width))
            return m;
        // The arrow is the first to go in a narrow panel.
        m.arrow = fits(width + 2 + kChevron);
        if (m.arrow)
            width += 2 + kChevron;
        m.load = QRect(m.right - width + 1, row.top(), width, row.height());
        m.right = m.load.left() - 8;
        return m;
    }

    static QColor dimTextOf(const QStyleOptionViewItem& full)
    {
        if (!(full.state & QStyle::State_Selected))
            return themeColor("dimText");
        QColor color = full.palette.color(QPalette::HighlightedText);
        color.setAlphaF(0.7f);
        return color;
    }

    /** The note, dimmed, in the space between the name and right. */
    static void paintNote(QPainter* painter, const QStyleOptionViewItem& full, int right, const QString& note)
    {
        const QStyle* style = full.widget ? full.widget->style() : QApplication::style();
        const QRect text = style->subElementRect(QStyle::SE_ItemViewItemText, &full, full.widget);
        const int margin = style->pixelMetric(QStyle::PM_FocusFrameHMargin, &full, full.widget) + 1;
        const int left = text.left() + margin + QFontMetrics(full.font).horizontalAdvance(full.text) + 10;
        QFont font = full.font;
        font.setItalic(false);
        const QFontMetrics fm(font);
        const int width = right - left;
        if (width < fm.horizontalAdvance(QStringLiteral("...")) * 2)
            return;
        painter->setFont(font);
        painter->setPen(dimTextOf(full));
        painter->drawText(QRect(left, full.rect.top(), width, full.rect.height()), Qt::AlignLeft | Qt::AlignVCenter,
                          fm.elidedText(note, Qt::ElideRight, width));
    }

    /** An icon whose state is off shows only under the cursor, except the eye, unless Always Show Icons is on. */
    static void paintStates(QPainter* painter, const QStyleOptionViewItem& option, uint32_t states, const std::vector<int>& slots, bool leftOut)
    {
        using outlinerStates::Id;
        using outlinerStates::Value;
        const bool selected = option.state & QStyle::State_Selected;
        const bool showOff = (option.state & QStyle::State_MouseOver) || outlinerStates::showOffIcons();
        for (size_t s = 0; s < slots.size(); ++s)
        {
            if (slots[s] < 0)
                continue;
            const Id id = Id(slots[s]);
            const Value v = outlinerStates::unpack(states, id);
            if (v == Value::Off && id != Id::Visibility && !showOff)
                continue;
            const outlinerStates::Def& d = outlinerStates::def(id);
            // Hidden reads dimmed, like the row; the other states read brighter on than off.
            const bool dim = v == Value::Inherited || (id == Id::Visibility ? v == Value::On : v == Value::Off);
            const bool slashed = v == Value::On || (v == Value::Inherited && id != Id::Visibility);
            // A visible row isolated out of the view gets its own eye, so it doesn't read as hidden.
            if (id == Id::Visibility && v == Value::Off && leftOut)
            {
                icon("eye-dotted").paint(painter, stateIconRect(option.rect, int(s)), Qt::AlignCenter, selected ? QIcon::Active : QIcon::Normal);
                continue;
            }
            icon(slashed ? d.iconOn : d.iconOff)
                .paint(painter, stateIconRect(option.rect, int(s)), Qt::AlignCenter, dim ? QIcon::Disabled : selected ? QIcon::Active : QIcon::Normal);
        }
    }
};

std::map<uint64_t, outliner::MenuSection>& menuSections()
{
    static std::map<uint64_t, outliner::MenuSection> all;
    return all;
}

std::map<uint64_t, outliner::LoadStateMenu>& loadMenus()
{
    static std::map<uint64_t, outliner::LoadStateMenu> all;
    return all;
}

std::vector<outliner::RowSource>& rowSources()
{
    static std::vector<outliner::RowSource> s;
    return s;
}

const outliner::RowSource* rowSource(const QTreeWidgetItem* item)
{
    if (!item || !item->data(0, kSourceRole).isValid())
        return nullptr;
    const std::string id = item->data(0, kSourceRole).toString().toStdString();
    for (const outliner::RowSource& src : rowSources())
        if (src.id == id)
            return &src;
    return nullptr;
}

std::vector<Outliner*> gOutliners;

/** The outliner under the cursor, else the first visible one. */
Outliner* activeOutliner()
{
    for (QWidget* w = QApplication::widgetAt(QCursor::pos()); w; w = w->parentWidget())
        if (auto* o = qobject_cast<Outliner*>(w))
            return o;
    for (Outliner* o : gOutliners)
        if (o->isVisible())
            return o;
    return nullptr;
}

/** How a row's issues show on its icon: its own worst, and below it the worst of a collapsed row's descendants. */
struct RowIssues
{
    std::optional<issues::Worst> own;
    std::optional<scene::diagnostics::Severity> below;

    QString key() const
    {
        QString k;
        if (own)
            k += QString("/e%1%2").arg(int(own->severity)).arg(own->blocking ? "b" : "");
        if (below)
            k += QString("/u%1").arg(int(*below));
        return k;
    }
};

/**
 * A type icon, dimmed for hidden rows, with a chain-link badge in the corner for referenced ones. Slashed rows get a
 * diagonal line through the glyph, as Tabler's "-off" icons have. An issue badge sits bottom left; a dot top right
 * says a collapsed row hides issues.
 */
QIcon rowIcon(const QString& name, bool referenced, bool dim, bool slashed = false, const RowIssues& marks = {})
{
    static QHash<QString, QIcon> cache;
    QString key = name + (referenced ? "/r" : "") + (dim ? "/d" : "") + (slashed ? "/s" : "") + marks.key();
    if (auto it = cache.find(key); it != cache.end())
        return *it;
    QIcon base = icon(name);
    if (base.isNull())
        base = icon("point");
    QIcon::Mode mode = dim ? QIcon::Disabled : QIcon::Normal;
    QIcon out;
    for (int size : {16, 32})
    {
        QPixmap pm = base.pixmap(QSize(size, size), mode);
        if (slashed)
        {
            QPainter p(&pm);
            p.setRenderHint(QPainter::Antialiasing);
            const double stroke = size / 12.0;
            const QLineF line(size * 0.125, size * 0.125, size * 0.875, size * 0.875);
            // A gap cut either side keeps the line readable where it crosses the glyph.
            p.setCompositionMode(QPainter::CompositionMode_Clear);
            p.setPen(QPen(Qt::transparent, stroke * 3.0, Qt::SolidLine, Qt::RoundCap));
            p.drawLine(line);
            p.setCompositionMode(QPainter::CompositionMode_SourceOver);
            p.setPen(QPen(themeColor(dim ? "iconDisabled" : "iconNormal"), stroke, Qt::SolidLine, Qt::RoundCap));
            p.drawLine(line);
        }
        if (referenced)
        {
            QPainter p(&pm);
            p.setRenderHint(QPainter::Antialiasing);
            int b = size * 9 / 16;
            QRect badge(size - b, size - b, b, b);
            p.setPen(Qt::NoPen);
            p.setBrush(themeShade(40));
            p.drawEllipse(badge);
            p.drawPixmap(badge.adjusted(1, 1, -1, -1), icon("link").pixmap(QSize(b - 2, b - 2), QIcon::Active));
        }
        if (marks.own)
        {
            QPainter p(&pm);
            const int b = size * 10 / 16;
            p.drawPixmap(0, size - b, issues::badge(marks.own->severity, marks.own->blocking, b));
        }
        if (marks.below)
        {
            QPainter p(&pm);
            p.setRenderHint(QPainter::Antialiasing);
            const int d = size * 6 / 16;
            p.setPen(QPen(themeShade(40), size / 16.0));
            p.setBrush(issues::color(*marks.below));
            p.drawEllipse(QRectF(size - d - 0.5, 0.5, d, d));
        }
        out.addPixmap(pm);
    }
    cache.insert(key, out);
    return out;
}

/** "|group1|pCube1", Maya's full DAG path. */
std::string dagPath(scene::Graph& g, scene::NodeId id)
{
    std::string out;
    for (scene::NodeId p = id; p != scene::kNoNode; p = g.parent(p))
        if (const scene::Node* n = g.node(p))
            out = "|" + n->name() + out;
    return out;
}

std::vector<scene::NodeId> selectedIds()
{
    return scene::Graph::current().selection();
}

json namesOf(const std::vector<scene::NodeId>& ids)
{
    json names = json::array();
    for (scene::NodeId id : ids)
        if (scene::Node* n = scene::Graph::current().node(id))
            names.push_back(n->path());
    return names;
}

constexpr const char* kShowSetsPref = "/outliner/showSets";

bool showSets()
{
    return PrefStore::get().value<bool>("general", kShowSetsPref, true);
}

constexpr const char* kFlagLightsPref = "/outliner/flagPlaceholderLights";

bool flagPlaceholderLights()
{
    return PrefStore::get().value<bool>("general", kFlagLightsPref, true);
}

void restyleOutliners()
{
    for (Outliner* o : gOutliners)
    {
        o->scheduleRestyle();
        o->viewport()->update();
    }
}

void copyToClipboard(bool fullPath)
{
    scene::Graph& g = scene::Graph::current();
    QStringList lines;
    for (scene::NodeId id : g.selection())
        if (scene::Node* n = g.node(id))
            lines << QString::fromStdString(fullPath ? dagPath(g, id) : n->name());
    if (!lines.isEmpty())
        QApplication::clipboard()->setText(lines.join('\n'));
}

/** Asks for the selected objects' note, starting from the first one's; an empty text removes it. */
void editNote()
{
    scene::Graph& g = scene::Graph::current();
    std::vector<scene::NodeId> ids;
    for (scene::NodeId id : g.selection())
        if (const scene::Node* n = g.node(id); n && !n->referenceId())
            ids.push_back(id);
    if (ids.empty())
        return log::warn("Note: select an object that isn't referenced");
    const QString was = QString::fromStdString(scene::objectNotes::of(*g.node(ids.front())));
    const json args = namesOf(ids);
    bool ok = false;
    const QString text = QInputDialog::getText(QApplication::activeWindow(), "Note", "Note", QLineEdit::Normal, was, &ok).trimmed();
    if (ok)
        runUi("note", {{"args", args}, {"text", text.toStdString()}});
}

void registerOutlinerActions()
{
    if (actions::find("outliner.revealSelected"))
        return;
    auto onOutliner = [](void (Outliner::*fn)()) {
        return [fn] {
            if (Outliner* o = activeOutliner())
                (o->*fn)();
        };
    };
    actions::add({"outliner.revealSelected", "Reveal Selected", "Outliner", onOutliner(&Outliner::revealSelected), nullptr,
                  "Expands the outliner down to the selected objects and scrolls to them (F over the outliner)."});
    actions::add({"outliner.rename", "Rename", "Outliner", onOutliner(&Outliner::renameSelected), nullptr,
                  "Edits the selected object's name in place in the outliner."});
    actions::add({"outliner.note", "Note...", "Outliner", editNote, nullptr,
                  "Sets the note shown beside the selected objects' names in the outliner. Clear it to remove the note.",
                  "note(text=\"weapon\")"});
    actions::add({"outliner.selectMatches", "Select Matches", "Outliner", [] {
                      if (Outliner* o = activeOutliner())
                          o->selectMatches();
                  }, nullptr, "Selects every object the outliner's filter matches (Enter in the filter)."});
    actions::add({"outliner.expandAll", "Expand All", "Outliner", onOutliner(&Outliner::expandEverything), nullptr,
                  "Opens every row of the outliner."});
    actions::add({"outliner.collapseAll", "Collapse All", "Outliner", onOutliner(&Outliner::collapseEverything), nullptr,
                  "Folds the outliner down to the top-level objects."});
    actions::add({.id = "outliner.toggleSets", .label = "Show Sets", .category = "Outliner",
                  .run =
                      [] {
                          PrefStore::get().set("general", kShowSetsPref, !showSets());
                          for (Outliner* o : gOutliners)
                              o->scheduleRebuild();
                      },
                  .doc = "Lists object sets after the hierarchy, each with its members under it.",
                  .python = "lila.prefs.set(\"general\", \"/outliner/showSets\", False)",
                  .checked = [] { return showSets(); }});
    actions::add({.id = "outliner.toggleFlagPlaceholderLights", .label = "Flag Placeholder Lights", .category = "Outliner",
                  .run = [] { PrefStore::get().set("general", kFlagLightsPref, !flagPlaceholderLights()); },
                  .doc = "Strikes through the icon of lights no light extension renders.",
                  .python = "lila.prefs.set(\"general\", \"/outliner/flagPlaceholderLights\", False)",
                  .checked = [] { return flagPlaceholderLights(); }});
    // Rows are keyed on the flag, so a restyle only touches what changed.
    PrefStore::get().onChanged([](const std::string& file) {
        if (file == "general")
            QTimer::singleShot(0, qApp, restyleOutliners);
    });
    scene::lights::providers().addListener([](RegistryChange, const std::string&, const std::string&) { restyleOutliners(); });
    scene::diagnostics::addListener(restyleOutliners);
    scene::isolation::addChangeListener(restyleOutliners);
    outlinerStates::registerActions();
    actions::add({"outliner.copyName", "Copy Name", "Outliner", [] { copyToClipboard(false); }, nullptr,
                  "Puts the selected objects' names on the clipboard, one per line."});
    actions::add({"outliner.copyPath", "Copy Path", "Outliner", [] { copyToClipboard(true); }, nullptr,
                  "Puts the selected objects' full DAG paths (|group|object) on the clipboard, one per line."});
    actions::add({"select.children", "Select Children", "Select", [] {
                      scene::Graph& g = scene::Graph::current();
                      std::vector<scene::NodeId> kids;
                      for (scene::NodeId id : g.selection())
                          for (scene::NodeId c : g.children(id))
                              if (std::find(kids.begin(), kids.end(), c) == kids.end())
                                  kids.push_back(c);
                      if (!kids.empty())
                          runUi("select", {{"args", namesOf(kids)}});
                  }, nullptr, "Replaces the selection with the direct children of the selected objects.",
                  "select(listRelatives(children=True))"});

    using iconBars::Kind;
    const std::string bar = iconBars::kOutliner;
    iconBars::add({.id = "outliner/rename", .bar = bar, .action = "window.rename", .icon = "forms", .label = "Batch Rename"});
    iconBars::add({.id = "outliner/removeNumberSuffix", .bar = bar, .action = "edit.removeNumberSuffix", .icon = "eraser"});
    iconBars::add({.id = "outliner/naming", .bar = bar, .kind = Kind::Menu, .icon = "text-spellcheck", .label = "Naming Conventions",
                   .menuActions = {"edit.checkNames", "edit.conformNames", "", "naming.toggleEnforce"}});
    iconBars::add({.id = "outliner/-view", .bar = bar, .kind = Kind::Separator});
    iconBars::add({.id = "outliner/reveal", .bar = bar, .action = "outliner.revealSelected", .icon = "focus-2"});
    iconBars::add({.id = "outliner/expand", .bar = bar, .action = "outliner.expandAll", .icon = "fold-down"});
    iconBars::add({.id = "outliner/collapse", .bar = bar, .action = "outliner.collapseAll", .icon = "fold-up"});
    iconBars::add({.id = "outliner/icons", .bar = bar, .kind = Kind::Menu, .icon = "layout-columns", .label = "Icons",
                   .menuActions = outlinerStates::iconActions()});
    iconBars::add({.id = "outliner/-copy", .bar = bar, .kind = Kind::Separator});
    iconBars::add({.id = "outliner/copy", .bar = bar, .kind = Kind::Menu, .icon = "copy", .label = "Copy",
                   .menuActions = {"outliner.copyName", "outliner.copyPath"}});
}

/** Adds an action's menu item, labelled as the action (or label) with its hotkey, running it through run. */
QAction* addItem(QMenu* menu, const std::string& id, const std::function<void(const json&)>& run, const QString& label = {})
{
    const Action* a = actions::find(id);
    if (!a)
        return nullptr;
    QString text = label.isEmpty() ? QString::fromStdString(a->label) : label;
    QString key = Hotkeys::get().keyFor(id);
    QAction* item = menu->addAction(key.isEmpty() ? text : text + "\t" + key, [run, id] { run(json(id)); });
    item->setToolTip(QString::fromStdString(a->doc));
    return item;
}

/** The label that follows the cursor while rows are moved: the first name, and how many more. */
QPixmap movePixmap(const QStringList& names, const QFont& font, const QPalette& pal, qreal dpr)
{
    QString text = names.size() == 1 ? names.front() : QString("%1 +%2").arg(names.front()).arg(names.size() - 1);
    QFontMetrics fm(font);
    QSize size(fm.horizontalAdvance(text) + 12, fm.height() + 6);
    QPixmap pm(size * dpr);
    pm.setDevicePixelRatio(dpr);
    pm.fill(Qt::transparent);
    QPainter p(&pm);
    p.setRenderHint(QPainter::Antialiasing);
    p.setPen(Qt::NoPen);
    p.setBrush(pal.color(QPalette::Highlight));
    p.drawRoundedRect(QRectF(QPointF(0, 0), QSizeF(size)), 3, 3);
    p.setFont(font);
    p.setPen(pal.color(QPalette::HighlightedText));
    p.drawText(QRect(QPoint(0, 0), size), Qt::AlignCenter, text);
    return pm;
}

const io::Reference* referenceById(uint32_t id)
{
    for (const io::Reference& r : io::refs::all())
        if (r.id == id)
            return &r;
    return nullptr;
}

void addReferenceItems(QMenu* menu, const io::Reference& r)
{
    json args = {{"args", {r.ns}}};
    const std::string now = io::refs::stateName(io::refs::stateOf(r));
    for (const referenceStates::StateAction& s : referenceStates::all())
    {
        json call = s.call;
        call["args"] = args["args"];
        QAction* a = menu->addAction(icon(s.icon), s.label, [call] { actions::run(json{{"command", "referenceState"}, {"args", call}}); });
        a->setToolTip(s.doc);
        a->setEnabled(call.contains("only") || call["state"] != now || (!r.loaded && io::refs::standInsOf(r).empty()));
    }
    menu->setToolTipsVisible(true);
    menu->addSeparator();
    auto add = [&](const char* label, const char* command) {
        menu->addAction(label, [command, args] { actions::run(json{{"command", command}, {"args", args}}); });
    };
    add("Reload Reference", "reloadReference");
    add("Import Objects from Reference", "importReference");
    menu->addSeparator();
    if (const Action* a = actions::find("window.referenceEditor"))
        menu->addAction(QString::fromStdString(a->label), [] { actions::run(json("window.referenceEditor")); });
}
} // namespace

Outliner::Outliner(QWidget* parent) : QTreeWidget(parent)
{
    gOutliners.push_back(this);
    registerOutlinerActions();
    for (events::Event e : {events::Event::SceneNew, events::Event::SceneOpened})
        mEventSubs.push_back(events::subscribe(e, [this](const events::EventData&) { mExpanded.clear(); }));

    setHeaderHidden(true);
    setSelectionMode(QAbstractItemView::ExtendedSelection);
    setEditTriggers(QAbstractItemView::DoubleClicked | QAbstractItemView::EditKeyPressed);
    setUniformRowHeights(true);
    setIconSize(QSize(16, 16));
    setItemDelegate(new OutlinerRowDelegate(this));
    setMouseTracking(true);
    setProperty("pickWalk", true);
    setProperty("hotkeyContext", "outliner");
    setProperty("hotkeyHover", true);
    deletion::claimScene(this);
    Hotkeys::passThrough(this);
    // Drops land through dropEvent; drags start only from MMB (startMove), so an LMB drag selects instead.
    setDragDropMode(QAbstractItemView::DragDrop);
    setDragEnabled(false);
    setDefaultDropAction(Qt::MoveAction);
    setContextMenuPolicy(Qt::CustomContextMenu);
    connect(this, &QWidget::customContextMenuRequested, this, &Outliner::showContextMenu);

    mListener = scene::Graph::current().addListener([this](scene::Change c, scene::NodeId id) {
        const scene::Node* n = scene::Graph::current().node(id);
        if (c == scene::Change::Value && n && scene::objectSets::isSet(*n))
            scheduleRebuild();
        else if (n && scene::displayLayers::isLayer(*n) && c == scene::Change::Value)
            scheduleRestyle();
        else if (n && n->type().standIn && c == scene::Change::Value)
            scheduleRestyle();
        else if (c == scene::Change::Value || c == scene::Change::Connection)
            scheduleRowRestyle(id);
        else if (c == scene::Change::Selection)
        {
            if (ops::currentArgs())
                mSelectionStale = true;
            else
                syncSelectionFromScene();
        }
        else
            scheduleRebuild();
    });
    mExecListener = ops::addExecuteListener([this](const ExecuteEvent& e) {
        if (e.done && std::exchange(mSelectionStale, false))
            syncSelectionFromScene();
    });

    connect(this, &QTreeWidget::itemSelectionChanged, this, &Outliner::pushSelectionToScene);
    connect(this, &QTreeWidget::itemChanged, this, [this](QTreeWidgetItem* item, int) {
        if (mSyncing)
            return;
        if (const outliner::RowSource* src = rowSource(item); src && item->data(0, kSourceRowRole).isValid())
        {
            if (src->rename && !item->text(0).trimmed().isEmpty())
                src->rename(item->data(0, kSourceRowRole).toString().toStdString(), item->text(0).trimmed().toStdString());
            return scheduleRebuild();
        }
        auto id = item->data(0, kIdRole).toULongLong();
        if (!id)
            id = item->data(0, kSetRole).toULongLong();
        scene::Node* n = scene::Graph::current().node(id);
        std::string to = item->text(0).trimmed().toStdString();
        if (!n || to == n->name())
            return;
        if (to.empty())
            return scheduleRebuild();
        try
        {
            ops::execute("rename", {{"args", {n->path(), to}}}, CallSource::UI);
            // Numbering or the naming convention can change the name, or keep the old one without a change event.
            if (n->name() != to)
                scheduleRebuild();
        }
        catch (const CommandError& e)
        {
            log::error("{}", e.what());
            scheduleRebuild();
        }
    });
    connect(this, &QTreeWidget::itemCollapsed, this, [this](QTreeWidgetItem* item) {
        if (mSyncing)
            return;
        if (item->data(0, kSourceRole).isValid() && !item->data(0, kSourceRowRole).isValid())
            mOpenSources.erase(item->data(0, kSourceRole).toString().toStdString());
        else if (scene::NodeId set = item->data(0, kSetRole).toULongLong())
            mOpenSets.erase(set);
        else
            mExpanded.erase(item->data(0, kIdRole).toULongLong());
        scheduleRestyle();
    });
    connect(this, &QTreeWidget::itemExpanded, this, [this](QTreeWidgetItem* item) {
        if (mSyncing)
            return;
        if (item->data(0, kSourceRole).isValid() && !item->data(0, kSourceRowRole).isValid())
            mOpenSources.insert(item->data(0, kSourceRole).toString().toStdString());
        else if (scene::NodeId set = item->data(0, kSetRole).toULongLong())
            mOpenSets.insert(set);
        else
            mExpanded.insert(item->data(0, kIdRole).toULongLong());
        scheduleRestyle();
    });
    connect(this, &QTreeWidget::itemClicked, this, [](QTreeWidgetItem* item, int) {
        if (const outliner::RowSource* src = rowSource(item); src && src->activate && item->data(0, kSourceRowRole).isValid())
            return src->activate(item->data(0, kSourceRowRole).toString().toStdString());
        if (scene::Node* set = scene::Graph::current().node(item->data(0, kSetRole).toULongLong()))
            runUi("selectSetMembers", {{"args", {set->path()}}});
    });

    rebuild();
}

Outliner::~Outliner()
{
    std::erase(gOutliners, this);
    for (events::SubscriptionId id : mEventSubs)
        events::unsubscribe(id);
    scene::Graph::current().removeListener(mListener);
    ops::removeExecuteListener(mExecListener);
}

std::vector<scene::NodeId> Outliner::sMoving;
QDrag* Outliner::sDrag = nullptr;

void Outliner::dragEnterEvent(QDragEnterEvent* e)
{
    if (sMoving.empty())
        return e->ignore();
    QTreeWidget::dragEnterEvent(e);
}

void Outliner::dropEvent(QDropEvent* e)
{
    const DropIndicatorPosition indicator = dropIndicatorPosition();
    // Ends the view's drag state, which hides the drop line.
    QDragLeaveEvent leave;
    QTreeWidget::dragLeaveEvent(&leave);
    e->setDropAction(Qt::IgnoreAction);
    e->accept();
    scene::Graph& g = scene::Graph::current();
    std::vector<scene::NodeId> moved = sMoving;
    std::erase_if(moved, [&](scene::NodeId id) { return !g.node(id); });
    if (moved.empty())
        return;

    QTreeWidgetItem* target = itemAt(e->position().toPoint());
    if (target && target->data(0, kSetRole).isValid())
    {
        if (scene::Node* set = g.node(target->data(0, kSetRole).toULongLong()))
        {
            json args = namesOf(moved);
            args.insert(args.begin(), set->path());
            runUi("addToSet", {{"args", args}});
        }
        return;
    }
    scene::NodeId targetId = target ? scene::NodeId(target->data(0, kIdRole).toULongLong()) : scene::kNoNode;
    DropIndicatorPosition where = targetId != scene::kNoNode ? indicator : OnViewport;
    scene::NodeId parent = scene::kNoNode;
    scene::NodeId anchor = scene::kNoNode; // the sibling the moved rows go in front of; none = the end
    bool place = true;
    if (where == OnItem)
    {
        if (std::find(moved.begin(), moved.end(), targetId) != moved.end())
            return;
        parent = targetId;
        place = false;
    }
    else if (where == AboveItem)
    {
        parent = g.parent(targetId);
        anchor = targetId;
    }
    else if (where == BelowItem && target->isExpanded() && !g.children(targetId).empty())
    {
        // The line sits between the row and its first child.
        parent = targetId;
        anchor = g.children(targetId).front();
    }
    else if (where == BelowItem)
    {
        parent = g.parent(targetId);
        const auto& sib = parent == scene::kNoNode ? g.roots() : g.children(parent);
        auto it = std::find(sib.begin(), sib.end(), targetId);
        if (it != sib.end() && it + 1 != sib.end())
            anchor = *(it + 1);
    }

    json call = {{"args", namesOf(moved)}};
    if (parent != scene::kNoNode)
        call["args"].push_back(g.node(parent)->path());
    else
        call["world"] = true;
    if (place)
        call["index"] = outliner::dropIndex(parent == scene::kNoNode ? g.roots() : g.children(parent), moved, anchor);
    runUi("parent", call);
    mDropRow = targetId;
    for (Outliner* o : gOutliners)
    {
        o->mDropped = true;
        o->scheduleRebuild();
    }
}

void Outliner::keyPressEvent(QKeyEvent* e)
{
    QWidget* editor = QApplication::focusWidget();
    // Enter commits the edit rather than cancelling it.
    bool renameKey = (Hotkeys::get().isKeyFor(e, "outliner.rename") || Hotkeys::get().isKeyFor(e, "edit.rename")) &&
                     e->key() != Qt::Key_Return && e->key() != Qt::Key_Enter;
    if (state() == EditingState && renameKey && editor && viewport()->isAncestorOf(editor))
    {
        closeEditor(editor, QAbstractItemDelegate::RevertModelCache);
        setFocus();
        return;
    }
    if (ViewportTool* tool = viewportTools::active(); tool && tool->picksNodes() && e->key() == Qt::Key_Escape && state() != EditingState)
    {
        tool->cancelPick();
        return e->accept();
    }
    QTreeWidget::keyPressEvent(e);
}

QTreeWidgetItem* Outliner::loadMarkAt(const QPoint& pos) const
{
    QTreeWidgetItem* item = itemAt(pos);
    if (!item || item->data(0, kLoadRole).toString().isEmpty())
        return nullptr;
    QStyleOptionViewItem option;
    initViewItemOption(&option);
    option.rect = visualItemRect(item);
    const auto* rows = static_cast<const OutlinerRowDelegate*>(itemDelegate());
    return rows->loadRect(option, indexFromItem(item)).contains(pos) ? item : nullptr;
}

void Outliner::showLoadMenu(QTreeWidgetItem* item)
{
    const scene::Graph& g = scene::Graph::current();
    const std::vector<scene::NodeId> targets = outliner::menuTargets(item->data(0, kIdRole).toULongLong(), selectedIds());
    const std::vector<scene::NodeId> standIns = scene::standIns::under(g, targets);
    const QString shown = item->data(0, kLoadRole).toString();
    const std::string current = shown == kProxyText ? "proxy" : shown == kUnloadedText ? "unloaded" : "";
    auto* menu = new QMenu(this);
    menu->setAttribute(Qt::WA_DeleteOnClose);
    menu->setToolTipsVisible(true);
    for (const auto& [id, m] : loadMenus())
        if (std::ranges::any_of(standIns, [&](scene::NodeId s) { return g.node(s)->type().isA(m.standInType); }))
        {
            if (!menu->isEmpty())
                menu->addSeparator();
            m.fill(menu, targets, current);
        }
    if (menu->isEmpty())
        return menu->deleteLater();
    QStyleOptionViewItem option;
    initViewItemOption(&option);
    option.rect = visualItemRect(item);
    const auto* rows = static_cast<const OutlinerRowDelegate*>(itemDelegate());
    menu->popup(viewport()->mapToGlobal(rows->loadRect(option, indexFromItem(item)).bottomLeft()));
}

std::optional<Outliner::StateHit> Outliner::stateAt(const QPoint& pos) const
{
    const QTreeWidgetItem* item = itemAt(pos);
    const uint32_t states = item ? item->data(0, kStatesRole).toUInt() : 0;
    if (!states)
        return std::nullopt;
    const std::vector<int> slots = outlinerStates::slots(states);
    const QRect row = visualItemRect(item);
    for (size_t s = 0; s < slots.size(); ++s)
        if (slots[s] >= 0 && stateIconRect(row, int(s)).adjusted(-2, -4, 2, 4).contains(pos))
            return StateHit{item->data(0, kIdRole).toULongLong(), slots[s]};
    return std::nullopt;
}

void Outliner::startStateDrag(const StateHit& hit)
{
    using outlinerStates::Id;
    const bool on = outlinerStates::valueOf(scene::Graph::current(), hit.node, Id(hit.state)) != outlinerStates::Value::On;
    mStateDrag = std::make_unique<StateDrag>(hit.state, on);
    outlinerStates::set(Id(hit.state), outliner::menuTargets(hit.node, selectedIds()), on);
}

void Outliner::dragState(const QPoint& pos)
{
    const QTreeWidgetItem* item = itemAt(pos);
    const scene::NodeId id = item ? scene::NodeId(item->data(0, kIdRole).toULongLong()) : scene::kNoNode;
    if (id != scene::kNoNode)
        outlinerStates::set(outlinerStates::Id(mStateDrag->state), {id}, mStateDrag->on);
}

void Outliner::hideEvent(QHideEvent* e)
{
    mStateDrag.reset();
    QTreeWidget::hideEvent(e);
}

void Outliner::focusOutEvent(QFocusEvent* e)
{
    mStateDrag.reset();
    QTreeWidget::focusOutEvent(e);
}

bool Outliner::viewportEvent(QEvent* e)
{
    if (e->type() == QEvent::ToolTip)
    {
        auto* help = static_cast<QHelpEvent*>(e);
        if (const auto hit = stateAt(help->pos()))
        {
            QToolTip::showText(help->globalPos(), outlinerStates::tooltip(scene::Graph::current(), hit->node, outlinerStates::Id(hit->state)), viewport());
            return true;
        }
    }
    return QTreeWidget::viewportEvent(e);
}

void Outliner::mouseDoubleClickEvent(QMouseEvent* e)
{
    if (e->button() == Qt::LeftButton && (stateAt(e->position().toPoint()) || loadMarkAt(e->position().toPoint())))
        return e->accept();
    QTreeWidget::mouseDoubleClickEvent(e);
}

void Outliner::mousePressEvent(QMouseEvent* e)
{
    mStateDrag.reset();
    if (e->button() == Qt::LeftButton && e->modifiers() == Qt::NoModifier)
        if (const auto hit = stateAt(e->position().toPoint()))
        {
            startStateDrag(*hit);
            return e->accept();
        }
    if (e->button() == Qt::LeftButton && e->modifiers() == Qt::NoModifier)
        if (QTreeWidgetItem* item = loadMarkAt(e->position().toPoint()))
        {
            showLoadMenu(item);
            return e->accept();
        }
    if (ViewportTool* tool = viewportTools::active(); tool && tool->picksNodes() && e->button() == Qt::LeftButton)
    {
        mDragSelecting = false;
        if (QTreeWidgetItem* item = itemAt(e->position().toPoint()))
        {
            // The branch arrow still opens and closes the row.
            if (e->position().x() < visualItemRect(item).left())
                return QTreeWidget::mousePressEvent(e);
            if (const scene::NodeId id = item->data(0, kIdRole).toULongLong())
                tool->pickNode(id);
        }
        return e->accept();
    }
    if (e->button() == Qt::MiddleButton)
    {
        sMoving.clear();
        mMovePress = e->position().toPoint();
        if (QTreeWidgetItem* item = itemAt(mMovePress))
            if (scene::NodeId id = item->data(0, kIdRole).toULongLong())
                sMoving = outliner::menuTargets(id, selectedIds());
        e->accept();
        return;
    }
    QTreeWidget::mousePressEvent(e);
    mDragSelecting = e->button() == Qt::LeftButton;
}

void Outliner::mouseMoveEvent(QMouseEvent* e)
{
    if (mStateDrag)
    {
        if (e->buttons() & Qt::LeftButton)
            dragState(e->position().toPoint());
        else
            mStateDrag.reset();
        return e->accept();
    }
    if (!sMoving.empty() && (e->buttons() & Qt::MiddleButton))
    {
        if ((e->position().toPoint() - mMovePress).manhattanLength() >= QApplication::startDragDistance())
            startMove();
        e->accept();
        return;
    }
    if (e->buttons() == Qt::NoButton)
        viewport()->setCursor(loadMarkAt(e->position().toPoint()) ? Qt::PointingHandCursor : Qt::ArrowCursor);
    QTreeWidget::mouseMoveEvent(e);
}

void Outliner::mouseReleaseEvent(QMouseEvent* e)
{
    if (mStateDrag && e->button() == Qt::LeftButton)
    {
        mStateDrag.reset();
        return e->accept();
    }
    if (e->button() == Qt::MiddleButton)
    {
        sMoving.clear();
        e->accept();
        return;
    }
    QTreeWidget::mouseReleaseEvent(e);
    if (e->button() == Qt::LeftButton)
    {
        mDragSelecting = false;
        if (mSelectionPending)
        {
            mSelectionPending = false;
            pushSelectionToScene();
        }
    }
}

void Outliner::startMove()
{
    // Top-to-bottom row order, so the rows land in the order they were shown.
    std::vector<scene::NodeId> rows;
    QModelIndexList indexes;
    QStringList names;
    for (QTreeWidgetItemIterator it(this); *it; ++it)
        if (scene::NodeId id = (*it)->data(0, kIdRole).toULongLong();
            id && std::find(sMoving.begin(), sMoving.end(), id) != sMoving.end())
        {
            rows.push_back(id);
            indexes << indexFromItem(*it);
            names << (*it)->text(0);
        }
    sMoving = rows;
    if (rows.empty())
        return;
    auto* drag = new QDrag(this);
    QMimeData* mime = model()->mimeData(indexes);
    QStringList nodeNames;
    for (scene::NodeId id : rows)
        if (scene::Node* n = scene::Graph::current().node(id))
            nodeNames << QString::fromStdString(n->path());
    mime->setData(kNodeNamesMime, nodeNames.join(QChar('\n')).toUtf8());
    drag->setMimeData(mime);
    drag->setPixmap(movePixmap(names, font(), palette(), devicePixelRatioF()));
    drag->setHotSpot(QPoint(-12, -4));
    mMoveScroll = verticalScrollBar()->value();
    sDrag = drag;
    {
        DragWheel wheel([drag](int delta) {
            QWidget* under = QApplication::widgetAt(QCursor::pos());
            for (Outliner* o : gOutliners)
                if (under && under == o->viewport())
                    return o->wheelWhileMoving(under->mapFromGlobal(QCursor::pos()), delta, *drag);
            return false;
        });
        drag->exec(Qt::MoveAction | Qt::LinkAction, Qt::MoveAction);
    }
    sDrag = nullptr;
    // Dragging out past an edge auto-scrolls the rows on the way.
    if (drag->target() != viewport())
        verticalScrollBar()->setValue(mMoveScroll);
    sMoving.clear();
}

bool Outliner::wheelWhileMoving(const QPoint& pos, int delta, const QDrag& drag)
{
    if (!PrefStore::get().value<bool>("general", kWheelWhileMovingPref, true))
        return false;
    const int before = verticalScrollBar()->value();
    QWheelEvent wheel(pos, viewport()->mapToGlobal(QPointF(pos)), {}, {0, delta}, Qt::MiddleButton, Qt::NoModifier,
                      Qt::NoScrollPhase, false);
    QTreeWidget::wheelEvent(&wheel);
    mMoveScroll += verticalScrollBar()->value() - before;
    // The drop lands by the last move's indicator, which still points at the row that scrolled away.
    QDragMoveEvent move(pos, drag.supportedActions(), drag.mimeData(), Qt::MiddleButton, QApplication::keyboardModifiers());
    dragMoveEvent(&move);
    return true;
}

void Outliner::wheelEvent(QWheelEvent* e)
{
    if (!sDrag)
        return QTreeWidget::wheelEvent(e);
    wheelWhileMoving(e->position().toPoint(), e->angleDelta().y(), *sDrag);
    e->accept();
}

void Outliner::scheduleRebuild()
{
    if (mQueued)
        return;
    mQueued = true;
    QTimer::singleShot(0, this, [this] {
        mQueued = false;
        if (height() <= 0)
            mStale = true;
        else
            rebuild();
    });
}

void Outliner::resizeEvent(QResizeEvent* e)
{
    QTreeWidget::resizeEvent(e);
    if (mStale && height() > 0)
    {
        mStale = false;
        rebuild();
    }
}

void Outliner::scheduleRestyle()
{
    if (mRestyleQueued || mQueued)
        return;
    mRestyleQueued = true;
    QTimer::singleShot(0, this, [this] {
        mRestyleQueued = false;
        mDirtyRows.clear();
        restyle();
    });
}

void Outliner::scheduleRowRestyle(scene::NodeId id)
{
    if (mRestyleQueued || mQueued)
        return;
    // A layer or other node outside the hierarchy can change rows anywhere.
    if (const scene::Node* n = scene::Graph::current().node(id); !n || !n->type().dag)
        return scheduleRestyle();
    const bool first = mDirtyRows.empty();
    mDirtyRows.insert(id);
    if (!first)
        return;
    QTimer::singleShot(0, this, [this] {
        if (mDirtyRows.empty())
            return;
        std::unordered_set<scene::NodeId> rows = std::move(mDirtyRows);
        mDirtyRows.clear();
        restyle(&rows);
    });
}

void Outliner::rebuild()
{
    LILA_ZONE();

    mStale = false;
    mSyncing = true;
    scene::Graph& g = scene::Graph::current();
    const int scroll = verticalScrollBar()->value();
    const std::vector<RowPlace> inView = rowsInView(std::exchange(mDropRow, scene::kNoNode));
    // Selected rows that moved to another parent get revealed once the tree is back, unless they were dropped there.
    const bool dropped = std::exchange(mDropped, false);
    std::vector<scene::NodeId> moved;
    for (scene::NodeId id : g.selection())
        if (auto it = mItems.find(id); it != mItems.end())
        {
            QTreeWidgetItem* was = it->second->parent();
            const scene::NodeId oldParent = was ? scene::NodeId(was->data(0, kIdRole).toULongLong()) : scene::kNoNode;
            if (g.node(id) && g.parent(id) != oldParent)
                moved.push_back(id);
        }
    clear();
    mItems.clear();
    std::function<void(scene::NodeId, QTreeWidgetItem*)> add = [&](scene::NodeId id, QTreeWidgetItem* parent) {
        scene::Node* n = g.node(id);
        auto* item = parent ? new QTreeWidgetItem(parent) : new QTreeWidgetItem(this);
        item->setText(0, QString::fromStdString(n->name()));
        item->setData(0, kIdRole, QVariant::fromValue<qulonglong>(id));
        item->setFlags(item->flags() | Qt::ItemIsEditable | Qt::ItemIsDragEnabled | Qt::ItemIsDropEnabled);
        // Referenced names can't be edited.
        if (n->referenceId())
            item->setFlags(item->flags() & ~Qt::ItemIsEditable);
        const std::string& doc = n->type().doc;
        item->setToolTip(0, QString::fromStdString(g.fullPath(id) + "\n" + n->type().name + (doc.empty() ? "" : "\n" + doc)));
        mItems[id] = item;
        for (scene::NodeId c : g.children(id))
            if (const scene::NodeType& type = g.node(c)->type(); !type.standIn || type.isA(io::refs::kStandInType))
                add(c, item);
    };
    for (scene::NodeId id : g.roots())
        add(id, nullptr);
    if (showSets())
        addSetRows();
    addSourceRows();
    // An unloaded reference has no nodes, so it gets a placeholder row to load it back from.
    for (const io::Reference& r : io::refs::all())
        if (!r.loaded && io::refs::standInsOf(r).empty())
        {
            auto* item = new QTreeWidgetItem(this);
            item->setText(0, QString::fromStdString(r.ns + " (unloaded)"));
            item->setData(0, kUnloadedRefRole, QString::fromStdString(r.ns));
            item->setFlags(Qt::ItemIsEnabled);
            item->setIcon(0, rowIcon("link-off", false, true));
            QFont f = item->font(0);
            f.setItalic(true);
            item->setFont(0, f);
            item->setForeground(0, themeShade(110));
            item->setToolTip(0, QString::fromStdString("Unloaded reference\n" + r.path.generic_string()));
        }
    collapseAll();
    std::erase_if(mExpanded, [&](scene::NodeId id) { return !mItems.contains(id); });
    for (scene::NodeId id : mExpanded)
        mItems[id]->setExpanded(true);
    for (int i = 0; i < topLevelItemCount(); ++i)
        if (QTreeWidgetItem* top = topLevelItem(i); top->data(0, kSetRole).isValid())
            top->setExpanded(mOpenSets.contains(top->data(0, kSetRole).toULongLong()));
        else if (top->data(0, kSourceRole).isValid())
            top->setExpanded(mOpenSources.contains(top->data(0, kSourceRole).toString().toStdString()));
    applyFilter();
    mSyncing = false;
    restyle();
    syncSelectionFromScene();
    restoreView(inView, scroll);
    if (!moved.empty() && !dropped)
        reveal(moved);
}

std::vector<Outliner::RowPlace> Outliner::rowsInView(scene::NodeId first) const
{
    std::vector<RowPlace> rows;
    for (QTreeWidgetItem* item = itemAt(0, 0); item; item = itemBelow(item))
    {
        const int top = visualItemRect(item).top();
        if (top >= viewport()->height())
            break;
        if (const scene::NodeId id = item->data(0, kIdRole).toULongLong())
            rows.insert(id == first ? rows.begin() : rows.end(), {id, top});
    }
    return rows;
}

void Outliner::restoreView(const std::vector<RowPlace>& rows, int scroll)
{
    verticalScrollBar()->setValue(scroll);
    // At the very top it stays there, so a row added first is seen.
    if (scroll == 0)
        return;
    for (const RowPlace& row : rows)
    {
        auto it = mItems.find(row.id);
        const QRect now = it == mItems.end() ? QRect() : visualItemRect(it->second);
        if (now.isEmpty())
            continue;
        const int shift = now.top() - row.top;
        const int step = verticalScrollMode() == ScrollPerPixel ? shift : shift / now.height();
        verticalScrollBar()->setValue(verticalScrollBar()->value() + step);
        return;
    }
}

void Outliner::addSetRows()
{
    scene::Graph& g = scene::Graph::current();
    std::erase_if(mOpenSets, [&](scene::NodeId id) { return !g.node(id); });
    for (const scene::Node* s : scene::objectSets::all(g))
    {
        const bool referenced = s->referenceId() != 0;
        const bool quick = s->as<bool>(scene::ObjectSet::kQuickSelect);
        auto* item = new QTreeWidgetItem(this);
        item->setText(0, QString::fromStdString(s->name()));
        item->setData(0, kSetRole, QVariant::fromValue<qulonglong>(s->id()));
        item->setFlags(Qt::ItemIsEnabled | Qt::ItemIsDropEnabled | (referenced ? Qt::ItemFlags() : Qt::ItemIsEditable));
        item->setIcon(0, rowIcon(quick ? "pointer" : "list-details", referenced, false));
        QFont f = item->font(0);
        f.setItalic(referenced);
        item->setFont(0, f);
        item->setToolTip(0, QString::fromStdString(std::string(quick ? "Quick select set" : "Object set") +
                                                   "\nClick to select its members. Drop rows on it to add them."));
        for (const std::string& m : scene::objectSets::format(g, scene::objectSets::members(g, s->id())))
        {
            auto* row = new QTreeWidgetItem(item);
            row->setText(0, QString::fromStdString(m));
            row->setData(0, kSetMemberRole, QString::fromStdString(m));
            row->setFlags(Qt::ItemIsEnabled);
            row->setForeground(0, themeShade(150));
        }
    }
}

void Outliner::addSourceRows()
{
    for (const outliner::RowSource& src : rowSources())
    {
        const std::vector<outliner::ExtraRow> rows = src.rows ? src.rows() : std::vector<outliner::ExtraRow>{};
        if (rows.empty())
            continue;
        auto* group = new QTreeWidgetItem(this);
        group->setText(0, QString::fromStdString(src.title));
        group->setData(0, kSourceRole, QString::fromStdString(src.id));
        group->setFlags(Qt::ItemIsEnabled);
        group->setIcon(0, rowIcon(QString::fromStdString(src.icon), false, false));
        for (const outliner::ExtraRow& r : rows)
        {
            auto* row = new QTreeWidgetItem(group);
            row->setText(0, QString::fromStdString(r.label));
            row->setData(0, kSourceRole, QString::fromStdString(src.id));
            row->setData(0, kSourceRowRole, QString::fromStdString(r.id));
            row->setFlags(Qt::ItemIsEnabled | Qt::ItemIsSelectable | (src.rename ? Qt::ItemIsEditable : Qt::ItemFlags()));
            row->setIcon(0, rowIcon(QString::fromStdString(r.icon.empty() ? src.icon : r.icon), false, r.hidden));
            row->setToolTip(0, QString::fromStdString(r.tooltip));
            if (r.hidden)
                row->setForeground(0, themeShade(100));
        }
    }
}

void Outliner::showSetMenu(QTreeWidgetItem* item, const QPoint& globalPos)
{
    scene::Graph& g = scene::Graph::current();
    QTreeWidgetItem* setItem = item->data(0, kSetRole).isValid() ? item : item->parent();
    scene::Node* set = setItem ? g.node(setItem->data(0, kSetRole).toULongLong()) : nullptr;
    if (!set)
        return;
    const std::string name = set->path();
    const bool editable = set->referenceId() == 0;
    QMenu menu(this);
    menu.setToolTipsVisible(true);
    if (item->data(0, kSetMemberRole).isValid())
    {
        const std::string member = item->data(0, kSetMemberRole).toString().toStdString();
        menu.addAction(icon("pointer"), "Select Member", [member] { runUi("select", {{"args", {member.substr(0, member.find('.'))}}}); });
        menu.addAction(icon("minus"), "Remove from Set", [name, member] { runUi("removeFromSet", {{"args", {name, member}}}); });
        menu.exec(globalPos);
        return;
    }
    menu.addAction(icon("pointer"), "Select Set Members", [name] { runUi("selectSetMembers", {{"args", {name}}}); });
    menu.addAction("Add Selection to Set", [name] { runUi("addToSet", {{"args", {name}}}); });
    menu.addAction("Remove Selection from Set", [name] { runUi("removeFromSet", {{"args", {name}}}); });
    menu.addSeparator();
    QAction* quick = menu.addAction("Quick Select Set", [name, on = !set->as<bool>(scene::ObjectSet::kQuickSelect)] {
        runUi("setAttr", {{"args", {name + ".quickSelect", on}}});
    });
    quick->setCheckable(true);
    quick->setChecked(set->as<bool>(scene::ObjectSet::kQuickSelect));
    quick->setToolTip("List it under Edit > Quick Select Sets.");
    menu.addAction(icon("pencil"), "Rename", [this, setItem] { editItem(setItem, 0); })->setEnabled(editable);
    menu.addAction(icon("trash"), "Delete Set", [name] { runUi("deleteSet", {{"args", {name}}}); });
    menu.exec(globalPos);
}

QString Outliner::loadText(scene::NodeId id, const QTreeWidgetItem* item) const
{
    const auto it = mNotLoaded.find(id);
    if (it == mNotLoaded.end())
        return {};
    const scene::Graph& g = scene::Graph::current();
    const auto standIn = [&](scene::NodeId n) { return g.node(n) && g.node(n)->type().standIn; };
    const auto [proxies, boxes] = it->second;
    // A USD asset's stand-in is its hidden child; a reference's is the row's own node.
    if (standIn(id) || std::ranges::any_of(g.children(id), [&](scene::NodeId c) { return standIn(c) && !mItems.contains(c); }))
        return proxies ? kProxyText : kUnloadedText;
    if (item->isExpanded())
        return {};
    QStringList parts;
    if (proxies)
        parts << QString(proxies == 1 ? "%1 proxy" : "%1 proxies").arg(proxies);
    if (boxes)
        parts << QString("%1 unloaded").arg(boxes);
    return parts.join(", ");
}

void Outliner::restyle(const std::unordered_set<scene::NodeId>* only)
{
    LILA_ZONE();

    scene::Graph& g = scene::Graph::current();
    const QColor normal = palette().color(QPalette::Text);
    const bool flagLights = flagPlaceholderLights();
    namespace dx = scene::diagnostics;
    const bool showInfo = issues::badgeInfo();
    const std::optional<dx::Severity> tint = issues::tintFrom();
    std::unordered_map<scene::NodeId, std::vector<const dx::Issue*>> own;
    std::unordered_map<scene::NodeId, dx::Severity> below;
    for (const dx::Issue& i : dx::issues())
    {
        if (i.node == scene::kNoNode || (!showInfo && i.severity == dx::Severity::Info))
            continue;
        own[i.node].push_back(&i);
        for (scene::NodeId p = g.parent(i.node); p != scene::kNoNode; p = g.parent(p))
            if (auto [it, added] = below.try_emplace(p, i.severity); !added)
                it->second = std::max(it->second, i.severity);
    }
    if (!only)
    {
        mNotLoaded.clear();
        for (scene::NodeId s : scene::standIns::under(g, {}))
        {
            const bool mesh = scene::standIns::showsMesh(*g.node(s));
            for (scene::NodeId p = s; p != scene::kNoNode; p = g.parent(p))
                ++(mesh ? mNotLoaded[p].proxies : mNotLoaded[p].boxes);
        }
    }
    // The rows to style: those that can be seen, all of them or under the edited nodes.
    std::vector<std::pair<scene::NodeId, QTreeWidgetItem*>> rows;
    std::vector<QTreeWidgetItem*> stack;
    auto shownChildren = [&](QTreeWidgetItem* item) {
        if (item->isExpanded())
            for (int i = 0; i < item->childCount(); ++i)
                stack.push_back(item->child(i));
    };
    auto seen = [](QTreeWidgetItem* item) {
        for (QTreeWidgetItem* p = item->parent(); p; p = p->parent())
            if (!p->isExpanded())
                return false;
        return true;
    };
    if (only)
    {
        for (scene::NodeId id : *only)
            if (auto it = mItems.find(id); it != mItems.end() && seen(it->second))
                stack.push_back(it->second);
    }
    else
        for (int i = 0; i < topLevelItemCount(); ++i)
            stack.push_back(topLevelItem(i));
    while (!stack.empty())
    {
        QTreeWidgetItem* item = stack.back();
        stack.pop_back();
        if (const scene::NodeId id = item->data(0, kIdRole).toULongLong(); id && mItems.contains(id) && mItems.at(id) == item)
            rows.emplace_back(id, item);
        shownChildren(item);
    }
    const scene::isolation::Set* iso = scene::isolation::active();
    if (iso && !iso->active())
        iso = nullptr;
    for (auto& [id, item] : rows)
    {
        scene::Node* n = g.node(id);
        if (!n)
            continue;
        RowIssues marks;
        const std::vector<const dx::Issue*>* rowIssues = nullptr;
        if (auto it = own.find(id); it != own.end())
        {
            rowIssues = &it->second;
            marks.own = issues::worst(it->second);
        }
        if (auto it = below.find(id); it != below.end() && !item->isExpanded() && item->childCount())
            marks.below = it->second;
        bool referenced = n->referenceId() != 0;
        bool hidden = outliner::hiddenInHierarchy(g, id);
        bool kept = mKept.contains(id);
        const scene::instancing::Kind shares = scene::instancing::kind(g, id);
        // Instances and references show the shared-data glyph and an italic name; their source stays as it is.
        const bool instanced = shares == scene::instancing::Kind::Instance || shares == scene::instancing::Kind::Reference;
        QString iconName = instanced ? QString("components") : QString::fromStdString(outliner::iconName(*n));
        const bool flagged = flagLights && scene::lights::isPlaceholder(*n);
        const bool tinted = tint && marks.own && marks.own->severity >= *tint;
        QString style = iconName + (referenced ? "/r" : "") + (hidden ? "/h" : "") + (kept ? "/k" : "") + (instanced ? "/i" : "") +
                        (flagged ? "/f" : "") + marks.key() + (tinted ? "/t" : "") +
                        (rowIssues ? QString("/v%1").arg(dx::version()) : QString());
        using outlinerStates::Id;
        using outlinerStates::Value;
        const uint32_t states = outlinerStates::packed(g, id);
        if (outlinerStates::unpack(states, Id::Visibility) == Value::On)
            style += "/o";
        for (int s = int(Id::Visibility) + 1; s < outlinerStates::kCount; ++s)
            if (const Value v = outlinerStates::unpack(states, Id(s)); v == Value::On || v == Value::Inherited)
                style += QString("/%1%2").arg(outlinerStates::def(Id(s)).key, v == Value::On ? "" : "+");
        const bool leftOut = iso && !iso->shows(id) && n->type().dag;
        if (leftOut)
            style += "/l";
        const QString note = QString::fromStdString(scene::objectNotes::of(*n));
        if (!note.isEmpty())
            style += "/n" + note;
        const QString load = loadText(id, item);
        if (!load.isEmpty())
            style += "/p" + load;
        if (item->data(0, kStyleRole).toString() == style)
            continue;
        item->setData(0, kStyleRole, style);
        item->setData(0, kLoadRole, load);
        item->setData(0, kStatesRole, states);
        item->setData(0, kLeftOutRole, leftOut && !hidden);
        item->setData(0, kNoteRole, note);
        item->setData(0, kIssueRole, marks.own ? QVariant(int(marks.own->severity) * 2 + (marks.own->blocking ? 1 : 0)) : QVariant());
        item->setData(0, kIssueCountRole, rowIssues ? int(rowIssues->size()) : 0);
        RowIssues iconMarks = marks;
        iconMarks.own.reset();
        item->setIcon(0, rowIcon(iconName, referenced, hidden || leftOut, flagged, iconMarks));
        QFont f = item->font(0);
        f.setItalic(referenced || instanced);
        item->setFont(0, f);
        if (instanced)
        {
            const scene::NodeId src = scene::instancing::source(g, id);
            item->setToolTip(0, QString::fromStdString(g.fullPath(id) + "\n" + scene::instancing::kindName(shares) + " of " +
                                                       (src ? g.fullPath(src) : std::string("?"))));
        }
        else
        {
            const std::string& doc = n->type().doc;
            item->setToolTip(0, QString::fromStdString(g.fullPath(id) + "\n" + n->type().name + (doc.empty() ? "" : "\n" + doc) +
                                                       (flagged ? "\nPlaceholder: no light extension renders this light." : "")));
        }
        if (load == kProxyText)
            item->setToolTip(0, item->toolTip(0) + "\nShown as a proxy. Click Proxy to change how much is loaded.");
        else if (load == kUnloadedText)
            item->setToolTip(0, item->toolTip(0) + "\nUnloaded, shown as a box. Click Unloaded to change how much is loaded.");
        else if (!load.isEmpty())
            item->setToolTip(0, item->toolTip(0) + "\nBelow it: " + load + ".");
        if (!note.isEmpty())
            item->setToolTip(0, item->toolTip(0) + "\n\n" + note);
        if (leftOut && !hidden)
            item->setToolTip(0, item->toolTip(0) + "\nLeft out of Isolate Select in the active view.");
        if (rowIssues)
            item->setToolTip(0, item->toolTip(0) + "\n\n" + issues::lines(*rowIssues));
        QColor c = hidden || kept || leftOut ? themeShade(100) : referenced ? themeShade(150) : normal;
        if (tinted)
            c = issues::color(marks.own->severity);
        item->setForeground(0, c);
    }
}

void Outliner::setFilter(outliner::Filter filter)
{
    mFilter = std::move(filter);
    rebuild();
}

void Outliner::selectMatches(Qt::KeyboardModifiers mods)
{
    if (mFilter.empty() || !mFilter.valid())
        return;
    const scene::Graph& g = scene::Graph::current();
    const std::set<scene::NodeId> matched = outliner::filterRows(g, mFilter).matched;
    if (matched.empty())
        return;
    const scene::isolation::Set* iso = scene::isolation::active();
    std::vector<scene::NodeId> ids;
    for (scene::NodeId id : outliner::hierarchyNodes(g))
        if (matched.contains(id) && (!iso || iso->shows(id)))
            ids.push_back(id);
    if (ids.empty())
        return log::warn("Select Matches: none of the matches are in the isolated view");
    json call = {{"args", namesOf(ids)}};
    if (mods & Qt::ControlModifier)
        call["toggle"] = true;
    else if (mods & Qt::ShiftModifier)
        call["add"] = true;
    runUi("select", call);
}

void Outliner::applyFilter()
{
    LILA_ZONE();

    mKept.clear();
    if (mFilter.empty() || !mFilter.valid())
        return;
    scene::Graph& g = scene::Graph::current();
    outliner::FilterRows rows = outliner::filterRows(g, mFilter);
    mKept = std::move(rows.kept);
    for (auto& [id, item] : mItems)
        item->setHidden(!rows.matched.contains(id) && !mKept.contains(id));
    // Opened without being remembered in mExpanded, so clearing the filter folds the rows back as they were.
    for (scene::NodeId id : rows.matched)
        for (scene::NodeId p = g.parent(id); p != scene::kNoNode; p = g.parent(p))
            if (auto it = mItems.find(p); it != mItems.end())
                it->second->setExpanded(true);
    for (int i = 0; i < topLevelItemCount(); ++i)
    {
        QTreeWidgetItem* top = topLevelItem(i);
        if (top->data(0, kSetRole).isValid())
        {
            const scene::Node* set = g.node(top->data(0, kSetRole).toULongLong());
            top->setHidden(!set || !mFilter.matches(set->name(), g.fullPath(set->id()), &set->type()));
        }
        else if (top->data(0, kUnloadedRefRole).isValid())
            top->setHidden(true);
        else if (top->data(0, kSourceRole).isValid())
        {
            bool any = false;
            for (int r = 0; r < top->childCount(); ++r)
            {
                const std::string label = top->child(r)->text(0).toStdString();
                const bool match = mFilter.matches(label, label, nullptr);
                top->child(r)->setHidden(!match);
                any |= match;
            }
            top->setHidden(!any);
            if (any)
                top->setExpanded(true);
        }
    }
}

void Outliner::syncSelectionFromScene()
{
    mSyncing = true;
    const auto& sel = scene::Graph::current().selection();
    for (QTreeWidgetItemIterator it(this); *it; ++it)
    {
        if (const outliner::RowSource* src = rowSource(*it); src && (*it)->data(0, kSourceRowRole).isValid())
        {
            (*it)->setSelected(src->current && src->current() == (*it)->data(0, kSourceRowRole).toString().toStdString());
            continue;
        }
        auto id = (*it)->data(0, kIdRole).toULongLong();
        (*it)->setSelected(id && std::find(sel.begin(), sel.end(), id) != sel.end());
    }
    shadeAncestors();
    mSyncing = false;
}

void Outliner::shadeAncestors()
{
    scene::Graph& g = scene::Graph::current();
    const std::set<scene::NodeId> chain = outliner::selectionAncestors(g, g.selection());
    // Part way from the list toward the selection colour, so the chain reads as tied to the selection in every theme.
    const QColor base = themeColor("base"), sel = themeColor("highlight");
    constexpr double kToward = 0.45;
    const QBrush shade(QColor::fromRgbF(float(base.redF() + (sel.redF() - base.redF()) * kToward),
                                        float(base.greenF() + (sel.greenF() - base.greenF()) * kToward),
                                        float(base.blueF() + (sel.blueF() - base.blueF()) * kToward)));
    for (auto& [id, item] : mItems)
    {
        const QVariant want = chain.contains(id) ? QVariant(shade) : QVariant();
        if (item->data(0, Qt::BackgroundRole) != want)
            for (int c = 0; c < item->columnCount(); ++c)
                item->setData(c, Qt::BackgroundRole, want);
    }
}

void Outliner::pushSelectionToScene()
{
    if (mSyncing)
        return;
    if (mDragSelecting)
    {
        mSelectionPending = true;
        return;
    }
    // Selection order matters (parent, parent chain, constraints). Qt's selectedItems() isn't click order, so keep
    // the scene's existing order and append whatever was newly selected.
    scene::Graph& g = scene::Graph::current();
    std::vector<scene::NodeId> picked;
    for (QTreeWidgetItem* item : selectedItems())
        if (scene::NodeId id = item->data(0, kIdRole).toULongLong())
            picked.push_back(id);
    std::vector<scene::NodeId> ordered;
    for (scene::NodeId id : g.selection())
        if (std::find(picked.begin(), picked.end(), id) != picked.end())
            ordered.push_back(id);
    for (scene::NodeId id : picked)
        if (std::find(ordered.begin(), ordered.end(), id) == ordered.end())
            ordered.push_back(id);
    json names = namesOf(ordered);
    try
    {
        if (names.empty())
            ops::execute("select", {{"clear", true}}, CallSource::UI);
        else
            ops::execute("select", {{"args", names}}, CallSource::UI);
    }
    catch (const CommandError& e)
    {
        log::error("{}", e.what());
    }
}

void Outliner::revealSelected()
{
    reveal(scene::Graph::current().selection(), QAbstractItemView::PositionAtCenter);
}

void Outliner::reveal(const std::vector<scene::NodeId>& ids, QAbstractItemView::ScrollHint hint)
{
    scene::Graph& g = scene::Graph::current();
    QTreeWidgetItem* first = nullptr;
    for (scene::NodeId id : ids)
    {
        auto it = mItems.find(id);
        if (it == mItems.end())
            continue;
        for (scene::NodeId p : outliner::ancestors(g, id))
            if (auto pit = mItems.find(p); pit != mItems.end())
            {
                pit->second->setExpanded(true);
                mExpanded.insert(p);
            }
        if (!first)
            first = it->second;
    }
    if (first)
        scrollToItem(first, hint);
}

void Outliner::renameSelected()
{
    scene::Graph& g = scene::Graph::current();
    if (g.selection().empty())
        return;
    auto it = mItems.find(g.selection().front());
    if (it == mItems.end() || !(it->second->flags() & Qt::ItemIsEditable))
        return;
    revealSelected();
    setCurrentItem(it->second, 0, QItemSelectionModel::NoUpdate);
    editItem(it->second, 0);
}

void Outliner::expandEverything()
{
    for (auto& [id, item] : mItems)
        if (item->childCount())
            mExpanded.insert(id);
    expandAll();
}

void Outliner::collapseEverything()
{
    collapseAll();
    mExpanded.clear();
}

void Outliner::showContextMenu(const QPoint& pos)
{
    scene::Graph& g = scene::Graph::current();
    QTreeWidgetItem* clickedItem = itemAt(pos);
    QMenu menu(this);
    menu.setToolTipsVisible(true);

    if (clickedItem && (clickedItem->data(0, kSetRole).isValid() || clickedItem->data(0, kSetMemberRole).isValid()))
    {
        showSetMenu(clickedItem, viewport()->mapToGlobal(pos));
        return;
    }
    if (const outliner::RowSource* src = rowSource(clickedItem))
    {
        if (src->menu && clickedItem->data(0, kSourceRowRole).isValid())
        {
            src->menu(&menu, clickedItem->data(0, kSourceRowRole).toString().toStdString());
            menu.exec(viewport()->mapToGlobal(pos));
        }
        return;
    }
    if (clickedItem && clickedItem->data(0, kUnloadedRefRole).isValid())
    {
        if (const io::Reference* r = io::refs::find(clickedItem->data(0, kUnloadedRefRole).toString().toStdString()))
            addReferenceItems(&menu, *r);
        menu.exec(viewport()->mapToGlobal(pos));
        return;
    }

    scene::NodeId clicked = clickedItem ? scene::NodeId(clickedItem->data(0, kIdRole).toULongLong()) : scene::kNoNode;
    const std::vector<scene::NodeId> targets = outliner::menuTargets(clicked, selectedIds());
    // Actions work on the selection, so a click outside it selects the clicked row first, when the item runs.
    auto run = [targets](const json& target) {
        scene::Graph& g = scene::Graph::current();
        std::vector<scene::NodeId> sel = g.selection();
        std::vector<scene::NodeId> want = targets;
        std::sort(sel.begin(), sel.end());
        std::sort(want.begin(), want.end());
        if (!want.empty() && sel != want)
            runUi("select", {{"args", namesOf(targets)}});
        actions::run(target);
    };

    bool any = !targets.empty();
    bool anyParented = false, anyGroup = false, anyTransform = false, anyMesh = false, anyChildren = false, anyShared = false;
    std::vector<uint32_t> refIds;
    for (scene::NodeId id : targets)
    {
        scene::Node* n = g.node(id);
        if (!n)
            continue;
        anyParented |= g.parent(id) != scene::kNoNode;
        anyGroup |= n->type().name == "transform" && !g.children(id).empty();
        anyTransform |= n->type().isA("transform");
        anyMesh |= n->type().isA("mesh");
        anyShared |= scene::instancing::kind(g, id) != scene::instancing::Kind::None;
        anyChildren |= !g.children(id).empty();
        if (const io::Reference* r = io::refs::of(id); r && std::find(refIds.begin(), refIds.end(), r->id) == refIds.end())
            refIds.push_back(r->id);
    }
    auto item = [&](const std::string& id, bool enabled = true, const QString& label = {}) {
        if (QAction* a = addItem(&menu, id, run, label))
            a->setEnabled(enabled);
    };

    item("select.hierarchy", any && anyChildren);
    item("select.children", any && anyChildren);
    item("viewport.frameSelected", any, "Frame in Viewport");
    item("outliner.revealSelected", any);
    if (io::undoRecord::recording())
        menu.addAction(icon("history"), "Bring Back from History...", [] { bringBack::open(); });
    menu.addSeparator();
    item("outliner.rename", targets.size() == 1 && clickedItem && (clickedItem->flags() & Qt::ItemIsEditable));
    item("outliner.note", std::any_of(targets.begin(), targets.end(), [&](scene::NodeId id) {
             const scene::Node* n = g.node(id);
             return n && !n->referenceId();
         }));
    item("edit.duplicate", any);
    item("edit.instance", anyMesh);
    if (anyShared)
    {
        item("edit.makeUnique");
        item("select.instances");
        item("select.instanceSource");
    }
    if (QAction* del = menu.addAction("Delete", [run] { run(json{{"command", "delete"}}); }))
        del->setEnabled(any);
    menu.addSeparator();
    item("edit.group", any);
    item("edit.ungroup", anyGroup);
    item("edit.unparent", anyParented);
    QAction* parentTo = menu.addAction("Parent To...", [this, targets] {
        scene::Graph& g = scene::Graph::current();
        std::set<scene::NodeId> excluded(targets.begin(), targets.end());
        for (scene::NodeId t : targets)
            for (scene::NodeId d : g.descendants(t))
                excluded.insert(d);
        QStringList candidates;
        for (QTreeWidgetItemIterator it(this); *it; ++it)
            if (scene::NodeId id = (*it)->data(0, kIdRole).toULongLong(); id && !excluded.contains(id))
                candidates << (*it)->text(0);
        bool ok = false;
        QString parentName = QInputDialog::getItem(this, "Parent To", "Parent", candidates, 0, true, &ok);
        if (!ok || parentName.isEmpty())
            return;
        json args = namesOf(targets);
        args.push_back(parentName.toStdString());
        actions::run(json{{"command", "parent"}, {"args", {{"args", args}}}});
    });
    parentTo->setEnabled(any);
    menu.addSeparator();
    if (any)
        outlinerStates::fillMenu(&menu, targets);
    menu.addSeparator();
    if (anyTransform)
    {
        item("modify.freezeTransforms");
        item("modify.centerPivot");
    }
    if (anyMesh)
    {
        item("mesh.bakeModifierStack");
        QMenu* mats = nullptr;
        for (scene::NodeId id : g.nodes())
            if (scene::Node* m = g.node(id); m && m->type().name == "material")
            {
                if (!mats)
                    mats = menu.addMenu("Assign Material");
                std::string name = m->path();
                mats->addAction(QString::fromStdString(m->name()), [run, name, targets] {
                    json args = namesOf(targets);
                    args.insert(args.begin(), name);
                    run(json{{"command", "assignMaterial"}, {"args", {{"args", args}}}});
                });
            }
    }
    if (anyTransform || anyMesh)
        menu.addSeparator();
    for (uint32_t refId : refIds)
        if (const io::Reference* r = referenceById(refId))
        {
            QMenu* sub = menu.addMenu(icon("link"), QString::fromStdString(refIds.size() == 1 ? "Reference" : "Reference " + r->ns));
            addReferenceItems(sub, *r);
        }
    if (!refIds.empty())
        menu.addSeparator();
    for (const auto& [owner, fill] : menuSections())
        fill(&menu, targets);
    auto plain = [](const json& target) { actions::run(target); };
    addItem(&menu, "outliner.expandAll", plain);
    addItem(&menu, "outliner.collapseAll", plain);
    menu.addSeparator();
    item("outliner.copyName", any);
    item("outliner.copyPath", any);
    menu.exec(viewport()->mapToGlobal(pos));
}

void revealSelectionInOutliners()
{
    for (Outliner* o : gOutliners)
        if (o->isVisible())
            o->revealSelected();
}

void revealInOutliners(const std::vector<scene::NodeId>& ids)
{
    for (Outliner* o : gOutliners)
        if (o->isVisible())
            o->reveal(ids);
}

namespace
{
constexpr const char* kSplitPref = "/outliner/split";
constexpr const char* kSecondPref = "/outliner/second";

/** Clicking into it selects all of it, so typing replaces the filter; Esc clears it. */
class FilterEdit : public QLineEdit
{
public:
    using QLineEdit::QLineEdit;

protected:
    void focusInEvent(QFocusEvent* e) override
    {
        QLineEdit::focusInEvent(e);
        // After the click that focused it has placed the cursor.
        if (e->reason() == Qt::MouseFocusReason)
            QTimer::singleShot(0, this, [this] { selectAll(); });
    }
    void keyPressEvent(QKeyEvent* e) override
    {
        if (e->key() == Qt::Key_Escape && !text().isEmpty())
            return clear();
        if ((e->key() == Qt::Key_Return || e->key() == Qt::Key_Enter) && onEnter)
        {
            e->accept();
            return onEnter(e->modifiers());
        }
        QLineEdit::keyPressEvent(e);
    }

public:
    std::function<void(Qt::KeyboardModifiers)> onEnter;
};

const char* kFilterSyntax = "Filter the outliner by name. Matches keep their parents, dimmed.\n"
                            "  pCube*  ?  [a-c]  [!0-9]   wildcards over the whole name\n"
                            "  cube sphere  or  cube, sphere   any of the terms\n"
                            "  !*Shape   leaves out what matches\n"
                            "  type:mesh   that type or one derived from it\n"
                            "  |rig|*   a term with | matches the full path\n"
                            "Case is ignored. Esc clears.\n\n"
                            "Enter selects the matches, Shift+Enter adds them, Ctrl+Enter toggles them.";

std::optional<bool> outlinerActionState(const std::string& id)
{
    return viewportActionState(id, nullptr);
}

/** The ... menu: every iconBars::kOutliner item as a labelled row, menus as submenus. */
void fillOutlinerMore(QMenu* menu)
{
    menu->clear();
    bool pendingSeparator = false;
    for (const iconBars::Item* item : iconBars::itemsIn(iconBars::kOutliner))
    {
        if (item->kind == iconBars::Kind::Separator)
        {
            pendingSeparator = !menu->isEmpty();
            continue;
        }
        if (pendingSeparator)
            menu->addSeparator();
        pendingSeparator = false;
        if (item->kind == iconBars::Kind::Menu)
        {
            const Action* a = item->action.empty() ? nullptr : actions::find(item->action);
            const QString title = QString::fromStdString(!item->label.empty() ? item->label : a ? a->label : item->id);
            QMenu* sub = menu->addMenu(icon(QString::fromStdString(item->icon)), title);
            if (item->fill)
                item->fill(sub);
            else
                iconBars::addActionRows(sub, item->menuActions, outlinerActionState);
            continue;
        }
        iconBars::addActionRows(menu, {item->action}, outlinerActionState);
        if (QAction* added = menu->actions().isEmpty() ? nullptr : menu->actions().back())
        {
            QString text = item->label.empty() ? added->text().section('\t', 0, 0) : QString::fromStdString(item->label);
            // Shown as text, not setShortcut: a QAction shortcut would take the key from the whole window.
            if (const QString key = Hotkeys::get().keyFor(item->action); !key.isEmpty())
                text += '\t' + key;
            added->setText(text);
            if (!item->icon.empty())
                added->setIcon(icon(QString::fromStdString(item->icon)));
        }
    }
    menu->setToolTipsVisible(true);
}

QToolButton* outlinerMenuButton(QWidget* parent, const char* iconName, const QString& tip, const char* objectName)
{
    auto* b = new QToolButton(parent);
    b->setObjectName(objectName);
    b->setAutoRaise(true);
    b->setIcon(icon(iconName));
    b->setToolTip(tip);
    b->setPopupMode(QToolButton::InstantPopup);
    b->setMenu(new QMenu(b));
    b->menu()->setToolTipsVisible(true);
    return b;
}

/** Shown while the active view isolates; a click ends it. */
QWidget* isolationBanner(QWidget* parent)
{
    auto* b = new QPushButton(icon("focus-2"), "Isolated", parent);
    b->setObjectName("outlinerIsolated");
    b->setToolTip("<b>Isolated</b><br>The active view shows only part of the scene. Click to show everything.");
    b->setFocusPolicy(Qt::NoFocus);
    auto sync = [b] {
        const scene::isolation::Set* iso = scene::isolation::active();
        b->setVisible(iso && iso->active());
    };
    QObject::connect(b, &QPushButton::clicked, b, [] { scene::isolation::clearActive(); });
    const int listener = scene::isolation::addChangeListener([b, sync] { QTimer::singleShot(0, b, sync); });
    QObject::connect(b, &QObject::destroyed, [listener] { scene::isolation::removeChangeListener(listener); });
    sync();
    return b;
}

/**
 * An outliner under its filter row: the filter field and its options; the first pane also carries + (new groups and
 * sets) and ... (the rarer outliner actions, extension items included).
 */
/** The filter row, then the tree. trailing, when given, ends the filter row. */
QWidget* filteredOutliner(QWidget* parent, bool primary, QWidget* trailing = nullptr)
{
    auto* pane = new QWidget(parent);
    auto* v = new QVBoxLayout(pane);
    v->setContentsMargins(0, 0, 0, 0);
    v->setSpacing(4);
    auto* row = new QHBoxLayout();
    row->setContentsMargins(0, 0, 0, 0);
    row->setSpacing(2);
    auto* edit = new FilterEdit(pane);
    edit->setObjectName("outlinerFilter");
    edit->setPlaceholderText("Filter");
    edit->setClearButtonEnabled(true);
    edit->addAction(icon("search"), QLineEdit::LeadingPosition);
    edit->setToolTip(kFilterSyntax);
    completion::attachSceneFilter(edit);
    row->addWidget(edit, 1);

    auto* options = outlinerMenuButton(pane, "filter", "<b>Filter Options</b><br>Regular expressions and what the outliner lists.",
                                       "outlinerFilterOptions");
    QAction* regex = options->menu()->addAction("Regular Expressions");
    regex->setObjectName("outlinerRegex");
    regex->setCheckable(true);
    regex->setToolTip("Each space separated term is a regex searched in the name (in the full path when it holds \\|). "
                      "! and type: still apply.");
    QAction* selectMatches = options->menu()->addAction("Select Matches\tEnter");
    selectMatches->setObjectName("outlinerSelectMatches");
    options->menu()->addSeparator();
    QMenu* listMenu = options->menu();
    QList<QAction*> fixed = listMenu->actions();
    QObject::connect(listMenu, &QMenu::aboutToShow, listMenu, [listMenu, fixed] {
        for (QAction* a : listMenu->actions())
            if (!fixed.contains(a))
            {
                listMenu->removeAction(a);
                a->deleteLater();
            }
        iconBars::addActionRows(listMenu, {"#Show", "outliner.toggleSets", "outliner.toggleFlagPlaceholderLights"}, outlinerActionState);
    });
    row->addWidget(options);

    if (primary)
    {
        row->addSpacing(4);
        auto* add = outlinerMenuButton(pane, "plus", "<b>New</b><br>Group the selection, or make an empty group or a set.", "outlinerAdd");
        // Filled on open: the sets actions register after the Outliner is built.
        QObject::connect(add->menu(), &QMenu::aboutToShow, add, [m = add->menu()] {
            m->clear();
            iconBars::addActionRows(m, {"edit.group", "create.emptyGroup", "", "sets.create", "sets.createQuickSelect"},
                                    outlinerActionState);
        });
        row->addWidget(add);
        auto* more = outlinerMenuButton(pane, "dots", "<b>More</b><br>Rename, naming, expand and collapse, copy names.", "outlinerMore");
        QObject::connect(more->menu(), &QMenu::aboutToShow, more, [m = more->menu()] { fillOutlinerMore(m); });
        row->addWidget(more);
    }
    if (trailing)
    {
        trailing->setParent(pane);
        row->addWidget(trailing);
    }
    v->addLayout(row);
    v->addWidget(isolationBanner(pane));
    auto* tree = new Outliner(pane);
    v->addWidget(tree, 1);

    auto* debounce = new QTimer(pane);
    debounce->setSingleShot(true);
    debounce->setInterval(120);
    auto apply = [edit, regex, options, tree] {
        outliner::Filter f(edit->text().toStdString(), regex->isChecked());
        achievementRules::outlinerFilter(edit->text().toStdString());
        edit->setToolTip(f.valid() ? QString(kFilterSyntax) : QString::fromStdString(f.error()) + "\n\n" + kFilterSyntax);
        options->setIcon(icon(regex->isChecked() ? "regex" : "filter"));
        tree->setFilter(std::move(f));
    };
    QObject::connect(debounce, &QTimer::timeout, pane, apply);
    QObject::connect(edit, &QLineEdit::textChanged, debounce, qOverload<>(&QTimer::start));
    QObject::connect(regex, &QAction::toggled, pane, apply);
    auto select = [debounce, apply, tree](Qt::KeyboardModifiers mods) {
        // Enter can beat the debounce, so the tree may still hold the filter from before the last keys.
        if (debounce->isActive())
        {
            debounce->stop();
            apply();
        }
        tree->selectMatches(mods);
    };
    edit->onEnter = [select, tree](Qt::KeyboardModifiers mods) {
        select(mods);
        // Hotkeys act on the new selection instead of typing in the field.
        if (!(mods & (Qt::ShiftModifier | Qt::ControlModifier)))
            tree->setFocus();
    };
    QObject::connect(selectMatches, &QAction::triggered, pane, [select] { select(Qt::NoModifier); });
    QObject::connect(listMenu, &QMenu::aboutToShow, pane,
                     [edit, selectMatches] { selectMatches->setEnabled(!edit->text().trimmed().isEmpty()); });
    return pane;
}
} // namespace

OutlinerPanel::OutlinerPanel(QWidget* parent) : QWidget(parent)
{
    // Keys over any part of the panel (its filter row, the gap below the rows) are the outliner's, not the focused viewport's.
    setProperty("hotkeyContext", "outliner");
    setProperty("hotkeyHover", true);
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    auto* split = new GripSplitter(this);

    auto* toggle = new QToolButton;
    toggle->setObjectName("outlinerSplit");
    toggle->setAutoRaise(true);
    toggle->setCheckable(true);
    toggle->setIcon(icon("layout-rows"));
    toggle->setToolTip("<b>Second Outliner</b><br>A second outliner below this one, with its own filter.");
    auto* close = new QToolButton;
    close->setObjectName("outlinerCloseSecond");
    close->setAutoRaise(true);
    close->setIcon(icon("x"));
    close->setToolTip("<b>Close</b><br>Close the second outliner.");

    split->addWidget(filteredOutliner(split, true, toggle));
    QWidget* second = filteredOutliner(split, false, close);
    split->addWidget(second);
    split->setCollapsible(0, false);
    split->setCollapsible(1, false);
    split->setStretchFactor(0, 1);
    split->setStretchFactor(1, 0);
    layout->addWidget(split);

    QList<int> sizes{1, 1};
    json saved = PrefStore::get().value("general", kSplitPref, json());
    if (saved.is_array() && saved.size() == 2 && saved[0].is_number_integer() && saved[1].is_number_integer() && saved[1].get<int>() > 0)
        sizes = {std::max(1, saved[0].get<int>()), saved[1].get<int>()};
    split->setSizes(sizes);
    auto show = [split, second, toggle, sizes](bool on) {
        second->setVisible(on);
        QSignalBlocker block(toggle);
        toggle->setChecked(on);
        // A fresh split takes half the height.
        if (on && split->sizes().value(1) <= 0)
            split->setSizes(sizes);
        PrefStore::get().set("general", kSecondPref, on);
    };
    show(PrefStore::get().value<bool>("general", kSecondPref, false));
    connect(toggle, &QToolButton::toggled, this, show);
    connect(close, &QToolButton::clicked, this, [show] { show(false); });
    connect(split, &QSplitter::splitterMoved, this, [split] {
        QList<int> s = split->sizes();
        if (s.size() == 2)
            PrefStore::get().set("general", kSplitPref, json::array({s[0], s[1]}));
    });
}
} // namespace lila::ui

namespace lila::ui::outliner
{
uint64_t addLoadMenu(LoadStateMenu menu)
{
    static uint64_t next = 0;
    const uint64_t id = ++next;
    loadMenus()[id] = std::move(menu);
    return id;
}

uint64_t addLoadMenu(ext::Context& ctx, LoadStateMenu menu)
{
    const uint64_t id = addLoadMenu(std::move(menu));
    return ctx.track("outlinerLoadMenu:" + std::to_string(id), [id] { loadMenus().erase(id); });
}

uint64_t addMenuSection(ext::Context& ctx, MenuSection fill)
{
    static uint64_t next = 0;
    const uint64_t id = ++next;
    menuSections()[id] = std::move(fill);
    return ctx.track("outlinerMenu:" + std::to_string(id), [id] { menuSections().erase(id); });
}

void addRowSource(RowSource source)
{
    std::erase_if(rowSources(), [&](const RowSource& s) { return s.id == source.id; });
    rowSources().push_back(std::move(source));
    refreshRowSources();
}

void refreshRowSources()
{
    for (Outliner* o : gOutliners)
        o->scheduleRebuild();
}
} // namespace lila::ui::outliner
