#pragma once

#include "core/Export.h"

#include <nlohmann/json.hpp>

#include <optional>
#include <string>
#include <string_view>
#include <vector>

/**
 * Old names of public things, so a saved call, lesson, recording, shelf or script made before a rename keeps working.
 * Renaming a command, flag, action, panel, node type or attr registers the old name here, with the version it changed in.
 *
 * Keys by kind:
 *   command  "polyExtrude"
 *   flag     "command.flag" (the command's current name)
 *   action   "mesh.extrude"
 *   panel    "outliner"
 *   nodeType "polyCube"
 *   attr     "nodeType.attr", or "*.attr" for an attr renamed on every type that has it
 *   mcpTool  "run_command"
 *   pref     "file:/key" ("general:/viewport/fov"): a pref read that finds nothing under the new key reads the old one
 *
 * Lookups in ops::find, flag parsing, actions::find, panels::show, scene::types::find, Graph::plug, MCP tool calls and
 * PrefStore::value fall through here. Each hit logs once per session with the new name.
 */
namespace lila::aliases
{
struct Alias
{
    std::string kind;
    std::string oldName;
    std::string newName;
    std::string since; // the Lila version the rename shipped in
};

struct Deprecation
{
    std::string kind;
    std::string name;
    std::string replacement; // empty when there is none
    std::string since;
    std::string removeIn;
};

/** Registers oldName as another name for newName. Chains (a -> b -> c) resolve to the end. */
LILA_FOUNDATION_API void add(std::string kind, std::string oldName, std::string newName, std::string since);
LILA_FOUNDATION_API void deprecate(Deprecation d);

/** The current name for oldName, or nullopt when it is not an alias. Logs the first hit per name. */
LILA_FOUNDATION_API std::optional<std::string> resolve(std::string_view kind, std::string_view oldName);
/** resolve() without logging, for health checks that report hits themselves. */
LILA_FOUNDATION_API std::optional<std::string> peek(std::string_view kind, std::string_view oldName);
LILA_FOUNDATION_API const Deprecation* deprecation(std::string_view kind, std::string_view name);

LILA_FOUNDATION_API std::vector<Alias> all();
/** The old names that now mean newName, for lookups keyed by the new name (prefs). */
LILA_FOUNDATION_API std::vector<std::string> oldNamesOf(std::string_view kind, std::string_view newName);
LILA_FOUNDATION_API void remove(std::string_view kind, std::string_view oldName);

/**
 * Loads {"aliases": [{kind, old, new, since}], "deprecated": [{kind, name, replacement, since, removeIn}]}. Problems go
 * to `errors`, one line each.
 */
LILA_FOUNDATION_API void load(const nlohmann::json& doc, std::vector<std::string>* errors = nullptr);
/** Lila's own: resources/aliases.json. */
LILA_FOUNDATION_API void loadBuiltins();
LILA_FOUNDATION_API nlohmann::json toJson();
} // namespace lila::aliases
