#include "retopo/Internal.h"
#include "retopo/Patch.h"

#include "core/Profile.h"
#include "geo/Attribute.h"

#include <AutoRemesher/MixedIntegerLeastSquares>

#include <glm/gtc/constants.hpp>

#include <algorithm>
#include <cmath>
#include <complex>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <numeric>
#include <unordered_map>

/**
 * Hard-surface quad remeshing by patches, after Reliable Feature-Line Driven Quad-Remeshing (Pietroni et al. 2021): the
 * surface is cut into patches along its creases and along curves traced in a crease-aligned cross field from its poles
 * and concave crease corners, each patch side gets a whole number of edges so opposite sides match, and each patch is
 * filled with quads. Creases are patch borders, so every one comes out as an edge loop.
 */
namespace lila::retopo::detail
{
namespace
{
constexpr double kPi = glm::pi<double>();

bool logging() { return std::getenv("LILA_STAGE_LOG") != nullptr; }

/** The working triangles with the field, and the curves traced on them so far as runs of their edges. */
class Tracer
{
public:
    Tracer(const Surface& s, const std::vector<glm::dvec3>& q, const std::vector<double>& size, double maxLength)
        : mS(s), mQ(q), mSize(size), mMaxLength(maxLength), mOnPath(s.vertexCount(), 0), mPathEdge(s.edges.size(), 0)
    {
        mDir.resize(s.tris.size());
        for (size_t t = 0; t < s.tris.size(); ++t)
        {
            const auto& f = s.tris[t];
            const glm::dvec3 n = s.triNormal[t];
            glm::dvec3 d = q[f[0]] - n * glm::dot(n, q[f[0]]);
            glm::dvec3 sum = d;
            for (int k = 1; k < 3; ++k)
            {
                const glm::dvec3 o = matchQuarterRotation(d, q[f[k]], n);
                sum += o - n * glm::dot(n, o);
            }
            const double len = glm::length(sum);
            mDir[t] = len > 0.0 ? sum / len : anyTangent(n);
        }
        for (size_t e = 0; e < s.edges.size(); ++e)
            mEdgeOf.emplace(edgeKey(s.edges[e][0], s.edges[e][1]), Index(e));
        for (Index v = 0; v < s.vertexCount(); ++v)
            if (s.feature[v] != FeatureKind::None)
                mOnPath[v] = kCrease;
    }

    /** The field direction in triangle t nearest d. */
    glm::dvec3 along(Index t, const glm::dvec3& d) const
    {
        const glm::dvec3 n = mS.triNormal[t], u = mDir[t], w = glm::cross(n, u);
        glm::dvec3 best = u;
        double bestDot = -2.0;
        for (const glm::dvec3& c : {u, w, -u, -w})
            if (const double dd = glm::dot(c, d); dd > bestDot)
            {
                bestDot = dd;
                best = c;
            }
        return best;
    }

    /** The field angle at a spot in triangle t, measured from its direction in its plane: corners blended as fourth powers. */
    double fieldAngle(Index t, const glm::dvec3& bary) const
    {
        const glm::dvec3 n = mS.triNormal[t], u = mDir[t], w = glm::cross(n, u);
        std::complex<double> z(0.0, 0.0);
        const auto& f = mS.tris[t];
        for (int k = 0; k < 3; ++k)
        {
            const glm::dvec3 q = mQ[f[k]];
            z += bary[k] * std::polar(1.0, 4.0 * std::atan2(glm::dot(q, w), glm::dot(q, u)));
        }
        return std::arg(z) / 4.0;
    }

    const glm::dvec3& dir(Index t) const { return mDir[t]; }

    /**
     * Traces from vertex v0, starting in its triangle t along the field direction nearest d, as a run of mesh edges: each
     * place the streamline crosses an edge goes to that edge's nearer end. It ends on a crease, on an earlier curve, or
     * within a fraction of a quad of one (so two curves never run side by side a sliver apart). Returns false, laying
     * nothing, when it runs past the length limit.
     */
    bool trace(Index v0, Index t, glm::dvec3 d)
    {
        const double reach = 0.75;
        std::vector<Index> path{v0};
        glm::dvec3 p = mS.pos[v0];
        double length = 0.0;
        int enteredBy = -1;
        // The start's own crease and the curves it leaves from don't stop it before it is clear of them.
        auto blocked = [&](Index u) {
            if (mOnPath[u] == 0)
                return false;
            return std::find(path.begin(), path.end() - 1, u) == path.end() - 1;
        };
        for (size_t guard = 0; guard < 20 * mS.tris.size() + 100; ++guard)
        {
            const auto& f = mS.tris[t];
            const glm::dvec3 n = mS.triNormal[t], u = mDir[t], w = glm::cross(n, u);
            auto to2 = [&](const glm::dvec3& x) { return glm::dvec2(glm::dot(x - mS.pos[f[0]], u), glm::dot(x - mS.pos[f[0]], w)); };
            const glm::dvec2 p2 = to2(p);
            double exitS = 0.0, exitTau = 0.0;
            int exitK = -1;
            auto findExit = [&](const glm::dvec3& dir) {
                const glm::dvec2 v2(glm::dot(dir, u), glm::dot(dir, w));
                exitS = std::numeric_limits<double>::max();
                exitK = -1;
                for (int k = 0; k < 3; ++k)
                {
                    if (k == enteredBy)
                        continue;
                    const glm::dvec2 a2 = to2(mS.pos[f[k]]), b2 = to2(mS.pos[f[(k + 1) % 3]]), e2 = b2 - a2;
                    const double den = v2.x * e2.y - v2.y * e2.x;
                    if (std::abs(den) < 1e-14)
                        continue;
                    const glm::dvec2 ap = a2 - p2;
                    const double sv = (ap.x * e2.y - ap.y * e2.x) / den;
                    const double tau = (ap.x * v2.y - ap.y * v2.x) / den;
                    if (sv > 1e-12 && tau >= -1e-9 && tau <= 1.0 + 1e-9 && sv < exitS)
                    {
                        exitS = sv;
                        exitTau = std::clamp(tau, 1e-3, 1.0 - 1e-3);
                        exitK = k;
                    }
                }
            };
            // The first step goes the way asked, out of its corner; after that the field leads, and where it turns back
            // on itself (beside a pole) the curve keeps its heading for a step.
            glm::dvec3 v = guard == 0 ? d : along(t, d);
            findExit(v);
            if (exitK < 0 && guard > 0)
            {
                v = d;
                findExit(v);
            }
            if (exitK < 0)
            {
                ++mWhy[0];
                return false;
            }
            const Index a = f[exitK], b = f[(exitK + 1) % 3];
            const glm::dvec3 x = glm::mix(mS.pos[a], mS.pos[b], exitTau);
            length += glm::distance(p, x);
            const Index snap = exitTau < 0.5 ? a : b;
            if (snap != path.back())
            {
                if (!adjacent(path.back(), snap))
                {
                    ++mWhy[1];
                    return false;
                }
                path.push_back(snap);
                if (blocked(snap))
                    return lay(path);
                // Into another pole's triangle: on to the pole's own point, where its curves leave from.
                if (const auto it = mPoleAt.find(snap); it != mPoleAt.end() && it->second != v0)
                {
                    if (it->second != snap)
                        path.push_back(it->second);
                    return lay(path);
                }
                // Close to an earlier curve or a crease: end on it rather than run alongside.
                if (length > reach * mSize[v0])
                    if (std::vector<Index> to = nearbyStop(snap, reach * mSize[snap], path); !to.empty())
                    {
                        path.insert(path.end(), to.begin(), to.end());
                        return lay(path);
                    }
            }
            if (length > mMaxLength)
            {
                if (logging() && mWhy[2] == 0)
                {
                    std::fprintf(stderr, "patches: long curve from %.2f %.2f %.2f, %zu points, ", mS.pos[v0].x, mS.pos[v0].y, mS.pos[v0].z, path.size());
                    for (size_t i = 0; i < std::min<size_t>(path.size(), 40); i += 4)
                        std::fprintf(stderr, "(%.1f %.1f %.1f f%d) ", mS.pos[path[i]].x, mS.pos[path[i]].y, mS.pos[path[i]].z, int(mS.feature[path[i]]));
                    std::fprintf(stderr, "\n");
                }
                ++mWhy[2];
                return false;
            }
            const Index e = mEdgeOf.at(edgeKey(a, b));
            if (mS.edgeTriCount[e] != 2)
                return lay(path);
            const Index next = mS.edgeTris[e][0] == t ? mS.edgeTris[e][1] : mS.edgeTris[e][0];
            const glm::dvec3 n2 = mS.triNormal[next];
            const glm::dvec3 d2 = v - n2 * glm::dot(n2, v);
            d = glm::length(d2) > 0.0 ? glm::normalize(d2) : v;
            enteredBy = -1;
            for (int k = 0; k < 3; ++k)
                if ((mS.tris[next][k] == a && mS.tris[next][(k + 1) % 3] == b) || (mS.tris[next][k] == b && mS.tris[next][(k + 1) % 3] == a))
                    enteredBy = k;
            p = x;
            t = next;
        }
        return false;
    }

