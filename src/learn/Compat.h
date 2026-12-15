#pragma once

#include "core/Export.h"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <functional>
#include <string>
#include <vector>

/**
 * The public-name registry dump and its check (stage-compat C3). A dump lists Lila's own commands with their flags and
 * node types with their attrs; each release commits one to compat/releases/<version>/registry.json. check() fails for
 * any name a release had that is gone now without an alias (resources/aliases.json), since saved calls, lessons,
 * shelves and scripts name it.
 */
namespace lila::compat
{
using json = nlohmann::json;

/** {"lila": version, "commands": {name: [flags]}, "nodeTypes": {type: [attrs]}} plus whatever the UI adds. */
LILA_SCENE_API json dump();
/**
 * Marks every command registered so far as core (startup calls it once the scene library's commands are in). Commands
 * registered later belong to the UI and go under "ui" in a dump, which only a run with the UI writes and checks.
 */
LILA_SCENE_API void markCoreCommands();
/** The UI adds its own kinds ("actions", "panels": [ids]) under "ui" when it is loaded. */
LILA_SCENE_API void setUiNames(std::function<json()> fn);

/** What `current` lost against `release` without an alias, one line each. Kinds missing from either side are skipped. */
LILA_SCENE_API std::vector<std::string> check(const json& release, const json& current);
/** check() against every compat/releases/<version>/registry.json under dir. */
LILA_SCENE_API std::vector<std::string> checkReleases(const std::filesystem::path& dir);
} // namespace lila::compat
