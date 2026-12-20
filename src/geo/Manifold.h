#pragma once

#include "core/Export.h"
#include "geo/Mesh.h"

#include <vector>

namespace lila::geo
{
/** A mesh's non-manifold elements, sorted. */
struct NonManifold
{
    /** Edges with three or more faces. */
    std::vector<Index> edges;
    /** Points on those edges, and points whose faces form more than one fan (parts touching at a single point). */
    std::vector<Index> points;
    /** How many of those points are on no non-manifold edge: parts touching at a single point. */
    size_t touching = 0;

    bool empty() const { return edges.empty() && points.empty(); }
};

LILA_SCENE_API NonManifold findNonManifold(const Mesh& m);
} // namespace lila::geo
