#include <doctest/doctest.h>

#include "core/PrefStore.h"
#include "learn/Library.h"
#include "ui/Apprentice.h"
#include "ui/Theme.h"

#include <QApplication>
#include <QCheckBox>
#include <QDialog>
#include <QPushButton>
#include <QRadioButton>
#include <QTimer>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>

using namespace lila;
namespace fs = std::filesystem;

namespace
{
/** Runs the start page, saving a grab to LILA_START_PAGE_GRAB when set, and picks the radio whose text starts with pick. */
std::string runAndPick(const QString& pick, QStringList* shown)
{
    QTimer::singleShot(50, [pick, shown] {
        for (QWidget* w : QApplication::topLevelWidgets())
        {
            auto* d = qobject_cast<QDialog*>(w);
            if (!d || !d->isVisible())
                continue;
            for (QRadioButton* r : d->findChildren<QRadioButton*>())
            {
                *shown << r->text();
                if (!pick.isEmpty() && r->text().startsWith(pick))
                    r->setChecked(true);
            }
            if (const char* grab = std::getenv("LILA_START_PAGE_GRAB"))
                d->grab().save(QString::fromUtf8(grab));
            if (pick == "<esc>")
                d->reject();
            else
                d->accept();
        }
    });
    return ui::runStartPage(nullptr);
}
} // namespace

TEST_CASE("How do you want to start? offers the lesson only when it is installed, and is shown once")
{
    PrefStore::get().remove("general", ui::kStartPageShownPref);
    QStringList shown;
    CHECK(runAndPick("Start with", &shown) == "empty");
    CHECK_FALSE(shown.join("|").contains("teddy bear"));
    CHECK(PrefStore::get().value<bool>("general", ui::kStartPageShownPref, false));

    const fs::path dir = fs::temp_directory_path() / "lila_start_page_lessons";
    fs::remove_all(dir);
    fs::create_directories(dir);
    fs::copy(fs::path(LILA_TEST_SOURCE_DIR) / "tests" / "learn" / "fixtures" / "test-cube", dir / "teddy-bear", fs::copy_options::recursive);
    {
        // The fixture under the day-one lesson's id.
        const fs::path manifest = dir / "teddy-bear" / "lesson.json";
        nlohmann::json doc = nlohmann::json::parse(std::ifstream(manifest));
        doc["id"] = ui::apprentice::kFirstLesson;
        std::ofstream(manifest) << doc.dump(2);
    }
    learn::library::addSource({"studio", dir, "startPageTest"});
    REQUIRE(ui::apprentice::firstLessonInstalled());
    shown.clear();
    // The lesson is the default pick.
    CHECK(runAndPick("", &shown) == "lesson");
    CHECK(shown.join("|").contains("teddy bear"));

    // Esc or the close button: nothing picked, and it doesn't come back.
    PrefStore::get().remove("general", ui::kStartPageShownPref);
    shown.clear();
    CHECK(runAndPick("<esc>", &shown).empty());
    CHECK(PrefStore::get().value<bool>("general", ui::kStartPageShownPref, false));
    learn::library::removeSourcesOwned("startPageTest");
}

TEST_CASE("first-run setup stores the usage statistics choice only once it is finished")
{
    PrefStore& prefs = PrefStore::get();
    for (const bool keep : {true, false})
    {
        prefs.remove("general", ui::kTelemetryUsagePref);
        bool ticked = false, storedEarly = true;
        QTimer::singleShot(50, [&] {
            for (QWidget* w : QApplication::topLevelWidgets())
            {
                auto* d = qobject_cast<QDialog*>(w);
                if (!d || !d->isVisible())
                    continue;
                for (QCheckBox* box : d->findChildren<QCheckBox*>())
                    if (box->text().startsWith("Send usage statistics"))
                    {
                        ticked = box->isChecked();
                        box->setChecked(keep);
                    }
                // No day-one lesson here, so setup has no start page.
                for (QRadioButton* r : d->findChildren<QRadioButton*>())
                    CHECK_FALSE(r->text().startsWith("Explore a sample scene"));
                storedEarly = !prefs.value("general", ui::kTelemetryUsagePref).is_null();
                d->accept();
            }
        });
        ui::runFirstRunSetup(nullptr);
        CHECK(ticked);
        CHECK_FALSE(storedEarly);
        CHECK(prefs.value("general", ui::kTelemetryUsagePref) == json(keep));
    }
    prefs.remove("general", ui::kTelemetryUsagePref);
}
