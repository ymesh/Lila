#pragma once

#include "core/Export.h"
#include "scene/Plug.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <vector>

/**
 * Recorded undo history: while a scene records, every scene state an undo step leaves is stored in its history file
 * (in the history folder, see storeFor). States share what they have in common, a mesh block at a time, so a stroke
 * costs about the blocks it changed. Saving the scene saves the history; opening it brings the steps back onto the undo
 * stack, and the timeline drives timelapse renders.
 */
namespace lila::io::undoRecord
{
enum class Kind : uint8_t
{
    Edit,    // a new state
    Undo,    // back to an earlier state
    Redo,    // forward to a later one
    Replace, // the newest step redone with other settings
    Opened,  // the scene as it opened, or as recording started
};

struct Entry
{
    uint32_t state = 0;
    Kind kind = Kind::Edit;
    int64_t time = 0; // unix seconds
    std::string label;
};

/** Whether the open scene records its undo history. Turning it on or off for a scene is kept with the scene. */
LILA_SCENE_API bool recording();
/** Turning it off stops recording; the file stays until deleteHistory. Throws std::runtime_error. */
LILA_SCENE_API void setRecording(bool on);
/**
 * Whether scenes with no setting of their own record: the open one from now, and each one opened or made after. Off until
 * the UI sets it from kRecordByDefaultPref, so batch runs record only scenes that ask for it.
 */
LILA_SCENE_API void setRecordByDefault(bool on);
inline constexpr const char* kRecordByDefaultPref = "/undo/recordByDefault";
/** Stops recording and removes the open scene's history file. */
LILA_SCENE_API void deleteHistory();

/** Every state change since recording began, in order, across sessions. */
LILA_SCENE_API std::vector<Entry> timeline();
/**
 * Timeline positions a replay shows, oldest first, each state once in a row. Without undone, work later undone and
 * replaced is left out, so the replay builds straight to the current state.
 */
LILA_SCENE_API std::vector<size_t> progression(bool undone);
/**
 * Takes the scene forward to the newest recorded step when some are undone, and back when destroyed, so a render made
 * while stepped back still has all of the work and the look it ended with.
 */
class LILA_SCENE_API Latest
{
public:
    Latest();
    ~Latest();
    Latest(const Latest&) = delete;
    Latest& operator=(const Latest&) = delete;

private:
    void go(size_t position);
    size_t mPosition = 0;
    bool mMoved = false;
};
/** The history file of the open scene, empty when not recording. */
LILA_SCENE_API std::filesystem::path storePath();
/** Where a scene's history lives: <history folder>/<stem>.lilahistory. */
LILA_SCENE_API std::filesystem::path storeFor(const std::filesystem::path& scene);
LILA_SCENE_API uint64_t storeBytes();
/** Blocks until every state recorded so far is written. */
LILA_SCENE_API void flush();

/** Nodes a replay always leaves as they are now, since it renders through them: cameras and turntables. */
LILA_SCENE_API bool isStageType(const std::string& type);
/** Nodes a replay also leaves as they are now with keepLook: lights and post processes, besides the stage ones. */
LILA_SCENE_API bool isLookType(const std::string& type);

/**
 * Puts the scene in recorded states one after another, for rendering, and back as it was when destroyed: the same
 * nodes, the undo stack untouched. Objects set to alwaysInTimelapse stay as they are now throughout. Only one at a time. Throws std::runtime_error when nothing is recorded.
 */
class LILA_SCENE_API Replay
{
public:
    /** keepLook leaves look nodes (isLookType) and the render settings as they are now. Stage nodes always stay. */
    explicit Replay(bool keepLook);
    ~Replay();
    Replay(const Replay&) = delete;
    Replay& operator=(const Replay&) = delete;

    /** Shows the state of timeline entry `entry`. */
    void show(size_t entry);
    /** Equal for entries show() makes the same picture of: they differ at most in what the replay holds still. */
    std::string picture(size_t entry);

private:
    struct Impl;
    std::unique_ptr<Impl> m;
};

/** A step an object was different at: the timeline entry that made it. */
struct ObjectVersion
{
    size_t entry = 0;
    int64_t time = 0;
    std::string label;
};

/** An object the recording holds, by its full path. */
struct RecordedObject
{
    std::string path;
    std::string type;
    /** Not in the scene now. */
    bool missing = false;
    /** Oldest first. */
    std::vector<ObjectVersion> versions;
};
/**
 * The objects to bring back, newest first: the topmost of those missing from the scene, and with all, the scene's own
 * top-level ones too. One that was renamed or reparented is listed under its last path only.
 */
LILA_SCENE_API std::vector<RecordedObject> recordedObjects(bool all);
/**
 * Copies an object and its children from the recording into the scene, undoable, with the materials, textures and
 * generators it had that the scene lacks. entry is a timeline entry, SIZE_MAX the newest that has it. Returns the copy,
 * selected. Throws std::runtime_error.
 */
LILA_SCENE_API scene::NodeId bringBackObject(const std::string& path, size_t entry = SIZE_MAX);

/** Hooks the undo stack and scene events. Once, at startup. */
LILA_SCENE_API void install();
/** Commands: undoHistoryRecord, undoHistoryInfo, undoHistoryObjects, undoHistoryBringBack, undoHistoryDelete. */
LILA_SCENE_API void registerCommands();
} // namespace lila::io::undoRecord
