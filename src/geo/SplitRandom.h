#pragma once

#include "core/Export.h"

#include "geo/Mesh.h"

#include <cstdint>
#include <span>
#include <vector>

namespace lila::geo
{
struct RandomSplitOptions
{
    /** How many times a face is cut in two, at most, down each branch. */
    int levels = 3;
    /** The smallest piece side, as a share of the face's side. */
    double minPiece = 0.2;
    /** Chance that a piece above the smallest size is cut again. */
    double splitChance = 0.85;
    uint32_t seed = 0;
};

/**
 * Cuts each quad face into random rectangles: cut in two across its longer direction more often, then each half again,
 * down to the smallest piece size. Faces that aren't quads are left whole. Points a cut adds on a face's border also go
 * into the neighbouring face, so the mesh stays closed. Returns every resulting piece (the input faces included).
 */
LILA_SCENE_API std::vector<Index> splitFacesRandom(Mesh& mesh, std::span<const Index> faces, const RandomSplitOptions& opts = {});
} // namespace lila::geo
