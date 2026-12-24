#pragma once

#include "retopo/Internal.h"

#include <deque>
#include <map>
#include <unordered_map>
#include <utility>
#include <vector>

/** Evens out the quads of a filled patch layout. */
namespace lila::retopo::detail
{
/** The surface cut along its creases: sheets of triangles, and the crease runs between them from corner to corner. */
class CreasedSheets
{
public:
    struct Run
    {
        std::vector<glm::dvec3> points;
        std::vector<double> along; // length up to each point
        bool closed = false;       // the last point is the first again
    };
    struct Place
    {
        int run = -1;
        double at = 0.0;
    };

    explicit CreasedSheets(const Surface& s);

    int sheetOf(Index tri) const { return mSheetOfTri[tri]; }
    /** Whether a sheet lies on both sides of one of its creases, joined round the crease's end. */
    bool wraps(int sheet) const { return mWraps[sheet] != 0; }
    /** Whether a number is a part's, not a whole sheet's. */
    bool isPart(int sheet) const { return sheet >= int(mWraps.size()); }
    /** A surface of these patches' triangles only, used like a sheet's number. */
    int part(const Surface& s, const std::vector<int>& patches, const std::vector<std::vector<Index>>& trisOf);
    int runs() const { return int(mRuns.size()); }
    bool closed(int run) const { return mRuns[run].closed; }
    double length(int run) const { return mRuns[run].along.back(); }
    /** Where a crease point of the surface lies on its run; no run for a corner or a point off the creases. */
    Place placeOf(Index v) const { return mPlace[v]; }
    /** The place `length` along the crease from edge (a, b)'s first point, heading for b. */
    Place along(Index a, Index b, double length) const;
    glm::dvec3 position(Place p) const;
    /** p moved along its run, staying short of a corner at its end. */
    Place moved(Place p, double by) const;
    /** Length along their run between two places on it, the shorter way round a loop. */
    double between(Place a, Place b) const;
    /** The nearest point of a sheet, and the sheet's normal there. */
    std::pair<glm::dvec3, glm::dvec3> nearest(int sheet, const glm::dvec3& p) const;

private:
    std::vector<int> mSheetOfTri;
    std::vector<Run> mRuns;
    std::vector<Place> mPlace;
    std::unordered_map<uint64_t, std::pair<int, size_t>> mSegment; // crease edge -> run and the point it starts at
    std::deque<geo::Mesh> mMeshes;
    std::deque<geo::MeshBvh> mBvh;
    std::vector<uint8_t> mWraps;
    std::map<std::vector<int>, int> mParts;
};

/**
 * Moves points so quads come out unfolded, square-cornered and even: points inside a sheet anywhere on it, crease points
 * along their crease, and points with neither where they are. sheetOfPoint is -1 off the sheets' insides. Points marked in
 * held stay too.
 */
void evenQuads(std::vector<glm::dvec3>& points, const std::vector<std::vector<Index>>& faces, const std::vector<int>& sheetOfFace,
               const std::vector<int>& sheetOfPoint, std::vector<CreasedSheets::Place>& places, const CreasedSheets& sheets, int rounds, double softest = 0.5,
               const std::vector<uint8_t>* held = nullptr);
} // namespace lila::retopo::detail
