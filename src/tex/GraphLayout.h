#pragma once

#include "core/Export.h"

#include "gn/NodeLayout.h"
#include "tex/Graph.h"

#include <string>

namespace lila::tex::layout
{
using gn::layout::kColumn;
using gn::layout::kNodeWidth;
using gn::layout::kRowGap;
using gn::layout::Positions;

/** The side of the preview image on a node. */
inline constexpr double kPreview = 96.0;

/** Whether the canvas draws a preview image on nodes of the type. */
LILA_SCENE_API bool hasPreview(const std::string& type);
/** An open node's height on the canvas with this many socket and setting rows. */
LILA_SCENE_API double height(size_t rows, bool preview);
/** The node's height on the canvas when drawn open, with its preview. */
LILA_SCENE_API double height(const Graph& g, const GNode& n);

/** Places every node: columns by longest path from a source, each stacked from y 0 without overlaps. */
LILA_SCENE_API void arrange(Graph& g);

LILA_SCENE_API Positions positionsOf(const Graph& g);
/**
 * Puts the nodes named in kept where it says. The others keep their places relative to the anchor node when kept has it,
 * moved down past whatever they would cover.
 */
LILA_SCENE_API void keep(Graph& g, const Positions& kept, const std::string& anchor = {});

/** Places a node just linked in ahead of target, in the column to its left; what is right of there moves over when there is no room. */
LILA_SCENE_API void insertBefore(Graph& g, const std::string& target, const std::string& node);

/** Identifies an arrangement: which nodes a graph has and where they are. */
LILA_SCENE_API uint64_t stamp(const Graph& g);
} // namespace lila::tex::layout
