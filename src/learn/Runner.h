#pragma once

#include "core/Export.h"
#include "learn/Checks.h"
#include "learn/Lesson.h"

#include <functional>
#include <string>
#include <vector>

/**
 * The learner's side: one lesson at a time, never modal and never locking the UI. The step panel, Python and MCP all
 * drive this. Events reach listeners as (name, data): started, step, passed, checked, chapterDone, finished, paused,
 * resumed, stopped.
 */
namespace lila::learn::runner
{
struct State
{
    std::string lesson;
    int chapter = -1;
    int step = -1; // within the chapter
    bool active = false;
    bool paused = false;
    std::vector<checks::Result> results;
    bool passed = false; // every accepted check passes (or the step has none it can fail)
    /** Make It Yours: only the structural checks run (a mesh exists, it has UVs, a material), not how close it is. */
    bool makeItYours = false;
};

/**
 * Starts a lesson. resume: back to the saved step in the learner's own scene; otherwise from the first step's start
 * checkpoint. False with err for an unknown lesson or a scene that won't load.
 */
LILA_SCENE_API bool start(const std::string& lessonId, bool resume = true, std::string* err = nullptr);
/** Saves the learner's scene and ends the session. */
LILA_SCENE_API void stop();
LILA_SCENE_API void pause();
LILA_SCENE_API void resume();

LILA_SCENE_API const State& state();
LILA_SCENE_API const Lesson* lesson();
LILA_SCENE_API const Step* step();
LILA_SCENE_API int flatStep();

/** Runs the step's checks; marks it done the first time they pass. */
LILA_SCENE_API const std::vector<checks::Result>& refresh();
/**
 * refresh() with the heavy checks (shape) on a worker thread, for re-checking while the learner works. The results land
 * on the main thread with a "checked" event; a newer edit's run replaces an older one's.
 */
LILA_SCENE_API void refreshLater();
/** To the next step; false when the step hasn't passed (use closeEnough) or there is none. */
LILA_SCENE_API bool next();
LILA_SCENE_API bool back();
/** Marks the step done as close enough and moves on. */
LILA_SCENE_API bool closeEnough();
/** Replays the step's solution as one undo step; when it no longer runs, opens the step's end checkpoint instead. */
LILA_SCENE_API bool doItForMe(std::string* err = nullptr);
/** Opens the chapter's start checkpoint and goes to its first step. */
LILA_SCENE_API bool skipToChapter(int chapter, std::string* err = nullptr);
/**
 * Switches between Follow (every check) and Make It Yours (structural checks only) and remembers it for the lesson.
 * False when the lesson locks its mode (lesson.json "modeLocked").
 */
LILA_SCENE_API bool setMakeItYours(bool on);
LILA_SCENE_API bool goToStep(const std::string& stepId, bool openStart = false, std::string* err = nullptr);

/** state() and the step as JSON, for Python and MCP. */
LILA_SCENE_API json status();

using Listener = std::function<void(const std::string& event, const json& data)>;
LILA_SCENE_API int addListener(Listener fn);
LILA_SCENE_API void removeListener(int id);
} // namespace lila::learn::runner
