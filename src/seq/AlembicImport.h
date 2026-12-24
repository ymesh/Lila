#pragma once

#include "core/Export.h"
#include "scene/Node.h"

#include <glm/glm.hpp>

#include <filesystem>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace lila::scene
{
class Graph;
}

namespace lila::seq
{
struct AlembicScene
{
    /** Every node made, animation curves and caches included. */
    std::vector<scene::NodeId> nodes;
    /** Each Xform's and PolyMesh's path in the file as a Maya DAG path ("|Body|BodyShape"), and the node standing for it. */
    std::vector<std::pair<std::string, scene::NodeId>> paths;
    std::vector<std::string> warnings;
};

/**
 * An Alembic file's hierarchy as nodes: Xforms keep their channels, pivots and animation, and moving points become a
 * meshCache. An Xform with one PolyMesh is a single mesh node. fileToScene turns the file's axes onto the scene's; unset,
 * it is the profile and scale the file records, else Y up facing +Z. Throws std::runtime_error when the file can't be read.
 */
LILA_SCENE_API AlembicScene importAlembicScene(scene::Graph& g, const std::filesystem::path& path,
                                               const std::optional<glm::dmat3>& fileToScene = std::nullopt);
} // namespace lila::seq
