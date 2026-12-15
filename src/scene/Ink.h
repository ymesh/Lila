#pragma once

#include "core/Export.h"
#include "scene/Node.h"

#include <string>
#include <vector>

namespace lila::scene
{
class Graph;

/**
 * Ink: lines drawn over the shaded scene by the viewport and renders. Each inkSet node is a Line Set: which lines it
 * finds (outline, contours, creases, material edges, intersections, object edges, and mesh strokes from silhouettes,
 * creases, borders and marked edges), on which objects, and how they draw. Objects and materials can override the
 * width and colour of their lines or draw none. Attribute order matches the Attr enum.
 */
namespace ink
{
enum Attr
{
    kEnabled,
    kPriority, // lower draws first where two sets find the same edge
    kInclude,  // names, wildcards or object sets; empty is every object
    kExclude,
    kOutline,
    kContour,
    kCrease,
    kMaterialEdges,
    kIntersections,
    kObjectEdges,
    kCreaseAngle,      // degrees
    kContourThreshold, // depth jump as a fraction of distance
    kWidth,
    kWidthUnits, // pixels, cm
    kMaxWidth,   // pixels: cm lines never draw wider
    kInnerWidth,
    kLightThinning,
    kTaperDistance, // cm
    kTaperMin,
    kColor,
    kOpacity,
    kSurfaceTint,
    kSurfaceDarken,
    kWobble,
    kWobbleScale,
    // Strokes: lines found on the meshes themselves, drawn as strokes with ends and dashes.
    kStrokes,
    kStrokeSilhouettes,
    kStrokeCreases,
    kStrokeBorders,
    kStrokeMarked,
    kStrokeCreaseAngle,
    kStrokeWidth, // pixels
    kStrokeTaper, // 0 to 1: how far from each end the stroke thins to a point
    kHiddenLines, // off, faint, dashed
    kHiddenOpacity,
    kDashLength, // pixels; 0 solid
    kGapLength,
    kCount
};

/** The edge flag mesh strokes draw with kStrokeMarked (geo::Mesh edge attribute). */
inline constexpr const char* kMarkedEdges = "inkEdge";

/** The per-object attributes inkObject adds. */
inline constexpr const char* kObjectLines = "inkLines";
inline constexpr const char* kObjectWidth = "inkWidth";
inline constexpr const char* kObjectColor = "inkColor";
inline constexpr const char* kObjectColorMix = "inkColorMix";

/** Enabled Line Sets in drawing order: by priority, then name. */
LILA_SCENE_API std::vector<Node*> sets(const Graph& g);

/** Whether a Line Set draws an object: its include list (empty is all) and not its exclude list, by the object or a parent. */
LILA_SCENE_API bool includes(const Graph& g, const Node& set, NodeId object);

/** True when a Line Set lists no objects, so it draws every object it does not exclude. */
LILA_SCENE_API bool coversAll(const Node& set);

/** Glob match with * and ?, case-sensitive. */
LILA_SCENE_API bool nameMatches(std::string_view pattern, std::string_view name);

/** Preset names for the inkSet command's preset flag. */
LILA_SCENE_API std::vector<std::string> presetNames();

/** Sets a Line Set's attributes to a preset (undoable). Throws std::invalid_argument for an unknown one. */
LILA_SCENE_API void applyPreset(Graph& g, NodeId set, const std::string& preset);

LILA_SCENE_API void registerTypes();
LILA_SCENE_API void registerCommands();
} // namespace ink
} // namespace lila::scene
