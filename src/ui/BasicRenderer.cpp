#include "ui/BasicRenderer.h"

#include "core/PrefStore.h"
#include "io/SceneFile.h"
#include "render/DriverGuard.h"
#include "render/Renderer.h"
#include "render/VulkanContext.h"
#include "ui/Actions.h"
#include "ui/Controls.h"
#include "ui/GpuDriverCheck.h"
#include "ui/Icons.h"
#include "ui/MainWindow.h"

#include <QApplication>
#include <QCursor>
#include <QDialog>
#include <QFrame>
#include <QHBoxLayout>
#include <QLabel>
#include <QMainWindow>
#include <QMenu>
#include <QMessageBox>
#include <QPointer>
#include <QProcess>
#include <QPushButton>
#include <QStatusBar>
#include <QTimer>
#include <QToolButton>
#include <QVBoxLayout>

#include <functional>
#include <optional>

namespace lila::ui::basicRenderer
{
namespace
{
/** The GPU and driver the crash dialog was last shown for. */
constexpr const char* kExplainedPref = "/viewport/rendererCrashExplained";

QPointer<QToolButton> gBasicChip;
/** The arguments restart() reopens Lila with. */
std::optional<QStringList> gRelaunch;

render::Renderer::GpuInfo basicGpu() { return render::Renderer::get().gpuInfo(); }

bool guardBlocked(std::string_view what) { return render::driverGuard::outcome(what) == "blocked"; }

/** The compute shaders a driver crash turned off, as one line: "paintDabCS, paintDepthCS". */
QString blockedShaders()
{
    QStringList names;
    for (const std::string& entry : render::driverGuard::blockedCompute())
        if (!names.contains(QString::fromStdString(entry)))
            names << QString::fromStdString(entry);
    return names.join(", ");
}

void retryAfterCrash(std::string_view what)
{
    render::driverGuard::clear(what);
    restart();
}

void useRenderer(bool basic)
{
    choose(basic);
    restart();
}

QLabel* basicNote(const QString& text, QWidget* parent)
{
    auto* label = new QLabel(text, parent);
    label->setWordWrap(true);
    label->setMinimumWidth(340);
    return label;
}

QPushButton* driverButton(QWidget* parent)
{
    const std::optional<gpuDriver::Outdated> old = gpuDriver::outdated(1);
    if (!old)
        return nullptr;
    auto* b = new QPushButton(icon("download"), "Download Driver", parent);
    QObject::connect(b, &QPushButton::clicked, b, [o = *old] { gpuDriver::openDownload(o); });
    return b;
}

/** What is off and the button that brings each back. */
void showRendererPopover(QWidget* anchor)
{
    auto* pop = new QFrame(anchor ? anchor->window() : nullptr, Qt::Popup);
    pop->setObjectName("basicRendererPopover");
    pop->setAttribute(Qt::WA_DeleteOnClose);
    pop->setFrameShape(QFrame::StyledPanel);
    auto* v = new QVBoxLayout(pop);
    v->setContentsMargins(12, 10, 12, 10);
    v->setSpacing(6);
    auto section = [&](const QString& title, const QString& text, const QString& button, std::function<void()> run) {
        auto* head = new QLabel(title, pop);
        QFont bold = head->font();
        bold.setBold(true);
        head->setFont(bold);
        v->addWidget(head);
        v->addWidget(basicNote(text, pop));
        auto* b = new QPushButton(button, pop);
        b->setToolTip("Restarts Lila");
        QObject::connect(b, &QPushButton::clicked, pop, [pop, run] {
            pop->close();
            QTimer::singleShot(0, qApp, run);
        });
        v->addWidget(b);
    };
    const render::Renderer::GpuInfo gpu = basicGpu();
    const bool volumes = guardBlocked(render::kVolumesGuard), pathTraced = guardBlocked(render::kPathTracerGuard);
    if (gpu.basic)
        section("Basic renderer",
                gpu.basicFromCrash ? "The GPU driver crashed building the full renderer. If it crashes again, Lila comes back in Basic."
                                   : "Ray tracing, ambient occlusion, post effects and volumes are off.",
                "Use Full Renderer", [] { useRenderer(false); });
    if (!gpu.basic && volumes)
        section("Volumes off", "The GPU driver crashed building them.", "Try Volumes Again", [] { retryAfterCrash(render::kVolumesGuard); });
    if (!gpu.basic && pathTraced)
        section("Path Traced off", "The GPU driver crashed building it.", "Try Path Traced Again",
                [] { retryAfterCrash(render::kPathTracerGuard); });
    if (const QString shaders = blockedShaders(); !shaders.isEmpty())
        section("Shaders off", "The GPU driver crashed building " + shaders + ". Tools that need them report an error instead.",
                "Try Shaders Again", [] {
                    render::driverGuard::clearCompute();
                    restart();
                });
    if (!gpu.basic && !volumes && !pathTraced)
        section("Full renderer", "Basic turns off ray tracing, ambient occlusion, post effects and volumes.", "Use Basic Renderer",
                [] { useRenderer(true); });
    if (QPushButton* driver = driverButton(pop))
        v->addWidget(driver);
    pop->adjustSize();
    QPoint at = QCursor::pos();
    if (anchor)
        at = anchor->mapToGlobal(QPoint(anchor->width(), 0)) - QPoint(pop->width(), pop->height() + 4);
    pop->move(at);
    pop->show();
}

void refreshBasicChip()
{
    if (!gBasicChip)
        return;
    const bool volumes = guardBlocked(render::kVolumesGuard), pathTraced = guardBlocked(render::kPathTracerGuard);
    QString text;
    if (basicGpu().basic)
        text = "Basic renderer";
    else if (volumes && pathTraced)
        text = "Volumes and Path Traced off";
    else if (volumes)
        text = "Volumes off";
    else if (pathTraced)
        text = "Path Traced off";
    else if (!blockedShaders().isEmpty())
        text = "Shaders off";
    gBasicChip->setText(text);
    gBasicChip->setVisible(!text.isEmpty());
}
} // namespace

bool recommended()
{
    const render::Renderer::GpuInfo gpu = basicGpu();
    return gpu.basicFromCrash || (!gpu.name.empty() && !gpu.discrete && gpuDriver::outdated(3));
}

bool needsRestart(bool basic) { return basicGpu().basic != basic; }

void choose(bool basic)
{
    PrefStore& p = PrefStore::get();
    p.set("general", render::VulkanContext::kRendererPref, std::string(basic ? "basic" : "auto"));
    if (basic)
        return;
    render::driverGuard::clear(render::kViewportGuard);
    p.set("general", kExplainedPref, std::string());
}

bool restart()
{
    for (QWidget* w : QApplication::topLevelWidgets())
        if (auto* window = qobject_cast<MainWindow*>(w))
        {
            const std::filesystem::path scene = io::currentPath();
            if (!window->close())
                return false;
            QStringList args;
            if (!scene.empty())
                args << QString::fromStdWString(scene.wstring());
            gRelaunch = args;
            QCoreApplication::quit();
            return true;
        }
    return false;
}

void relaunchIfAsked()
{
    if (gRelaunch)
        QProcess::startDetached(QCoreApplication::applicationFilePath(), *gRelaunch);
}

bool askRestart(QWidget* parent, const QString& what)
{
    QMessageBox ask(QMessageBox::Question, "Restart Lila", what + " applies after a restart.", QMessageBox::NoButton, parent);
    QPushButton* now = ask.addButton("Restart Now", QMessageBox::AcceptRole);
    ask.addButton("Later", QMessageBox::RejectRole);
    ask.setDefaultButton(now);
    ask.exec();
    return ask.clickedButton() == now;
}

bool explainCrash(QMainWindow* window)
{
    const render::Renderer::GpuInfo gpu = basicGpu();
    PrefStore& prefs = PrefStore::get();
    if (!gpu.basicFromCrash || prefs.value<std::string>("general", kExplainedPref, "") == render::driverGuard::device())
        return false;
    prefs.set("general", kExplainedPref, render::driverGuard::device());
    QDialog dlg(window);
    dlg.setWindowTitle("Basic Renderer");
    auto* layout = new QVBoxLayout(&dlg);
    layout->setContentsMargins(20, 16, 20, 14);
    auto* title = new QLabel("Lila is using the Basic renderer", &dlg);
    QFont f = title->font();
    f.setPointSizeF(f.pointSizeF() * 1.25);
    title->setFont(f);
    layout->addWidget(title);
    layout->addWidget(basicNote(QString("The driver for %1 crashed building the full renderer. You can model as usual, but ray tracing, ambient "
                                        "occlusion, post effects and volumes are off. You can switch back from the status bar.")
                                    .arg(QString::fromStdString(gpu.name)),
                                &dlg));
    layout->addSpacing(8);
    auto* row = new QHBoxLayout;
    if (QPushButton* driver = driverButton(&dlg))
        row->addWidget(driver);
    row->addStretch(1);
    auto* full = new QPushButton("Use Full Renderer", &dlg);
    full->setToolTip("Restarts Lila. If the driver crashes again, Lila comes back in Basic.");
    auto* keep = new QPushButton("Keep Basic", &dlg);
    keep->setDefault(true);
    row->addWidget(full);
    row->addWidget(keep);
    layout->addLayout(row);
    QObject::connect(keep, &QPushButton::clicked, &dlg, &QDialog::accept);
    bool useFull = false;
    QObject::connect(full, &QPushButton::clicked, &dlg, [&dlg, &useFull] {
        useFull = true;
        dlg.accept();
    });
    dlg.exec();
    if (useFull)
        choose(false);
    return useFull && restart();
}

void install(QMainWindow* window)
{
    auto* chip = new QToolButton(window);
    chip->setObjectName("basicRendererChip");
    chip->setIcon(controls::tintedIcon("alert-triangle", "issueWarning"));
    chip->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    chip->setProperty("lilaRawColors", true);
    chip->setAutoRaise(true);
    chip->setForegroundRole(QPalette::PlaceholderText);
    chip->setToolTip("Part of the renderer is off. Click to turn it back on.");
    chip->hide();
    QObject::connect(chip, &QToolButton::clicked, chip, [chip] { showRendererPopover(chip); });
    window->statusBar()->insertPermanentWidget(0, chip);
    gBasicChip = chip;
    QTimer::singleShot(0, chip, [] { refreshBasicChip(); });
}

void registerActions()
{
    actions::add({.id = "viewport.basicRenderer",
                  .label = "Basic Renderer...",
                  .category = "Display",
                  .run = [] { showRendererPopover(gBasicChip && gBasicChip->isVisible() ? gBasicChip.data() : nullptr); },
                  .doc = "Switches between the full renderer and Basic, or retries what a GPU driver crash turned off. Restarts Lila.",
                  .python = "lila.ui.run_action(\"viewport.basicRenderer\")",
                  .icon = "device-desktop-cog",
                  .keywords = {"safe mode", "graphics crash", "integrated graphics", "low spec", "full renderer"}});
}

void addMenuItem(QMenu* menu)
{
    const bool basic = basicGpu().basic;
    menu->addSeparator();
    QAction* a = menu->addAction(basic ? "Use Full Renderer (Restart)" : "Use Basic Renderer (Restart)");
    QObject::connect(a, &QAction::triggered, qApp, [basic] { useRenderer(!basic); }, Qt::QueuedConnection);
}
} // namespace lila::ui::basicRenderer
