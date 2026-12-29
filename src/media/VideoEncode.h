#pragma once

#include "core/Export.h"
#include "core/VideoWriter.h"

namespace lila::media
{
/**
 * A video writer by the path's extension. An .mp4 goes to the system's encoder (video::Writer::open). A .mkv or .mov is
 * written by FFmpeg: H.264 and HEVC through the system's software encoder, ProRes 4444 with FFmpeg's own. A .mkv plays up to
 * its last second or so however the render ends; an .mp4 or .mov needs finish().
 */
LILA_SCENE_API std::unique_ptr<video::Writer> openVideoWriter(const std::filesystem::path& path, const video::Options& options, std::string* err = nullptr);
} // namespace lila::media
