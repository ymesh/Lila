#include "ui/UnrealSetup.h"

#include "core/Log.h"
#include "core/MainQueue.h"
#include "core/Paths.h"
#include "link/BuildTools.h"
#include "link/PluginInstall.h"
#include "link/UnrealLink.h"
#include "ui/Actions.h"
#include "ui/FileDialog.h"
#include "ui/UiCommands.h"

#include <QCoreApplication>
#include <QEventLoop>
#include <QFile>
#include <QMessageBox>
#include <QNetworkAccessManager>
#include <QNetworkInformation>
#include <QNetworkReply>
#include <QPointer>
#include <QProgressDialog>
#include <QPushButton>

#include <filesystem>
#include <functional>
#include <thread>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#endif

namespace lila::ui::unrealSetup
{
namespace fs = std::filesystem;
using json = nlohmann::json;

namespace
{
constexpr const char* kInstallTitle = "Install LilaLink in Project";
constexpr const char* kToolsTitle = "Install Build Tools";

QString qs(const std::string& s) { return QString::fromStdString(s); }

/** The project folder to start a picker in: the connected editor's, else the first configured one. */
QString knownProject()
{
    const link::Link& l = link::Link::get();
    std::string start = l.connected() ? l.status().value("projectDir", std::string()) : std::string();
    if (start.empty())
        if (const std::vector<fs::path> known = link::configuredProjects(); !known.empty())
            start = known.front().generic_string();
    return qs(start);
}

bool metered()
{
    return QNetworkInformation::loadBackendByFeatures(QNetworkInformation::Feature::Metered) && QNetworkInformation::instance()->isMetered();
}

QProgressDialog* progressDialog(QWidget* parent, const QString& title, const QString& label)
{
    auto* p = new QProgressDialog(label, QString(), 0, 1000, parent);
    p->setWindowTitle(title);
    p->setWindowModality(Qt::ApplicationModal);
    p->setMinimumDuration(0);
    p->setAutoClose(false);
    p->setAutoReset(false);
    p->setCancelButton(nullptr);
    p->setMinimumWidth(480);
    p->setValue(0);
    return p;
}

std::vector<std::string> strings(const json& j, const char* key)
{
    std::vector<std::string> out;
    for (const json& v : j.value(key, json::array()))
        if (v.is_string())
            out.push_back(v.get<std::string>());
    return out;
}

#ifdef _WIN32
/** Runs the installer through Windows' elevation prompt and waits; returns its exit code, or -1 when it didn't start. */
int runElevated(const fs::path& exe, const std::vector<std::string>& args)
{
    std::wstring params;
    for (const std::string& a : args)
        params += (params.empty() ? L"" : L" ") + std::wstring(L"\"") + QString::fromStdString(a).toStdWString() + L"\"";
    const std::wstring file = exe.wstring();
    SHELLEXECUTEINFOW info{};
    info.cbSize = sizeof(info);
    info.fMask = SEE_MASK_NOCLOSEPROCESS;
    info.lpVerb = L"open";
    info.lpFile = file.c_str();
    info.lpParameters = params.c_str();
    info.nShow = SW_SHOWNORMAL;
    if (!ShellExecuteExW(&info) || !info.hProcess)
        return -1;
    WaitForSingleObject(info.hProcess, INFINITE);
    DWORD code = DWORD(-1);
    GetExitCodeProcess(info.hProcess, &code);
    CloseHandle(info.hProcess);
    return int(code);
}
#endif

bool downloadBootstrapper(QWidget* parent, const fs::path& file, std::string& why)
{
    fs::create_directories(file.parent_path());
    QFile out(QString::fromStdWString(file.wstring()));
    if (!out.open(QIODevice::WriteOnly | QIODevice::Truncate))
    {
        why = "can't write " + paths::toUtf8(file);
        return false;
    }
    QNetworkAccessManager nam;
    QNetworkRequest req{QUrl(link::kBuildToolsUrl)};
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);
    req.setHeader(QNetworkRequest::UserAgentHeader, QCoreApplication::applicationName());
    QNetworkReply* reply = nam.get(req);
    QProgressDialog* bar = progressDialog(parent, kToolsTitle, "Downloading Microsoft's Build Tools installer...");
    QEventLoop loop;
    QObject::connect(reply, &QNetworkReply::readyRead, &loop, [&] { out.write(reply->readAll()); });
    QObject::connect(reply, &QNetworkReply::downloadProgress, bar, [bar](qint64 got, qint64 total) {
        if (total > 0)
            bar->setValue(int(std::min<qint64>(1000, got * 1000 / total)));
    });
    QObject::connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
    loop.exec();
    bar->deleteLater();
    out.write(reply->readAll());
    out.close();
    const bool ok = reply->error() == QNetworkReply::NoError && out.size() > 0;
    if (!ok)
        why = "Downloading Microsoft's installer failed: " + reply->errorString().toStdString();
    reply->deleteLater();
    return ok;
}

/**
 * Shows what the engine needs and, on consent, installs it; `then` runs on the main thread once the installer finished
 * well. Missing pieces Microsoft's installer can't provide (RunUAT) are only reported.
 */
void offerToolchain(QWidget* parent, const json& toolchain, std::function<void()> then)
{
    const std::vector<std::string> missing = strings(toolchain, "missing");
    if (!toolchain.value("runUat", false))
    {
        QMessageBox::warning(parent, kInstallTitle, qs(missing.empty() ? std::string("The engine's RunUAT is missing.") : missing.front()) + ".");
        return;
    }
    QString list;
    for (const std::string& m : missing)
        list += "\n- " + qs(m);
    QMessageBox ask(QMessageBox::Question, kToolsTitle,
                    "Building LilaLink for Unreal " + qs(toolchain.value("engineVersion", std::string())) + " needs:" + list,
                    QMessageBox::NoButton, parent);
    QString detail = "Lila can install them with Microsoft's free Visual Studio Build Tools, choosing the components this "
                     "engine asks for. The download is several gigabytes, and Microsoft's installer shows its progress. Windows "
                     "asks for permission to install.";
    if (metered())
        detail += "\n\nYou're on a metered connection, so this may cost you data.";
    ask.setInformativeText(detail);
    QPushButton* go = ask.addButton("Install", QMessageBox::AcceptRole);
    ask.addButton(QMessageBox::Cancel);
    ask.exec();
    if (ask.clickedButton() != go)
        return;

#ifdef _WIN32
    const fs::path exe = paths::userConfigDir() / "cache" / "buildtools" / "vs_BuildTools.exe";
    std::string why;
    if (!downloadBootstrapper(parent, exe, why))
    {
        QMessageBox::warning(parent, kToolsTitle, qs(why));
        return;
    }
    const std::vector<std::string> args = strings(toolchain, "installArgs");
    log::info("Installing Visual Studio Build Tools: {} {}", paths::toUtf8(exe), json(args).dump());
    QPointer<QProgressDialog> bar = progressDialog(parent, kToolsTitle, "Microsoft's installer is running. Its own window shows the progress.");
    bar->setRange(0, 0);
    std::thread([parent = QPointer<QWidget>(parent), bar, exe, args, then = std::move(then)] {
        const int code = runElevated(exe, args);
        mainq::post([parent, bar, code, then] {
            if (bar)
                bar->deleteLater();
            // 3010 is success with a restart pending.
            if (code == 0 || code == 3010)
            {
                log::info("Visual Studio Build Tools installed (exit code {})", code);
                if (code == 3010)
                    QMessageBox::information(parent, kToolsTitle, "The build tools are installed. Windows wants a restart, but building can go ahead.");
                then();
                return;
            }
            const QString why = code == 1602 ? "The installation was cancelled."
                                : code == -1 ? "Microsoft's installer didn't start."
                                             : QString("Microsoft's installer stopped with code %1. Its logs are the dd_*.log files in "
                                                       "your Temp folder.")
                                                   .arg(code);
            log::warn("Install Build Tools: {}", why.toStdString());
            QMessageBox::warning(parent, kToolsTitle, why);
        });
    }).detach();
#else
    (void)then;
    QMessageBox::information(parent, kToolsTitle, "Installing the build tools from Lila needs Windows.");
#endif
}

/** Builds and installs LilaLink on a thread, with a progress bar and the outcome in a message. */
void buildAndInstall(QWidget* parent, const fs::path& project)
{
    QPointer<QProgressDialog> bar = progressDialog(parent, kInstallTitle, "Building LilaLink with the project's engine...");
    std::thread([parent = QPointer<QWidget>(parent), bar, project] {
        json result;
        std::string error;
        try
        {
            result = link::installPlugin(project, {}, true, [bar](double f, const std::string& line) {
                mainq::post([bar, f, line] {
                    if (!bar)
                        return;
                    bar->setValue(int(f * 1000));
                    bar->setLabelText(qs(line.size() > 96 ? line.substr(0, 93) + "..." : line));
                });
            });
        }
        catch (const std::exception& e)
        {
            error = e.what();
        }
        mainq::post([parent, bar, result, error] {
            if (bar)
                bar->deleteLater();
            if (!error.empty())
            {
                log::error("Install LilaLink: {}", error);
                QMessageBox::warning(parent, kInstallTitle, qs(error));
                return;
            }
            QMessageBox::information(parent, kInstallTitle,
                                     "LilaLink " + qs(result.value("version", std::string())) + " is built and installed. Open the project in "
                                     "Unreal, then use Connect to Unreal.");
        });
    }).detach();
}

/** The project's toolchain report, or null after showing why there is none. */
json toolchainOf(QWidget* parent, const fs::path& project, const char* title)
{
    json t;
    std::string error;
    if (!tryRunUi("unrealToolchain", {{"args", {paths::toUtf8(project)}}}, &t, &error))
    {
        QMessageBox::warning(parent, title, qs(error));
        return nullptr;
    }
    return t;
}
} // namespace

