#pragma once

#include "core/Export.h"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <string>
#include <vector>

/**
 * Apprentice lessons: the format. A lesson is a folder (a package) holding lesson.json (manifest, chapters, steps,
 * checks, targets, solutions), strings/<locale>.json (the text per step id), checkpoints/*.lila (the scene at each step
 * boundary) and optionally recording/ (the journal it was cut from). Every reference in it is by stable id.
 */
namespace lila::learn
{
using json = nlohmann::json;

/** lesson.json's "format". Older files go through upgrade(). */
inline constexpr int kFormatVersion = 1;

/** Something in the UI a step points at. */
struct LILA_SCENE_API Target
{
    std::string kind; // action, panel, command (id "command.flag" for a flag), attr ("node.attr")
    std::string id;
    std::string label;     // shown in the editor; derived when empty
    bool accepted = true;  // suggested targets start out false
    json toJson() const;
    static Target fromJson(const json& j);
};

/** A test of the scene that ticks a step. See learn/Checks.h for the types and their params. */
struct LILA_SCENE_API Check
{
    std::string id;
    std::string type;
    json params = json::object();
    /** accepted (runs for learners), suggested (from the recording, waiting for the author) or rejected. */
    std::string state = "accepted";
    json toJson() const;
    static Check fromJson(const json& j);
};

/** One recorded command call. */
struct LILA_SCENE_API Call
{
    std::string command;
    json call = json::object();
    double time = 0.0; // seconds into the recording
    std::string source; // ui, script or agent
    int version = 1;    // the command's call version when recorded
    bool amends = false; // re-ran the call before it with new settings (adjust-last-op); replaces it in a solution
    json toJson() const;
    static Call fromJson(const json& j);
};

struct Step
{
    std::string id;
    std::string title;
    std::string text; // markdown subset with {action:...} and {attr:...} tokens
    std::vector<std::string> hints;
    std::vector<Target> targets;
    std::vector<Check> checks;
    /** The commands that do the step, replayed by Do it for me and by verification. */
    std::vector<Call> solution;
    /** The scene before and after, as package-relative paths (absolute while a draft points into a recording). */
    std::string startCheckpoint;
    std::string endCheckpoint;
    double startTime = 0.0; // in the recording, for Watch
    double endTime = 0.0;
    /**
     * False when part of the step was done with interactive tools (sculpting, painting) that leave no command to replay:
     * Do it for me and verification then use the step's end checkpoint. Stored as "replay" in extra.
     */
    bool replayable() const { return extra.value("replay", true); }
    /** Keys this version doesn't know, kept on save. */
    json extra = json::object();
};

struct Chapter
{
    std::string id;
    std::string title;
    std::vector<Step> steps;
    json extra = json::object();
};

struct LILA_SCENE_API Lesson
{
    int format = kFormatVersion;
    std::string id;      // stable forever: "teddy-bear", "com.studio.pipeline"
    std::string version = "1.0.0";
    std::string title;
    std::string summary;
    std::string author;
    std::string licence;
    std::string minLila;
    std::string testedWith;
    int minutes = 0; // about how long it takes
    std::string thumbnail; // package-relative image
    std::vector<std::string> extensions; // extension ids it needs
    std::vector<Chapter> chapters;
    json extra = json::object();

    /** Where it was loaded from; empty for a draft that was never saved. */
    std::filesystem::path root;
    /** builtin, extension, studio or user. */
    std::string source;

    /**
     * How the lesson presents, set by its author (lesson.json "presenter"): autoAdvance (go on when a step passes),
     * offerHints, offerShowMe, offerDoIt, showAccuracy, mode ("follow" or "makeItYours") and modeLocked.
     */
    bool presenter(const char* key, bool fallback) const
    {
        const json p = extra.value("presenter", json::object());
        return p.is_object() ? p.value(key, fallback) : fallback;
    }

    int stepCount() const;
    /** The step with that id, or null. chapter and index receive its position when given. */
    const Step* findStep(const std::string& id, int* chapter = nullptr, int* index = nullptr) const;
    Step* findStep(const std::string& id, int* chapter = nullptr, int* index = nullptr);
    /** A path stored in the lesson made absolute against root. */
    std::filesystem::path resolve(const std::string& stored) const;
};

/** Brings an older lesson.json to kFormatVersion. Notes say what changed. Throws std::runtime_error for a newer one. */
LILA_SCENE_API json upgrade(json doc, std::vector<std::string>* notes = nullptr);

/** lesson.json plus its strings (null for none) into a Lesson. Throws std::runtime_error with the reason. */
LILA_SCENE_API Lesson parse(const json& doc, const json& strings = nullptr);
/** lesson.json without the text, which goes to stringsJson(). */
LILA_SCENE_API json toJson(const Lesson& lesson);
LILA_SCENE_API json stringsJson(const Lesson& lesson);

/** Reads a package folder. Throws std::runtime_error. */
LILA_SCENE_API Lesson loadPackage(const std::filesystem::path& dir, const std::string& locale = "en");
/** Writes lesson.json and strings/en.json into dir (files it references must already be there). */
LILA_SCENE_API void writePackage(const Lesson& lesson, const std::filesystem::path& dir);

/** A short hash of what the step asks and checks, so progress reopens a step whose content changed. */
LILA_SCENE_API std::string stepHash(const Step& step);

/** A lesson id: lowercase letters, digits, '-', '_' and '.', starting with a letter. */
LILA_SCENE_API bool validId(const std::string& id);
/** "Teddy Bear!" -> "teddy-bear". */
LILA_SCENE_API std::string idFromTitle(const std::string& title);
} // namespace lila::learn
