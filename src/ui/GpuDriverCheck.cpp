#include "ui/GpuDriverCheck.h"

#include "core/CrashHandler.h"
#include "core/Log.h"
#include "core/Paths.h"
#include "core/PrefStore.h"
#include "render/Renderer.h"
#include "ui/Actions.h"
#include "ui/Controls.h"
#include "ui/Icons.h"
#include "ui/Theme.h"

#include <QApplication>
#include <QComboBox>
#include <QDateTime>
#include <QDesktopServices>
#include <QFile>
#include <QFrame>
#include <QHBoxLayout>
#include <QLabel>
#include <QMainWindow>
#include <QNetworkAccessManager>
#include <QNetworkInformation>
#include <QNetworkReply>
#include <QPalette>
#include <QPointer>
#include <QPushButton>
#include <QRegularExpression>
#include <QStatusBar>
#include <QTimer>
#include <QToolButton>
#include <QUrl>
#include <QVariantAnimation>
#include <QVBoxLayout>

#include <algorithm>
#include <charconv>
#include <filesystem>
#include <fstream>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dxgi.h>
#endif

namespace lila::ui::gpuDriver
{
namespace
{
using nlohmann::json;
namespace fs = std::filesystem;

constexpr const char* kRemindPref = "/gpuDriver/remindAt";
constexpr const char* kSkipPref = "/gpuDriver/skip";
constexpr const char* kFetchedPref = "/gpuDriver/fetchedAt";
constexpr const char* kListUrl = "https://lila-3d.github.io/gpu-drivers.json";
constexpr int kDefaultRemind = 3;

fs::path cachedList() { return paths::userConfigDir() / "cache" / "gpu-drivers.json"; }

json readJson(const fs::path& p)
{
    std::ifstream f(p);
    if (!f)
        return nullptr;
    return json::parse(f, nullptr, false);
}

/** The bundled list, or the downloaded one when it is newer. */
json driverList()
{
    json bundled = readJson(paths::resourcesDir() / "gpu-drivers.json");
    json cached = readJson(cachedList());
    auto updated = [](const json& j) { return j.is_object() ? j.value("updated", std::string()) : std::string(); };
    if (cached.is_object() && cached.contains("vendors") && updated(cached) > updated(bundled))
        return cached;
    return bundled;
}

/** The installed driver of the GPU with these ids, from DXGI. */
std::optional<Version> installedVersion(uint32_t vendorId, uint32_t deviceId)
{
#ifdef _WIN32
    IDXGIFactory1* factory = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory))))
        return std::nullopt;
    std::optional<Version> out;
    IDXGIAdapter1* adapter = nullptr;
    for (UINT i = 0; !out && factory->EnumAdapters1(i, &adapter) != DXGI_ERROR_NOT_FOUND; ++i)
    {
        DXGI_ADAPTER_DESC1 d{};
        adapter->GetDesc1(&d);
        LARGE_INTEGER umd{};
        if (d.VendorId == vendorId && d.DeviceId == deviceId && SUCCEEDED(adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &umd)))
            out = Version{HIWORD(umd.HighPart), LOWORD(umd.HighPart), HIWORD(umd.LowPart), LOWORD(umd.LowPart)};
        adapter->Release();
    }
    factory->Release();
    return out;
#else
    (void)vendorId;
    (void)deviceId;
    return std::nullopt;
#endif
}

/** What the check found for this machine's GPU; empty name while the renderer is not up. */
struct Status
{
    std::string gpu;
    std::optional<Line> line;
    std::optional<Version> installed;
    int behind = 0;
};

Status currentStatus()
{
    Status s;
    const render::Renderer::GpuInfo info = render::Renderer::get().gpuInfo();
    s.gpu = info.name;
    if (s.gpu.empty())
        return s;
    s.line = lineFor(driverList(), info.vendorId, info.name);
    s.installed = installedVersion(info.vendorId, info.deviceId);
    if (s.line && s.installed)
        s.behind = releasesBehind(*s.line, *s.installed);
    return s;
}

