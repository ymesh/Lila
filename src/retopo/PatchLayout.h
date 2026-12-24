#pragma once

#include "retopo/Internal.h"

#include <string>
#include <utility>
#include <vector>

/**
 * The patch layout for hard-surface remeshing: which working triangles belong to which patch, the lines between the
 * patches, and where each patch has its corners.
 */
namespace lila::retopo::detail
{
/** How a layout is weighed: poles against stretch, and which of many equal orders of joining cells is tried. */
struct LayoutChoice
{
    /** What it costs, in poles, for a patch's opposite sides to differ by a quad; higher stretches quads sooner. */
    double mismatch = 1.2;
    uint64_t seed = 7;
    /**
     * Every patch with two corners gets two more, making a grid of it. Otherwise only those with sides over two quads and
     * a node half way along each do, and the rest are filled round a pair of poles.
     */
    bool gridLenses = false;
};

struct PatchLayout
{
    /** A crease or curve run between two nodes, as working points in order. */
    struct Line
    {
        std::vector<Index> points;
        bool crease = false;
        /** Runs along the cut a half was closed over at; a crease too. */
        bool rim = false;
    };
    /** A patch's border with the patch on its left: lines (reversed ones marked), and whether a corner follows each. */
    struct Border
    {
        std::vector<std::pair<int, bool>> lines;
        std::vector<uint8_t> cornerAfter;
    };

    std::vector<int> patchOf; // per working triangle; -1 on a cover
    std::vector<Line> lines;
    std::vector<Border> borders; // per patch
    /** Patches left with two corners that LayoutChoice::gridLenses would make grids of. */
    int lenses = 0;
    std::string error;
    /** With an error: crease edges the layout might work without. */
    std::vector<Index> blocking;
    bool ok() const { return error.empty(); }
};

/**
 * Lays curves along the cross field from every pole and concave crease corner, all crossing freely, then chooses which
 * of the cells between them to join so that the patches together cost the fewest poles and the least stretch, after
 * Reliable Feature-Line Driven Quad-Remeshing (Pietroni et al. 2021). s must be closed; size is the quad size per point.
 * A half to be mirrored comes closed by covers over its cut: cover marks their triangles (empty for none). Nothing is laid
 * on them, and lines meet the cut squarely, so they run straight on into the mirror image.
 */
PatchLayout layOutPatches(const Surface& s, const std::vector<glm::dvec3>& field, const std::vector<double>& size, const std::vector<uint8_t>& cover,
                          const LayoutChoice& choice);
} // namespace lila::retopo::detail
