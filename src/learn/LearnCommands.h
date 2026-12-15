#pragma once

#include "core/Export.h"
#include "learn/Lesson.h"

/** Apprentice's commands: aliases, lessons, lessonInfo, lessonRecord, lessonFromRecording, lessonDraft, lessonEdit,
 * lessonSave, lessonRerecord, lessonRun, lessonVerify, lessonReplay, lessonProgress. */
namespace lila::learn
{
LILA_SCENE_API void registerCommands();
/** The lesson with its text merged into each step, as the editor and the API show it. */
LILA_SCENE_API json fullJson(const Lesson& lesson);
} // namespace lila::learn
