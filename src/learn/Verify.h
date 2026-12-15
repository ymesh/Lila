#pragma once

#include "core/Export.h"
#include "learn/Lesson.h"

#include <filesystem>
#include <functional>
#include <string>
#include <vector>

/**
 * Lessons are tests. The health check resolves every reference against the live registries: green when all resolve,
 * yellow when some only resolve through an alias or a reference can't be checked here, red when a command, flag,
 * checkpoint or extension is missing. verify() also replays each step's solution from its start checkpoint and runs its
 * accepted checks on the result.
 */
namespace lila::learn::verify
{
struct LILA_SCENE_API Report
{
    std::string lesson;
    std::string health = "green"; // green, yellow, red
    std::vector<std::string> problems; // make it red
    std::vector<std::string> warnings; // make it yellow
    int steps = 0;
    int passed = 0; // steps whose replay passed their checks
    bool ok() const { return problems.empty() && passed == steps; }
    json toJson() const;
};

/** Whether an action id exists; the UI installs it. Without one, action references are left unchecked. */
LILA_SCENE_API void setActionResolver(std::function<bool(const std::string&)> fn);
/** Whether an extension is loaded; installed by the extension host. Without one, dependencies are left unchecked. */
LILA_SCENE_API void setExtensionResolver(std::function<bool(const std::string&)> fn);

LILA_SCENE_API Report health(const Lesson& lesson);
/** health() plus a replay of every step. Leaves the last step's end state open. */
LILA_SCENE_API Report run(const Lesson& lesson);

/**
 * lilabatch --verify-lessons: every built-in and extension lesson, plus the packages (or folders of packages) given.
 * Prints one line per lesson and each problem; returns 0 when all pass, 1 otherwise.
 */
LILA_SCENE_API int cli(const std::vector<std::string>& paths);
} // namespace lila::learn::verify
