#pragma once

#include "core/Export.h"
#include "curve/Spline.h"
#include "scene/Components.h"
#include "scene/Plug.h"

#include <string>
#include <vector>

namespace lila::scene
{
class Graph;
class Node;
struct NodeType;
} // namespace lila::scene

/**
 * Keys set straight on a curve's points and handles. The curve holds one `pointKeys` element per keyed component: its
 * object-space x, y and z, each driven by an anim curve. A keyed point carries a number in its spline (kPointId) that the
 * element index is made from, so its keys stay on it when points are added, deleted or reordered.
 */
namespace lila::curve::pointkeys
{
/** Adds the pointKeys group to the curve type. */
void addAttrs(scene::NodeType& curveType);

/** Whether any of the curve's points or handles is keyed. */
LILA_SCENE_API bool any(const scene::Node& curve);

/** The splines with every keyed component where its keys put it, object space. */
Splines keyed(const scene::Node& curve, Splines s);

/**
 * The plugs to key for the given components: x, y and z of each, or the translate of the control driving it. With create,
 * components not keyed yet get theirs, starting where they are; without, they are left out.
 */
std::vector<scene::PlugRef> plugs(scene::Graph& g, scene::NodeId curve, const scene::components::Ids& ids, bool create);

/** What editors call a pointKeys plug, such as "Point 3 X" or "Point 3 In Y". Empty for any other plug. */
std::string label(scene::Graph& g, const scene::PlugRef& plug);

/**
 * Stores splines edited from the curve's current shape, freezing any history feeding it. Keyed components the edit moved
 * hold their new place as any keyed channel does, or are keyed by Auto Key. When it added or deleted points, the ones it moved
 * to keep the shape take the offset on every key instead, and the keys of deleted points go.
 */
void store(scene::Graph& g, scene::Node& curve, Splines s);

/** Applies an object-space matrix to every key. */
void transformKeys(scene::Graph& g, scene::Node& curve, const glm::dmat4& m);
} // namespace lila::curve::pointkeys
