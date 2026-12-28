#include "ui/MainWindowDetail.h"
#include "ui/Apprentice.h"
#include "ui/AchievementRules.h"
#include "ui/BasicRenderer.h"
#include "ui/SceneThumbs.h"
#include "ui/FileDialog.h"
#include "ops/CommandOptions.h"

#include <QComboBox>
#include "ui/FileDrop.h"
#include "ui/Shelf.h"
#include "ui/TranslatorFields.h"
#include "ui/UnrealSendOptions.h"
#include "ui/ViewportToast.h"
#include "link/UnrealLink.h"
#include "seq/MeshSequence.h"

#include <QDragEnterEvent>
#include <QFileInfo>
#include <QGuiApplication>
#include <QMimeData>
#include <QPushButton>

#include <algorithm>
#include <set>

namespace lila::ui
{
using namespace mainWindowDetail;

namespace
{
/** A scene from a newer Lila still opens; the toast says what saving it here risks. The log has the details. */
void toastIfNewer()
{
    const io::SceneOrigin& o = io::openedOrigin();
    if (o.age != io::SceneOrigin::Age::Newer)
        return;
    viewportToast::showActive(QString("Saved by newer Lila %1. Saving here can lose data.").arg(QString::fromStdString(o.version)), 8000,
                              viewportToast::Kind::Error);
}

/** The Gaussian splat a node is or sits under, or null. */
const scene::Node* splatHolding(const std::string& path)
{
    scene::Graph& g = scene::Graph::current();
    for (const scene::Node* n = g.find(path); n;)
    {
        if (n->type().isA("gaussianSplat"))
            return n;
        const scene::NodeId up = g.parent(n->id());
        n = up == scene::kNoNode ? nullptr : g.node(up);
    }
    return nullptr;
}
} // namespace

bool MainWindow::confirmDiscard()
{
    if (!io::modified())
        return true;
    QString name = io::displayName() == "untitled" ? QString("untitled scene") : QString::fromStdString(io::displayName());
    bringToFront(this);
    QMessageBox box(QMessageBox::Question, "Unsaved changes", "Save changes to " + name + "?",
                    QMessageBox::Save | QMessageBox::Discard | QMessageBox::Cancel, this);
    box.setDefaultButton(QMessageBox::Save);
    box.button(QMessageBox::Save)->setText("&Save");
    box.button(QMessageBox::Discard)->setText("&Discard");
    box.button(QMessageBox::Cancel)->setText("&Cancel");
    QTimer::singleShot(0, &box, [&box] { bringToFront(&box); });
    auto choice = QMessageBox::StandardButton(box.exec());
    if (choice == QMessageBox::Cancel)
        return false;
    if (choice == QMessageBox::Save)
        return saveScene(false);
    return true;
}

bool MainWindow::saveScene(bool saveAs, const std::filesystem::path& target)
{
    std::filesystem::path path = target.empty() ? io::currentPath() : target;
    if (target.empty() && (saveAs || path.empty()))
    {
        QString start = Workspace::get().isOpen() ? QString::fromStdWString(Workspace::get().root().wstring()) : QString();
        if (!path.empty())
            start = QString::fromStdWString(path.wstring());
        const ui::fileDialog::ContextScope scope("scene", "Scenes");
        QString chosen = ui::fileDialog::getSaveFileName(this, "Save Scene", start, "Lila binary (*.lila);;Lila text (*.lilaa)");
        if (chosen.isEmpty())
            return false;
        path = chosen.toStdWString();
    }
    else if (target.empty() && io::upToDate(path))
    {
        log::info("No changes to save");
        viewportToast::showActive("No changes to save");
        return true;
    }
    // Read-only files under source control get checked out first (or we ask, per the autoCheckout pref).
    std::string why;
    vcs::WriteAccess access = vcs::SourceControl::get().requestWrite(path, &why);
    if (access == vcs::WriteAccess::NeedsPrompt)
    {
        auto answer = QMessageBox::question(this, "Check out?", QString::fromStdString(why + "\n\nCheck it out and save?"));
        if (answer != QMessageBox::Yes)
            return false;
        access = vcs::SourceControl::get().requestWrite(path, &why, true);
    }
    if (access == vcs::WriteAccess::Denied)
    {
        QMessageBox::warning(this, "Save failed", QString::fromStdString(why));
        return false;
    }
    try
    {
        ops::execute("saveScene", {{"args", {path.generic_string()}}}, CallSource::UI);
        addRecentFile(path);
        ui::sceneThumbs::capture(path);
        vcs::markForAddIfNew(path);
        refreshSourceStatus();
        viewportToast::showActive("Saved " + QString::fromStdWString(path.filename().wstring()));
        return true;
    }
    catch (const CommandError& e)
    {
        QMessageBox::warning(this, "Save failed", e.what());
        return false;
    }
}

bool MainWindow::openScene(const std::filesystem::path& given)
{
    if (mStartupDialog)
        mStartupDialog->close();
    if (!confirmDiscard())
        return false;
    std::filesystem::path path = given;
    json options = json::object();
    if (path.empty())
    {
        QString start = Workspace::get().isOpen() ? QString::fromStdWString(Workspace::get().root().wstring()) : QString();
        const ui::fileDialog::ContextScope scope("scene", "Scenes");
        const TranslatorFields asked(io::translators::Op::Open);
        const ui::fileDialog::FileFieldsScope fields(asked.fields());
        QString chosen = ui::fileDialog::getOpenFileName(this, "Open Scene", start,
                                                      QString::fromStdString(io::translators::dialogFilter(io::translators::Op::Open, "All supported")));
        if (chosen.isEmpty())
            return false;
        path = chosen.toStdWString();
        options = asked.optionsFor(chosen);
    }
    const LogProblems problems;
    try
    {
        io::translators::run(io::translators::Op::Open, path, options, CallSource::UI);
        addRecentFile(path);
        ui::sceneThumbs::captureIfStale(path);
        refreshSourceStatus();
        mViewports->frameUnlessRestored();
        problems.toast("Opened", QString::fromStdWString(path.filename().wstring()));
        toastIfNewer();
        return true;
    }
    catch (const CommandCancelled& e)
    {
        log::info("{}", e.what());
        return false;
    }
    catch (const CommandError& e)
    {
        QMessageBox::warning(this, "Open failed", e.what());
        return false;
    }
}

void MainWindow::reloadScene()
{
    const std::filesystem::path path = io::currentPath();
    if (path.empty())
        return;
    if (io::modified())
    {
        bringToFront(this);
        QMessageBox box(QMessageBox::Warning, "Reload Scene",
                        QString::fromStdString(io::displayName()) + " has unsaved changes. Reloading it from disk loses them.", QMessageBox::Cancel, this);
        QPushButton* discard = box.addButton("&Discard && Reload", QMessageBox::DestructiveRole);
        box.setDefaultButton(QMessageBox::Cancel);
        box.button(QMessageBox::Cancel)->setText("&Cancel");
        box.exec();
        if (box.clickedButton() != discard)
            return;
    }
    try
    {
        io::translators::run(io::translators::Op::Open, path, json::object(), CallSource::UI);
        refreshSourceStatus();
        mViewports->frameUnlessRestored();
    }
    catch (const CommandCancelled& e)
    {
        log::info("{}", e.what());
    }
    catch (const CommandError& e)
    {
        QMessageBox::warning(this, "Reload failed", e.what());
    }
}

void MainWindow::openRecoveredScene(const std::filesystem::path& file)
{
    if (!confirmDiscard())
        return;
    try
    {
        ops::execute("openRecoveredScene", {{"args", {QString::fromStdWString(file.generic_wstring()).toStdString()}}, {"force", true}}, CallSource::UI);
        mViewports->frameUnlessRestored();
    }
    catch (const CommandError& e)
    {
        QMessageBox::warning(this, "Open failed", e.what());
    }
}

void MainWindow::incrementAndSave()
{
    if (io::currentPath().empty())
    {
        saveScene(true);
        return;
    }
    saveScene(false, io::history::nextIncrement(io::currentPath()));
}

void MainWindow::showVersions()
{
    // While a version is open, the list is still the one of the scene it came from.
    const io::VersionSource& version = io::versionSource();
    const std::filesystem::path scene = version.file.empty() ? io::currentPath() : version.scene;
    if (auto* shown = findChild<VersionsDialog*>(); shown && shown->isVisible() && shown->scene() == scene)
    {
        shown->raise();
        shown->activateWindow();
        return;
    }
    auto* dialog = new VersionsDialog(
        scene,
        {.opened =
             [this] {
                 refreshSourceStatus();
                 mViewports->frameUnlessRestored();
             },
         .restored = [](const QString& label) { viewportToast::showActive("Restored " + label + ". Save to keep it."); }},
        this);
    dialog->show();
}

void MainWindow::startup(const std::vector<io::recovery::Session>& stale, bool showStartup)
{
    const bool firstRun = themeChooserPending();
    // Offscreen or scripted runs (test instances, agents) have nobody to answer a modal dialog, which would stall
    // startup and every call queued behind it.
    const char* noUi = std::getenv("LILA_CRASH_NO_UI");
    const bool interactive = QGuiApplication::platformName() != "offscreen" && !(noUi && *noUi && *noUi != '0');
    // A restart from here comes before recovery is read, so the next start still offers it.
    if (firstRun)
    {
        if (runFirstRunSetup(this) && basicRenderer::restart())
            return;
    }
    else if (interactive && basicRenderer::explainCrash(this))
        return;
    std::vector<io::recovery::Candidate> candidates = io::recovery::findRecoverable(stale);
    io::recovery::keep(candidates);
    io::recovery::forget(stale);
    io::recovery::prune(PrefStore::get().value<int>("general", "/recovery/keepDays", 30));
    std::filesystem::path crashReport = pendingCrashReport(stale, !candidates.empty());
    if (!interactive)
    {
        if (!candidates.empty() || !crashReport.empty())
            log::info("recovery: {} recoverable scene(s) kept without a dialog (non-interactive run). File > Recovered Scenes opens them",
                      candidates.size());
        candidates.clear();
        crashReport.clear();
    }
    else
    {
        askCrashReportsOnce(this);
    }
    if (!crashReport.empty() && candidates.empty())
    {
        RecoveryDialog dialog(candidates, crashReport, this);
        dialog.exec();
        acknowledgeCrashReports();
    }
    if (!candidates.empty())
    {
        RecoveryDialog dialog(candidates, crashReport, this);
        dialog.exec();
        if (!crashReport.empty())
            acknowledgeCrashReports();
        const io::recovery::Candidate& c = dialog.selected();
        try
        {
            if (dialog.choice() == RecoveryDialog::Choice::Recover)
            {
                io::loadVersion(c.file, c.scene, !c.scene.empty(), "untitled (recovered)");
                achievementRules::recoveredSceneOpened();
                if (!c.scene.empty())
                    addRecentFile(c.scene);
                mViewports->frameUnlessRestored();
                return;
            }
            if (dialog.choice() == RecoveryDialog::Choice::OpenSaved)
            {
                openScene(c.scene);
                return;
            }
        }
        catch (const std::exception& e)
        {
            QMessageBox::warning(this, "Recovery failed", e.what());
        }
    }
    if (!showStartup)
        return;
    if (io::sceneTemplate::apply())
        mViewports->frameUnlessRestored();
    std::string startChoice = firstRun ? firstRunStartChoice() : std::string();
    // A user from before the start page (or whose first run restarted for the renderer) sees it once, when it has the
    // day-one lesson to offer.
    if (startChoice.empty() && interactive && !PrefStore::get().value<bool>("general", kStartPageShownPref, false) &&
        apprentice::firstLessonInstalled())
        startChoice = runStartPage(this);
    if (startChoice == "lesson")
    {
        // The shelf's intro waits for the lesson, so a new user meets one thing at a time.
        QTimer::singleShot(0, this, [] {
            apprentice::startLesson(apprentice::kFirstLesson, true);
            apprentice::afterLesson([] { FloatingShelf::introduce(); });
        });
        return;
    }
    const bool welcome = PrefStore::get().value<bool>("general", kShowWelcomePref, true);
    if (startChoice != "empty" && (welcome || PrefStore::get().value<bool>("general", kShowRecentPref, true)))
        showStartupDialog(welcome);
    if (!firstRun)
        return;
    // The shelf comes up only once the welcome page is gone (and any lesson it started), so the two never compete.
    if (mStartupDialog)
        connect(mStartupDialog, &QDialog::finished, this, [] { apprentice::afterLesson([] { FloatingShelf::introduce(); }); });
    else
        FloatingShelf::introduce();
}

void MainWindow::showStartupDialog(bool welcome)
{
    if (mStartupDialog)
        mStartupDialog->close();
    StartupDialog::Hooks hooks{
        .open = [this](const std::filesystem::path& p) { openScene(p); },
        .openExample = [this](const io::examples::Example& x) { openExample(x); },
        .openSample = [this](const io::samples::Sample& s) { openSample(s); },
        .mayReplaceScene = [this] { return confirmDiscard(); },
        .newScene = [] { actions::run("file.new"); },
    };
    auto* dialog = new StartupDialog(std::move(hooks), welcome, this);
    mStartupDialog = dialog;
    dialog->present();
}

void MainWindow::openExample(const io::examples::Example& example)
{
    if (!confirmDiscard())
        return;
    try
    {
        ops::execute("openExample", {{"args", {example.name}}, {"force", true}}, CallSource::UI);
        mViewports->frameUnlessRestored();
    }
    catch (const CommandError& e)
    {
        QMessageBox::warning(this, "Open failed", e.what());
    }
}

void MainWindow::openSample(const io::samples::Sample& sample)
{
    try
    {
        ops::execute("openSample", {{"args", {sample.id}}, {"force", true}}, CallSource::UI);
        const scene::Node* cam = sample.camera.empty() ? nullptr : scene::Graph::current().find(sample.camera);
        if (cam && cam->type().isA("camera") && mViewports->active())
            mViewports->active()->lookThrough(cam->id());
        else
            mViewports->frameUnlessRestored();
    }
    catch (const CommandError& e)
    {
        QMessageBox::warning(this, "Open failed", e.what());
    }
}

void MainWindow::importFile()
{
    QString start = Workspace::get().isOpen() ? QString::fromStdWString(Workspace::get().root().wstring()) : QString();
    const ui::fileDialog::ContextScope scope("import", "Imports");
    const TranslatorFields asked(io::translators::Op::Import);
    const ui::fileDialog::FileFieldsScope fields(asked.fields());
    const QStringList files = ui::fileDialog::getOpenFileNames(
        this, "Import", start, QString::fromStdString(io::translators::dialogFilter(io::translators::Op::Import, "Scenes and meshes")));
    for (const QString& file : files)
        runTranslator(io::translators::Op::Import, file, {}, asked.optionsFor(file));
}

void MainWindow::dragEnterEvent(QDragEnterEvent* e)
{
    if (fileDrop::plan(fileDrop::localFiles(e->mimeData()), false).empty())
        return e->ignore();
    e->acceptProposedAction();
}

void MainWindow::dragMoveEvent(QDragMoveEvent* e)
{
    if (fileDrop::plan(fileDrop::localFiles(e->mimeData()), false).empty())
        return e->ignore();
    e->acceptProposedAction();
}

void MainWindow::dropEvent(QDropEvent* e)
{
    // Ctrl imports scenes too, rather than opening the first.
    fileDrop::Plan plan = fileDrop::plan(fileDrop::localFiles(e->mimeData()), e->modifiers().testFlag(Qt::ControlModifier));
    if (plan.empty())
        return e->ignore();
    e->acceptProposedAction();
    for (const std::filesystem::path& f : plan.skipped)
        log::warn("Nothing imports {}, skipped", f.generic_string());
    // After the drop returns: a save prompt inside it would hold Explorer's drag loop.
    QTimer::singleShot(0, this, [this, plan = std::move(plan)] {
        activateWindow();
        if (!plan.open.empty() && !openScene(plan.open))
            return;
        for (const std::filesystem::path& f : plan.imports)
            runTranslator(io::translators::Op::Import, QString::fromStdWString(f.wstring()), {});
    });
}

void MainWindow::convertMayaFolder()
{
    QString start = Workspace::get().isOpen() ? QString::fromStdWString(Workspace::get().root().wstring()) : QString();
    QString dir = ui::fileDialog::getExistingDirectory(this, "Convert Maya Files in Folder", start);
    if (dir.isEmpty() || !confirmDiscard())
        return;
    try
    {
        json results = ops::execute("mayaConvert", {{"source", dir.toStdString()}, {"force", true}}, CallSource::UI);
        int failed = 0;
        for (const json& r : results)
            failed += r.contains("error") ? 1 : 0;
        QMessageBox::information(this, "Convert Maya Files",
                                 QString("Converted %1 of %2 file(s) to .lila next to the originals. Details are in the log.")
                                     .arg(int(results.size()) - failed)
                                     .arg(int(results.size())));
    }
    catch (const CommandError& e)
    {
        QMessageBox::warning(this, "Convert Maya Files", e.what());
    }
}

void MainWindow::exportSelection()
{
    QString start = Workspace::get().isOpen() ? QString::fromStdWString(Workspace::get().root().wstring()) : QString();
    const std::string last = PrefStore::get().value<std::string>("general", "/export/lastFormat", "");
    const QString filter = QString::fromStdString(io::translators::dialogFilter(io::translators::Op::Export, {}));
    // Qt preselects only an exact entry, so match the remembered format's label to its whole entry.
    QString selected;
    for (const io::translators::FileTranslator* t : io::translators::supporting(io::translators::Op::Export))
        if (t->id == last)
            for (const QString& entry : filter.split(";;"))
                if (entry.startsWith(QString::fromStdString(t->label + " (")))
                    selected = entry;
    const ui::fileDialog::ContextScope scope("export", "Exports");
    const ui::fileDialog::OptionsScope options([](const QString& entry, QWidget* parent) -> QWidget* {
        for (const io::translators::FileTranslator* t : io::translators::supporting(io::translators::Op::Export))
        {
            const io::translators::Operation& o = t->exportSelection;
            if (entry.startsWith(QString::fromStdString(t->label + " (")) && !o.command.empty() && ops::options::hasOptions(o.command, o.flags))
                return optionBox::fieldsPanel(o.command, o.flags, QString::fromStdString(t->label + " Options"), parent);
        }
        return nullptr;
    });
    QString file = ui::fileDialog::getSaveFileName(this, "Export Selection", start, filter, &selected);
    if (file.isEmpty())
        return;
    // The chosen filter entry names the format when the typed name has no extension a translator knows.
    std::string translator;
    if (const io::translators::FileTranslator* byExt = io::translators::forPath(io::translators::Op::Export, file.toStdWString()))
        PrefStore::get().set("general", "/export/lastFormat", byExt->id);
    else
        for (const io::translators::FileTranslator* t : io::translators::supporting(io::translators::Op::Export))
            if (selected.startsWith(QString::fromStdString(t->label + " (")))
            {
                translator = t->id;
                PrefStore::get().set("general", "/export/lastFormat", t->id);
                if (!t->extensions.empty())
                    file += QString::fromStdString(t->extensions.front());
            }
    if (runTranslator(io::translators::Op::Export, file, translator))
        viewportToast::showActive("Exported " + QFileInfo(file).fileName());
}

void MainWindow::exportSelectionOptions()
{
    static QPointer<QDialog> open;
    if (open)
    {
        open->show();
        open->raise();
        open->activateWindow();
        return;
    }
    auto* d = new QDialog(this);
    open = d;
    d->setAttribute(Qt::WA_DeleteOnClose);
    d->setWindowTitle("Export Selection Options");
    auto* root = new QVBoxLayout(d);
    root->setContentsMargins(12, 10, 12, 10);
    auto* formatRow = new QHBoxLayout;
    formatRow->addWidget(new QLabel("Format", d));
    auto* format = new QComboBox(d);
    for (const io::translators::FileTranslator* t : io::translators::supporting(io::translators::Op::Export))
        if (!t->exportSelection.command.empty() && ops::options::hasOptions(t->exportSelection.command, t->exportSelection.flags))
            format->addItem(QString::fromStdString(t->label), QString::fromStdString(t->id));
    formatRow->addWidget(format, 1);
    root->addLayout(formatRow);
    auto* host = new QVBoxLayout;
    host->setContentsMargins(0, 0, 0, 0);
    root->addLayout(host, 1);
    auto show = [d, format, host] {
        while (QLayoutItem* item = host->takeAt(0))
        {
            delete item->widget();
            delete item;
        }
        const io::translators::FileTranslator* t = io::translators::find(format->currentData().toString().toStdString());
        if (!t)
            return;
        PrefStore::get().set("general", "/export/lastFormat", t->id);
        host->addWidget(optionBox::fieldsPanel(t->exportSelection.command, t->exportSelection.flags, QString::fromStdString(t->label + " Options"), d));
    };
    const int last = format->findData(QString::fromStdString(PrefStore::get().value<std::string>("general", "/export/lastFormat", "fbx")));
    format->setCurrentIndex(last >= 0 ? last : std::max(0, format->findData("fbx")));
    QObject::connect(format, &QComboBox::currentIndexChanged, d, show);
    show();
    auto* buttons = new QHBoxLayout;
    buttons->addStretch(1);
    auto* go = new QPushButton("Export...", d);
    go->setDefault(true);
    auto* close = new QPushButton("Close", d);
    buttons->addWidget(go);
    buttons->addWidget(close);
    root->addLayout(buttons);
    QObject::connect(go, &QPushButton::clicked, this, [this] { exportSelection(); });
    QObject::connect(close, &QPushButton::clicked, d, &QDialog::close);
    d->resize(440, 640);
    d->show();
}

void MainWindow::exportWebViewer()
{
    QString start = Workspace::get().isOpen() ? QString::fromStdWString(Workspace::get().root().wstring()) : QString();
    start = QString::fromStdString(PrefStore::get().value<std::string>("general", "/export/webViewerFolder", start.toStdString()));
    QString dir = ui::fileDialog::getExistingDirectory(this, "Export Web Viewer", start);
    if (dir.isEmpty())
        return;
    PrefStore::get().set("general", "/export/webViewerFolder", dir.toStdString());
    try
    {
        ops::execute("exportWebViewer", {{"args", {dir.toStdString()}}}, CallSource::UI);
        statusBar()->showMessage("Web viewer written to " + dir + " (upload the folder, because index.html needs a web server)", 8000);
    }
    catch (const CommandError& e)
    {
        QMessageBox::warning(this, "Export Web Viewer", e.what());
    }
}

void MainWindow::sendToUnreal()
{
    // First send maps each object under the send settings; after that, saving the scene re-exports and reimports it.
    json selection = ops::execute("ls", {{"selection", true}});
    if (selection.empty())
    {
        QMessageBox::information(this, "Send to Unreal", "Select the objects to send first.");
        return;
    }
    scene::Graph& g = scene::Graph::current();
    auto mapped = [&g](scene::NodeId id) {
        for (; id != scene::kNoNode; id = g.parent(id))
            if (!link::mappingOf(g.node(id)->fullPath()).is_null())
                return true;
        return false;
    };
    json send = json::array();
    int newObjects = 0;
    int splats = 0;
    std::set<std::string> sentSplats;
    for (const json& name : selection)
    {
        const std::string node = name.get<std::string>();
        // A splat, or a shape under it, sends the splat with its collision: no content path to ask.
        if (const scene::Node* top = splatHolding(node))
        {
            if (!sentSplats.insert(top->path()).second)
                continue;
            try
            {
                ops::execute("unrealSendSplat", {{"args", {top->path()}}}, CallSource::UI);
                ++splats;
            }
            catch (const CommandError& e)
            {
                log::error("{}", e.what());
            }
            continue;
        }
        send.push_back(name);
        if (const scene::Node* n = g.find(node))
        {
            const std::vector<scene::NodeId> meshes = seq::meshNodes(g, {n->id()});
            if (std::ranges::any_of(meshes, [&](scene::NodeId id) { return !mapped(id); }))
                ++newObjects;
        }
    }
    if (splats > 0)
        viewportToast::showActive(splats == 1 ? QString("Sending 1 splat to Unreal") : QString("Sending %1 splats to Unreal").arg(splats));
    if (send.empty())
        return;
    if (newObjects > 0 && PrefStore::get().value<bool>(link::kUnrealPrefFile, "/send/ask", true) && !unrealSendOptions::edit(this, newObjects))
        return;
    try
    {
        const json result = ops::execute("unrealSend", {{"args", send}}, CallSource::UI);
        const int n = result.value("queued", 0);
        if (n > 0)
            viewportToast::showActive(n == 1 ? QString("Sending 1 object to Unreal") : QString("Sending %1 objects to Unreal").arg(n));
        else if (splats == 0)
            QMessageBox::information(this, "Send to Unreal", "Nothing to send: select meshes or the group holding them. A skeleton goes with its skinned meshes.");
    }
    catch (const CommandError& e)
    {
        log::error("{}", e.what());
    }
}

void MainWindow::refreshSourceStatus()
{
    QPointer<QLabel> label = mSourceLabel;
    sceneSourceStatus(io::currentPath(), [label](QString text) {
        if (label)
            label->setText(text);
    });
}

void MainWindow::addRecentFile(const std::filesystem::path& path)
{
    json recent = PrefStore::get().value("general", "/recentFiles", json::array());
    if (!recent.is_array())
        recent = json::array();
    std::string s = path.generic_string();
    recent.erase(std::remove(recent.begin(), recent.end(), json(s)), recent.end());
    recent.insert(recent.begin(), s);
    const size_t keep = size_t(std::max(1.0, PrefStore::get().value<double>("general", "/recentFilesMax", 20.0)));
    if (recent.size() > keep)
        recent.erase(recent.begin() + ptrdiff_t(keep), recent.end());
    PrefStore::get().set("general", "/recentFiles", recent);
}

void MainWindow::refreshTitle()
{
    auto& ws = Workspace::get();
    QString scene = QString::fromStdString(io::displayName());
    QString title = scene + (io::modified() ? "*" : "");
    if (mTitleLabel)
        mTitleLabel->setText(title);
    if (ws.isOpen())
    {
        std::filesystem::path root = ws.root();
        if (root.has_parent_path() && root.parent_path() != root.root_path())
            title += " - " + QString::fromStdWString(root.parent_path().filename().wstring()) + "\\" + QString::fromStdWString(root.filename().wstring());
        else
            title += " - " + QString::fromStdWString(root.filename().wstring());
    }
    setWindowTitle(title + " - Lila " + version::number());
}

} // namespace lila::ui