bool worthReminding(const Status& s)
{
    const int at = remindAt();
    return s.line && s.installed && at > 0 && s.behind >= at &&
           PrefStore::get().value<std::string>("general", kSkipPref, "") != versionText(*s.installed);
}

QPointer<QToolButton> gChip;
bool gPulsed = false;

/** A few slow pulses of the warning colour behind the chip, once a session, so the eye finds it in the status bar. */
void pulse(QToolButton* chip)
{
    const QColor c = themeColor("issueWarning");
    const QColor text = themeColor("brightText");
    auto* anim = new QVariantAnimation(chip);
    anim->setStartValue(0.0);
    anim->setEndValue(1.0);
    anim->setDuration(4000);
    const QPalette rest = chip->palette();
    chip->setAutoFillBackground(true);
    chip->setBackgroundRole(QPalette::Window);
    QObject::connect(anim, &QVariantAnimation::valueChanged, chip, [chip, c, text, rest](const QVariant& v) {
        // Three pulses, easing out to nothing.
        const double t = v.toDouble();
        const double a = 0.5 * (1.0 - std::cos(t * 6.0 * 3.14159265358979)) * (1.0 - t * 0.5);
        QPalette pal = rest;
        QColor fill = c;
        fill.setAlpha(int(a * 110));
        pal.setColor(QPalette::Window, fill);
        pal.setColor(QPalette::ButtonText, text);
        chip->setPalette(pal);
    });
    QObject::connect(anim, &QVariantAnimation::finished, chip, [chip, rest] {
        chip->setAutoFillBackground(false);
        chip->setPalette(rest);
    });
    anim->start(QAbstractAnimation::DeleteWhenStopped);
}

void refreshChip()
{
    if (!gChip)
        return;
    const Status s = currentStatus();
    const bool show = worthReminding(s);
    gChip->setVisible(show);
    if (show && !std::exchange(gPulsed, true))
        pulse(gChip);
}

/** Fetches the website's list at most once a day, never on a metered connection. */
void refreshList()
{
    PrefStore& prefs = PrefStore::get();
    const int64_t now = QDateTime::currentSecsSinceEpoch();
    if (now - prefs.value<int64_t>("general", kFetchedPref, 0) < 24 * 3600)
        return;
    if (QNetworkInformation::loadBackendByFeatures(QNetworkInformation::Feature::Metered) && QNetworkInformation::instance()->isMetered())
        return;
    prefs.set("general", kFetchedPref, now);
    static QPointer<QNetworkAccessManager> nam;
    if (!nam)
        nam = new QNetworkAccessManager(qApp);
    QNetworkRequest req{QUrl(QString::fromLatin1(kListUrl))};
    req.setTransferTimeout(10000);
    QNetworkReply* reply = nam->get(req);
    QObject::connect(reply, &QNetworkReply::finished, qApp, [reply] {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError)
            return;
        const QByteArray body = reply->readAll();
        const json j = json::parse(body.toStdString(), nullptr, false);
        if (!j.is_object() || !j.contains("vendors"))
            return;
        std::error_code ec;
        fs::create_directories(cachedList().parent_path(), ec);
        std::ofstream(cachedList(), std::ios::binary).write(body.constData(), body.size());
        refreshChip();
    });
}

QString behindText(int n) { return n == 1 ? "1 update behind" : QString("%1 updates behind").arg(n); }

