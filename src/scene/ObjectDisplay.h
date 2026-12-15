#pragma once

#include "core/Export.h"

#include "scene/Node.h"

namespace lila::scene
{
class Graph;

/**
 * Per-object display and selection states, held as attributes on every object: selectLock, template,
 * boundingBoxDisplay, castsShadows, receiveShadows, renderable and alwaysInTimelapse. A state set on an object applies to everything under
 * it too, except a selectLock of "object".
 */
namespace objectDisplay
{
enum class Lock : int64_t
{
    Off,
    Hierarchy,
    Object,
};

/** States by what they change from the default: NoCast is castsShadows off. */
enum class State
{
    Lock,
    Template,
    BoundingBox,
    NoCast,
    NoReceive,
    NoRender,
    InTimelapse,
};
inline constexpr State kStates[] = {State::Lock, State::Template, State::BoundingBox, State::NoCast, State::NoReceive, State::NoRender,
                                    State::InTimelapse};

/** The objectDisplay flag that sets a state. */
LILA_SCENE_API const char* flagName(State s);
/** Whether the object itself sets the state, its ancestors aside. */
LILA_SCENE_API bool self(const Graph& g, NodeId id, State s);
/** The nearest of the object and its ancestors whose setting applies the state to the object, kNoNode for none. */
LILA_SCENE_API NodeId source(const Graph& g, NodeId id, State s);

/** objectDisplay (set or toggle the states) and unlockAll. */
LILA_SCENE_API void registerCommands();
} // namespace objectDisplay
} // namespace lila::scene