void installPlugin(QWidget* parent)
{
    const QString dir = fileDialog::getExistingDirectory(parent, "Unreal Project Folder", knownProject());
    if (dir.isEmpty())
        return;
    const fs::path project = paths::fromUtf8(dir.toStdString());
    if (link::projectEditorOpen(project))
    {
        QMessageBox::warning(parent, kInstallTitle, "Unreal has this project open. Close the editor, then install LilaLink again.");
        return;
    }
    const json tools = toolchainOf(parent, project, kInstallTitle);
    if (tools.is_null())
        return;
    if (tools.value("ready", false))
    {
        buildAndInstall(parent, project);
        return;
    }
    QPointer<QWidget> p = parent;
    offerToolchain(parent, tools, [p, project] {
        const json again = toolchainOf(p, project, kInstallTitle);
        if (again.is_null())
            return;
        if (!again.value("ready", false))
        {
            QString list;
            for (const std::string& m : strings(again, "missing"))
                list += "\n- " + qs(m);
            QMessageBox::warning(p, kInstallTitle, "The installer finished, but this is still missing:" + list);
            return;
        }
        buildAndInstall(p, project);
    });
}

void installBuildTools(QWidget* parent)
{
    QString dir = knownProject();
    if (dir.isEmpty())
        dir = fileDialog::getExistingDirectory(parent, "Unreal Project Folder (for its engine's requirements)");
    if (dir.isEmpty())
        return;
    const json tools = toolchainOf(parent, paths::fromUtf8(dir.toStdString()), kToolsTitle);
    if (tools.is_null())
        return;
    if (tools.value("ready", false))
    {
        QMessageBox::information(parent, kToolsTitle,
                                 "This computer has what Unreal " + qs(tools.value("engineVersion", std::string())) + " needs: MSVC " +
                                     qs(tools.value("toolset", std::string())) + " and Windows SDK " + qs(tools.value("sdk", std::string())) + ".");
        return;
    }
    QPointer<QWidget> p = parent;
    offerToolchain(parent, tools, [p] { QMessageBox::information(p, kToolsTitle, "The build tools are installed. Install LilaLink in Project now builds the plugin."); });
}

