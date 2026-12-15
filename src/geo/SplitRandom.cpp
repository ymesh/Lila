#include "geo/SplitRandom.h"

#include "core/Profile.h"

#include <algorithm>
#include <array>
#include <limits>
#include <random>
#include <unordered_map>

namespace lila::geo
{
namespace
{
constexpr double kSplitEps = 1e-9;

struct Piece
{
    Index face;
    glm::dvec2 lo, hi; // the piece's extent in its quad's (u, v)
    int depth = 0;
};

/** One quad's cuts, with every point placed in the quad's (u, v) so a cut can find where it meets the piece's sides. */
class QuadSplitter
{
public:
    QuadSplitter(Mesh& mesh, std::mt19937& rng, const RandomSplitOptions& opts) : mMesh(mesh), mRng(rng), mOpts(opts) {}

    /** pts are the quad's four corners as they were before any cut, in winding order. */
    void split(Index face, const std::array<Index, 4>& pts, std::vector<Index>& out)
    {
        const glm::dvec2 corners[4] = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
        for (int i = 0; i < 4; ++i)
            mUv[pts[i]] = corners[i];
        // Points a neighbour's cuts added on this quad's border sit on one of its sides.
        for (Index p : mMesh.facePoints(face))
        {
            if (mUv.count(p))
                continue;
            int bestSide = 0;
            double bestDist = std::numeric_limits<double>::max(), bestT = 0.0;
            for (int i = 0; i < 4; ++i)
            {
                const glm::dvec3 a = mMesh.position(pts[i]), b = mMesh.position(pts[(i + 1) % 4]);
                const double len2 = glm::dot(b - a, b - a);
                const double t = len2 > 0.0 ? std::clamp(glm::dot(mMesh.position(p) - a, b - a) / len2, 0.0, 1.0) : 0.0;
                const double d = glm::distance(mMesh.position(p), glm::mix(a, b, t));
                if (d < bestDist)
                {
                    bestDist = d;
                    bestSide = i;
                    bestT = t;
                }
            }
            mUv[p] = glm::mix(corners[bestSide], corners[(bestSide + 1) % 4], bestT);
        }
        mSize = {glm::distance(mMesh.position(pts[0]), mMesh.position(pts[1])), glm::distance(mMesh.position(pts[0]), mMesh.position(pts[3]))};
        std::vector<Piece> todo{{face, {0, 0}, {1, 1}, 0}};
        while (!todo.empty())
        {
            Piece p = todo.back();
            todo.pop_back();
            if (Piece other; cut(p, other))
            {
                todo.push_back(p);
                todo.push_back(other);
            }
            else
                out.push_back(p.face);
        }
    }

private:
    bool cut(Piece& p, Piece& other)
    {
        const double minShare = std::clamp(mOpts.minPiece, 0.01, 0.5);
        const glm::dvec2 size = p.hi - p.lo;
        const bool canU = size.x >= 2.0 * minShare, canV = size.y >= 2.0 * minShare;
        if (p.depth >= mOpts.levels || (!canU && !canV))
            return false;
        std::uniform_real_distribution<double> unit(0.0, 1.0);
        if (p.depth > 0 && unit(mRng) > mOpts.splitChance)
            return false;
        const glm::dvec2 extent = size * mSize;
        // The longer side is cut more often, so pieces lean towards squares.
        const int axis = canU && canV ? (unit(mRng) * (extent.x + extent.y) < extent.x ? 0 : 1) : canU ? 0 : 1;
        const double lo = p.lo[axis] + minShare, hi = p.hi[axis] - minShare;
        const double at = lo + (hi - lo) * unit(mRng);
        glm::dvec2 a = p.lo, b = p.hi;
        a[axis] = b[axis] = at;
        const Index ca = cornerAt(p.face, a), cb = cornerAt(p.face, b);
        if (ca == kInvalid || cb == kInvalid || mMesh.cornerNext(ca) == cb || mMesh.cornerNext(cb) == ca)
            return false;
        const Index made = mMesh.splitFace(p.face, ca, cb);
        if (made == kInvalid)
            return false;
        other = p;
        other.face = made;
        ++p.depth;
        ++other.depth;
        const bool keptBelow = meanUv(p.face)[axis] < at;
        (keptBelow ? p.hi : p.lo)[axis] = at;
        (keptBelow ? other.lo : other.hi)[axis] = at;
        return true;
    }

    glm::dvec2 meanUv(Index f) const
    {
        glm::dvec2 sum(0.0);
        const std::vector<Index> pts = mMesh.facePoints(f);
        for (Index p : pts)
            sum += mUv.at(p);
        return sum / double(pts.size());
    }

    /** The corner of f at q, splitting the side q lies on when no point is there yet. */
    Index cornerAt(Index f, const glm::dvec2& q)
    {
        for (Index c : mMesh.faceCorners(f))
        {
            const Index pa = mMesh.cornerPoint(c), pb = mMesh.cornerNextPoint(c);
            const glm::dvec2 a = mUv.at(pa), b = mUv.at(pb);
            if (glm::distance(q, a) < kSplitEps)
                return c;
            const glm::dvec2 ab = b - a, aq = q - a;
            const double len2 = glm::dot(ab, ab);
            if (len2 < kSplitEps || std::abs(ab.x * aq.y - ab.y * aq.x) > kSplitEps)
                continue;
            const double s = glm::dot(aq, ab) / len2;
            if (s <= kSplitEps || s >= 1.0 - kSplitEps)
                continue;
            const Index e = mMesh.cornerEdge(c);
            const Index p = mMesh.splitEdge(e, mMesh.edgePoint(e, 0) == pa ? s : 1.0 - s);
            mUv[p] = q;
            return mMesh.findCorner(f, p);
        }
        return kInvalid;
    }

    Mesh& mMesh;
    std::mt19937& mRng;
    const RandomSplitOptions& mOpts;
    std::unordered_map<Index, glm::dvec2> mUv;
    glm::dvec2 mSize{1.0};
};
} // namespace

std::vector<Index> splitFacesRandom(Mesh& mesh, std::span<const Index> faces, const RandomSplitOptions& opts)
{
    LILA_ZONE();

    // Corners are read before any cut: a quad whose border a neighbour's cut has split is still a quad to split.
    std::vector<std::pair<Index, std::array<Index, 4>>> quads;
    std::vector<Index> out;
    for (Index f : faces)
    {
        if (!mesh.faceValid(f))
            continue;
        if (mesh.faceSize(f) != 4)
        {
            out.push_back(f);
            continue;
        }
        const std::vector<Index> pts = mesh.facePoints(f);
        quads.push_back({f, {pts[0], pts[1], pts[2], pts[3]}});
    }
    std::mt19937 rng(opts.seed);
    for (const auto& [f, pts] : quads)
        QuadSplitter(mesh, rng, opts).split(f, pts, out);
    return out;
}
} // namespace lila::geo
