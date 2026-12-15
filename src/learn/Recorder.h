#pragma once

#include "core/Export.h"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <functional>
#include <string>
#include <vector>

/**
 * The lesson recorder: a timeline of what happened, as data, in a recording folder:
 *   recording.json         manifest: Lila version, start, duration, markers, checkpoints, command signatures
 *   journal.jsonl          one event per line, each with "t" (seconds) and "type"
 *   checkpoints/NNNN.lila  the scene at the start, at each marker, every few minutes and at the end
 *
 * Event types: command (user-source commands; agent calls labelled), group (a change stream group's summary), selection,
 * marker, checkpoint, and whatever the UI notes (tool, mode, camera, action). Nothing leaves the machine.
 */
namespace lila::learn::recorder
{
using json = nlohmann::json;

struct Options
{
    /** Empty: a new folder under <config>/recordings. */
    std::filesystem::path dir;
    /** Seconds between periodic checkpoints; 0 for none. */
    double checkpointEvery = 180.0;
    /**
     * Each edit becomes a step of its own: a step boundary (an "auto" checkpoint) goes in when an edit is followed by a
     * different one. Repeats of the same edit (the same command on the same thing, adjust-last-op, strokes) stay one
     * step; selections join the edit after them. Off: only markers make steps.
     */
    bool autoSteps = true;
};

/** Starts recording. False, with err, when one is running or the folder can't be written. */
LILA_SCENE_API bool start(const Options& options = {}, std::string* err = nullptr);
/** Writes the end checkpoint and the manifest. Returns the folder; empty when nothing was recording. */
LILA_SCENE_API std::filesystem::path stop();
LILA_SCENE_API bool active();
LILA_SCENE_API std::filesystem::path dir();
LILA_SCENE_API double elapsed();
LILA_SCENE_API int markerCount();
LILA_SCENE_API int commandCount();

/** Drops a step boundary with a one-line note and a checkpoint. Returns the marker's index, -1 when not recording. */
LILA_SCENE_API int marker(const std::string& note = {});
/** Records a UI event (tool, mode, camera, action): {"type": type, "t": now, ...data}. */
LILA_SCENE_API void note(const std::string& type, json data = json::object());
/** Writes a periodic checkpoint when one is due. Cheap to call often. */
LILA_SCENE_API void tick();

/**
 * The steps recorded so far, for showing while recording: [{title, commands: [names], current}], the last one the step
 * in progress. Empty when not recording.
 */
LILA_SCENE_API json liveSteps();

/** <config>/recordings. */
LILA_SCENE_API std::filesystem::path recordingsDir();

/** Called on start, stop and marker. */
LILA_SCENE_API int onChanged(std::function<void()> fn);
LILA_SCENE_API void removeOnChanged(int id);

/** Installs the command and change stream listeners; called once at startup. */
LILA_SCENE_API void install();
} // namespace lila::learn::recorder
