#pragma once

#include "core/Export.h"

#include <nlohmann/json.hpp>

#include <string>

/** Targets an agent states once (sizes, heights, budgets, contacts) and every later call checks. */
namespace lila::scene::targets
{
using json = nlohmann::json;

/** Every target as expect() stored it: {name, object, size, ...}, to set them again elsewhere. */
LILA_SCENE_API json all();
/** Each target with ok and its failures. */
LILA_SCENE_API json check();
/** "targets: 3 of 4 met" and a line per target that is off; empty when none are set. */
LILA_SCENE_API std::string summary();
/** expect, checkTargets, clearTargets. */
LILA_SCENE_API void registerCommands();
} // namespace lila::scene::targets
