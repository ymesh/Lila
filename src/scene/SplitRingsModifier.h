#pragma once

#include "core/Export.h"

#include "scene/Components.h"
#include "scene/Node.h"

namespace lila::geo
{
class Mesh;
class PickMap;
}

namespace lila::scene
{
class Graph;

namespace splitRingsModifier
{
/** A direct edit of the mesh under a splitRingsModifier: its components follow. Records undo with the edit. */
LILA_SCENE_API void baseRemapped(Graph& g, Node& modifier, const geo::PickMap& follow, const geo::Mesh& before, const geo::Mesh& base);

/** The mesh's points were transformed: a splitRingsModifier's components move with them. Records undo. */
LILA_SCENE_API void baseTransformed(Graph& g, Node& modifier, const glm::dmat4& m);

LILA_SCENE_API bool isSplitRings(const Node& n);
/** Edit Selection is in progress: the modifier shows its input with its components selected. */
LILA_SCENE_API bool editing(const Node& modifier);

/** The edges or faces a splitRingsModifier splits, found on its current input. */
struct Selection
{
    ComponentMode kind = ComponentMode::Face;
    components::Ids ids;
    /** Nothing stored: it splits every face. */
    bool whole = true;
    int lost = 0;
};
LILA_SCENE_API Selection selection(Graph& g, NodeId modifier);

LILA_SCENE_API void registerTypes();
/** splitRingsEditSelection, splitRingsApplySelection, splitRingsCancelSelection. */
LILA_SCENE_API void registerCommands();
} // namespace splitRingsModifier
} // namespace lila::scene
