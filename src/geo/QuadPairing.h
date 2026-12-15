#pragma once

#include "geo/Mesh.h"

#include <vector>

namespace lila::geo::detail
{
/** An edge two triangles may be joined across. shape is 0 for a rectangle and grows as its corners leave 90 degrees. */
struct QuadCandidate
{
    Index edge = kInvalid;
    Index faces[2] = {kInvalid, kInvalid};
    double shape = 0.0;
};

/**
 * Picks the candidates to join, each face used at most once, weighing the shape of every quad, the triangles left over
 * and how far each vertex ends up from the number of edges a quad grid has there. Deterministic.
 */
std::vector<Index> pairTriangles(const Mesh& mesh, const std::vector<QuadCandidate>& candidates);
} // namespace lila::geo::detail
