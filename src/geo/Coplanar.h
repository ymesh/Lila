#pragma once

#include "core/Export.h"

#include "geo/Mesh.h"

#include <vector>

namespace lila::geo
{
/** Two faces of different shells lying in one plane, facing the same way and overlapping: they z-fight in a renderer. */
struct CoplanarOverlap
{
    Index faceA = 0, faceB = 0;
    int shellA = 0, shellB = 0; // connected parts, as numbered by the call
    double area = 0.0;          // of the overlap
    glm::dvec3 normal{0.0};
};

/**
 * Coplanar overlaps between shells: faces within tolerance of one plane (cm), facing the same way, overlapping by more
 * than minArea (cm2). Faces of one shell never count (a shell's own faces don't overlap unless it is broken).
 */
LILA_SCENE_API std::vector<CoplanarOverlap> coplanarOverlaps(const Mesh& m, double tolerance = 0.02, double minArea = 0.25);

/**
 * Moves shells apart until no coplanar overlaps are left (or passes run out): of each overlapping pair the smaller
 * shell (by bounding box) moves offset cm along the shared face normal, so it sits proud of the other. Returns how many
 * shells moved.
 */
LILA_SCENE_API int separateCoplanar(Mesh& m, double offset = 0.1, int passes = 6);
} // namespace lila::geo
