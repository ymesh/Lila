#pragma once

#include "core/Export.h"
#include "learn/Lesson.h"

#include <filesystem>
#include <functional>
#include <string>
#include <vector>

/**
 * Where lessons come from. Each source is a folder of package folders (<dir>/<id>/lesson.json): Lila's own in
 * resources/lessons, extensions' in their lessons folders, studio folders listed in general.json /lessons/studioPaths,
 * and the user's in <config>/lessons. A later source wins over an earlier one with the same id, so a user can edit a
 * copy of a built-in lesson.
 */
namespace lila::learn::library
{
struct Source
{
    std::string kind; // builtin, extension, studio, user
    std::filesystem::path dir;
    std::string owner; // the extension for kind extension
};

/** Adds a folder of lessons and rescans. */
LILA_SCENE_API void addSource(Source source);
LILA_SCENE_API void removeSourcesOwned(const std::string& owner);
LILA_SCENE_API std::vector<Source> sources();

/** Reads every source again. Problems go to the log, one line per package. */
LILA_SCENE_API void rescan();
LILA_SCENE_API std::vector<const Lesson*> all();
LILA_SCENE_API const Lesson* find(const std::string& id);
/** Problems from the last scan, "<folder>: <reason>". */
LILA_SCENE_API std::vector<std::string> problems();

/** <config>/lessons, where the editor saves. */
LILA_SCENE_API std::filesystem::path userDir();
/** resources/lessons beside the binaries. */
LILA_SCENE_API std::filesystem::path builtinDir();
/** resources/lessons in the source tree, where "add to built-in lessons" writes; empty when the tree isn't there. */
LILA_SCENE_API std::filesystem::path sourceTreeDir();

/** Called after every rescan. */
LILA_SCENE_API int onChanged(std::function<void()> fn);
LILA_SCENE_API void removeOnChanged(int id);
} // namespace lila::learn::library
