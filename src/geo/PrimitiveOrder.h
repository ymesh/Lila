#pragma once

#include "core/Export.h"
#include "geo/Mesh.h"

namespace lila::geo
{
enum class PrimitiveKind : uint8_t
{
    Cube,
    Plane,
    Sphere,
    Cylinder,
    Cone,
};

/**
 * A primitive's mesh, as its maker built it up +Y, with its points, edges and faces numbered as Maya numbers that
 * primitive's. One whose Maya numbering isn't known (ringed caps, partial sweeps) comes back as it is, and returns false.
 * subdivisions: across, up and deep for a cube, across and deep for a plane, around and up for the rest.
 */
LILA_SCENE_API bool mayaOrder(Mesh& m, PrimitiveKind kind, const glm::ivec3& subdivisions);
} // namespace lila::geo
