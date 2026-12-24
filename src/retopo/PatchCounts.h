#pragma once

#include <array>
#include <vector>

/** Whole edge counts for the lines of a patch layout. */
namespace lila::retopo::detail
{
struct CountedLine
{
    /** Length in quads. */
    double quads = 1.0;
    /** How many rows of quads take on this line's stretch: half the depth of the patches either side. */
    double depth = 1.0;
    /** The fewest edges its bends need to keep their shape; 0 for none. */
    int least = 0;
    /** The fewest edges it can have at all, unless it vanishes. */
    int fewest = 1;
    /** May shrink to a point, joining the lines that end either side of it into one crossing. */
    bool mayVanish = false;
    std::array<int, 2> node{-1, -1};
};

struct CountedPatch
{
    /** Per side, the lines along it. */
    std::vector<std::vector<int>> sides;
};

/**
 * Edge counts that cost least all together: quads stretched by a line's count, and poles where a patch's sides can't be
 * filled by a grid or a star of the counts they get. Every patch's total comes out even and every side at least one. A
 * line only one patch has (the cut of a half) takes whatever count suits that patch.
 * mismatch is the price of opposite sides a quad apart. fixedNode marks nodes that can't move: no two end up on one point.
 */
std::vector<int> solveLineCounts(const std::vector<CountedLine>& lines, const std::vector<CountedPatch>& patches, const std::vector<char>& fixedNode,
                                double mismatch);
} // namespace lila::retopo::detail
