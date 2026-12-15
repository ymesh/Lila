#pragma once

#include "core/Export.h"
#include "learn/Lesson.h"

#include <filesystem>
#include <string>
#include <vector>

/** Reading recordings back: Watch, scrub and seek by checkpoint. Checkpoints are the truth; commands are for showing. */
namespace lila::learn::replay
{
struct Checkpoint
{
    std::string file; // relative to the recording
    double time = 0.0;
    std::string reason; // start, marker, periodic, end
    int marker = -1;
    std::string note;
    json summary;
};

struct LILA_SCENE_API Recording
{
    std::filesystem::path dir;
    json manifest;
    std::vector<json> events; // in journal order
    std::vector<Checkpoint> checkpoints;
    double duration = 0.0;

    /** The newest checkpoint at or before t; -1 when none. */
    int checkpointAt(double t) const;
    /** Command events with time in (from, to]. */
    std::vector<Call> commandsBetween(double from, double to, bool includeAgent = true) const;
};

/** A note on a recording's timeline, in one author's layer (annotations/<author>.json). Layers never overwrite each other. */
struct Note
{
    double time = 0.0;
    std::string text;
    std::string author;
    std::string date;
};

/** Every author's notes on the recording, by time. */
LILA_SCENE_API std::vector<Note> notes(const std::filesystem::path& recording);
/** Adds a note to the author's layer (the user name when empty) and returns it. */
LILA_SCENE_API Note addNote(const std::filesystem::path& recording, double time, const std::string& text, std::string author = {});
/** Removes the author's note at that time; false when there is none. */
LILA_SCENE_API bool removeNote(const std::filesystem::path& recording, double time, std::string author = {});

/** Reads a recording folder. Throws std::runtime_error. */
LILA_SCENE_API Recording load(const std::filesystem::path& dir);

/**
 * Opens a checkpoint scene as an untitled scene, so saving never writes over the lesson's or recording's file. Throws
 * on a load error.
 */
LILA_SCENE_API void openCheckpoint(const std::filesystem::path& file);

/** Runs calls in order as script calls. Stops at the first failure: its index and message go to failedAt/err. */
LILA_SCENE_API bool run(const std::vector<Call>& calls, int* failedAt = nullptr, std::string* err = nullptr);

/**
 * The scene as it was at t: opens the newest checkpoint before it and replays the commands up to t. A command that no
 * longer runs stops the replay there, leaving the checkpoint's state, and err says which.
 */
LILA_SCENE_API bool seek(const Recording& rec, double t, std::string* err = nullptr);
} // namespace lila::learn::replay
