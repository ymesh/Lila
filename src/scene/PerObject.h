#pragma once

#include "ops/Command.h"
#include "scene/Graph.h"

#include <functional>
#include <vector>

namespace lila::scene
{
/** The node a command acts on when given n (a clay blob's object, say), or kNoNode when n is nothing it can use. */
using PickTarget = std::function<NodeId(const Graph& g, const Node& n, const Args& a)>;

/** Which of several objects a command written for one used to act on. */
enum class OneArg : uint8_t
{
    First,
    Last,
};

/**
 * The nodes a call names, or the selection when it names none, each once and in order. Selected nodes pick refuses are
 * left out; a named one stays, so the command can say what is wrong with it. Throws CommandError for an unknown name.
 */
LILA_SCENE_API std::vector<NodeId> targetsOf(const Args& a, const char* cmd, const PickTarget& pick = {});

/** Picks nodes of a type (or derived from it). */
LILA_SCENE_API PickTarget pickType(std::string type);

/** Upgrades a saved call that listed several objects while the command acted on one of them. */
LILA_SCENE_API std::function<json(json)> keepOneArg(OneArg which);

/**
 * A command whose run handles one object, made to run on every object named or selected. One object returns run's own
 * result, several a list of them. What each run selects ends up selected together.
 */
LILA_SCENE_API CommandDef perObject(CommandDef def, PickTarget pick, OneArg was);
} // namespace lila::scene