    /** Curves traced from here on belong to a new group, which drop() takes back whole. */
    int beginGroup()
    {
        mGroups.emplace_back();
        return int(mGroups.size()) - 1;
    }
    void drop(int group)
    {
        if (group < 0 || group >= int(mGroups.size()) || mGroups[group].dropped)
            return;
        mGroups[group].dropped = true;
        for (Index e : mGroups[group].edges)
        {
            mPathEdge[e] = 0;
            mGroupOfEdge.erase(e);
        }
        for (Index v : mGroups[group].points)
        {
            if (mOnPath[v] == kCurve)
                mOnPath[v] = 0;
            mGroupOfPoint.erase(v);
        }
        const std::vector<int> leaning = mGroups[group].leaning;
        mGroups[group].edges.clear();
        mGroups[group].points.clear();
        // Curves that ended on this one would hang in the open.
        for (int g : leaning)
            drop(g);
    }

    /** The pole in triangle t, whose curves leave from its corner v: curves reaching any of its corners end at v. */
    void addPole(Index t, Index v)
    {
        for (Index c : mS.tris[t])
            mPoleAt.emplace(c, v);
    }

    /** The group of the curve along the edge between a and b, or -1. */
    int groupOf(Index a, Index b) const
    {
        const auto it = mEdgeOf.find(edgeKey(a, b));
        if (it == mEdgeOf.end())
            return -1;
        const auto g = mGroupOfEdge.find(it->second);
        return g == mGroupOfEdge.end() ? -1 : g->second;
    }
    size_t groupSize(int g) const { return mGroups[g].edges.size(); }

    /** Per working edge, whether a curve runs along it. */
    const std::vector<uint8_t>& pathEdges() const { return mPathEdge; }

private:
    static constexpr uint8_t kCurve = 1, kCrease = 2;

    bool adjacent(Index a, Index b) const
    {
        for (Index k = mS.adjStart[a]; k < mS.adjStart[a + 1]; ++k)
            if (mS.adj[k] == b)
                return true;
        return false;
    }

    /**
     * The way along the edges from u to the nearest crease or curve point within reach (straight-line distance), not on
     * this curve; empty when there is none.
     */
    std::vector<Index> nearbyStop(Index u, double reach, const std::vector<Index>& path) const
    {
        std::unordered_map<Index, Index> parent{{u, kInvalid}};
        std::vector<Index> frontier{u};
        Index found = kInvalid;
        double bestD = reach;
        for (int ring = 0; ring < 8 && !frontier.empty(); ++ring)
        {
            std::vector<Index> next;
            for (Index x : frontier)
                for (Index k = mS.adjStart[x]; k < mS.adjStart[x + 1]; ++k)
                {
                    const Index w = mS.adj[k];
                    if (parent.contains(w) || glm::distance(mS.pos[u], mS.pos[w]) > reach)
                        continue;
                    parent[w] = x;
                    if (mOnPath[w] && std::find(path.begin(), path.end(), w) == path.end())
                    {
                        if (const double dd = glm::distance(mS.pos[u], mS.pos[w]); dd < bestD)
                        {
                            bestD = dd;
                            found = w;
                        }
                        continue;
                    }
                    if (!mOnPath[w])
                        next.push_back(w);
                }
            frontier = std::move(next);
        }
        std::vector<Index> way;
        for (Index x = found; x != kInvalid && x != u; x = parent[x])
            way.push_back(x);
        std::reverse(way.begin(), way.end());
        return way;
    }

