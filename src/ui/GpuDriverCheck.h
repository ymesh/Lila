#pragma once

#include "core/Export.h"

#include <nlohmann/json.hpp>

#include <array>
#include <optional>
#include <string>
#include <vector>

class QMainWindow;

namespace lila::ui
{
/**
 * Spots a GPU driver that is several releases behind its vendor's latest and offers the download, from a status bar
 * chip that stays quiet otherwise. The release lists come from resources/gpu-drivers.json, refreshed daily from the
 * website's copy.
 */
namespace gpuDriver
{
/** A Windows driver version, as DXGI and Device Manager show it: 31.0.101.4314. */
using Version = std::array<int, 4>;

LILA_UI_API std::optional<Version> parseVersion(const std::string& text);
LILA_UI_API std::string versionText(const Version& v);

/** One vendor's driver line: the GPUs it serves, where to get it and its releases. */
struct Line
{
    std::string vendor; // "NVIDIA"
    std::string name;   // "Intel Arc Graphics"
    std::string download;
    std::vector<Version> releases;
    /** The vendor's own name for each release (NVIDIA's 610.88), same order; empty where the list has none. */
    std::vector<std::string> names;
};

/** How the installed driver reads to its owner: the vendor's release name when the line lists it, else the Windows version. */
LILA_UI_API std::string displayName(const Line& line, const Version& installed);

/** The line for a GPU: the vendor's first line whose name pattern matches the GPU's name. Null when none. */
LILA_UI_API std::optional<Line> lineFor(const nlohmann::json& list, uint32_t vendorId, const std::string& gpuName);

/**
 * How many of the line's releases are newer than installed: the ones listed before it, or for a version the line does not
 * list, the ones listed before the first release it isn't older than. Releases are listed newest first, and an older
 * release can carry a higher version when a vendor moves between driver branches.
 */
LILA_UI_API int releasesBehind(const Line& line, const Version& installed);

/** This machine's GPU driver when it is at least `atLeast` releases behind, whatever the reminder settings say. */
struct Outdated
{
    std::string gpu;
    std::string installed; // as displayName() reads it
    std::string download;
    int behind = 0;
};
LILA_UI_API std::optional<Outdated> outdated(int atLeast = 3);
LILA_UI_API void openDownload(const Outdated& o);

/** The release count the user is reminded at; 0 is never. */
LILA_UI_API int remindAt();
LILA_UI_API const std::vector<std::pair<int, std::string>>& remindChoices();

/** Help > Check GPU Driver. */
LILA_UI_API void registerActions();
/** The status bar chip, shown once the renderer is up and the driver is behind enough. */
LILA_UI_API void install(QMainWindow* window);
} // namespace gpuDriver
} // namespace lila::ui
