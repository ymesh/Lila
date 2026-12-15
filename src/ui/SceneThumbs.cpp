#include "ui/SceneThumbs.h"

#include "core/Log.h"
#include "core/Paths.h"
#include "io/SceneFile.h"
#include "ui/AgentCapture.h"

#include <QApplication>
#include <QCryptographicHash>
#include <QImage>
#include <QTimer>

namespace lila::ui::sceneThumbs
{
namespace fs = std::filesystem;

namespace
{
/** 16:9 at twice the size the recent list draws it. */
constexpr int kWidth = 160, kHeight = 90;
/** Long enough after an open for the view to frame and the first textures to arrive. */
constexpr int kSettleMs = 2500;
} // namespace

fs::path file(const fs::path& scene)
{
    std::error_code ec;
    const fs::path abs = fs::absolute(scene, ec);
    const QByteArray key = QString::fromStdWString((ec ? scene : abs).lexically_normal().wstring()).toLower().toUtf8();
    const std::string hash = QCryptographicHash::hash(key, QCryptographicHash::Sha1).toHex().left(16).toStdString();
    return paths::userConfigDir() / "cache" / "sceneThumbs" / (hash + ".jpg");
}

QString existing(const fs::path& scene)
{
    const fs::path f = file(scene);
    std::error_code ec;
    return fs::is_regular_file(f, ec) ? QString::fromStdWString(f.wstring()) : QString();
}

void capture(const fs::path& scene)
{
    try
    {
        ui::capture::Options o;
        o.width = kWidth;
        o.height = kHeight;
        o.display = "shaded";
        o.view = "three-quarter";
        o.grid = false;
        o.showSelection = false;
        o.label = false;
        o.samples = 4;
        const QImage image = ui::capture::render(o);
        const fs::path out = file(scene);
        std::error_code ec;
        fs::create_directories(out.parent_path(), ec);
        if (image.isNull() || !image.save(QString::fromStdWString(out.wstring()), "JPG", 88))
            log::debug("scene thumbnail: could not write {}", out.string());
    }
    catch (const std::exception& e)
    {
        log::debug("scene thumbnail: {}", e.what());
    }
}

void captureIfStale(const fs::path& scene)
{
    std::error_code ec;
    const fs::path thumb = file(scene);
    if (fs::exists(thumb, ec) && fs::last_write_time(thumb, ec) >= fs::last_write_time(scene, ec))
        return;
    QTimer::singleShot(kSettleMs, qApp, [scene] {
        // Skipped when another scene replaced it in the meantime.
        if (io::currentPath() == scene)
            capture(scene);
    });
}
} // namespace lila::ui::sceneThumbs
