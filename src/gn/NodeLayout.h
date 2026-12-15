#pragma once

#include "core/Export.h"

#include "gn/Group.h"

#include <functional>
#include <map>
#include <string>
#include <vector>

/** Where generated nodes go on the canvas: geometry and texture graphs both lay out through this. */
namespace lila::gn::layout
{
/** The node canvas's sizes, which NodeCanvasLayout.cpp checks against the ones it draws with. */
inline constexpr double kNodeWidth = 170.0;
inline constexpr double kHeader = 24.0;
inline constexpr double kRow = 20.0;

inline constexpr double kColumnGap = 80.0;
inline constexpr double kRowGap = 30.0;
inline constexpr double kColumn = kNodeWidth + kColumnGap;

using HeightOf = std::function<double(const GNode&)>;
using Positions = std::map<std::string, glm::dvec2>;

/** An open node's height with this many socket and setting rows, and a preview image that tall. */
LILA_SCENE_API double height(size_t rows, double preview = 0.0);
/** A geometry node's height drawn open. */
LILA_SCENE_API double height(const Group& g, const GNode& n);

/** Places every node: columns by longest path from a source, each stacked from y 0 without overlaps. */
LILA_SCENE_API void arrange(std::vector<GNode>& nodes, const std::vector<GLink>& links, const HeightOf& heightOf);
LILA_SCENE_API void arrange(Group& g);

/**
 * Puts the nodes named in kept where it says. The others keep their places relative to the anchor node when kept has it,
 * moved down past whatever they would cover.
 */
LILA_SCENE_API void keep(std::vector<GNode>& nodes, const Positions& kept, const HeightOf& heightOf, const std::string& anchor = {});
LILA_SCENE_API void keep(Group& g, const Positions& kept);
} // namespace lila::gn::layout
