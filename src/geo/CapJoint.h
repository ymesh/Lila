#pragma once
#include "core/Export.h"
#include "geo/Mesh.h"

#include <optional>
#include <span>
#include <vector>

namespace lila::geo::pieces
{
/**
 * A seam stepped into a tongue: the cap's middle strip, set in from the outline's two long sides, stands height above (or
 * below) the seam and runs out flush through both ends, so the piece across the seam is notched there to fit over it.
 */
struct CapJoint
{
    /** A point on the seam, the cap's outward normal, and the outline's long and short directions. */
    glm::dvec3 origin{0.0}, normal{0.0}, along{0.0}, across{0.0};
    /** The strip's two sides along across, and the outline's ends along along, from origin. */
    double lo = 0.0, hi = 0.0, from = 0.0, to = 0.0;
    double height = 0.0;
};

struct JointWish
{
    int piece = 0;
    double inset = 0.0;
    double height = 0.0;
};

struct JointCuts
{
    std::vector<CapJoint> joints;
    /** Pieces with a seam that can't take a joint: no level outline the strip runs straight through. */
    std::vector<int> failed;
};

/** Steps the seams of the wished pieces: cuts the mesh along the strip's lines and moves the notches' faces across. */
LILA_SCENE_API JointCuts cutJoints(Mesh& mesh, std::span<const JointWish> wishes);

/** The joints of a mesh whose wished seams are all stepped as asked already, as a baked modifier leaves them; else empty. */
LILA_SCENE_API std::vector<CapJoint> steppedJoints(const Mesh& mesh, std::span<const JointWish> wishes);

/**
 * Creases the lines the joints step along, so a subdivision doesn't slide them along the surface and away from
 * the caps'; hold = false clears them again. Modifiers that rebuild edges drop creases, so run it before each.
 */
LILA_SCENE_API void holdJoints(Mesh& mesh, std::span<const CapJoint> joints, bool hold);

struct JointFaces
{
    std::vector<Index> top, sides;
};

/** Closes a border loop (in the cap's winding) that follows the joint, or returns nothing when it doesn't. */
std::optional<JointFaces> closeJoint(Mesh& mesh, const std::vector<Index>& loop, const CapJoint& joint, Index like);
} // namespace lila::geo::pieces
