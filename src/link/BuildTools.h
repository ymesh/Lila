#pragma once

#include "core/Export.h"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace lila::link
{
namespace fs = std::filesystem;

/** Microsoft's Visual Studio 2022 Build Tools bootstrapper. It downloads the components it is given itself. */
inline constexpr const char* kBuildToolsUrl = "https://aka.ms/vs/17/release/vs_BuildTools.exe";

/** The engine a .uproject names (EngineAssociation: a version for launcher installs, a GUID or path for source builds). */
LILA_SCENE_API std::optional<fs::path> engineRootFor(const fs::path& uproject);

/** An engine's version and build, from Engine/Build/Build.version and Engine/Binaries/Win64/UnrealEditor.modules. */
struct EngineBuild
{
    std::string version; // 5.8.4
    std::string branch;
    int changelist = 0;
    std::string buildId; // the modules this engine loads must carry it
};
LILA_SCENE_API EngineBuild engineBuild(const fs::path& engineRoot);

/** A dotted version ("14.44.35211") as numbers, for comparing. */
LILA_SCENE_API std::vector<int> parseVersion(const std::string& text);
/** Whether version lies in "low-high" (inclusive, compared by number). */
LILA_SCENE_API bool inVersionRange(const std::string& version, const std::string& range);

/**
 * What building a plugin for an engine needs and what this machine has, from the engine's
 * Engine/Config/Windows/Windows_SDK.json: a C++ toolset at least MinimumVisualCppVersion and not banned, a Windows SDK
 * between MinVersion and MaxVersion, and RunUAT.
 */
struct Toolchain
{
    fs::path engineRoot;
    EngineBuild engine;
    bool runUat = false;
    std::vector<std::string> toolsets; // MSVC versions found (VC/Tools/MSVC/<version>)
    std::string toolset;               // the first usable one, empty when none
    std::vector<std::string> sdks;     // Windows SDK versions found
    std::string sdk;                   // the first usable one
    std::vector<std::string> missing;  // what is needed, in words
    std::vector<std::string> components; // the Build Tools components the engine asks for
    bool ready() const { return runUat && !toolset.empty() && !sdk.empty(); }
};

/** Checks an engine's needs against this machine. installedToolsets and installedSdks default to what is installed. */
LILA_SCENE_API Toolchain checkToolchain(const fs::path& engineRoot, const std::optional<std::vector<std::string>>& installedToolsets = {},
                                        const std::optional<std::vector<std::string>>& installedSdks = {});
LILA_SCENE_API nlohmann::json toJson(const Toolchain& t);

/** MSVC toolset versions of every Visual Studio install with the x64 C++ tools, found with vswhere. */
LILA_SCENE_API std::vector<std::string> installedToolsets();
/** Windows 10/11 SDK versions with headers installed. */
LILA_SCENE_API std::vector<std::string> installedWindowsSdks();

/**
 * vs_BuildTools.exe arguments that install what an engine asks for: the C++ build tools workload plus the engine's own
 * component list (its pinned MSVC toolset, Windows SDK and .NET targeting pack), without the IDE parts. --passive shows
 * Microsoft's progress window and asks nothing.
 */
LILA_SCENE_API std::vector<std::string> buildToolsArgs(const Toolchain& t);

/** RunUAT.bat BuildPlugin arguments that build `uplugin` for the editor into packageDir. */
LILA_SCENE_API std::vector<std::string> buildPluginArgs(const fs::path& engineRoot, const fs::path& uplugin, const fs::path& packageDir);

/** Where built LilaLink binaries are kept, one folder per engine build and LilaLink version. */
LILA_SCENE_API fs::path pluginBuildCache(const EngineBuild& engine, const std::string& lilaLinkVersion);

/** How far a build log line says UnrealBuildTool is ("[12/345] Compile ..." gives 12/345), or nothing. */
LILA_SCENE_API std::optional<double> buildProgress(const std::string& line);

/** The BuildId a built plugin's Binaries/Win64/UnrealEditor.modules carries, or empty. */
LILA_SCENE_API std::string binariesBuildId(const fs::path& binaries);

/**
 * Builds the LilaLink source at `source` for the engine with the engine's own RunUAT BuildPlugin, once per engine build and
 * LilaLink version, and returns the folder of its Binaries (kept in pluginBuildCache). The build runs on a copy, so
 * `source` may be read-only. onProgress gets 0 to 1 and the line it came from. Throws with a readable message when the
 * toolchain is incomplete, the build fails (naming its log) or the result isn't built for this engine. Returns {binaries,
 * cached, log, version, engine}.
 */
LILA_SCENE_API nlohmann::json buildPluginForEngine(const fs::path& engineRoot, const fs::path& source,
                                                   const std::function<void(double, const std::string&)>& onProgress = {});

void registerBuildToolsCommands();
} // namespace lila::link
