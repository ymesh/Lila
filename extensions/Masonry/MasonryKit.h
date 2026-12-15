#pragma once

#include "MasonryCore.h"

#include <string>
#include <vector>

namespace masonry
{
/** What a modular kit holds and how big its panels are. */
struct KitOptions
{
    int panels = 4;
    int bricks = 3;
    int slabs = 2;
    double panelWidth = 0.0;  // cm; 0 is six stone lengths
    double panelHeight = 0.0; // cm; 0 is ten courses
    double thickness = 0.0;   // cm, panel thickness; 0 is one stone depth
    double slabThickness = 0.0; // cm; 0 is half a stone height
    bool core = true;         // panels keep the mortar behind their stones
    uint32_t seed = 1;
};

/** One piece of a kit: its LOD chain (LOD0 first), standing on y = 0, centred on x, its face toward +Z. */
struct KitPiece
{
    std::string kind; // panel, brick or slab
    std::vector<geo::Mesh> levels;
    glm::dvec3 size{0.0};
    int stones = 0;
};

/**
 * A kit of generic pieces in the look of o (bond, stones, roundness, chips): panels of stones with a broken outline and
 * their mortar, merged one mesh each at three LODs with kStoneColorSet, single loose stones, and plaster slabs.
 * Deterministic for the same options.
 */
std::vector<KitPiece> makeKit(const BuildOptions& o, const KitOptions& kit);
} // namespace masonry
