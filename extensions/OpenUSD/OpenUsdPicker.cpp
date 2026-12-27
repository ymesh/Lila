// File > Import USD Prims: a file's prims as a checkable tree with its variants, shown before importing it as a live stage.

#include "OpenUsd.h"
#include "lila/Actions.h"
#include "lila/FileDialog.h"
#include "lila/Menus.h"

#include <lila/Command.h>
#include <lila/Log.h>
#include <lila/OptionBox.h>

#include <QApplication>
#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QMainWindow>
#include <QPushButton>
#include <QSignalBlocker>
#include <QTimer>
#include <QTreeWidget>
#include <QTreeWidgetItemIterator>
#include <QVBoxLayout>

#include <functional>
#include <map>
#include <set>

using json = nlohmann::json;

namespace lila::usd
{
namespace
{
constexpr int kPathRole = Qt::UserRole;
/** Files with more prims than this open with only the top levels expanded. */
constexpr int kExpandAll = 300;

enum Column
{
    Name,
    Type,
    Variants,
    ColumnCount
};

QString toQString(const std::string& s) { return QString::fromStdString(s); }

class PrimPicker : public QDialog
{
public:
    PrimPicker(QWidget* parent, const std::string& file) : QDialog(parent), mFile(file)
    {
        setObjectName("usdPrimPicker");
        setWindowTitle("Import USD Prims: " + QFileInfo(toQString(file)).fileName());
        setAttribute(Qt::WA_DeleteOnClose);
        resize(760, 560);

        auto* v = new QVBoxLayout(this);
        mFilter = new QLineEdit(this);
        mFilter->setPlaceholderText("Filter");
        mFilter->setClearButtonEnabled(true);
        v->addWidget(mFilter);

        mTree = new QTreeWidget(this);
        mTree->setColumnCount(ColumnCount);
        mTree->setHeaderLabels({"Prim", "Type", "Variants"});
        mTree->setUniformRowHeights(false);
        mTree->header()->setStretchLastSection(true);
        v->addWidget(mTree, 1);

        mError = new QLabel(this);
        mError->setObjectName("error");
        mError->setWordWrap(true);
        mError->hide();
        v->addWidget(mError);

        auto* foot = new QHBoxLayout;
        mCount = new QLabel(this);
        mCount->setObjectName("count");
        foot->addWidget(mCount, 1);
        auto* buttons = new QDialogButtonBox(QDialogButtonBox::Cancel, this);
        mImport = buttons->addButton("Import", QDialogButtonBox::AcceptRole);
        mImport->setDefault(true);
        foot->addWidget(buttons);
        v->addLayout(foot);

        connect(buttons, &QDialogButtonBox::accepted, this, [this] { import(); });
        connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
        connect(mFilter, &QLineEdit::textChanged, this, [this] { filter(); });
        connect(mTree, &QTreeWidget::itemChanged, this, [this](QTreeWidgetItem*, int column) {
            // Checking a prim changes every prim below it, one signal each.
            if (column == Name)
                mRecount.start();
        });
        mRecount.setSingleShot(true);
        mRecount.setInterval(0);
        connect(&mRecount, &QTimer::timeout, this, [this] { recount(); });
        list();
        mTree->setColumnWidth(Name, 360);
        mTree->setColumnWidth(Type, 110);
    }

    ~PrimPicker() override { release(); }

private:
    /** Closes the file the backend keeps open for this window, so other programs can write to it. */
    static void release()
    {
        try
        {
            runBackend("usdFilePrims.release", Args{});
        }
        catch (const std::exception& e)
        {
            log::error("OpenUSD: {}", e.what());
        }
    }

    json variantFlag() const
    {
        json out = json::object();
        for (const auto& [path, sets] : mVariants)
            for (const auto& [set, variant] : sets)
                out[path][set] = variant;
        return out;
    }