    bool lay(const std::vector<Index>& path)
    {
        if (path.size() < 2)
            return false;
        auto& g = mGroups.back();
        // A run wholly along existing curves and creases cuts nothing.
        bool fresh = false;
        for (size_t i = 0; i + 1 < path.size() && !fresh; ++i)
        {
            const Index e = mEdgeOf.at(edgeKey(path[i], path[i + 1]));
            fresh = !mPathEdge[e] && !mS.edgeFeature[e];
        }
        if (!fresh)
            return false;
        for (size_t i = 0; i + 1 < path.size(); ++i)
        {
            const Index e = mEdgeOf.at(edgeKey(path[i], path[i + 1]));
            if (!mPathEdge[e] && !mS.edgeFeature[e])
            {
                mPathEdge[e] = 1;
                g.edges.push_back(e);
                mGroupOfEdge[e] = int(mGroups.size()) - 1;
            }
        }
        const int self = int(mGroups.size()) - 1;
        for (Index v : {path.front(), path.back()})
            if (const auto it = mGroupOfPoint.find(v); it != mGroupOfPoint.end() && it->second != self)
                mGroups[it->second].leaning.push_back(self);
        for (Index v : path)
            if (mOnPath[v] == 0)
            {
                mOnPath[v] = kCurve;
                g.points.push_back(v);
                mGroupOfPoint[v] = self;
            }
        return true;
    }

public:
    int mWhy[3] = {0, 0, 0};

private:
    struct Group
    {
        std::vector<Index> edges, points;
        /** Groups with a curve ending on one of this group's points. */
        std::vector<int> leaning;
        bool dropped = false;
    };
    const Surface& mS;
    const std::vector<glm::dvec3>& mQ;
    const std::vector<double>& mSize;
    double mMaxLength;
    std::vector<uint8_t> mOnPath, mPathEdge;
    std::vector<glm::dvec3> mDir;
    std::vector<Group> mGroups;
    std::unordered_map<uint64_t, Index> mEdgeOf;
    std::unordered_map<Index, Index> mPoleAt;
    std::unordered_map<Index, int> mGroupOfEdge, mGroupOfPoint;
};

/**
 * Directions out of a pole in triangle t along which the field points straight out from it: a three-edge pole has
 * three, a five-edge pole five. Sampled round the triangle's centre.
 */
std::vector<glm::dvec3> separatrices(const Surface& s, const Tracer& tr, Index t, int count)
{
    constexpr int kSamples = 144;
    const auto& f = s.tris[t];
    const glm::dvec3 n = s.triNormal[t], u = tr.dir(t), w = glm::cross(n, u);
    std::vector<double> miss(kSamples);
    for (int i = 0; i < kSamples; ++i)
    {
        const double phi = 2.0 * kPi * i / kSamples;
        // A point a third of the way from the centre towards the rim, by its barycentric weights.
        const glm::dvec3 c = (s.pos[f[0]] + s.pos[f[1]] + s.pos[f[2]]) / 3.0;
        double r = std::numeric_limits<double>::max();
        for (int k = 0; k < 3; ++k)
            r = std::min(r, glm::distance(c, 0.5 * (s.pos[f[k]] + s.pos[f[(k + 1) % 3]])));
        const glm::dvec3 x = c + 0.5 * r * (std::cos(phi) * u + std::sin(phi) * w);
        const glm::dvec3 e0 = s.pos[f[1]] - s.pos[f[0]], e1 = s.pos[f[2]] - s.pos[f[0]], ex = x - s.pos[f[0]];
        const double d00 = glm::dot(e0, e0), d01 = glm::dot(e0, e1), d11 = glm::dot(e1, e1), d20 = glm::dot(ex, e0), d21 = glm::dot(ex, e1);
        const double den = d00 * d11 - d01 * d01;
        const double b1 = (d11 * d20 - d01 * d21) / den, b2 = (d00 * d21 - d01 * d20) / den;
        const double a = tr.fieldAngle(t, glm::dvec3(1.0 - b1 - b2, b1, b2));
        miss[i] = std::abs(std::remainder(4.0 * (a - phi), 2.0 * kPi));
    }
    std::vector<std::pair<double, int>> minima;
    for (int i = 0; i < kSamples; ++i)
        if (miss[i] <= miss[(i + kSamples - 1) % kSamples] && miss[i] < miss[(i + 1) % kSamples])
            minima.push_back({miss[i], i});
    std::sort(minima.begin(), minima.end());
    std::vector<glm::dvec3> out;
    for (const auto& [m, i] : minima)
    {
        if (int(out.size()) == count)
            break;
        const double phi = 2.0 * kPi * i / kSamples;
        out.push_back(std::cos(phi) * u + std::sin(phi) * w);
    }
    return out;
}

/** Per vertex, its triangles in fan order (counter-clockwise about the normal) and whether the fan closes. */
struct Fan
{
    std::vector<Index> tris;
    std::vector<Index> firstSide; // per fan triangle, the vertex after v going round
    bool closed = false;
};

Fan fanOf(const Surface& s, const std::vector<std::vector<Index>>& around, Index v)
{
    Fan fan;
    std::unordered_map<Index, Index> byFirst;
    auto sides = [&](Index t, Index& a, Index& b) {
        const auto& tri = s.tris[t];
        const int k = tri[0] == v ? 0 : tri[1] == v ? 1 : 2;
        a = tri[(k + 1) % 3];
        b = tri[(k + 2) % 3];
    };
    for (Index t : around[v])
    {
        Index a, b;
        sides(t, a, b);
        byFirst[a] = t;
    }
    // Start after a border if there is one, else anywhere.
    Index start = around[v].empty() ? kInvalid : around[v].front();
    for (Index t : around[v])
    {
        Index a, b;
        sides(t, a, b);
        bool hasBefore = false;
        for (Index o : around[v])
        {
            Index c, d;
            sides(o, c, d);
            hasBefore |= d == a;
        }
        if (!hasBefore)
            start = t;
    }
    Index t = start;
    for (size_t guard = 0; t != kInvalid && guard <= around[v].size(); ++guard)
    {
        Index a, b;
        sides(t, a, b);
        fan.tris.push_back(t);
        fan.firstSide.push_back(a);
        auto it = byFirst.find(b);
        if (it == byFirst.end())
            break;
        if (it->second == start)
        {
            fan.closed = true;
            break;
        }
        t = it->second;
    }
    return fan;
}

double cornerAngle(const glm::dvec3& at, const glm::dvec3& a, const glm::dvec3& b)
{
    return std::acos(std::clamp(glm::dot(glm::normalize(a - at), glm::normalize(b - at)), -1.0, 1.0));
}

/** The triangle round v that direction d leaves v through, or kInvalid. */
Index fanTriangleToward(const Surface& s, const std::vector<std::vector<Index>>& around, Index v, const glm::dvec3& d)
{
    Index best = kInvalid;
    double bestScore = -1e300;
    for (Index t : around[v])
    {
        const auto& tri = s.tris[t];
        const int k = tri[0] == v ? 0 : tri[1] == v ? 1 : 2;
        const glm::dvec3 n = s.triNormal[t];
        const glm::dvec3 a = s.pos[tri[(k + 1) % 3]] - s.pos[v], b = s.pos[tri[(k + 2) % 3]] - s.pos[v];
        glm::dvec3 dp = d - n * glm::dot(n, d);
        if (glm::length(dp) <= 0.0)
            continue;
        dp = glm::normalize(dp);
        // Inside the corner: on the inner side of both its edges. The least outside wins when rounding leaves none.
        const double sa = glm::dot(glm::cross(a, dp), n), sb = glm::dot(glm::cross(dp, b), n);
        const double score = std::min(sa / glm::length(a), sb / glm::length(b));
        if (score > bestScore)
        {
            bestScore = score;
            best = t;
        }
    }
    return best;
}

/**
 * Curves from crease corners whose sectors turn the long way (a concave corner, a crease that ends in the open): each
 * sector of k quarter turns gets ceil(k / 2) - 1 curves, at every half turn from its first crease.
 */
void traceFromCorners(const Surface& s, Tracer& tr, const std::vector<std::vector<Index>>& around, int& traced)
{
    for (Index v = 0; v < s.vertexCount(); ++v)
    {
        int creases = 0;
        for (Index k = s.adjStart[v]; k < s.adjStart[v + 1]; ++k)
            creases += s.edgeFeature[s.adjEdge[k]] != 0;
        if (creases == 0 || s.onBoundary[v])
            continue;
        const Fan fan = fanOf(s, around, v);
        if (!fan.closed)
            continue;
        auto isCrease = [&](Index a) {
            for (Index k = s.adjStart[v]; k < s.adjStart[v + 1]; ++k)
                if (s.adj[k] == a)
                    return s.edgeFeature[s.adjEdge[k]] != 0;
            return false;
        };
        // Rotate the fan to start at a crease.
        size_t first = 0;
        while (first < fan.tris.size() && !isCrease(fan.firstSide[first]))
            ++first;
        if (first == fan.tris.size())
            continue;
        const size_t n = fan.tris.size();
        size_t i = 0;
        while (i < n)
        {
            // One sector: from the crease at fan position first + i round to the next crease.
            std::vector<size_t> sector;
            double angle = 0.0;
            size_t j = i;
            do
            {
                const size_t at = (first + j) % n;
                sector.push_back(at);
                const Index t = fan.tris[at];
                const auto& tri = s.tris[t];
                const int k = tri[0] == v ? 0 : tri[1] == v ? 1 : 2;
                angle += cornerAngle(s.pos[v], s.pos[tri[(k + 1) % 3]], s.pos[tri[(k + 2) % 3]]);
                ++j;
            } while (j < n && !isCrease(fan.firstSide[(first + j) % n]));
            const int quarters = int(std::lround(angle / (0.5 * kPi)));
            for (int c = 1; c < (quarters + 1) / 2; ++c)
            {
                // At c half turns, spread over the sector by angle so the curve starts in the right triangle.
                const double want = std::min(angle, c * kPi * angle / (0.5 * kPi * quarters));
                double before = 0.0;
                for (size_t at : sector)
                {
                    const Index t = fan.tris[at];
                    const auto& tri = s.tris[t];
                    const int k = tri[0] == v ? 0 : tri[1] == v ? 1 : 2;
                    const glm::dvec3 a = s.pos[tri[(k + 1) % 3]], b = s.pos[tri[(k + 2) % 3]];
                    const double own = cornerAngle(s.pos[v], a, b);
                    if (before + own >= want)
                    {
                        const glm::dvec3 first2 = glm::normalize(a - s.pos[v]);
                        const glm::dvec3 nrm = s.triNormal[t];
                        const double turn = want - before;
                        const glm::dvec3 d = std::cos(turn) * first2 + std::sin(turn) * glm::cross(nrm, first2);
                        tr.beginGroup();
                        tr.trace(v, t, d);
                        ++traced;
                        break;
                    }
                    before += own;
                }
            }
            i = j;
        }
    }
}

/**
 * Mends the layout until every patch can be filled, or a few rounds pass: a curve left hanging is carried on, a patch
 * that isn't a disc (a tube's wall between its rims, a face round a hole) is cut from its border point farthest from its
 * curves and corners, and a disc with a corner turning inwards or more than six corners is cut from that corner or from
 * a junction on its side. Cuts run inward along the field. Returns how many were made.
 */
int repairLayout(const Surface& s, Tracer& tr, const std::vector<std::vector<Index>>& around)
{
    int made = 0;
    for (int round = 0; round < 8; ++round)
    {
        const std::vector<uint8_t>& path = tr.pathEdges();
        auto wall = [&](size_t e) { return s.edgeFeature[e] || path[e] || s.edgeTriCount[e] != 2; };
        std::vector<int> region(s.tris.size(), -1);
        int regions = 0;
        std::vector<std::array<Index, 3>> triEdges(s.tris.size());
        {
            std::unordered_map<uint64_t, Index> edgeOf;
            for (size_t e = 0; e < s.edges.size(); ++e)
                edgeOf.emplace(edgeKey(s.edges[e][0], s.edges[e][1]), Index(e));
            for (size_t t = 0; t < s.tris.size(); ++t)
                for (int k = 0; k < 3; ++k)
                    triEdges[t][k] = edgeOf.at(edgeKey(s.tris[t][k], s.tris[t][(k + 1) % 3]));
        }
        for (size_t t0 = 0; t0 < s.tris.size(); ++t0)
        {
            if (region[t0] >= 0)
                continue;
            std::vector<Index> stack{Index(t0)};
            region[t0] = regions;
            while (!stack.empty())
            {
                const Index t = stack.back();
                stack.pop_back();
                for (Index e : triEdges[t])
                    if (!wall(e))
                    {
                        const Index o = s.edgeTris[e][0] == t ? s.edgeTris[e][1] : s.edgeTris[e][0];
                        if (region[o] < 0)
                        {
                            region[o] = regions;
                            stack.push_back(o);
                        }
                    }
            }
            ++regions;
        }
        // Euler characteristic and slits per region: a disc has 1 and none.
        std::vector<long> chi(regions, 0);
        std::vector<int> slits(regions, 0);
        std::vector<std::unordered_set<Index>> verts(regions);
        std::vector<std::unordered_set<Index>> edges(regions);
        for (size_t t = 0; t < s.tris.size(); ++t)
        {
            const int r = region[t];
            ++chi[r];
            for (Index v : s.tris[t])
                verts[r].insert(v);
            for (Index e : triEdges[t])
                edges[r].insert(e);
        }
        for (size_t e = 0; e < s.edges.size(); ++e)
            if (wall(e) && s.edgeTriCount[e] == 2 && region[s.edgeTris[e][0]] == region[s.edgeTris[e][1]])
                ++slits[region[s.edgeTris[e][0]]];
        int cutThisRound = 0;
        // Inward from a point of region r round v: the mean direction to its triangles there.
        auto cutFrom = [&](int r, Index v) {
            glm::dvec3 inward(0.0);
            for (Index t : around[v])
                if (region[t] == r)
                    inward += glm::normalize((s.pos[s.tris[t][0]] + s.pos[s.tris[t][1]] + s.pos[s.tris[t][2]]) / 3.0 - s.pos[v]);
            if (glm::length(inward) <= 0.0)
                return false;
            inward = glm::normalize(inward);
            const Index t = fanTriangleToward(s, around, v, inward);
            if (t == kInvalid || region[t] != r)
                return false;
            tr.beginGroup();
            if (!tr.trace(v, t, inward))
                return false;
            ++made;
            ++cutThisRound;
            return true;
        };
        // Walls per point, for curve ends left hanging and for nodes.
        std::vector<int> wallDegree(s.vertexCount(), 0), pathDegree(s.vertexCount(), 0);
        std::vector<Index> pathNeighbour(s.vertexCount(), kInvalid);
        for (size_t e = 0; e < s.edges.size(); ++e)
            if (wall(e))
                for (int k = 0; k < 2; ++k)
                {
                    ++wallDegree[s.edges[e][k]];
                    if (path[e] && !s.edgeFeature[e])
                    {
                        ++pathDegree[s.edges[e][k]];
                        pathNeighbour[s.edges[e][k]] = s.edges[e][1 - k];
                    }
                }
        for (Index v = 0; v < s.vertexCount(); ++v)
            if (wallDegree[v] == 1 && pathDegree[v] == 1 && s.feature[v] == FeatureKind::None)
            {
                // A curve that ended at a pole whose own curves were dropped: carried on the way it was going.
                const glm::dvec3 dir = glm::normalize(s.pos[v] - s.pos[pathNeighbour[v]]);
                const Index t = fanTriangleToward(s, around, v, dir);
                if (t == kInvalid)
                    continue;
                tr.beginGroup();
                if (tr.trace(v, t, dir))
                {
                    ++made;
                    ++cutThisRound;
                }
            }
        if (cutThisRound > 0)
            continue;
        for (int r = 0; r < regions; ++r)
        {
            chi[r] += long(verts[r].size()) - long(edges[r].size());
            if (chi[r] == 1 && slits[r] == 0)
            {
                // A disc: it still needs no corner turning inwards and at most six corners.
                std::vector<std::pair<double, Index>> nodes;
                for (Index v : verts[r])
                {
                    bool isNode = wallDegree[v] >= 3 || s.feature[v] == FeatureKind::Corner;
                    if (!isNode)
                        continue;
                    double angle = 0.0;
                    for (Index t : around[v])
                        if (region[t] == r)
                        {
                            const auto& tri = s.tris[t];
                            const int k = tri[0] == v ? 0 : tri[1] == v ? 1 : 2;
                            angle += cornerAngle(s.pos[v], s.pos[tri[(k + 1) % 3]], s.pos[tri[(k + 2) % 3]]);
                        }
                    nodes.push_back({angle, v});
                }
                std::sort(nodes.begin(), nodes.end());
                if (!nodes.empty() && nodes.back().first > 1.25 * kPi)
                {
                    cutFrom(r, nodes.back().second);
                    continue;
                }
                const long corners = std::count_if(nodes.begin(), nodes.end(), [](const auto& n) { return n.first < 0.75 * kPi; });
                if (corners > 6)
                    for (const auto& [angle, v] : nodes)
                        if (angle >= 0.75 * kPi && angle <= 1.25 * kPi && cutFrom(r, v))
                            break;
                continue;
            }
            // The border point farthest from the region's curves and corners, measured inside the region.
            std::vector<double> dist(s.vertexCount(), std::numeric_limits<double>::max());
            std::vector<std::pair<double, Index>> heap;
            for (Index v : verts[r])
            {
                bool seed = s.feature[v] == FeatureKind::Corner;
                for (Index k = s.adjStart[v]; k < s.adjStart[v + 1] && !seed; ++k)
                    seed = path[s.adjEdge[k]] != 0;
                if (seed)
                {
                    dist[v] = 0.0;
                    heap.push_back({0.0, v});
                }
            }
            if (heap.empty())
                for (Index v : verts[r])
                    if (s.feature[v] != FeatureKind::None)
                    {
                        dist[v] = 0.0;
                        heap.push_back({0.0, v});
                        break;
                    }
            std::make_heap(heap.begin(), heap.end(), std::greater<>());
            while (!heap.empty())
            {
                std::pop_heap(heap.begin(), heap.end(), std::greater<>());
                const auto [d, v] = heap.back();
                heap.pop_back();
                if (d > dist[v])
                    continue;
                for (Index k = s.adjStart[v]; k < s.adjStart[v + 1]; ++k)
                {
                    const Index u = s.adj[k];
                    if (!verts[r].contains(u))
                        continue;
                    if (const double nd = d + glm::distance(s.pos[u], s.pos[v]); nd < dist[u])
                    {
                        dist[u] = nd;
                        heap.push_back({nd, u});
                        std::push_heap(heap.begin(), heap.end(), std::greater<>());
                    }
                }
            }
            Index start = kInvalid;
            double far = -1.0;
            for (Index v : verts[r])
                if (s.feature[v] == FeatureKind::Line && dist[v] < std::numeric_limits<double>::max() && dist[v] > far)
                {
                    far = dist[v];
                    start = v;
                }
            if (start == kInvalid)
                continue;
            // Inward: the bisector of the region's sector round the start, in the triangle it falls in.
            std::vector<Index> fan;
            for (Index t : around[start])
                if (region[t] == r)
                    fan.push_back(t);
            if (fan.empty())
                continue;
            glm::dvec3 inward(0.0);
            for (Index t : fan)
            {
                const glm::dvec3 c = (s.pos[s.tris[t][0]] + s.pos[s.tris[t][1]] + s.pos[s.tris[t][2]]) / 3.0;
                inward += glm::normalize(c - s.pos[start]);
            }
            if (glm::length(inward) <= 0.0)
                continue;
            inward = glm::normalize(inward);
            const Index t = fanTriangleToward(s, around, start, inward);
            if (t == kInvalid || region[t] != r)
                continue;
            tr.beginGroup();
            if (tr.trace(start, t, inward))
            {
                ++made;
                ++cutThisRound;
            }
        }
        if (cutThisRound == 0)
            break;
    }
    return made;
}

/** A crease or traced run between two nodes, as points of the cut mesh in order. */
struct Arc
{
    std::vector<Index> points;
    double length = 0.0;
    int count = 1;
};

/** A patch: its boundary as arcs in order (reversed ones marked), and which arc ends are its corners. */
struct PatchLoop
{
    std::vector<std::pair<int, bool>> arcs;
    std::vector<uint8_t> cornerAfter; // per arc: the node after it is a corner
};
} // namespace

PatchRemeshResult patchRemesh(const PatchRemeshInput& in)
{
    LILA_ZONE();

    PatchRemeshResult out;
    const Surface& s = *in.iso;
    const Index nv = s.vertexCount();
    // The working triangles as a mesh to cut, creases marked hard so their pieces stay hard through the cut.
    geo::Mesh m;
    {
        std::vector<Index> sizes(s.tris.size(), 3), corners;
        for (const auto& t : s.tris)
            corners.insert(corners.end(), t.begin(), t.end());
        m = geo::Mesh::fromPolygons(s.pos, sizes, corners);
        if (m.pointCapacity() != nv || m.faceCapacity() != Index(s.tris.size()))
        {
            out.error = "the working triangles don't make a clean mesh";
            return out;
        }
        std::span<bool> hard = m.edgeAttrs().getOrAdd<bool>(geo::attr::kHard);
        for (size_t e = 0; e < s.edges.size(); ++e)
            if (s.edgeFeature[e])
                if (const Index me = m.findEdge(s.edges[e][0], s.edges[e][1]); me != kInvalid)
                    hard[me] = true;
    }

    FieldOptions fo;
    fo.scale = in.h0;
    fo.jointStiffness = 0.0;
    const std::vector<glm::dvec3> q = solveCrossField(s, fo);
    const geo::Bounds box = in.src->bounds();
    Tracer tr(s, q, *in.size, 4.0 * glm::length(box.max - box.min));
    std::vector<std::vector<Index>> around(nv);
    for (Index t = 0; t < Index(s.tris.size()); ++t)
        for (Index v : s.tris[t])
            around[v].push_back(t);

    int traced = 0, unfinished = 0;
    // A three-edge and five-edge pole closer than a quad and a half turn the flow no further between them: no curves.
    const std::vector<FieldSingularity> poles = cancelClosePoles(s, fieldSingularities(s, q), *in.size, 1.5);
    auto onCrease = [&](Index t) {
        for (Index c : s.tris[t])
            if (s.feature[c] != FeatureKind::None)
                return true;
        return false;
    };
    for (const FieldSingularity& p : poles)
        if (!onCrease(p.tri))
            tr.addPole(p.tri, s.tris[p.tri][0]);
    for (const FieldSingularity& p : poles)
    {
        const int valence = 4 - p.index;
        const auto& f = s.tris[p.tri];
        // A pole on a crease is the crease's own corner turning; the creases already bound it.
        if (valence < 1 || valence > 8 || s.feature[f[0]] != FeatureKind::None || s.feature[f[1]] != FeatureKind::None ||
            s.feature[f[2]] != FeatureKind::None)
            continue;
        // The curves leave from one of the pole's corners. All of a pole's curves or none: one that runs out would leave
        // the others hanging.
        const Index v0 = f[0];
        const int group = tr.beginGroup();
        bool all = true;
        for (const glm::dvec3& d : separatrices(s, tr, p.tri, valence))
        {
            const Index t = fanTriangleToward(s, around, v0, d);
            if (t == kInvalid)
            {
                all = false;
                break;
            }
            const glm::dvec3 n = s.triNormal[t];
            glm::dvec3 dd = d - n * glm::dot(n, d);
            dd = glm::length(dd) > 0.0 ? glm::normalize(dd) : d;
            all = all && tr.trace(v0, t, dd);
            ++traced;
        }
        if (!all)
        {
            tr.drop(group);
            ++unfinished;
        }
    }
    traceFromCorners(s, tr, around, traced);
    const int cuts = repairLayout(s, tr, around);
    if (logging())
        std::fprintf(stderr, "patches: %zu poles, %d curves traced, %d poles' curves ran out (no exit %d, jump %d, length %d), %d repair cuts\n",
                     poles.size(), traced, unfinished, tr.mWhy[0], tr.mWhy[1], tr.mWhy[2], cuts);

    std::vector<uint8_t> meshCrease(m.edgeCapacity(), 0);
    for (size_t e = 0; e < s.edges.size(); ++e)
        if (s.edgeFeature[e])
            if (const Index me = m.findEdge(s.edges[e][0], s.edges[e][1]); me != kInvalid)
                meshCrease[me] = 1;
    auto isCrease = [&](Index e) { return e < meshCrease.size() && meshCrease[e]; };
    // The layout from the creases and curves; patches that can't be filled lose a curve and it is built again.
    constexpr int kAttempts = 12;
    std::vector<int> region;
    int regions = 0;
    std::vector<Arc> arcs;
    std::vector<PatchLoop> loops;
    std::span<const bool> hard;
    auto isHard = [&](Index e) { return e < hard.size() && (hard[e] || m.isBoundaryEdge(e)); };
    for (int attempt = 0; attempt < kAttempts; ++attempt)
    {
        {
            std::span<bool> hardOut = m.edgeAttrs().getOrAdd<bool>(geo::attr::kHard);
            for (Index e = 0; e < m.edgeCapacity(); ++e)
                hardOut[e] = isCrease(e);
            for (size_t e = 0; e < s.edges.size(); ++e)
                if (tr.pathEdges()[e])
                    if (const Index me = m.findEdge(s.edges[e][0], s.edges[e][1]); me != kInvalid)
                        hardOut[me] = true;
        }
        hard = m.edgeAttrs().get<bool>(geo::attr::kHard);

        if (const char* path = std::getenv("LILA_PATCH_DUMP"))
            if (FILE* f = std::fopen(path, "w"))
            {
                for (Index p = 0; p < m.pointCapacity(); ++p)
                    std::fprintf(f, "v %.9g %.9g %.9g\n", m.position(p).x, m.position(p).y, m.position(p).z);
                for (Index e = 0; e < m.edgeCapacity(); ++e)
                    if (m.edgeValid(e) && isHard(e))
                        std::fprintf(f, "l %u %u\n", unsigned(m.edgePoint(e, 0) + 1), unsigned(m.edgePoint(e, 1) + 1));
                std::fclose(f);
            }
        // Patches: faces joined across soft edges.
        region.assign(m.faceCapacity(), -1);
        regions = 0;
        for (Index f0 = 0; f0 < m.faceCapacity(); ++f0)
        {
            if (!m.faceValid(f0) || region[f0] >= 0)
                continue;
            std::vector<Index> stack{f0};
            region[f0] = regions;
            while (!stack.empty())
            {
                const Index f = stack.back();
                stack.pop_back();
                for (Index c : m.faceCorners(f))
                {
                    const Index e = m.cornerEdge(c);
                    if (isHard(e))
                        continue;
                    const Index g = m.oppositeFace(e, f);
                    if (g != kInvalid && region[g] < 0)
                    {
                        region[g] = regions;
                        stack.push_back(g);
                    }
                }
            }
            ++regions;
        }

        // Nodes: where hard edges branch or end, and where a hard run bends sharply.
        std::vector<int> hardDegree(m.pointCapacity(), 0);
        for (Index e = 0; e < m.edgeCapacity(); ++e)
            if (m.edgeValid(e) && isHard(e))
            {
                ++hardDegree[m.edgePoint(e, 0)];
                ++hardDegree[m.edgePoint(e, 1)];
            }
        std::vector<uint8_t> node(m.pointCapacity(), 0);
        for (Index p = 0; p < m.pointCapacity(); ++p)
        {
            if (!m.pointValid(p) || hardDegree[p] == 0)
                continue;
            if (hardDegree[p] != 2 || (p < nv && s.feature[p] == FeatureKind::Corner))
            {
                node[p] = 1;
                continue;
            }
            // A crease bending sharply is a corner; a curve's bends are only the zigzag of following mesh edges.
            std::vector<Index> ends;
            bool creaseOnly = true;
            m.forEachPointEdge(p, [&](Index e) {
                if (isHard(e))
                {
                    ends.push_back(m.edgeOtherPoint(e, p));
                    creaseOnly = creaseOnly && isCrease(e);
                }
            });
            if (creaseOnly && ends.size() == 2 && cornerAngle(m.position(p), m.position(ends[0]), m.position(ends[1])) < 0.75 * kPi)
                node[p] = 1;
        }

        // Arcs: hard runs from node to node; a closed run with no node gets one.
        arcs.clear();
        std::unordered_map<Index, std::pair<int, bool>> arcOfEdge; // first edge from a point -> arc and whether walked backwards
        std::vector<uint8_t> walked(m.edgeCapacity(), 0);
        auto walkArc = [&](Index from, Index e0) {
            Arc a;
            a.points.push_back(from);
            Index p = from, e = e0;
            while (true)
            {
                walked[e] = 1;
                const Index next = m.edgeOtherPoint(e, p);
                a.length += glm::distance(m.position(p), m.position(next));
                a.points.push_back(next);
                p = next;
                if (node[p])
                    break;
                Index ne = kInvalid;
                m.forEachPointEdge(p, [&](Index x) {
                    if (ne == kInvalid && isHard(x) && !walked[x])
                        ne = x;
                });
                if (ne == kInvalid)
                    break;
                e = ne;
            }
            arcs.push_back(std::move(a));
        };
        for (Index p = 0; p < m.pointCapacity(); ++p)
            if (m.pointValid(p) && node[p])
                m.forEachPointEdge(p, [&](Index e) {
                    if (isHard(e) && !walked[e])
                        walkArc(p, e);
                });
        for (Index e = 0; e < m.edgeCapacity(); ++e)
            if (m.edgeValid(e) && isHard(e) && !walked[e])
            {
                node[m.edgePoint(e, 0)] = 1;
                walkArc(m.edgePoint(e, 0), e);
            }
        // Each directed hard edge's arc, for walking patch borders.
        std::unordered_map<uint64_t, std::pair<int, bool>> arcByStep; // (from, to) of an arc's first step -> arc, reversed
        for (size_t i = 0; i < arcs.size(); ++i)
        {
            const auto& pts = arcs[i].points;
            arcByStep[(uint64_t(pts[0]) << 32) | pts[1]] = {int(i), false};
            arcByStep[(uint64_t(pts.back()) << 32) | pts[pts.size() - 2]] = {int(i), true};
        }

        // Each patch's border, walked with the patch on its left, as arcs; patches must be discs.
        loops.assign(regions, {});
        std::vector<std::unordered_map<Index, Index>> nextOf(regions);
        std::vector<int> faceCount(regions, 0), badLoops(regions, 0);
        for (Index f = 0; f < m.faceCapacity(); ++f)
        {
            if (!m.faceValid(f))
                continue;
            const int r = region[f];
            ++faceCount[r];
            const std::vector<Index> corners = m.faceCorners(f);
            for (Index c : corners)
            {
                const Index e = m.cornerEdge(c);
                if (!isHard(e))
                    continue;
                const Index other = m.oppositeFace(e, f);
                if (other != kInvalid && region[other] == r)
                {
                    ++badLoops[r]; // a slit: the same patch on both sides
                    if (logging() && badLoops[r] < 4)
                    {
                        const glm::dvec3 mid = 0.5 * (m.position(m.edgePoint(e, 0)) + m.position(m.edgePoint(e, 1)));
                        std::fprintf(stderr, "patches: slit at %.2f %.2f %.2f, ends hard degree %d %d\n", mid.x, mid.y, mid.z,
                                     hardDegree.empty() ? -1 : 0, 0);
                    }
                    continue;
                }
                const Index a = m.cornerPoint(c), b = m.cornerNextPoint(c);
                if (!nextOf[r].emplace(a, b).second)
                    ++badLoops[r];
            }
        }
        // Corner test: the patch's own angle at a node, from its faces' corners there.
        std::vector<std::unordered_map<Index, double>> angleAt(regions);
        for (Index f = 0; f < m.faceCapacity(); ++f)
        {
            if (!m.faceValid(f))
                continue;
            const std::vector<Index> pts = m.facePoints(f);
            for (size_t k = 0; k < pts.size(); ++k)
                if (node[pts[k]])
                    angleAt[region[f]][pts[k]] += cornerAngle(m.position(pts[k]), m.position(pts[(k + pts.size() - 1) % pts.size()]),
                                                              m.position(pts[(k + 1) % pts.size()]));
        }
        int failed = 0;
        std::vector<int> badRegions;
        std::string why;
        std::map<std::string, int> reasons;
        for (int r = 0; r < regions; ++r)
        {
            auto fail = [&](const std::string& w) {
                ++failed;
                badRegions.push_back(r);
                ++reasons[w];
                if (why.empty())
                    why = w;
            };
            if (badLoops[r] || nextOf[r].empty())
            {
                fail("a patch has a curve ending inside it");
                continue;
            }
            // One loop through every border step, starting at a node.
            Index start = kInvalid;
            for (const auto& [a, b] : nextOf[r])
                if (node[a])
                {
                    start = a;
                    break;
                }
            if (start == kInvalid)
            {
                fail("a patch has no corner on its border");
                continue;
            }
            size_t steps = 0;
            Index p = start;
            bool broken = false;
            do
            {
                auto it = arcByStep.find((uint64_t(p) << 32) | nextOf[r][p]);
                if (it == arcByStep.end())
                {
                    broken = true;
                    break;
                }
                const auto [ai, rev] = it->second;
                const auto& pts = arcs[ai].points;
                for (size_t k = 0; k + 1 < pts.size(); ++k)
                {
                    const Index a = rev ? pts[pts.size() - 1 - k] : pts[k], b = rev ? pts[pts.size() - 2 - k] : pts[k + 1];
                    auto nx = nextOf[r].find(a);
                    if (nx == nextOf[r].end() || nx->second != b)
                    {
                        broken = true;
                        break;
                    }
                    ++steps;
                }
                if (broken)
                    break;
                loops[r].arcs.push_back({ai, rev});
                p = rev ? pts.front() : pts.back();
            } while (p != start && !broken && steps <= nextOf[r].size());
            if (broken || steps != nextOf[r].size())
            {
                fail("a patch isn't a disc");
                continue;
            }
            // Each node's angle inside the patch, from points half a quad along the arcs either side: the arcs zigzag
            // along mesh edges right at a junction.
            bool inward = false;
            const size_t na = loops[r].arcs.size();
            for (size_t k = 0; k < na; ++k)
            {
                const auto [ai, rev] = loops[r].arcs[k];
                const auto [bi, brev] = loops[r].arcs[(k + 1) % na];
                const Index at = rev ? arcs[ai].points.front() : arcs[ai].points.back();
                const double reach = 0.5 * (at < nv ? in.size->at(at) : in.h0);
                auto along = [&](int a, bool backwards, bool fromEnd) {
                    // Walk from the arc's end at the node out to reach.
                    std::vector<Index> pts = arcs[a].points;
                    if (backwards)
                        std::reverse(pts.begin(), pts.end());
                    if (fromEnd)
                        std::reverse(pts.begin(), pts.end());
                    double gone = 0.0;
                    for (size_t i = 1; i < pts.size(); ++i)
                    {
                        const double step = glm::distance(m.position(pts[i - 1]), m.position(pts[i]));
                        if (gone + step >= reach)
                            return glm::mix(m.position(pts[i - 1]), m.position(pts[i]), (reach - gone) / std::max(step, 1e-300));
                        gone += step;
                    }
                    return m.position(pts.back());
                };
                const glm::dvec3 before = along(ai, rev, true), after = along(bi, brev, false), here = m.position(at);
                glm::dvec3 n(0.0);
                for (Index f : m.pointFaces(at))
                    if (region[f] == r)
                        n += m.faceNormal(f);
                double interior = angleAt[r][at];
                if (glm::length(n) > 0.0 && glm::length(here - before) > 0.0 && glm::length(after - here) > 0.0)
                {
                    n = glm::normalize(n);
                    const glm::dvec3 u = glm::normalize(here - before), w = glm::normalize(after - here);
                    const double turn = std::atan2(glm::dot(glm::cross(u, w), n), glm::dot(u, w));
                    // A crease corner keeps its true angle: the surface bends there, the plane test can't see it.
                    if (!(at < nv && s.feature[at] == FeatureKind::Corner))
                        interior = kPi - turn;
                }
                angleAt[r][at] = interior;
                loops[r].cornerAfter.push_back(interior < 0.75 * kPi);
                inward = inward || interior > 1.25 * kPi;
            }
            if (inward)
                fail("a patch turns inwards at a corner");
            else
            {
                const int cornersHere = int(std::count(loops[r].cornerAfter.begin(), loops[r].cornerAfter.end(), uint8_t(1)));
                if (cornersHere < 2 || cornersHere > 6)
                {
                    fail("a patch has " + std::to_string(cornersHere) + " corners");
                    if (logging())
                    {
                        std::fprintf(stderr, "patches: corners of a %d-corner patch:", cornersHere);
                        for (size_t k = 0; k < loops[r].arcs.size(); ++k)
                        {
                            const auto [ai, rev] = loops[r].arcs[k];
                            const Index end = rev ? arcs[ai].points.front() : arcs[ai].points.back();
                            const glm::dvec3 at = m.position(end);
                            std::fprintf(stderr, " (%.1f %.1f %.1f %s%.0f deg%s)", at.x, at.y, at.z, loops[r].cornerAfter[k] ? "C " : "", glm::degrees(angleAt[r][end]),
                                         end < nv && s.feature[end] == FeatureKind::Corner ? " crease corner" : "");
                        }
                        std::fprintf(stderr, "\n");
                    }
                }
            }
        }
        if (logging())
        {
            std::fprintf(stderr, "patches: %d patches, %zu arcs, %d unusable:", regions, arcs.size(), failed);
            for (const auto& [w, n] : reasons)
                std::fprintf(stderr, " %d %s;", n, w.c_str());
            std::fprintf(stderr, "\n");
        }
        if (failed == 0)
            break;
        // Take back the shortest curve on each unusable patch's border: its neighbour and it then make one patch.
        std::unordered_set<int> dropped;
        for (int r : badRegions)
        {
            int best = -1;
            size_t bestEdges = std::numeric_limits<size_t>::max();
            for (Index f = 0; f < m.faceCapacity(); ++f)
                if (m.faceValid(f) && region[f] == r)
                    for (Index c : m.faceCorners(f))
                    {
                        const Index e = m.cornerEdge(c);
                        if (!isHard(e) || isCrease(e))
                            continue;
                        const int g = tr.groupOf(m.edgePoint(e, 0), m.edgePoint(e, 1));
                        if (g >= 0 && !dropped.contains(g) && tr.groupSize(g) < bestEdges)
                        {
                            bestEdges = tr.groupSize(g);
                            best = g;
                        }
                    }
            if (best >= 0)
            {
                tr.drop(best);
                dropped.insert(best);
            }
        }
        if (dropped.empty() || attempt + 1 == kAttempts)
        {
            out.error = std::to_string(failed) + " of " + std::to_string(regions) + " patches can't be filled: " + why;
            return out;
        }
        const int recut = repairLayout(s, tr, around);
        if (logging())
            std::fprintf(stderr, "patches: %zu curves taken back, %d repair cuts\n", dropped.size(), recut);
    }

    // Edge counts: as near each arc's length over the quad size as lets every four-sided patch's opposite sides
    // match and every other patch's total come out even.
    {
        const size_t na = arcs.size();
        size_t vars = na;
        std::vector<size_t> pairVar(regions, size_t(-1));
        for (int r = 0; r < regions; ++r)
            if (std::count(loops[r].cornerAfter.begin(), loops[r].cornerAfter.end(), uint8_t(1)) != 4)
                pairVar[r] = vars++;
        std::vector<double> target(na);
        for (size_t a = 0; a < na; ++a)
        {
            double size = 0.0;
            for (Index p : arcs[a].points)
                size += p < nv ? in.size->at(p) : in.h0;
            size /= double(arcs[a].points.size());
            target[a] = std::max(1.0, arcs[a].length / std::max(size, 1e-12));
        }
        std::vector<uint8_t> atLeastOne(na, 0);
        for (int round = 0; round < 8; ++round)
        {
            AutoRemesher::MixedIntegerLeastSquares mi(vars);
            for (size_t v = 0; v < vars; ++v)
                mi.setVariablePeriod(v, 1);
            for (size_t a = 0; a < na; ++a)
            {
                mi.addEnergy({{a, 1.0}}, target[a], 1.0 / target[a]);
                if (atLeastOne[a])
                    mi.addEnergy({{a, 1.0}}, 1.0, 1e4);
            }
            for (int r = 0; r < regions; ++r)
            {
                std::vector<std::vector<size_t>> sides(1);
                for (size_t k = 0; k < loops[r].arcs.size(); ++k)
                {
                    sides.back().push_back(size_t(loops[r].arcs[k].first));
                    if (loops[r].cornerAfter[k] && k + 1 < loops[r].arcs.size())
                        sides.emplace_back();
                }
                // The loop starts at a node that may not be a corner: the last side then runs on into the first.
                if (!loops[r].cornerAfter.back() && sides.size() > 1)
                {
                    sides.front().insert(sides.front().end(), sides.back().begin(), sides.back().end());
                    sides.pop_back();
                }
                if (pairVar[r] == size_t(-1) && sides.size() == 4)
                    for (int k = 0; k < 2; ++k)
                    {
                        std::map<size_t, double> row;
                        for (size_t a : sides[k])
                            row[a] += 1.0;
                        for (size_t a : sides[k + 2])
                            row[a] -= 1.0;
                        std::vector<std::pair<size_t, double>> coeffs(row.begin(), row.end());
                        mi.addConstraint(coeffs);
                    }
                else
                {
                    std::map<size_t, double> row;
                    for (const auto& [a, rev] : loops[r].arcs)
                        row[size_t(a)] += 1.0;
                    row[pairVar[r]] -= 2.0;
                    std::vector<std::pair<size_t, double>> coeffs(row.begin(), row.end());
                    mi.addConstraint(coeffs);
                }
            }
            mi.finalizeConstraints();
            mi.setRoundingFraction(0.2);
            bool solved = false;
            for (int it = 0; it < 400; ++it)
            {
                if (!mi.solveIteration())
                    break;
                if (mi.converged())
                {
                    solved = true;
                    break;
                }
            }
            if (!solved)
            {
                out.error = "the patches' edge counts couldn't be solved";
                return out;
            }
            bool again = false;
            for (size_t a = 0; a < na; ++a)
            {
                arcs[a].count = int(std::lround(mi.value(a)));
                if (arcs[a].count < 1)
                {
                    atLeastOne[a] = 1;
                    again = true;
                }
            }
            if (!again)
                break;
        }
        for (const Arc& a : arcs)
            if (a.count < 1)
            {
                out.error = "a patch side came out with no edges";
                return out;
            }
    }

    // Points along each arc, shared by both patches on it.
    std::vector<glm::dvec3> points;
    std::unordered_map<Index, Index> nodePoint;
    auto pointOfNode = [&](Index p) {
        auto [it, fresh] = nodePoint.try_emplace(p, Index(points.size()));
        if (fresh)
            points.push_back(m.position(p));
        return it->second;
    };
    std::vector<std::vector<Index>> arcPoints(arcs.size());
    for (size_t a = 0; a < arcs.size(); ++a)
    {
        const Arc& arc = arcs[a];
        // A curve's run zigzags along the mesh edges: smoothed on the surface first, its ends held. Creases are exact.
        std::vector<glm::dvec3> at;
        for (Index p : arc.points)
            at.push_back(m.position(p));
        bool curve = false;
        for (size_t k = 0; k + 1 < arc.points.size() && !curve; ++k)
            curve = !isCrease(m.findEdge(arc.points[k], arc.points[k + 1]));
        if (curve && at.size() > 2)
            for (int it = 0; it < 30; ++it)
            {
                std::vector<glm::dvec3> next = at;
                for (size_t k = 1; k + 1 < at.size(); ++k)
                {
                    next[k] = 0.5 * at[k] + 0.25 * (at[k - 1] + at[k + 1]);
                    geo::BvhClosest c;
                    if (in.bvh->closestPoint(next[k], c))
                        next[k] = c.point;
                }
                at = std::move(next);
            }
        std::vector<double> along{0.0};
        for (size_t k = 1; k < at.size(); ++k)
            along.push_back(along.back() + glm::distance(at[k - 1], at[k]));
        arcPoints[a].push_back(pointOfNode(arc.points.front()));
        size_t seg = 0;
        for (int i = 1; i < arc.count; ++i)
        {
            const double want = along.back() * i / arc.count;
            while (seg + 2 < along.size() && along[seg + 1] < want)
                ++seg;
            const double span = std::max(1e-300, along[seg + 1] - along[seg]);
            arcPoints[a].push_back(Index(points.size()));
            points.push_back(glm::mix(at[seg], at[seg + 1], std::clamp((want - along[seg]) / span, 0.0, 1.0)));
        }
        arcPoints[a].push_back(pointOfNode(arc.points.back()));
    }

    std::vector<std::vector<Index>> faces;
    int unfilled = 0;
    std::string fillWhy;
    for (int r = 0; r < regions; ++r)
    {
        PatchBoundary b;
        std::vector<Index> ids;
        for (size_t k = 0; k < loops[r].arcs.size(); ++k)
        {
            const auto [a, rev] = loops[r].arcs[k];
            std::vector<Index> pts = arcPoints[a];
            if (rev)
                std::reverse(pts.begin(), pts.end());
            pts.pop_back();
            ids.insert(ids.end(), pts.begin(), pts.end());
            if (loops[r].cornerAfter[k])
                b.corners.push_back(k + 1 < loops[r].arcs.size() ? int(ids.size()) : 0);
        }
        std::sort(b.corners.begin(), b.corners.end());
        for (Index id : ids)
            b.points.push_back(points[id]);
        PatchOptions po;
        PatchResult res = fillPatch(b, po, in.bvh);
        if (!res.ok())
        {
            ++unfilled;
            if (fillWhy.empty())
                fillWhy = res.error;
            continue;
        }
        std::vector<Index> map(res.positions.size());
        for (size_t i = 0; i < res.positions.size(); ++i)
        {
            if (i < ids.size())
                map[i] = ids[i];
            else
            {
                map[i] = Index(points.size());
                points.push_back(res.positions[i]);
            }
        }
        for (const auto& f : res.faces)
        {
            std::vector<Index> g;
            for (Index v : f)
                g.push_back(map[v]);
            faces.push_back(std::move(g));
        }
    }
    if (logging())
        std::fprintf(stderr, "patches: %zu faces, %d patches not filled (%s)\n", faces.size(), unfilled, fillWhy.c_str());
    if (unfilled > 0)
    {
        out.error = std::to_string(unfilled) + " of " + std::to_string(regions) + " patches couldn't be filled: " + fillWhy;
        return out;
    }
    std::vector<Index> sizes, idx;
    for (const auto& f : faces)
    {
        sizes.push_back(Index(f.size()));
        idx.insert(idx.end(), f.begin(), f.end());
    }
    out.mesh = geo::Mesh::fromPolygons(points, sizes, idx);
    out.mesh.compact();
    out.patches = regions;
    return out;
}
} // namespace lila::retopo::detail
