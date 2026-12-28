#pragma once

#include "io/References.h"

#include <string>
#include <vector>

/**
 * How much of a reference is in the scene: all of it, or a stand-in for each of its top objects, which keeps their place and
 * shows a simplified copy or a box. Stand-ins are the scene's own nodes and save with it, so a scene opens without reading the
 * files behind them.
 */
namespace lila::io::refs
{
enum class State
{
    Full,
    Proxy,
    Unloaded,
};

inline constexpr const char* kStandInType = "referenceStandIn";

LILA_SCENE_API const char* stateName(State s);
LILA_SCENE_API State stateOf(const Reference& r);
/** The reference a node belongs to or stands in for, null when none. */
LILA_SCENE_API Reference* of(scene::NodeId id);
LILA_SCENE_API std::vector<scene::NodeId> standInsOf(const Reference& r);
/**
 * Changes how much of a reference is loaded; false when it already is so. Where its stand-ins were moved, hidden or parented
 * becomes an edit of the objects. Throws, leaving the stand-ins as they were, when the file can't be read.
 */
LILA_SCENE_API bool setState(Reference& r, State state, std::vector<std::string>& warnings);
/** Takes the stand-ins out of the scene, putting what was done to them in the reference's edits. */
LILA_SCENE_API void removeStandIns(Reference& r);

void registerStateCommands();
} // namespace lila::io::refs