void registerActions(QWidget* window)
{
    QPointer<QWidget> w = window;
    actions::add({.id = "unreal.installPlugin",
                  .label = "Install LilaLink in Project...",
                  .category = "Unreal",
                  .run = [w] { installPlugin(w); },
                  .doc = "Builds the LilaLink plugin that comes with this Lila for an Unreal project's engine and installs it in "
                         "the project, so it opens without a rebuild prompt. Offers to install the C++ tools the engine needs first. "
                         "Close the project's editor first.",
                  .python = "unrealInstallPlugin(\"D:/Game\")",
                  .keywords = {"lilalink", "plugin", "update", "unreal", "install", "uproject", "build", "compile"}});
    actions::add({.id = "unreal.installBuildTools",
                  .label = "Install Build Tools...",
                  .category = "Unreal",
                  .run = [w] { installBuildTools(w); },
                  .doc = "Installs Microsoft's free Visual Studio Build Tools with the C++ compiler and Windows SDK your Unreal "
                         "engine asks for, so Install LilaLink in Project can build the plugin. Shows what it installs and asks first.",
                  .python = "unrealToolchain(\"D:/Game\")",
                  .keywords = {"visual studio", "msvc", "compiler", "c++", "build tools", "lilalink", "unreal", "sdk"}});
}
} // namespace lila::ui::unrealSetup
