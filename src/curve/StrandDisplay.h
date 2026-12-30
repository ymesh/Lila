#pragma once

#include "core/Export.h"
#include "curve/Spline.h"

#include <glm/glm.hpp>

#include <vector>

namespace lila::scene
{
class Node;
}

namespace lila::curve
{
/** How a curve node draws: Auto is strands for a groom or a very large set, lines for the rest. */
enum class DisplayAs
{
    Auto,
    Lines,
    Strands
};

/** Auto draws a curve node as strands from this many points on. */
inline constexpr size_t kAutoStrandPoints = 100000;
/** A strand's width where nothing gives one, cm: GroomLab's Width node default, about a human hair. */
inline constexpr double kDefaultStrandWidth = 0.007;
/** The pointAttrs entry holding widths, cm in the curve's space. */
inline constexpr const char* kWidthAttr = "width";
/** The default strand colour, linear: brown hair. */
inline constexpr glm::dvec3 kDefaultStrandColor{0.1559, 0.0723, 0.0284};

/** The curve shows a groom's strands. */
LILA_SCENE_API bool showsGroom(const scene::Node& curve);
/** The curve holds kAutoStrandPoints points or more. */
LILA_SCENE_API bool isLargeSet(const scene::Node& curve);
/** The curve draws as strands. */
LILA_SCENE_API bool showsStrands(const scene::Node& curve);

LILA_SCENE_API DisplayAs displayAs(const scene::Node& curve);
/** Linear RGB. */
LILA_SCENE_API glm::dvec3 strandColor(const scene::Node& curve);
/** The width where the points carry none, cm. */
LILA_SCENE_API double strandWidth(const scene::Node& curve);
/** The spline's own widths, one per point, or null where it has none. groom: from showsGroom, whose widths of 1 mean not set. */
LILA_SCENE_API const std::vector<double>* pointWidths(const Spline& s, bool groom);
} // namespace lila::curve
