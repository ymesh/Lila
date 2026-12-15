#pragma once

#include "core/Export.h"
#include "learn/Lesson.h"

#include <filesystem>
#include <string>
#include <vector>

/**
 * Learner progress, in <config>/lessons/progress.json, keyed by lesson id, then step id (never by index). Each done
 * step keeps the lesson version and the step's content hash it was done with: when a lesson update changes a step, that
 * step reopens with an "updated" tag; unchanged steps stay done and removed steps drop out.
 */
namespace lila::learn::progress
{
struct StepState
{
    bool done = false;
    bool closeEnough = false; // passed with "Close enough, continue"
    bool updated = false;     // was done, but the step changed since
};

/** Re-reads the file (tests and other processes). */
LILA_SCENE_API void reload();

LILA_SCENE_API bool started(const std::string& lessonId);
LILA_SCENE_API bool finished(const std::string& lessonId);
LILA_SCENE_API StepState step(const Lesson& lesson, const Step& step);
LILA_SCENE_API int stepsDone(const Lesson& lesson);
LILA_SCENE_API bool chapterDone(const Lesson& lesson, int chapter);

/** The step to resume at: the saved current step if it still exists, else the first step not done. Empty when none. */
LILA_SCENE_API std::string resumeStep(const Lesson& lesson);
/** The learner's own scene for the lesson, saved on pause; empty when there is none. */
LILA_SCENE_API std::filesystem::path scene(const std::string& lessonId);
/** Where that scene is written. */
LILA_SCENE_API std::filesystem::path scenePath(const std::string& lessonId);

LILA_SCENE_API void markStarted(const Lesson& lesson);
LILA_SCENE_API void markStep(const Lesson& lesson, const Step& step, bool closeEnough = false);
LILA_SCENE_API void setCurrent(const Lesson& lesson, const std::string& stepId);
LILA_SCENE_API void setScene(const std::string& lessonId, const std::filesystem::path& scene);
/** Marks finished; returns true the first time. */
LILA_SCENE_API bool markFinished(const Lesson& lesson);
/** Marks a chapter's completion as reported; returns true the first time. */
LILA_SCENE_API bool markChapterReported(const Lesson& lesson, int chapter);
LILA_SCENE_API void reset(const std::string& lessonId);
/** The learner's mode for a lesson: "follow" or "makeItYours"; empty when they never picked one. */
LILA_SCENE_API std::string mode(const std::string& lessonId);
LILA_SCENE_API void setMode(const Lesson& lesson, const std::string& mode);

/** Progress for one lesson as stored, null for none. */
LILA_SCENE_API json raw(const std::string& lessonId);
} // namespace lila::learn::progress
