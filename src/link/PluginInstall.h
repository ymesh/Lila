#pragma once

#include "core/Export.h"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <functional>
#include <string>

namespace lila::link
{
/** The .uproject in a project folder (or the path itself when it is one). Throws when there is none or more than one. */
LILA_SCENE_API std::filesystem::path findUproject(const std::filesystem::path& projectDir);

/**
 * The .uproject text with plugin `name` enabled: its entry's "Enabled" set to true, or a new entry added to "Plugins"
 * (the array made when missing). The rest of the text is kept as written. Throws when the text isn't a JSON object.
 */
LILA_SCENE_API std::string enablePluginInUproject(const std::string& text, const std::string& name);

/** Whether an Unreal editor has the project open: a LilaLink port file names a live process, or its log or plugin is locked. */
LILA_SCENE_API bool projectEditorOpen(const std::filesystem::path& projectDir);

/**
 * Puts LilaLink into <project>/Plugins/LilaLink, replacing an older copy, and enables it in the .uproject. With `build`,
 * it is first built for the project's engine (buildPluginForEngine) and goes in with its binaries, so the editor opens
 * without a rebuild prompt; a failed build leaves the project untouched. Without, only the source goes in. Refuses while
 * an editor has the project open. `source` defaults to the LilaLink shipped with this Lila. Returns {project, uproject,
 * plugin, version, previousVersion, enabled, built, cached, log}.
 */
LILA_SCENE_API nlohmann::json installPlugin(const std::filesystem::path& projectDir, const std::filesystem::path& source = {}, bool build = true,
                                            const std::function<void(double, const std::string&)>& onProgress = {});

void registerPluginInstallCommands();
} // namespace lila::link
