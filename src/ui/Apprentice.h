#pragma once

#include "core/Export.h"

#include <functional>
#include <string>

class QMainWindow;
class QWidget;

namespace lila::ui
{
class ViewportWidget;
}

/**
 * Apprentice in the window: Help > Apprentice (Learn, Record Lesson, Drop Marker, Lesson Editor, Step Panel), the
 * recording badge in the viewport, the Learn button at the tool box foot, the step panel, the Learn hub and the lesson
 * editor, live checks while a lesson runs, and the first-run and welcome offers of the day-one lesson.
 */
namespace lila::ui::apprentice
{
/** The day-one lesson offered at first run and on the welcome page, once it is installed. */
inline constexpr const char* kFirstLesson = "teddy-bear";
/** Set once the Learn hub has been opened; the Learn button draws the eye until then. */
inline constexpr const char* kHubOpenedPref = "/apprentice/hubOpened";
/** Startups whose welcome page offered the day-one lesson and closed without it being started. */
inline constexpr const char* kWelcomeSkipsPref = "/apprentice/welcomeSkips";
/** Whether the running step's ghost target is drawn, and how strongly (0 to 1). */
inline constexpr const char* kGhostPref = "/apprentice/ghost";
inline constexpr const char* kGhostOpacityPref = "/apprentice/ghostOpacity";

/** mayReplaceScene asks to save unsaved changes before a lesson replaces the scene; false keeps the scene. */
LILA_UI_API void install(QMainWindow* window, std::function<ViewportWidget*()> activeView, std::function<bool()> mayReplaceScene = {});

/**
 * Starts or resumes a lesson and shows the step panel. confirm asks to save unsaved work first (pass false when the
 * caller already asked). False, with the reason logged, when it can't or the user kept their scene.
 */
LILA_UI_API bool startLesson(const std::string& id, bool resume = true, bool confirm = true);
LILA_UI_API void openHub();
LILA_UI_API void openEditor();
/** Asks the active viewport for a frame, after the ghost or badge changed. */
LILA_UI_API void redrawViews();

/** True while the Learn button's sweep is still due (the hub never opened), so the Guide's sweep waits its turn. */
LILA_UI_API bool learnSweepPending();

/** The day-one lesson is installed (built-in or user). */
LILA_UI_API bool firstLessonInstalled();
/** The welcome page shows the "Make a teddy bear" button: installed, never started, skipped fewer than twice. */
LILA_UI_API bool welcomeOffersFirstLesson();
/** The welcome page closed while it offered the day-one lesson and the lesson wasn't started. */
LILA_UI_API void welcomeOfferSkipped();

/** Runs fn now when no lesson is running, else once the lesson stops or finishes (the floating shelf intro waits). */
LILA_UI_API void afterLesson(std::function<void()> fn);

/** Telemetry for the first-run offer: what was picked on the setup page ("lesson", "sample", "empty"). */
LILA_UI_API void setupChoice(const std::string& choice, bool offered);
/** Telemetry: the day-one lesson was offered ("setup", "welcome"). */
LILA_UI_API void offered(const std::string& where);
} // namespace lila::ui::apprentice
