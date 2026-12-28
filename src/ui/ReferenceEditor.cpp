#include "ui/ReferenceEditor.h"

#include "ops/Command.h"
#include "core/Log.h"
#include "core/PrefStore.h"
#include "core/Workspace.h"
#include "io/FileTranslators.h"
#include "io/References.h"
#include "ui/ReferenceStatesUi.h"
#include "io/SceneFile.h"
#include "scene/Graph.h"
#include "ui/Controls.h"
#include "ui/FileDialog.h"
#include "ui/Icons.h"
#include "ui/Theme.h"

#include <QApplication>
#include <QClipboard>
#include <QFileDialog>
#include <QDir>
#include <QFileInfo>
#include <QFileSystemWatcher>
#include <QHBoxLayout>
#include <QMenu>
#include <QMessageBox>
#include <QPainter>
#include <QShortcut>
#include <QStyledItemDelegate>
#include <QToolButton>
#include <QTimer>
#include <QTreeWidget>
#include <QVBoxLayout>

#include <vector>

namespace lila::ui
{
using json = nlohmann::json;

namespace
{
enum Role
{
    PathRole = Qt::UserRole,
    LoadedRole,
    ProxyRole,
    EditsRole,
    ChangedRole,
};

/** Two lines per reference: namespace with its state and edit count, then the file path. */
class ReferenceRow : public QStyledItemDelegate
{
public:
    using QStyledItemDelegate::QStyledItemDelegate;

    QSize sizeHint(const QStyleOptionViewItem& opt, const QModelIndex&) const override
    {
        return {opt.rect.width(), opt.fontMetrics.height() * 2 + 14};
    }