    /** Fills the tree for the picked variants. Prims that were listed before keep their check and whether they are open. */
    void list()
    {
        std::map<QString, Qt::CheckState> checks;
        std::set<QString> closed;
        for (QTreeWidgetItemIterator it(mTree); *it; ++it)
        {
            const QString path = (*it)->data(Name, kPathRole).toString();
            checks[path] = (*it)->checkState(Name);
            if ((*it)->childCount() && !(*it)->isExpanded())
                closed.insert(path);
        }
        const bool first = checks.empty();

        Args a;
        a.positional = json::array({mFile});
        a.flags = {{"keep", true}, {"variants", variantFlag()}};
        const json listed = runBackend("usdFilePrims", a);

        const QSignalBlocker block(mTree);
        mTree->clear();
        mTotal = 0;
        std::map<std::string, std::map<std::string, std::string>> still;
        const std::string defaultPrim = listed["defaultPrim"].get<std::string>();
        std::function<void(QTreeWidgetItem*, const json&, bool)> add = [&](QTreeWidgetItem* parent, const json& p, bool checked) {
            auto* item = new QTreeWidgetItem(parent);
            const std::string path = p["path"].get<std::string>();
            const auto was = checks.find(toQString(path));
            if (was != checks.end())
                checked = was->second != Qt::Unchecked;
            item->setText(Name, toQString(p["name"].get<std::string>()));
            item->setText(Type, toQString(p["type"].get<std::string>()));
            item->setData(Name, kPathRole, toQString(path));
            item->setToolTip(Name, toQString(path) + (path == defaultPrim ? "\nThe file's default prim" : ""));
            if (path == defaultPrim)
            {
                QFont bold = item->font(Name);
                bold.setBold(true);
                item->setFont(Name, bold);
            }
            item->setFlags(Qt::ItemIsEnabled | Qt::ItemIsSelectable | Qt::ItemIsUserCheckable | Qt::ItemIsAutoTristate);
            if (!p.contains("children"))
                item->setCheckState(Name, checked ? Qt::Checked : Qt::Unchecked);
            ++mTotal;
            if (p.contains("variants"))
            {
                mTree->setItemWidget(item, Variants, variantRow(path, p["variants"]));
                if (const auto picked = mVariants.find(path); picked != mVariants.end())
                    still[path] = picked->second;
            }
            if (p.contains("children"))
                for (const json& c : p["children"])
                    add(item, c, checked);
        };
        for (const json& p : listed["prims"])
            add(mTree->invisibleRootItem(), p, true);
        // Selections on prims another variant took away would only warn at import.
        mVariants = std::move(still);

        if (first && mTotal > kExpandAll)
            mTree->expandToDepth(1);
        else
            for (QTreeWidgetItemIterator it(mTree); *it; ++it)
                (*it)->setExpanded(!closed.count((*it)->data(Name, kPathRole).toString()));
        filter();
        recount();
    }

    QWidget* variantRow(const std::string& path, const json& sets)
    {
        auto* w = new QWidget(mTree);
        auto* row = new QHBoxLayout(w);
        row->setContentsMargins(0, 1, 4, 1);
        row->setSpacing(4);
        for (const json& s : sets)
        {
            const std::string set = s["set"].get<std::string>();
            const QString selection = toQString(s["selection"].get<std::string>());
            row->addWidget(new QLabel(toQString(set), w));
            auto* box = new QComboBox(w);
            box->setObjectName(toQString(set));
            if (selection.isEmpty())
                box->addItem("None");
            for (const json& v : s["variants"])
                box->addItem(toQString(v.get<std::string>()), true);
            if (!selection.isEmpty())
                box->setCurrentText(selection);
            connect(box, &QComboBox::activated, this, [this, box, path, set](int index) {
                if (!box->itemData(index).toBool())
                    return;
                mVariants[path][set] = box->itemText(index).toStdString();
                // The rebuild deletes this box, which is still handling its signal.
                QMetaObject::invokeMethod(this, [this] { relist(); }, Qt::QueuedConnection);
            });
            row->addWidget(box);
        }
        row->addStretch(1);
        return w;
    }

    void relist()
    {
        try
        {
            list();
            mError->hide();
        }
        catch (const std::exception& e)
        {
            showError(e.what());
        }
    }

    void showError(const char* text)
    {
        mError->setText(text);
        mError->show();
    }

    /** Shows the prims whose name or type has the filter text, with the prims above them. */
    void filter()
    {
        const QString text = mFilter->text().trimmed();
        std::function<bool(QTreeWidgetItem*)> show = [&](QTreeWidgetItem* item) {
            bool any = text.isEmpty() || item->text(Name).contains(text, Qt::CaseInsensitive) || item->text(Type).contains(text, Qt::CaseInsensitive);
            for (int i = 0; i < item->childCount(); ++i)
                any = show(item->child(i)) || any;
            item->setHidden(!any);
            return any;
        };
        for (int i = 0; i < mTree->topLevelItemCount(); ++i)
            show(mTree->topLevelItem(i));
    }

