#pragma once

#include "core/Export.h"
#include "learn/Lesson.h"

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

/**
 * The lesson editor's model: a recording cut into a lesson. Markers become steps; each step's solution is the commands
 * recorded between its markers and its start state is the checkpoint at the earlier one. Trimming a step replays it from
 * its start to make a new end checkpoint, and every later step is replayed after it, so checkpoints stay the truth.
 */
namespace lila::learn::authoring
{
struct FromRecordingOptions
{
    std::string id;    // idFromTitle(title) when empty
    std::string title; // "Untitled lesson" when empty
    /** Commands an agent ran over MCP are labelled in the journal and left out unless this is set. */
    bool includeAgent = false;
    bool autoChapter = true;
};

/** Throws std::runtime_error when the recording can't be read or holds no step. */
LILA_SCENE_API Lesson fromRecording(const std::filesystem::path& recording, const FromRecordingOptions& options = {});

/**
 * Groups steps into chapters by the kind of work their commands do (modelling, UVs, materials and textures) and
 * splits at idle gaps of two minutes or more. Chapter ids and titles are regenerated.
 */
LILA_SCENE_API void autoChapter(Lesson& lesson);

/** Drops commands an undo took back straight after, and the undos themselves. A redo leaves the run as it was. */
LILA_SCENE_API std::vector<Call> collapseUndos(std::vector<Call> calls);

/**
 * Replays steps from flat index `from` on: each opens its start checkpoint, runs its solution and saves a fresh end
 * checkpoint into workDir, which becomes the next step's start. False with err at the first step that fails.
 */
LILA_SCENE_API bool regenerate(Lesson& lesson, int from, const std::filesystem::path& workDir, std::string* err = nullptr);

/** Removes the solution calls at `indices` from a step and regenerates from it. */
LILA_SCENE_API bool trim(Lesson& lesson, const std::string& stepId, std::vector<int> indices, const std::filesystem::path& workDir,
                         std::string* err = nullptr);

/**
 * Replaces a step with a re-recording made from its start checkpoint: the recording's commands become the solution and
 * its end checkpoint the step's end. Later steps are regenerated.
 */
LILA_SCENE_API bool replaceStep(Lesson& lesson, const std::string& stepId, const std::filesystem::path& recording,
                                const std::filesystem::path& workDir, std::string* err = nullptr);

/**
 * Writes the lesson as a package folder <root>/<id>: checkpoints copied in under checkpoints/, the recording's journal
 * under recording/, lesson.json and strings/en.json. Returns the folder. Throws std::runtime_error.
 */
LILA_SCENE_API std::filesystem::path save(const Lesson& lesson, const std::filesystem::path& root, const std::filesystem::path& recording = {});

/** Folds a step into the one before it: one step from the earlier start to the later end. False with err for the first step. */
LILA_SCENE_API bool mergeIntoPrevious(Lesson& lesson, const std::string& stepId, std::string* err = nullptr);

/** Drops a step; the step after it starts where the one before ended, and the steps from there are replayed. */
LILA_SCENE_API bool removeStep(Lesson& lesson, const std::string& stepId, const std::filesystem::path& workDir, std::string* err = nullptr);

/** The draft the editor works on. */
struct Draft
{
    Lesson lesson;
    std::filesystem::path recording; // the recording it was cut from; empty for an opened package
    std::filesystem::path work;      // where regenerated checkpoints go
};

LILA_SCENE_API Draft* current();
LILA_SCENE_API Draft& setCurrent(Draft draft);
LILA_SCENE_API void clearCurrent();

/** The flat index of a step (chapter by chapter), -1 for none. */
LILA_SCENE_API int flatIndex(const Lesson& lesson, const std::string& stepId);
LILA_SCENE_API Step* stepAt(Lesson& lesson, int flat);
} // namespace lila::learn::authoring