    void paint(QPainter* p, const QStyleOptionViewItem& option, const QModelIndex& index) const override
    {
        QStyleOptionViewItem opt = option;
        initStyleOption(&opt, index);
        const QWidget* w = opt.widget;
        QStyle* style = w ? w->style() : QApplication::style();
        style->drawPrimitive(QStyle::PE_PanelItemViewItem, &opt, p, w);

        p->save();
        p->setFont(opt.font);
        // The painter's metrics, not opt.fontMetrics: they disagree on high-DPI screens and the texts then overlap.
        const QFontMetrics fm = p->fontMetrics();
        const QRect r = opt.rect.adjusted(8, 6, -8, -6);
        const int lineH = fm.height();
        const QRect top(r.left(), r.top(), r.width(), lineH), bottom(r.left(), r.bottom() - lineH + 1, r.width(), lineH);
        const bool loaded = index.data(LoadedRole).toBool();

        // Right side of the first line: state tags, then the edit count.
        const int edits = index.data(EditsRole).toInt();
        int right = top.right();
        if (edits > 0)
        {
            const QString editText = edits == 1 ? "1 edit" : QString("%1 edits").arg(edits);
            p->setPen(themeColor("dimText"));
            p->drawText(top, Qt::AlignRight | Qt::AlignVCenter, editText);
            right -= fm.horizontalAdvance(editText) + 12;
        }
        if (index.data(ChangedRole).toBool())
        {
            const QString t = "Changed on disk";
            p->setPen(themeColor("statusWarning"));
            p->drawText(QRect(top.left(), top.top(), right - top.left(), lineH), Qt::AlignRight | Qt::AlignVCenter, t);
            right -= fm.horizontalAdvance(t) + 12;
        }
        if (!loaded)
        {
            const QString t = index.data(ProxyRole).toBool() ? "Proxy" : "Unloaded";
            p->setPen(themeColor("dimText"));
            p->drawText(QRect(top.left(), top.top(), right - top.left(), lineH), Qt::AlignRight | Qt::AlignVCenter, t);
            right -= fm.horizontalAdvance(t) + 12;
        }

        QFont bold = opt.font;
        bold.setWeight(QFont::DemiBold);
        p->setFont(bold);
        p->setPen(themeColor(loaded ? "text" : "dimText"));
        const QFontMetrics bm = p->fontMetrics();
        const QRect nameRect(top.left(), top.top(), std::max(0, right - top.left()), lineH);
        p->drawText(nameRect, Qt::AlignLeft | Qt::AlignVCenter, bm.elidedText(index.data(Qt::DisplayRole).toString(), Qt::ElideRight, nameRect.width()));

        // File name first, so the folder is what gets elided.
        const QFileInfo file(index.data(PathRole).toString());
        p->setFont(opt.font);
        p->setPen(themeColor(loaded ? "text" : "dimText"));
        const QString name = fm.elidedText(file.fileName(), Qt::ElideMiddle, bottom.width());
        QRect drawn;
        p->drawText(bottom, Qt::AlignLeft | Qt::AlignVCenter, name, &drawn);
        const int folderLeft = drawn.right() + 10;
        if (folderLeft < bottom.right())
        {
            const QRect folderRect(folderLeft, bottom.top(), bottom.right() - folderLeft, lineH);
            p->setPen(themeColor("dimText"));
            p->drawText(folderRect, Qt::AlignLeft | Qt::AlignVCenter,
                        fm.elidedText(QDir::toNativeSeparators(file.path()), Qt::ElideMiddle, folderRect.width()));
        }
        p->restore();
    }
};
} // namespace

ReferenceEditor::ReferenceEditor(QWidget* parent) : QWidget(parent)
{
    auto* v = new QVBoxLayout(this);
    v->setContentsMargins(4, 4, 4, 4);
    v->setSpacing(4);
    auto* buttons = new QHBoxLayout;
    buttons->setSpacing(2);
    std::vector<QWidget*> needSelection;
    auto button = [&](const char* label, const QString& tip, std::function<void()> fn) {
        auto* b = new QToolButton(this);
        b->setText(label);
        b->setToolTip(tip);
        controls::setRole(b, "push");
        connect(b, &QToolButton::clicked, this, fn);
        buttons->addWidget(b);
        return b;
    };
    button("Create...", "<b>Create Reference</b><br>Reference a scene or mesh file, such as Lila, Maya, Blender, FBX, glTF or OBJ.", [this] { createReferenceDialog(this); });
    buttons->addSpacing(10);
    needSelection.push_back(button("Reload", "<b>Reload</b><br>Read the selected references from disk again.",
                                   [this] { runOnSelected("reloadReference"); }));
    needSelection.push_back(button("Full", "<b>Load Full</b><br>Load the selected references as real objects you can edit.",
                                   [this] { runOnSelected("referenceState", {{"state", "full"}}); }));
    needSelection.push_back(button("Proxy", "<b>Show Proxy</b><br>Show the selected references as a simplified copy, for display only.",
                                   [this] { runOnSelected("referenceState", {{"state", "proxy"}}); }));
    needSelection.push_back(button("Unload", "<b>Unload</b><br>Show the selected references as bounding boxes, keeping their edits.",
                                   [this] { runOnSelected("referenceState", {{"state", "unloaded"}}); }));
    buttons->addStretch(1);
    auto* more = new QToolButton(this);
    more->setIcon(icon("dots"));
    more->setToolTip("<b>More</b><br>Import or remove the selected references.");
    more->setPopupMode(QToolButton::InstantPopup);
    auto* moreMenu = new QMenu(more);
    moreMenu->setToolTipsVisible(true);
    moreMenu->addAction("Import Objects", this, [this] { runOnSelected("importReference"); })
        ->setToolTip("Make the selected references' objects part of this scene and drop the reference.");
    moreMenu->addAction(icon("trash"), "Remove Reference", this, [this] { removeSelected(); })
        ->setToolTip("Remove the selected references and their objects. Del.");
    more->setMenu(moreMenu);
    buttons->addWidget(more);
    needSelection.push_back(more);
    v->addLayout(buttons);

    mTree = new QTreeWidget(this);
    mTree->setColumnCount(1);
    mTree->setHeaderHidden(true);
    mTree->setRootIsDecorated(false);
    mTree->setUniformRowHeights(true);
    mTree->setSelectionMode(QAbstractItemView::ExtendedSelection);
    mTree->setItemDelegate(new ReferenceRow(mTree));
    mTree->setMouseTracking(true);
    mTree->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(mTree, &QWidget::customContextMenuRequested, this, [this](const QPoint& pos) { showContextMenu(mTree->viewport()->mapToGlobal(pos)); });
    for (QKeySequence key : {QKeySequence(Qt::Key_Delete), QKeySequence(Qt::Key_Backspace)})
    {
        auto* del = new QShortcut(key, mTree, nullptr, nullptr, Qt::WidgetWithChildrenShortcut);
        connect(del, &QShortcut::activated, this, [this] { removeSelected(); });
    }
    setEmptyHint(mTree, "No references. Click Create to reference a file.");
    v->addWidget(mTree, 1);
    auto syncButtons = [this, needSelection] {
        const bool any = !mTree->selectedItems().isEmpty();
        for (QWidget* w : needSelection)
            w->setEnabled(any);
    };
    connect(mTree, &QTreeWidget::itemSelectionChanged, this, syncButtons);
    syncButtons();

    // Referenced files edited elsewhere either reload on their own (pref) or get flagged here.
    mWatcher = new QFileSystemWatcher(this);
    connect(mWatcher, &QFileSystemWatcher::fileChanged, this, [this](const QString& path) {
        QTimer::singleShot(300, this, [this, path] {
            json refs = ops::execute("references", json::object());
            for (const json& r : refs)
                if (QString::fromStdString(r.value("path", "")) == path)
                {
                    std::string ns = r.value("namespace", "");
                    if (PrefStore::get().value<bool>("general", "/references/autoReload", true))
                    {
                        log::info("reference {} changed on disk, reloading", ns);
                        ops::execute("reloadReference", {{"args", {ns}}}, CallSource::UI);
                    }
                    else if (!mChanged.contains(path))
                        mChanged.push_back(path);
                }
            refresh();
        });
    });

    // References change the node set, so any structural scene change is a cue to refresh.
    mListener = scene::Graph::current().addListener([this](scene::Change c, scene::NodeId) {
        if (c == scene::Change::Created || c == scene::Change::Deleted || c == scene::Change::Cleared || c == scene::Change::Reset)
            scheduleRefresh();
    });
    refresh();
}

ReferenceEditor::~ReferenceEditor()
{
    scene::Graph::current().removeListener(mListener);
}

void ReferenceEditor::scheduleRefresh()
{
    if (mQueued)
        return;
    mQueued = true;
    QTimer::singleShot(0, this, [this] {
        mQueued = false;
        if (isVisible())
            refresh();
        else
        {
            mStale = true;
            watchFiles();
        }
    });
}

void ReferenceEditor::showEvent(QShowEvent* e)
{
    QWidget::showEvent(e);
    if (mStale)
        refresh();
}

void ReferenceEditor::refresh()
{
    mStale = false;
    QStringList selected;
    for (QTreeWidgetItem* item : mTree->selectedItems())
        selected.push_back(item->text(0));
    mTree->clear();
    json refs = ops::execute("references", json::object());
    for (const json& r : refs)
    {
        auto* item = new QTreeWidgetItem(mTree);
        const QString path = QString::fromStdString(r.value("path", ""));
        const bool changed = mChanged.contains(path);
        item->setText(0, QString::fromStdString(r.value("namespace", "")));
        item->setData(0, PathRole, path);
        item->setData(0, LoadedRole, r.value("loaded", true));
        item->setData(0, ProxyRole, r.value("state", "") == "proxy");
        item->setData(0, EditsRole, int(r.value("edits", json::array()).size()));
        item->setData(0, ChangedRole, changed);
        item->setToolTip(0, QDir::toNativeSeparators(path) + (changed ? "<br>The file changed on disk. Reload to read it again." : ""));
    }
    if (!selected.isEmpty())
        for (int i = 0; i < mTree->topLevelItemCount(); ++i)
            if (selected.contains(mTree->topLevelItem(i)->text(0)))
                mTree->topLevelItem(i)->setSelected(true);
    watchFiles();
}

void ReferenceEditor::watchFiles()
{
    QStringList wanted;
    for (const io::Reference& r : io::refs::all())
        wanted.push_back(QString::fromStdString(r.path.generic_string()));
    QStringList watched = mWatcher->files();
    for (const QString& f : watched)
        if (!wanted.contains(f))
            mWatcher->removePath(f);
    // Editors often save by replacing the file, which drops it from the watch; re-adding covers that.
    for (const QString& f : wanted)
        if (!f.isEmpty() && !mWatcher->files().contains(f))
            mWatcher->addPath(f);
}

void ReferenceEditor::runOnSelected(const char* command, const json& flags)
{
    for (QTreeWidgetItem* item : mTree->selectedItems())
    {
        try
        {
            json args = flags;
            args["args"] = {item->text(0).toStdString()};
            ops::execute(command, args, CallSource::UI);
            mChanged.removeAll(item->data(0, PathRole).toString());
        }
        catch (const CommandError& e)
        {
            log::error("{}", e.what());
        }
    }
    refresh();
}

void ReferenceEditor::removeSelected()
{
    const QList<QTreeWidgetItem*> items = mTree->selectedItems();
    if (items.isEmpty())
        return;
    const QString what = items.size() == 1 ? "'" + items.front()->text(0) + "'" : QString("%1 references").arg(items.size());
    if (QMessageBox::question(this, "Remove Reference", "Remove " + what + " and its objects? This can't be undone.") != QMessageBox::Yes)
        return;
    runOnSelected("removeReference");
}

void ReferenceEditor::showContextMenu(const QPoint& globalPos)
{
    const QList<QTreeWidgetItem*> items = mTree->selectedItems();
    QMenu menu(this);
    if (items.isEmpty())
    {
        menu.addAction("Create Reference...", this, [this] { createReferenceDialog(this); });
        menu.exec(globalPos);
        return;
    }
    menu.addAction("Reload", this, [this] { runOnSelected("reloadReference"); });
    for (const referenceStates::StateAction& s : referenceStates::all())
        if (!s.call.contains("only"))
            menu.addAction(icon(s.icon), s.label, this, [this, call = s.call] { runOnSelected("referenceState", call); });
    menu.addSeparator();
    if (items.size() == 1)
    {
        const QString path = items.front()->data(0, PathRole).toString();
        menu.addAction(icon("folder-search"), "Open Containing Folder", this, [path] { fileOps::reveal(path); });
        menu.addAction(icon("copy"), "Copy Path", this, [path] { QApplication::clipboard()->setText(QDir::toNativeSeparators(path)); });
        menu.addSeparator();
    }
    menu.addAction("Import Objects", this, [this] { runOnSelected("importReference"); });
    QAction* remove = menu.addAction(icon("trash"), "Remove Reference", this, [this] { removeSelected(); });
    remove->setShortcut(QKeySequence(Qt::Key_Delete));
    remove->setShortcutVisibleInContextMenu(true);
    menu.exec(globalPos);
}

void ReferenceEditor::createReferenceDialog(QWidget* parent)
{
    QString start = Workspace::get().isOpen() ? QString::fromStdWString(Workspace::get().root().wstring()) : QString();
    const ui::fileDialog::ContextScope scope("reference", "References");
    QString file = ui::fileDialog::getOpenFileName(parent, "Create Reference", start,
                                                QString::fromStdString(io::translators::referenceFilter("Scenes and meshes")));
    if (file.isEmpty())
        return;
    try
    {
        ops::execute("createReference", {{"args", {file.toStdString()}}}, CallSource::UI);
    }
    catch (const CommandError& e)
    {
        log::error("{}", e.what());
    }
}
} // namespace lila::ui
