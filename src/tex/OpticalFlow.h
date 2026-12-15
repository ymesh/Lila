#pragma once

#include "core/Export.h"
#include "core/ImageIO.h"

#include <string>

/**
 * Dense optical flow between two frames, for Image Sequence's Motion interpolation: how each texel moves from one frame
 * to the next, worked out classically (coarse-to-fine, warped, robust Horn-Schunck), with no learned model.
 */
namespace lila::tex::flow
{
enum class Quality
{
    Fast,
    Accurate,
};

/**
 * Motion between a and b in uv units, at a working size no larger than the quality allows: rg is how far each texel of a
 * moves to reach b (a(x) matches b(x + rg)), ba how far each texel of b moves to reach a. V points up, as uv does.
 */
LILA_SCENE_API image::Image compute(const image::Image& a, const image::Image& b, Quality quality);

/**
 * The flow image from file a to file b (both UTF-8 paths), computed on first use and cached in a .lilaflow folder beside
 * a, else in Lila's cache folder when a's folder can't be written. Empty, with err set, when either file can't be read.
 */
LILA_SCENE_API std::string cached(const std::string& a, const std::string& b, Quality quality, std::string* err = nullptr);

/** The folder the flow between a and its neighbours is cached in, beside a; for tests and cleanup. */
LILA_SCENE_API std::filesystem::path cacheFolder(const std::string& a);
} // namespace lila::tex::flow
