#pragma once

#include "core/Export.h"

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

namespace lila::paths
{
namespace fs = std::filesystem;

/** A file time as one integer for cache keys: it changes whenever the file is rewritten. The epoch differs per platform. */
inline int64_t timeKey(fs::file_time_type t) { return int64_t(t.time_since_epoch().count()); }

/** A file time as seconds since the Unix epoch. */
LILA_FOUNDATION_API int64_t unixSeconds(fs::file_time_type t);

/** %APPDATA%/Lila, ~/.config/Lila, ~/Library/Application Support/Lila. Created on first call. */
LILA_FOUNDATION_API fs::path userConfigDir();
/** Machine-local caches that can be rebuilt: %LOCALAPPDATA%/Lila/cache, ~/.cache/Lila, ~/Library/Caches/Lila (LILA_CONFIG_DIR/cache when set). */
LILA_FOUNDATION_API fs::path userCacheDir();

LILA_FOUNDATION_API fs::path executableDir();

/** Read-only app data: resources/ and python/. Source tree in dev builds, next to the exe when installed. */
LILA_FOUNDATION_API fs::path resourcesDir();
LILA_FOUNDATION_API fs::path pythonDir();
/** The Unreal plugins' source (LilaLink and its companions), installed beside the exe as ue/. */
LILA_FOUNDATION_API fs::path ueDir();

LILA_FOUNDATION_API fs::path fromUtf8(std::string_view utf8);
/** Generic (forward slash) UTF-8 form. */
LILA_FOUNDATION_API std::string toUtf8(const fs::path& p);

/** Folder of the open scene file, empty for an untitled scene. io keeps it current. */
LILA_FOUNDATION_API const fs::path& currentSceneDir();
LILA_FOUNDATION_API void setCurrentSceneDir(const fs::path& dir);

/**
 * path relative to base, lexically, with ".." where it leaves base and case blind on Windows. Empty when no relative
 * form exists: either path is relative, or they sit on different drives / root names.
 */
LILA_FOUNDATION_API fs::path relativeTo(const fs::path& path, const fs::path& base);

/**
 * How a file path is written to a scene or workspace file: relative to the workspace root when one is open and on the
 * path's drive, else to sceneDir, ".." allowed, forward slashes. Absolute only when neither has a relative form
 * (another drive) or there is no base. A relative path is taken as stored for the open scene, so it is resolved first and re-expressed against
 * sceneDir, which is where the file being written lives. Empty and URL-like strings pass through.
 */
LILA_FOUNDATION_API std::string storedPath(const fs::path& path, const fs::path& sceneDir = currentSceneDir());

/**
 * A stored path made usable: absolute ones as written, relative ones against the workspace root, then sceneDir. The
 * first base where the file exists wins, then the first where its folder does (a sequence pattern names no file),
 * then the first base.
 */
LILA_FOUNDATION_API fs::path resolvePath(std::string_view stored, const fs::path& sceneDir = currentSceneDir());

/** Starts a stored path naming one of the icons Lila ships ("icon:map-pin"), so scenes using them open on any machine. */
inline constexpr std::string_view kIconScheme = "icon:";
LILA_FOUNDATION_API bool isBuiltinIcon(std::string_view stored);
/** An icon given by a user: a bare name is one of Lila's, as a stored path; anything with a dot or a slash is a file, as is. */
LILA_FOUNDATION_API std::string iconPath(std::string_view nameOrFile);
} // namespace lila::paths