/** The driver details and the download, with the reminder settings kept small under them. */
void showPopover(QWidget* anchor)
{
    const Status s = currentStatus();
    auto* pop = new QFrame(anchor ? anchor->window() : nullptr, Qt::Popup);
    pop->setAttribute(Qt::WA_DeleteOnClose);
    pop->setFrameShape(QFrame::StyledPanel);
    auto* v = new QVBoxLayout(pop);
    v->setContentsMargins(12, 10, 12, 10);
    v->setSpacing(4);

    auto* title = new QLabel(QString::fromStdString(s.gpu.empty() ? std::string("No GPU in use") : s.gpu), pop);
    QFont bold = title->font();
    bold.setBold(true);
    title->setFont(bold);
    v->addWidget(title);

    QString detail;
    if (!s.installed)
        detail = "Driver version unknown";
    else if (!s.line)
        detail = QString("Driver %1, not in Lila's driver list").arg(QString::fromStdString(versionText(*s.installed)));
    else
        detail = QString("Driver %1, %2").arg(QString::fromStdString(displayName(*s.line, *s.installed)), s.behind == 0 ? QString("up to date") : behindText(s.behind));
    auto* details = new QLabel(detail, pop);
    if (s.installed)
        details->setToolTip(QString("Windows driver version %1").arg(QString::fromStdString(versionText(*s.installed))));
    v->addWidget(details);
    if (s.line && s.behind > 0)
    {
        auto* why = new QLabel("Newer drivers fix crashes and drawing problems.", pop);
        why->setForegroundRole(QPalette::PlaceholderText);
        v->addWidget(why);
    }

    if (s.line)
    {
        v->addSpacing(6);
        auto* download = new QPushButton(icon("download"), "Download Driver", pop);
        download->setDefault(true);
        download->setToolTip(QString::fromStdString(s.line->name + ": " + s.line->download));
        const std::string url = s.line->download;
        QObject::connect(download, &QPushButton::clicked, pop, [pop, url] {
            QDesktopServices::openUrl(QUrl(QString::fromStdString(url)));
            pop->close();
        });
        v->addWidget(download);
    }

    // The ways to quiet it sit below the download, smaller, as the crash reporter's choices do.
    v->addSpacing(8);
    auto* row = new QHBoxLayout;
    row->setSpacing(6);
    auto* remindLabel = new QLabel("Remind me", pop);
    remindLabel->setForegroundRole(QPalette::PlaceholderText);
    auto* remind = new QComboBox(pop);
    for (const auto& [n, label] : remindChoices())
    {
        remind->addItem(QString::fromStdString(label), n);
        if (n == remindAt())
            remind->setCurrentIndex(remind->count() - 1);
    }
    remind->setToolTip("How far behind the driver gets before the status bar mentions it");
    QObject::connect(remind, &QComboBox::currentIndexChanged, remind, [remind](int) {
        PrefStore::get().set("general", kRemindPref, remind->currentData().toInt());
        refreshChip();
    });
    row->addWidget(remindLabel);
    row->addWidget(remind);
    row->addStretch(1);
    if (s.installed && s.line && s.behind > 0)
    {
        auto* skip = new QToolButton(pop);
        skip->setText("Skip This Driver");
        skip->setAutoRaise(true);
        skip->setToolTip("No reminder until a different driver is installed");
        const std::string installed = versionText(*s.installed);
        QObject::connect(skip, &QToolButton::clicked, pop, [pop, installed] {
            PrefStore::get().set("general", kSkipPref, installed);
            refreshChip();
            pop->close();
        });
        row->addWidget(skip);
    }
    v->addLayout(row);

    pop->adjustSize();
    QPoint at = QCursor::pos();
    if (anchor)
        at = anchor->mapToGlobal(QPoint(anchor->width(), 0)) - QPoint(pop->width(), pop->height() + 4);
    pop->move(at);
    pop->show();
}
} // namespace

std::optional<Version> parseVersion(const std::string& text)
{
    Version v{};
    size_t at = 0;
    for (int i = 0; i < 4; ++i)
    {
        const size_t end = i < 3 ? text.find('.', at) : text.size();
        if (end == std::string::npos)
            return std::nullopt;
        auto [p, ec] = std::from_chars(text.data() + at, text.data() + end, v[size_t(i)]);
        if (ec != std::errc() || p != text.data() + end)
            return std::nullopt;
        at = end + 1;
    }
    return v;
}

std::string versionText(const Version& v)
{
    return std::to_string(v[0]) + "." + std::to_string(v[1]) + "." + std::to_string(v[2]) + "." + std::to_string(v[3]);
}

