#pragma once

// A domain's graph as compiled code: the Plume nodes of a geometry-nodes group become one Slang kernel per solver stage,
// run by both solvers. Unlinked values are uniforms, so editing one never recompiles.

#include "Solver.h"

#include <lila/GeometryNodes.h>
#include <lila/Graph.h>

#include <array>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace plume
{
/** Custom grids a graph may keep, packed in one vector per voxel. */
inline constexpr int kCustomGrids = 4;
/** Meshes a graph may mask by, packed the same way. */
inline constexpr int kMeshMasks = 4;

/** What a program is besides its values. */
struct StageCode
{
    std::string source; // Slang, entry texMain; empty when the graph has nothing at this stage
    uint64_t hash = 0;
    bool writesVelocity = false;
};

struct Program
{
    std::array<StageCode, kStageCount> stages;
    std::vector<std::string> custom; // custom grid names, by slot
    std::vector<std::string> meshes; // the meshes it masks by, by slot
    std::array<bool, kCustomGrids> carried{}; // moved by the flow
    uint64_t hash = 0; // of the code and the custom grids

    bool empty() const;
};

/** A graph's values for one frame: its unlinked inputs, curves and object matrices. */
struct ProgramValues
{
    std::vector<glm::vec4> values;
    /** Signed distance to each of the program's meshes at every voxel, cm; null when it has none. */
    std::shared_ptr<const std::vector<glm::vec4>> meshField;
    int64_t frame = 0;
    uint64_t hash = 0;
};

/**
 * The group's Plume nodes as a program, and its values now. Group inputs read the domain's attribute of their name when it
 * has one (so they key), else their default. Throws std::invalid_argument naming the node that can't compile.
 */
std::shared_ptr<const Program> compileGraph(lila::scene::Graph& g, const lila::gn::Group& group, const lila::scene::Node* domain, ProgramValues& values);

/** Header every kernel's uniforms start with: grid, time and the values after it. */
std::vector<glm::vec4> uniformsOf(const ProgramValues& v, const Params& p, double seconds, double dt);

/** Runs a stage on the CPU. Throws std::runtime_error with the compiler's message. */
void runStageCpu(const Program& program, const ProgramValues& values, Stage stage, const Params& p, State& s, double dt);

/** The stage's SPIR-V as a file gpu::Recorder loads. Throws std::runtime_error with the compiler's message. */
std::string stageSpirvFile(const StageCode& code);

/** The Plume node declarations (fields, shapes, sinks, wrangle). */
void registerGraphNodes(lila::ext::Context& ctx);
/** Starter graph definitions by name, as gnGroup JSON. */
lila::gn::Group starterGraph(const std::string& name);
} // namespace plume
