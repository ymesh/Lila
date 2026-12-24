#pragma once

#include "scene/Node.h"

#include <glm/glm.hpp>

#include <string>
#include <utility>
#include <vector>

/**
 * Skin weights moved between meshes and files: copySkinWeights' transfer by closest point, point id or UV, and
 * exportSkinWeights / importSkinWeights to a JSON file or text (the clipboard).
 */
namespace lila::scene::skinio
{
/** One mesh's weights as they travel: world bind positions, triangles with their UVs, and per point (joint name slot, weight). */
struct Weights
{
    std::vector<std::string> joints;
    /** The joints themselves when read from a skin in this scene; empty from a file. */
    std::vector<NodeId> jointIds;
    /** Where each joint was bound, in world space, for matching joints by position. */
    std::vector<glm::dvec3> jointPositions;
    std::vector<glm::dvec3> positions;
    /** Point ids, three per triangle. */
    std::vector<uint32_t> triangles;
    /** A UV per triangle corner, matching triangles; empty when the mesh has none. */
    std::vector<glm::vec2> triangleUvs;
    std::vector<std::vector<std::pair<uint32_t, float>>> points;
    /** Per point, the joint slots whose weight is automatic (see SkinWeights::automatic). Empty: none. */
    std::vector<std::vector<uint32_t>> automatic;
};

/** How joints pair up: by name (the name without namespace or path also counts) falling back to the nearest joint, or always the nearest. */
enum class Joints
{
    Name,
    Closest,
};

enum class Match
{
    /** Point id when the meshes have the same points and faces, else closest point. */
    Auto,
    ClosestPoint,
    PointIndex,
    Uv,
};

/** Where closest points are measured: in the world, or in each mesh's own space (a copy that was rotated or moved). */
enum class Space
{
    World,
    Object,
};

/** A skin's weights, with the mesh's bind shape (in world or its own space) and the UVs of uvSet. */
Weights read(Graph& g, NodeId skin, const std::string& uvSet, Space space = Space::World);

struct Applied
{
    size_t points = 0;
    /** The match used: Auto resolves to one of the others. */
    Match match = Match::Auto;
};

const char* matchName(Match m);

/**
 * Writes weights onto a skin. Joints pair up within the destination's own skeleton (the hierarchies of its influences),
 * so weights carry across to a skeleton with other names or proportions; a joint the skin lacks is added. With only, just
 * those points are written. A weight is automatic where a source weight it came from is, or where dropping influences
 * re-split it. Undoable.
 */
Applied apply(Graph& g, const Weights& from, NodeId toSkin, Match match, Joints joints, const std::string& uvSet, Space space = Space::World,
              const std::vector<uint32_t>* only = nullptr);

void registerCommands();
} // namespace lila::scene::skinio
