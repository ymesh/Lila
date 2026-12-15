#pragma once

#include "core/Export.h"

#include "scene/Plug.h"

#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

/**
 * The pythonExpression node: Python code computing outputs from inputs. Its ports are attributes added to the node
 * (addAttr, or the pythonExpression command): inputs of any plug type read by name, outputs (added with output=True) set
 * by assigning to their name. A single expression sets output. With stateful on it is a simulation: `state`, a dict
 * pickled into the simulation cache, carries from frame to frame, starting empty on the start frame, where `first` is
 * true; scrubbing reads the cache, so every frame has one answer however it is reached.
 */
namespace lila::scene::pyexpr
{
inline constexpr const char* kType = "pythonExpression";

enum Attr
{
    kCode,
    kInputs,
    kOutput,
    kError,
    kTime,
    kFrame,
    kStateful,
    kStartFrame,
};

struct Port
{
    std::string name;
    PlugType type = PlugType::Float;
};

/** One run of a node's code. */
struct Call
{
    std::string code;
    /** Bound by name before the code runs: the added inputs, and v0, v1 ... for the inputs array. */
    std::vector<std::pair<std::string, PlugValue>> inputs;
    /** Read back after it runs; output (Float) first. */
    std::vector<Port> outputs;
    double time = 0.0;
    double frame = 0.0;
    bool stateful = false;
    /** Stateful only: the start frame's run, the seconds a step covers, and the pickled state ({} when empty). */
    bool first = false;
    double dt = 0.0;
    std::string state;
};

struct Result
{
    /** Per Call::outputs; empty where the code didn't set it. */
    std::vector<std::optional<PlugValue>> outputs;
    std::string state;
    /** Why it failed; empty on success. */
    std::string error;
};

/** Runs Python for the node: set by the Python runtime, so nodes evaluate to their defaults (with an error) without it. */
using Evaluator = std::function<void(const Call&, Result&)>;
LILA_SCENE_API void setEvaluator(Evaluator fn);
/** Runs call through the evaluator; false with error set when there is none or the run failed. */
LILA_SCENE_API bool run(const Call& call, Result& result);

/** The type names ports take: float, int, bool, vector, matrix, string. Throws std::invalid_argument for others. */
LILA_SCENE_API PlugType portType(const std::string& name);

LILA_SCENE_API void registerTypes();
/** pythonExpression: make or edit a node with typed ports. */
LILA_SCENE_API void registerCommands();
} // namespace lila::scene::pyexpr
