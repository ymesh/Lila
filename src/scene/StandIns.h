#pragma once

#include "core/Export.h"
#include "core/ExtensionContext.h"
#include "scene/Graph.h"

#include <cstddef>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace lila
{
struct Args;
}

/**
 * Objects shown by a stand-in while they aren't loaded in full (a USD asset as its proxy or a box): a child node whose
 * type sets NodeType::standIn. Whatever needs the real geometry, an export or a bake, loads it first.
 */
namespace lila::scene::standIns
{
/** The type stand-ins derive from: a transform holding what it shows, a mesh or else the box between its bounds. */
inline constexpr const char* kType = "standIn";
inline constexpr const char* kMesh = "standInMesh";
inline constexpr const char* kMin = "boundsMin";
inline constexpr const char* kMax = "boundsMax";

/** Registers kType, with the other built-in node types. */
void registerType();

struct Provider
{
    /** The stand-in node type, and the types derived from it. */
    std::string nodeType;
    /** Loads the objects these stand-ins stand for in full, undoably. Nodes may be replaced; paths stay the same. */
    std::function<void(const std::vector<std::string>& standIns)> load;
};

LILA_SCENE_API void add(Provider provider);
/** For extensions: owned by ctx and removed when it unloads. */
LILA_SCENE_API void add(ext::Context& ctx, Provider provider);

/** Whether a stand-in shows a proxy mesh rather than its box. */
LILA_SCENE_API bool showsMesh(const Node& standIn);

/** The stand-ins at and below these nodes; of the whole scene when none are given. */
LILA_SCENE_API std::vector<NodeId> under(const Graph& g, const std::vector<NodeId>& nodes);

/**
 * Loads in full everything shown by a stand-in at and below nodes (the whole scene for none), saying so in the log.
 * Returns how many there were. Look nodes up again after it returns more than 0.
 */
LILA_SCENE_API size_t loadFull(Graph& g, const std::vector<NodeId>& nodes, std::string_view command);

/** The node a path names, or the nearest one above it that exists: what is inside an object not loaded has no node. */
LILA_SCENE_API NodeId nearest(const Graph& g, std::string path);

/**
 * loadFull for a command's objects, before it looks them up: the positional names from index first, else the selection, or
 * the whole scene with selectionOnly=False.
 */
LILA_SCENE_API size_t loadFor(const Args& a, std::string_view command, size_t first = 0);
} // namespace lila::scene::standIns
