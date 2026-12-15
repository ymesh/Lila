#pragma once

#include "core/Export.h"
#include "core/ImageIO.h"

#include "tex/Graph.h"

#include <array>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace lila::scene
{
class Node;
}

/**
 * Texture states: layers of a set's stack that blend in by a weight (a morph, a joint, any attribute), every channel they
 * write. A state layer's mask is scaled by the set's state_<name> attribute, so the viewport follows the weight live.
 * Exports keep states out of the base maps and write each one's changed region into a shared atlas, for a material to
 * blend in as base + sum(weight * (state - base)) inside each state's rect.
 */
namespace lila::tex
{
/** Node value on a compiled state node: the state it scales. */
inline constexpr const char* kStateKey = "state";

/** The texture set attribute holding a state's weight. */
LILA_SCENE_API std::string stateAttr(std::string_view state);

/** The states a graph's stack compiled, by name, sorted. */
LILA_SCENE_API std::vector<std::string> statesIn(const Graph& g);

/** Puts each state node at a fixed weight, its driver removed: the weight named in weights, else others. */
LILA_SCENE_API void setStateWeights(Graph& g, const std::map<std::string, double>& weights, double others);

/** The weights the set's state attributes hold now (connections evaluated), by state; a missing attribute weighs 1. */
LILA_SCENE_API std::map<std::string, double> stateWeights(scene::Node& set, const std::vector<std::string>& states);

/** Adds the set's keyable weight attribute for a state (0 to 1, at 1) when it is missing. Inside a command. */
LILA_SCENE_API void ensureStateAttr(scene::Node& set, const std::string& state);

/** A pixel rect, x0 y0 inclusive and x1 y1 exclusive. */
using PixelRect = std::array<int, 4>;

/**
 * The bounds of the texels where any state image differs from its base image by more than threshold in any component,
 * grown by pad and out to multiples of align, clamped to the image. nullopt when nothing differs. Pairs share a size.
 */
LILA_SCENE_API std::optional<PixelRect> changedRect(const std::vector<std::pair<const image::Image*, const image::Image*>>& pairs, float threshold,
                                                    int pad, int align);

/** A rect's place in an atlas: its top-left corner. */
struct AtlasPlacement
{
    int x = 0;
    int y = 0;
};

struct AtlasLayout
{
    int width = 0;
    int height = 0;
    /** In the order the rects were given. */
    std::vector<AtlasPlacement> placements;
};

/** Shelf-packs rects (their sizes only) into the smallest power-of-two atlas found, spacing them by gap texels. */
LILA_SCENE_API AtlasLayout packAtlas(const std::vector<PixelRect>& rects, int gap);
} // namespace lila::tex
