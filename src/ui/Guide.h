#pragma once

#include "core/Export.h"
#include "core/Registry.h"
#include "ui/Owner.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

/**
 * The Guide: what to use for a piece of work, by goal rather than by feature. An area ("Level") holds goals ("Terrain"),
 * and a goal is a short ordered path of steps, each one tool (an action) with what it is for and where its docs are.
 * Lila's own goals load from the json files in resources/guide; an extension adds its own with addGoal(ctx, ...) or loadFile.
 */
namespace lila::ui::guide
{
struct Area
{
    std::string id;    // "level"
    std::string title; // "Level"
    std::string icon;  // a Tabler name
    /** Layouts that open the Guide on this area. */
    std::vector<std::string> layouts;
    /** Words that find every goal in the area ("environment" for Levels). */
    std::vector<std::string> keywords;
    /** Sort key among areas; lower first. */
    int order = 0;
};

struct Step
{
    std::string action; // the tool's action id
    std::string label;  // the action's label when empty
    std::string why;    // what it is for here, one short clause
    std::string docs;   // a docs page spec ("terrain?id=erosion"); empty for none
    /** A panel to open before looking for the tool's button; the goal's panel when empty. */
    std::string panel;
};

struct Goal
{
    std::string id; // "level.terrain"
    std::string area;
    std::string title;
    std::string summary;
    std::vector<std::string> keywords;
    std::string layout; // the layout the work is done in; empty for any
    std::string panel;  // the panel the steps' buttons live in, opened by Show; empty for none
    std::string docs;   // the goal's main docs page
    /** The extension that provides the steps, named when they are missing. */
    std::string extension;
    std::vector<Step> steps;
};

LILA_UI_API Registry<Area>& areas();
LILA_UI_API Registry<Goal>& goals();

/** Adds, or replaces the one with its id. */
LILA_UI_API void addArea(Area area, std::string owner = kLilaOwner);
LILA_UI_API void addGoal(Goal goal, std::string owner = kLilaOwner);
/** Owned by the extension and removed when it unloads. 0, with a log message, when another owner has the id. */
LILA_UI_API uint64_t addArea(ext::Context& ctx, Area area);
LILA_UI_API uint64_t addGoal(ext::Context& ctx, Goal goal);

/** Parses {"areas": [...], "goals": [...]}. Problems go to `errors`, one line each, and skip that entry. */
LILA_UI_API std::vector<Area> parseAreas(const nlohmann::json& doc, std::vector<std::string>& errors);
LILA_UI_API std::vector<Goal> parseGoals(const nlohmann::json& doc, std::vector<std::string>& errors);
/** Registers a file's areas and goals under owner. Returns its problems; empty when it loaded cleanly. */
LILA_UI_API std::vector<std::string> loadFile(const std::filesystem::path& file, const std::string& owner = kLilaOwner);
/** loadFile for every .json in dir, in name order. */
LILA_UI_API std::vector<std::string> loadDir(const std::filesystem::path& dir, const std::string& owner = kLilaOwner);
/** Lila's own: resources/guide. Problems go to the log. */
LILA_UI_API void loadBuiltins();

/** Areas by order, then title. */
LILA_UI_API std::vector<const Area*> sortedAreas();
/** The area's goals in the order they were added. */
LILA_UI_API std::vector<const Goal*> goalsIn(const std::string& area);
/** The area whose layouts list includes `layout`; empty for none. */
LILA_UI_API std::string areaForLayout(const std::string& layout);

/**
 * How well a goal answers a query, 0 for not at all. Every word of the query must match a word of the goal's title,
 * keywords, area (its title and keywords), summary or steps. Title and keyword hits weigh most.
 */
LILA_UI_API int score(const Goal& goal, std::string_view query, const Area* area = nullptr);
/** Goals with a score, best first. */
LILA_UI_API std::vector<const Goal*> search(std::string_view query);

/** A step's label: its own, else the action's, else the action id. */
LILA_UI_API std::string stepLabel(const Step& step);
/** The action ids of a goal's steps that no registered action has. */
LILA_UI_API std::vector<std::string> missingActions(const Goal& goal);

/** The pref (general) set once the Guide has been opened; the button draws the eye until then. */
inline constexpr const char* kOpenedPref = "/guide/opened";
} // namespace lila::ui::guide