    void recount()
    {
        int checked = 0;
        for (QTreeWidgetItemIterator it(mTree); *it; ++it)
            checked += (*it)->checkState(Name) != Qt::Unchecked;
        mCount->setText(QString("%1 of %2 prims").arg(checked).arg(mTotal));
        mImport->setEnabled(checked > 0);
    }

    /** The topmost fully checked prims. */
    void chosen(const QTreeWidgetItem* item, json& out) const
    {
        if (item->checkState(Name) == Qt::Checked)
            out.push_back(item->data(Name, kPathRole).toString().toStdString());
        else if (item->checkState(Name) == Qt::PartiallyChecked)
            for (int i = 0; i < item->childCount(); ++i)
                chosen(item->child(i), out);
    }

    void import()
    {
        json call = {{"args", {mFile}}};
        json prims = json::array();
        bool all = true;
        for (int i = 0; i < mTree->topLevelItemCount(); ++i)
        {
            all = all && mTree->topLevelItem(i)->checkState(Name) == Qt::Checked;
            chosen(mTree->topLevelItem(i), prims);
        }
        if (!all)
            call["prims"] = std::move(prims);
        if (!mVariants.empty())
            call["variants"] = variantFlag();
        try
        {
            ops::execute("usdStageOpen", ops::options::callWith("usdStageOpen", call), CallSource::UI);
            accept();
        }
        catch (const std::exception& e)
        {
            showError(e.what());
        }
    }

    std::string mFile;
    /** Variants picked here, by prim path and set. */
    std::map<std::string, std::map<std::string, std::string>> mVariants;
    int mTotal = 0;
    QTimer mRecount;
    QLineEdit* mFilter;
    QTreeWidget* mTree;
    QLabel* mError;
    QLabel* mCount;
    QPushButton* mImport;
};

QWidget* mainWindow()
{
    for (QWidget* w : QApplication::topLevelWidgets())
        if (qobject_cast<QMainWindow*>(w))
            return w;
    return nullptr;
}

json openPicker(const Args& a)
{
    if (!qobject_cast<QApplication*>(QCoreApplication::instance()))
        throw CommandError("usdPrimPicker: needs Lila's window. usdFilePrims lists a file's prims without one");
    QWidget* parent = mainWindow();
    std::string file = a.positional.empty() || !a.positional[0].is_string() ? std::string() : a.positional[0].get<std::string>();
    if (file.empty())
    {
        const ui::fileDialog::ContextScope scope("import", "Imports");
        file = ui::fileDialog::getOpenFileName(parent, "Import USD Prims", {}, "USD (*.usd *.usda *.usdc *.usdz)").toStdString();
        if (file.empty())
            return {};
    }
    for (QWidget* w : QApplication::topLevelWidgets())
        if (w->objectName() == "usdPrimPicker")
            delete w;
    auto* picker = new PrimPicker(parent, file);
    picker->setWindowModality(Qt::WindowModal);
    picker->show();
    return {};
}
} // namespace

void registerPicker(ext::Context& ctx)
{
    ctx.registerCommand({
        .name = "usdPrimPicker",
        .doc = "Open the Import USD Prims window for a file, to choose which prims and variants to import as a live stage. Asks for "
               "the file when none is given. Scripts can use usdFilePrims and usdStageOpen's prims flag instead.",
        .positionalDoc = "[path]",
        .undoable = false,
        .run = openPicker,
        .examples = {"usdPrimPicker()", "usdPrimPicker(\"C:/assets/kitchen.usd\")"},
    });
    ui::actions::add(ctx, {.id = "file.importUsdPrims",
                           .label = "Import USD Prims...",
                           .category = "File",
                           .doc = "Shows what is in a USD file, so you can choose which prims and variants to import.",
                           .python = "usdPrimPicker()",
                           .command = "usdPrimPicker",
                           .icon = "list-tree",
                           .keywords = {"usd", "variants", "hierarchy", "scope", "prims"}});
    ui::menus::addItem(ctx, {.id = "usd.menu.importPrims", .menu = "File", .action = "file.importUsdPrims", .after = "File/file.import"});
}
} // namespace lila::usd
