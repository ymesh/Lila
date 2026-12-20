#pragma once

#include "core/Export.h"
#include "learn/Lesson.h"

#include <glm/vec3.hpp>

#include <filesystem>
#include <functional>
#include <string>
#include <vector>

/**
 * Ghost targets: a step's end result drawn see-through over the learner's scene. The recorder writes the scene's meshes
 * as world-space wireframes beside each checkpoint (ghosts/NNNN.json), so drawing one never has to open a scene.
 */
namespace lila::learn::ghosts
{
struct Mesh
{
    std::string name;
    std::string hash; // of its points and edges, to tell which meshes a step changed
    std::vector<glm::vec3> points;
    std::vector<uint32_t> edges; // point index pairs
};

/** Writes the current scene's meshes to file. Meshes over maxEdges edges are left out, with a log line. */
LILA_SCENE_API void write(const std::filesystem::path& file, size_t maxEdges = 400000);
/** write, with the scene read here and the conversion and file write left to the returned function, for any thread. */
LILA_SCENE_API std::function<void()> prepare(const std::filesystem::path& file, size_t maxEdges = 400000);
/** Throws std::runtime_error. */
LILA_SCENE_API std::vector<Mesh> read(const std::filesystem::path& file);

/**
 * The step's ghost: the meshes of its end that differ from its start (new or changed), read once and cached. Empty when
 * the lesson has no ghosts for the step.
 */
LILA_SCENE_API const std::vector<Mesh>& forStep(const Lesson& lesson, const Step& step);

/** The ghost file stored beside a checkpoint path: checkpoints/0003.lila -> ghosts/0003.json, kept relative. */
LILA_SCENE_API std::string besideCheckpoint(const std::string& checkpoint);
} // namespace lila::learn::ghosts
