#pragma once

#include "core/Export.h"

#include <nlohmann/json.hpp>

#include <memory>

#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace lila::geo
{
class Mesh;
}
namespace lila::scene::paging
{
class PagedMesh;
}

namespace lila::io
{
enum class SceneFormat
{
    Binary, // .lila
    Ascii,  // .lilaa
    Json,   // legacy v1 .lila files
};

/** Sniffs the first bytes of a file. */
LILA_SCENE_API SceneFormat detectFormat(std::string_view bytes);

/**
 * Binary .lila: an 8-byte magic, then chunks {fourcc, flags, crc32, rawSize, storedSize, payload}. "JSON" holds the
 * scene document with every large numeric array swapped for {"$blob": n, "shape", "dtype"}; a "BLOB" chunk and the
 * "BLB+" chunks after it hold that array as raw little-endian values of its dtype (f64 when absent). Payloads are zstd
 * compressed and checksummed, so a damaged chunk only loses its array. Packed arrays (core/PackedArray.h) in the
 * document go straight into blobs.
 */
LILA_SCENE_API std::string encodeBinary(nlohmann::json doc);
/** encodeBinary, handing the file to write() piece by piece as chunks finish compressing. */
LILA_SCENE_API void encodeBinary(nlohmann::json doc, const std::function<void(std::string_view)>& write);
/**
 * The document back as json. Large arrays inside meshes stay packed (see core/PackedArray.h), which meshFromJson reads
 * directly; packed::unpackAll gives plain json.
 */
LILA_SCENE_API nlohmann::json decodeBinary(std::string_view bytes, std::vector<std::string>* warnings);
/** Only the document chunk: large arrays stay {"$blob": n} placeholders. For reading metadata cheaply. */
LILA_SCENE_API nlohmann::json decodeBinaryHeader(std::string_view bytes);

/**
 * decodeBinary straight from the file, reading only what it decodes. With page (and scene::paging::enabled()), meshes
 * from scene::paging::minBytes() up stay in the file: each becomes {"$paged": id}, a record stashed with
 * scene::paging::stash that reads it when its node needs it. encodeBinary copies such a mesh's chunks as they are.
 * Meshes in reference edits always decode.
 */
LILA_SCENE_API nlohmann::json decodeBinaryFile(const std::filesystem::path& path, std::vector<std::string>* warnings, bool page);
/**
 * Before path is overwritten: meshes still paged from it keep reading its old contents, moved (or copied) to a hidden
 * file beside it that goes once they do.
 */
LILA_SCENE_API void releaseSourceFile(const std::filesystem::path& path);
/**
 * Writes a mesh that lives only in memory to the session's page file and returns a record that reads it back (and that
 * saves copy as stored). For scene::paging::setPageWriter; any thread.
 */
LILA_SCENE_API std::shared_ptr<scene::paging::PagedMesh> pageOutMesh(const std::shared_ptr<const geo::Mesh>& mesh);
/** Removes moved scene files (releaseSourceFile) that a Lila no longer running left in sceneDir. */
LILA_SCENE_API void removeStaleSourceFiles(const std::filesystem::path& sceneDir);

/**
 * ASCII .lilaa: one fact per line, stable order, so it diffs and merges well and a damaged line only loses itself.
 *
 *   lila 2 ascii
 *   upAxis y
 *   node locator Target
 *     parent Rig
 *     translate 0 10 0
 *   connect Driver.translateX Target.translateY
 *   select Target
 */
LILA_SCENE_API std::string encodeAscii(const nlohmann::json& doc);
LILA_SCENE_API nlohmann::json decodeAscii(std::string_view text, std::vector<std::string>* warnings);
} // namespace lila::io