std::optional<Line> lineFor(const json& list, uint32_t vendorId, const std::string& gpuName)
{
    if (!list.is_object() || !list.contains("vendors"))
        return std::nullopt;
    char id[8];
    std::snprintf(id, sizeof(id), "0x%04X", vendorId);
    auto vendor = list["vendors"].find(id);
    if (vendor == list["vendors"].end() || !vendor->is_object())
        return std::nullopt;
    for (const json& l : vendor->value("lines", json::array()))
    {
        const std::string match = l.value("match", std::string());
        if (!match.empty() && !QRegularExpression(QString::fromStdString(match), QRegularExpression::CaseInsensitiveOption)
                                    .match(QString::fromStdString(gpuName))
                                    .hasMatch())
            continue;
        Line line{vendor->value("name", std::string()), l.value("name", std::string()), l.value("download", std::string()), {}};
        for (const json& r : l.value("releases", json::array()))
            if (std::optional<Version> v = parseVersion(r.value("windows", std::string())))
            {
                line.releases.push_back(*v);
                line.names.push_back(r.value("name", std::string()));
            }
        return line;
    }
    return std::nullopt;
}

std::string displayName(const Line& line, const Version& installed)
{
    for (size_t i = 0; i < line.releases.size() && i < line.names.size(); ++i)
        if (line.releases[i] == installed && !line.names[i].empty())
            return line.names[i];
    return versionText(installed);
}

int releasesBehind(const Line& line, const Version& installed)
{
    if (auto at = std::ranges::find(line.releases, installed); at != line.releases.end())
        return int(at - line.releases.begin());
    auto newer = std::ranges::find_if(line.releases, [&](const Version& r) { return !(r > installed); });
    return int(newer - line.releases.begin());
}

std::optional<Outdated> outdated(int atLeast)
{
    const Status s = currentStatus();
    if (!s.line || !s.installed || s.behind < std::max(1, atLeast))
        return std::nullopt;
    return Outdated{s.gpu, displayName(*s.line, *s.installed), s.line->download, s.behind};
}

void openDownload(const Outdated& o) { QDesktopServices::openUrl(QUrl(QString::fromStdString(o.download))); }

int remindAt() { return PrefStore::get().value<int>("general", kRemindPref, kDefaultRemind); }

const std::vector<std::pair<int, std::string>>& remindChoices()
{
    static const std::vector<std::pair<int, std::string>> choices = {
        {1, "1 update behind"}, {3, "3 updates behind"}, {5, "5 updates behind"}, {10, "10 updates behind"}, {0, "Never"}};
    return choices;
}

void registerActions()
{
    actions::add({.id = "help.gpuDriver",
                  .label = "Check GPU Driver...",
                  .category = "Help",
                  .run = [] { showPopover(gChip && gChip->isVisible() ? gChip.data() : nullptr); },
                  .doc = "Shows the GPU's driver version, how far behind its vendor's latest it is, and where to download a newer one.",
                  .python = "lila.ui.run_action(\"help.gpuDriver\")",
                  .icon = "device-desktop-cog",
                  .keywords = {"graphics driver", "update driver", "nvidia", "amd", "intel"}});
}

void install(QMainWindow* window)
{
    auto* chip = new QToolButton(window);
    chip->setIcon(controls::tintedIcon("alert-triangle", "issueWarning"));
    chip->setText("GPU driver out of date");
    chip->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    chip->setProperty("lilaRawColors", true);
    chip->setAutoRaise(true);
    chip->setForegroundRole(QPalette::PlaceholderText);
    chip->setToolTip("A newer graphics driver is out. Click for the download.");
    chip->hide();
    QObject::connect(chip, &QToolButton::clicked, chip, [chip] { showPopover(chip); });
    window->statusBar()->insertPermanentWidget(0, chip);
    gChip = chip;

    // The renderer starts after the window; check once it is up.
    auto* wait = new QTimer(chip);
    QObject::connect(wait, &QTimer::timeout, chip, [wait] {
        if (render::Renderer::get().gpuInfo().name.empty())
            return;
        wait->stop();
        wait->deleteLater();
        // For crash reports and support bundles, not the status line.
        const Status s = currentStatus();
        if (s.installed)
            crash::setContext("gpu", "driver.windows", versionText(*s.installed));
        if (s.line && s.installed)
            crash::setContext("gpu", "driver.behind", std::to_string(s.behind) + " (" + s.line->name + ")");
        refreshChip();
        refreshList();
    });
    wait->start(2000);
}
} // namespace lila::ui::gpuDriver
