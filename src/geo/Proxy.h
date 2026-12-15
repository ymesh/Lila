#pragma once

#include "core/Export.h"
#include "geo/Mesh.h"

namespace lila::geo
{
/**
 * A light stand-in for drawing a mesh far away: triangulated and simplified to about `ratio` of its triangles (at least
 * minTriangles, at most maxTriangles), per material so each keeps its slot, with the first UV set kept and its seams
 * and the mesh's open borders held in place. Empty for a mesh without faces.
 */
LILA_SCENE_API Mesh makeProxy(const Mesh& mesh, double ratio = 0.05, size_t minTriangles = 64, size_t maxTriangles = 50000);
} // namespace lila::geo
