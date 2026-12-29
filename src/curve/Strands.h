#pragma once

#include "core/Export.h"
#include "curve/Spline.h"

#include <glm/glm.hpp>

#include <optional>
#include <vector>

namespace lila::scene
{
class Graph;
class Node;
} // namespace lila::scene

/**
 * Curves that are hair, yarn or grass rather than lines to edit: a groom's strands, and large sets imported with widths.
 * They draw as ribbons at those widths instead of as lines a few pixels wide. Widths are pointAttrs "width", scene units
 * across. Colours, linear, are "colorR", "colorG" and "colorB": attrs for a colour per curve, pointAttrs for one per point.
 */
namespace lila::curve::strands
{
inline constexpr const char* kWidth = "width";
inline constexpr const char* kColor[3] = {"colorR", "colorG", "colorB"};
/** Sets with widths smaller than this stay lines: a handful of curves are more likely paths or controls. */
inline constexpr size_t kMinImported = 64;

/** The curve node shows a groom's strands. */
LILA_SCENE_API bool fromGroom(const scene::Graph& g, const scene::Node& curve);
/** The curve node draws as strands: a groom's, or kMinImported or more curves with widths and no symmetry or comb shown. */
LILA_SCENE_API bool drawn(const scene::Graph& g, const scene::Node& curve);

/** The curve's widths, one per point, or null without any. A groom's strands carry 1 until a Width node sets them. */
LILA_SCENE_API const std::vector<double>* widths(const Spline& s, bool groom);
/** The colour at point i, linear, when the curve has one. */
LILA_SCENE_API std::optional<glm::dvec3> color(const Spline& s, size_t i);
LILA_SCENE_API bool hasPointColors(const Spline& s);

/**
 * The curves as open polylines for drawing, widths and colours carried along: one to four segments a span, fewer the more
 * spans there are. Curves too short to draw come back empty, so indices still match.
 */
LILA_SCENE_API Splines lines(const Splines& s);
} // namespace lila::curve::strands
