#include "retopo/PatchLayout.h"

#include "core/Profile.h"

#include <glm/gtc/constants.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <complex>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <queue>
#include <unordered_map>

namespace lila::retopo::detail
{
namespace
{
constexpr double kLayoutPi = glm::pi<double>();
constexpr double kInf = 1e18;

using Heap = std::priority_queue<std::pair<double, Index>, std::vector<std::pair<double, Index>>, std::greater<>>;

bool layoutLogging() { return std::getenv("LILA_STAGE_LOG") != nullptr; }

/**
 * The directions a line can leave a point by, one per quarter turn: four on plain surface, as many as its edges at a pole,
 * and the creases plus the quarter turns between them on a crease. Angles run round the point counter-clockwise from its
 * first neighbour. Every line through a point takes the slots it enters and leaves by, so lines cross at right angles or
 * end on each other but never run into one another, and a patch's corner at a point is the count of slots it spans.
 */
struct Slots
{
    std::vector<Index> ring;       // neighbours, counter-clockwise
    std::vector<double> ringAngle; // per neighbour
    double total = 0.0;            // the whole angle round the point
    std::vector<double> angle;     // per slot, ascending
    std::vector<uint8_t> crease;   // per slot
    bool pole = false;
};

/** A line's edge at a point: which neighbour it goes to and the slot it takes. */
struct Taken
{
    int ring = 0;
    int slot = 0;
    int curve = -1; // -1 for a crease
};

struct Streamline
{
    std::vector<glm::dvec3> pts, heading;
    std::vector<Index> edge;   // the working edge crossed there, kInvalid at the start
    std::vector<double> quads; // length so far in quads
    bool reachedCrease = false;
};

/** The curves laid on the working edges so far, and the slots they and the creases take. */
class Overlay
{
public:
    Overlay(const Surface& s, const std::vector<glm::dvec3>& q, const std::vector<double>& size, const std::vector<uint8_t>& cover)
        : mS(s), mQ(q), mSize(size), mCover(cover)
    {
        mAround.resize(s.vertexCount());
        for (Index t = 0; t < Index(s.tris.size()); ++t)
            for (Index v : s.tris[t])
                mAround[v].push_back(t);
        for (size_t e = 0; e < s.edges.size(); ++e)
            mEdgeOf.emplace(edgeKey(s.edges[e][0], s.edges[e][1]), Index(e));
        mTriDir.resize(s.tris.size());
        for (size_t t = 0; t < s.tris.size(); ++t)
        {
            const auto& f = s.tris[t];
            const glm::dvec3 n = s.triNormal[t];
            const glm::dvec3 d = flat(q[f[0]], n);
            glm::dvec3 sum = d;
            for (int k = 1; k < 3; ++k)
                sum += flat(matchQuarterRotation(d, q[f[k]], n), n);
            const double len = glm::length(sum);
            mTriDir[t] = len > 0.0 ? sum / len : anyTangent(n);
        }
        mSlots.resize(s.vertexCount());
        mTaken.resize(s.vertexCount());
        mCurveOfEdge.assign(s.edges.size(), -1);
        mCrease.assign(s.vertexCount(), 0);
        for (size_t e = 0; e < s.edges.size(); ++e)
            if (s.edgeFeature[e])
                mCrease[s.edges[e][0]] = mCrease[s.edges[e][1]] = 1;
        mRim.assign(s.vertexCount(), 0);
        for (size_t e = 0; e < s.edges.size(); ++e)
            if (onRim(Index(e)))
                mRim[s.edges[e][0]] = mRim[s.edges[e][1]] = 1;
        for (Index v = 0; v < s.vertexCount(); ++v)
            buildSlots(v);
    }

    /** Whether every point's triangles make one closed fan. */
    bool closed() const { return mClosed; }
    const Slots& slots(Index v) const { return mSlots[v]; }
    const std::vector<Taken>& taken(Index v) const { return mTaken[v]; }
    const std::vector<int>& curveOfEdge() const { return mCurveOfEdge; }
    bool onCrease(Index v) const { return mCrease[v] != 0; }
    bool covered(Index tri) const { return !mCover.empty() && mCover[tri]; }
    /** Whether an edge lies between the surface and a cover. */
    bool onRim(Index e) const { return !mCover.empty() && mS.edgeTriCount[e] == 2 && mCover[mS.edgeTris[e][0]] != mCover[mS.edgeTris[e][1]]; }
    /** Whether a point is inside a cover. */
    bool inCover(Index v) const { return !mCover.empty() && !mRim[v] && !mAround[v].empty() && mCover[mAround[v].front()]; }
    Index edgeBetween(Index a, Index b) const { return mEdgeOf.at(edgeKey(a, b)); }

    /** Makes v a pole with a slot along each direction. */
    void addPole(Index v, const std::vector<glm::dvec3>& dirs)
    {
        Slots& z = mSlots[v];
        std::vector<double> a;
        for (const glm::dvec3& d : dirs)
            a.push_back(angleOf(v, d));
        std::sort(a.begin(), a.end());
        z.angle = a;
        z.crease.assign(a.size(), 0);
        z.pole = true;
    }

    bool slotFree(Index v, int slot) const
    {
        for (const Taken& t : mTaken[v])
            if (t.slot == slot)
                return false;
        return true;
    }

    /** Follows the field out of v at the given angle round it, turned by bend throughout, to a crease or for maxQuads. */
    Streamline follow(Index v, double angle, double bend, double maxQuads) const
    {
        Streamline c;
        auto [d, t] = directionAt(v, angle + bend);
        c.pts.push_back(mS.pos[v]);
        c.heading.push_back(d);
        c.edge.push_back(kInvalid);
        c.quads.push_back(0.0);
        glm::dvec3 p = mS.pos[v];
        // The side the line came in by, or at the start the only one it can leave by.
        int entered = -1, only = -1;
        for (int k = 0; k < 3; ++k)
            if (mS.tris[t][k] == v)
                only = (k + 1) % 3;
        for (size_t guard = 0; guard < 20000; ++guard)
        {
            const auto& f = mS.tris[t];
            const glm::dvec3 n = mS.triNormal[t], u = mTriDir[t], w = glm::cross(n, u);
            auto to2 = [&](const glm::dvec3& x) { return glm::dvec2(glm::dot(x - mS.pos[f[0]], u), glm::dot(x - mS.pos[f[0]], w)); };
            const glm::dvec2 p2 = to2(p);
            double tau = 0.0;
            int exit = -1;
            auto findExit = [&](const glm::dvec3& dir) {
                const glm::dvec2 v2(glm::dot(dir, u), glm::dot(dir, w));
                double nearest = kInf;
                exit = -1;
                for (int k = 0; k < 3; ++k)
                {
                    if (k == entered || (only >= 0 && k != only))
                        continue;
                    const glm::dvec2 a2 = to2(mS.pos[f[k]]), e2 = to2(mS.pos[f[(k + 1) % 3]]) - a2;
                    const double den = v2.x * e2.y - v2.y * e2.x;
                    if (std::abs(den) < 1e-14)
                        continue;
                    const glm::dvec2 ap = a2 - p2;
                    const double sv = (ap.x * e2.y - ap.y * e2.x) / den, tv = (ap.x * v2.y - ap.y * v2.x) / den;
                    if (sv > 1e-12 && tv >= -1e-6 && tv <= 1.0 + 1e-6 && sv < nearest)
                    {
                        nearest = sv;
                        tau = std::clamp(tv, 1e-4, 1.0 - 1e-4);
                        exit = k;
                    }
                }
            };
            // Straight for the first bit out: round a pole the field turns too fast to follow.
            glm::dvec3 go = d;
            if (c.quads.back() > (mSlots[v].pole ? 0.5 : 0.15))
            {
                go = along(t, d);
                if (bend != 0.0)
                    go = std::cos(bend) * go + std::sin(bend) * glm::cross(n, go);
            }
            findExit(go);
            if (exit < 0)
                findExit(go = d);
            if (exit < 0)
                return c;
            const Index a = f[exit], b = f[(exit + 1) % 3];
            const glm::dvec3 x = glm::mix(mS.pos[a], mS.pos[b], tau);
            const Index e = mEdgeOf.at(edgeKey(a, b));
            c.pts.push_back(x);
            c.heading.push_back(go);
            c.edge.push_back(e);
            c.quads.push_back(c.quads.back() + glm::distance(p, x) / glm::mix(mSize[a], mSize[b], tau));
            if (mS.edgeFeature[e])
            {
                c.reachedCrease = true;
                return c;
            }
            if (c.quads.back() > maxQuads)
                return c;
            const Index next = mS.edgeTris[e][0] == t ? mS.edgeTris[e][1] : mS.edgeTris[e][0];
            d = flat(go, mS.triNormal[next]);
            d = glm::length(d) > 0.0 ? glm::normalize(d) : go;
            only = entered = -1;
            for (int k = 0; k < 3; ++k)
            {
                const Index g = mS.tris[next][k], h = mS.tris[next][(k + 1) % 3];
                if ((g == a && h == b) || (g == b && h == a))
                    entered = k;
            }
            p = x;
            t = next;
        }
        return c;
    }

    /**
     * Lays a line on the working edges beside a streamline out of one of a point's slots: to target when given, else to
     * the crease the streamline reached. Blocked by lines already there, it ends on the last one it could reach. False
     * when it reached none.
     */
    bool lay(Index from, int fromSlot, const Streamline& c, Index target = kInvalid)
    {
        if (!slotFree(from, fromSlot) || c.pts.size() < 2)
            return false;
        // The points beside the streamline, each with the place along it nearest it.
        std::unordered_map<Index, size_t> band;
        auto offer = [&](Index x, size_t k) {
            auto [it, fresh] = band.try_emplace(x, k);
            if (!fresh && glm::distance(mS.pos[x], c.pts[k]) < glm::distance(mS.pos[x], c.pts[it->second]))
                it->second = k;
        };
        for (size_t k = 1; k < c.pts.size(); ++k)
            if (const Index e = c.edge[k]; e != kInvalid)
                for (Index t : mS.edgeTris[e])
                    for (Index x : mS.tris[t])
                        offer(x, k);
        if (target != kInvalid)
            band[target] = c.pts.size() - 1;
        const double length = c.quads.back();
        struct Step
        {
            double cost;
            Index parent;
            int slotIn;
        };
        std::unordered_map<Index, Step> best;
        std::unordered_set<Index> done;
        Heap heap;
        best[from] = {0.0, kInvalid, -1};
        heap.push({0.0, from});
        Index goal = kInvalid, stop = kInvalid;
        double stopAt = 0.35;
        auto slotOutOf = [&](Index x) { return x == from ? fromSlot : nearestSlot(x, angleOf(x, c.heading[band.at(x)])); };
        while (!heap.empty())
        {
            const auto [cost, x] = heap.top();
            heap.pop();
            if (!done.insert(x).second)
                continue;
            const Step here = best.at(x);
            if (x != from)
            {
                if (target != kInvalid ? x == target : mCrease[x] != 0)
                {
                    goal = x;
                    break;
                }
                // Ending on another line here would leave a clean T.
                const double at = c.quads[band.at(x)];
                if (at > stopAt && !mTaken[x].empty() && !mSlots[x].pole && fits(x, here.parent, here.slotIn, kInvalid, -1))
                {
                    stopAt = at;
                    stop = x;
                }
            }
            const int slotOut = slotOutOf(x);
            if (slotOut == here.slotIn)
                continue;
            for (Index k = mS.adjStart[x]; k < mS.adjStart[x + 1]; ++k)
            {
                const Index y = mS.adj[k], e = mS.adjEdge[k];
                const auto in = band.find(y);
                if (in == band.end() || y == from || done.contains(y) || mS.edgeFeature[e] || mCurveOfEdge[e] >= 0)
                    continue;
                const size_t place = in->second;
                const glm::dvec3 step = mS.pos[y] - mS.pos[x], head = c.heading[place];
                const double len = glm::length(step), onward = glm::dot(step, head) / std::max(len, 1e-300);
                if (onward < 0.1 || shareLine(x, y))
                    continue;
                // A crease is reached only where the streamline does.
                if (mCrease[y] && y != target && (target != kInvalid || !c.reachedCrease || c.quads[place] < length - 0.6 || onward < 0.5))
                    continue;
                if (mSlots[y].pole && y != target)
                    continue;
                if (!fits(x, here.parent, here.slotIn, y, slotOut))
                    continue;
                const int slotIn = nearestSlot(y, angleOf(y, -head));
                if (mSlots[y].crease[slotIn] || !fits(y, x, slotIn, kInvalid, -1))
                    continue;
                const double off = glm::distance(mS.pos[y], c.pts[place]) / mSize[y];
                const double then = cost + len / mSize[y] * (1.0 + 4.0 * off * off + 0.5 * (1.0 - onward));
                if (auto it = best.find(y); it == best.end() || then < it->second.cost)
                {
                    best[y] = {then, x, slotIn};
                    heap.push({then, y});
                }
            }
        }
        if (goal == kInvalid)
        {
            if (target != kInvalid || stop == kInvalid)
                return false;
            goal = stop;
        }
        std::vector<Index> way;
        for (Index x = goal; x != kInvalid; x = best.at(x).parent)
            way.push_back(x);
        std::reverse(way.begin(), way.end());
        for (size_t k = 0; k < way.size(); ++k)
        {
            const Index x = way[k];
            if (k > 0)
                mTaken[x].push_back({ringOf(x, way[k - 1]), best.at(x).slotIn, mCurves});
            if (k + 1 < way.size())
            {
                mTaken[x].push_back({ringOf(x, way[k + 1]), slotOutOf(x), mCurves});
                mCurveOfEdge[edgeBetween(x, way[k + 1])] = mCurves;
            }
        }
        ++mCurves;
        mLastEnd = {goal, best.at(goal).slotIn};
        return true;
    }

    /**
     * Lays a line as lay does, then carries it straight on across each crease it ends on, for up to maxQuads more: lines
     * either side of a crease that miss each other by a little pull the quads there askew.
     */
    bool layThrough(Index from, int fromSlot, const Streamline& c, double maxQuads)
    {
        if (!lay(from, fromSlot, c))
            return false;
        for (double left = maxQuads; left > 0.0;)
        {
            const auto [v, in] = mLastEnd;
            const Slots& z = mSlots[v];
            if (!mCrease[v] || mRim[v] || z.angle.size() != 4 || mS.feature[v] == FeatureKind::Corner || !slotFree(v, (in + 2) % 4))
                break;
            const Streamline on = follow(v, z.angle[(in + 2) % 4], 0.0, left);
            if (!on.reachedCrease || !lay(v, (in + 2) % 4, on))
                break;
            left -= on.quads.back();
        }
        return true;
    }

    /** Lays a run of points as it is, taking the free slots nearest its edges; false when it can't. */
    bool layRun(const std::vector<Index>& way)
    {
        std::vector<std::pair<Index, Taken>> add;
        for (size_t k = 0; k < way.size(); ++k)
        {
            const Index x = way[k], before = k > 0 ? way[k - 1] : kInvalid, after = k + 1 < way.size() ? way[k + 1] : kInvalid;
            const int in = before != kInvalid ? freeSlotToward(x, before, -1) : -1;
            const int out = after != kInvalid ? freeSlotToward(x, after, in) : -1;
            if ((before != kInvalid && in < 0) || (after != kInvalid && out < 0) || !fits(x, before, in, after, out))
                return false;
            if (before != kInvalid)
                add.push_back({x, {ringOf(x, before), in, mCurves}});
            if (after != kInvalid)
                add.push_back({x, {ringOf(x, after), out, mCurves}});
        }
        for (const auto& [x, t] : add)
            mTaken[x].push_back(t);
        for (size_t k = 0; k + 1 < way.size(); ++k)
            mCurveOfEdge[edgeBetween(way[k], way[k + 1])] = mCurves;
        ++mCurves;
        return true;
    }

    /** Lays a run of points as layRun does, giving its ends a slot more for it: it always goes in. */
    void forceRun(const std::vector<Index>& way)
    {
        for (size_t k = 0; k < way.size(); ++k)
        {
            if (k > 0 && k + 1 < way.size() && mTaken[way[k]].empty() && mSlots[way[k]].angle.size() == 4)
            {
                // Straight through a point nothing else runs through.
                const int in = freeSlotToward(way[k], way[k - 1], -1);
                mTaken[way[k]].push_back({ringOf(way[k], way[k - 1]), in, mCurves});
                mTaken[way[k]].push_back({ringOf(way[k], way[k + 1]), (in + 2) % 4, mCurves});
                mCurveOfEdge[edgeBetween(way[k], way[k + 1])] = mCurves;
                continue;
            }
            if (k > 0)
                addSlot(way[k], way[k - 1]);
            if (k + 1 < way.size())
            {
                addSlot(way[k], way[k + 1]);
                mCurveOfEdge[edgeBetween(way[k], way[k + 1])] = mCurves;
            }
        }
        ++mCurves;
    }

    /** The angle round v of a direction. */
    double angleOf(Index v, const glm::dvec3& d) const
    {
        const Slots& z = mSlots[v];
        const size_t n = z.ring.size();
        double bestScore = -kInf, out = 0.0;
        for (size_t k = 0; k < n; ++k)
        {
            const glm::dvec3 a = glm::normalize(mS.pos[z.ring[k]] - mS.pos[v]), b = glm::normalize(mS.pos[z.ring[(k + 1) % n]] - mS.pos[v]);
            const glm::dvec3 cr = glm::cross(a, b);
            if (glm::length(cr) <= 1e-12)
                continue;
            const glm::dvec3 nn = glm::normalize(cr);
            glm::dvec3 dp = flat(d, nn);
            if (glm::length(dp) <= 1e-12)
                continue;
            dp = glm::normalize(dp);
            // Inside the triangle's corner: on the inner side of both its edges. The least outside wins when rounding leaves none.
            const double score = std::min(glm::dot(glm::cross(a, dp), nn), glm::dot(glm::cross(dp, b), nn));
            if (score > bestScore && glm::dot(dp, a + b) > 0.0)
            {
                bestScore = score;
                const double span = (k + 1 < n ? z.ringAngle[k + 1] : z.total) - z.ringAngle[k];
                out = z.ringAngle[k] + std::clamp(std::atan2(glm::dot(glm::cross(a, dp), nn), glm::dot(a, dp)), 0.0, span);
            }
        }
        return out;
    }

    int nearestSlot(Index v, double a) const
    {
        const Slots& z = mSlots[v];
        int best = 0;
        double off = kInf;
        for (size_t k = 0; k < z.angle.size(); ++k)
            if (const double d = std::abs(std::remainder(a - z.angle[k], z.total)); d < off)
            {
                off = d;
                best = int(k);
            }
        return best;
    }

    int ringOf(Index v, Index u) const
    {
        const auto& r = mSlots[v].ring;
        return int(std::find(r.begin(), r.end(), u) - r.begin());
    }

private:
    static glm::dvec3 flat(const glm::dvec3& d, const glm::dvec3& n) { return d - n * glm::dot(n, d); }

    /** The field direction in triangle t nearest d. */
    glm::dvec3 along(Index t, const glm::dvec3& d) const
    {
        const glm::dvec3 u = mTriDir[t], w = glm::cross(mS.triNormal[t], u);
        const double a = glm::dot(u, d), b = glm::dot(w, d);
        return std::abs(a) >= std::abs(b) ? (a >= 0.0 ? u : -u) : (b >= 0.0 ? w : -w);
    }

    /** The direction at v whose angle round it is a, and the triangle it leaves through. */
    std::pair<glm::dvec3, Index> directionAt(Index v, double a) const
    {
        const Slots& z = mSlots[v];
        a = std::fmod(std::fmod(a, z.total) + z.total, z.total);
        const size_t k = size_t(std::upper_bound(z.ringAngle.begin(), z.ringAngle.end(), a) - z.ringAngle.begin()) - 1;
        const glm::dvec3 u = glm::normalize(mS.pos[z.ring[k]] - mS.pos[v]);
        const Index t = triangleOf(v, z.ring[k], z.ring[(k + 1) % z.ring.size()]);
        const double turn = a - z.ringAngle[k];
        return {std::cos(turn) * u + std::sin(turn) * glm::cross(mS.triNormal[t], u), t};
    }

    Index triangleOf(Index v, Index a, Index b) const
    {
        for (Index t : mAround[v])
        {
            const auto& f = mS.tris[t];
            if ((f[0] == a || f[1] == a || f[2] == a) && (f[0] == b || f[1] == b || f[2] == b))
                return t;
        }
        return mAround[v].front();
    }

    void buildSlots(Index v)
    {
        Slots& z = mSlots[v];
        if (mAround[v].empty())
            return;
        std::unordered_map<Index, Index> after;
        for (Index t : mAround[v])
        {
            const auto& f = mS.tris[t];
            const int k = f[0] == v ? 0 : f[1] == v ? 1 : 2;
            if (!after.emplace(f[(k + 1) % 3], f[(k + 2) % 3]).second)
                mClosed = false;
        }
        const auto& f0 = mS.tris[mAround[v].front()];
        const Index first = f0[0] == v ? f0[1] : f0[1] == v ? f0[2] : f0[0];
        Index at = first;
        do
        {
            z.ring.push_back(at);
            z.ringAngle.push_back(z.total);
            const auto it = after.find(at);
            if (it == after.end())
            {
                mClosed = false;
                return;
            }
            const glm::dvec3 a = glm::normalize(mS.pos[at] - mS.pos[v]), b = glm::normalize(mS.pos[it->second] - mS.pos[v]);
            z.total += std::max(1e-6, std::acos(std::clamp(glm::dot(a, b), -1.0, 1.0)));
            at = it->second;
        } while (at != first && z.ring.size() <= after.size());
        if (z.ring.size() != after.size())
        {
            mClosed = false;
            return;
        }
        std::vector<int> creases;
        for (size_t k = 0; k < z.ring.size(); ++k)
            if (mS.edgeFeature[mEdgeOf.at(edgeKey(v, z.ring[k]))])
                creases.push_back(int(k));
        constexpr double kQuarterTurn = 0.5 * kLayoutPi;
        if (creases.empty())
        {
            const int n = mS.feature[v] == FeatureKind::Corner ? std::clamp(int(std::lround(z.total / kQuarterTurn)), 1, 8) : 4;
            const double a = angleOf(v, mQ[v]);
            for (int k = 0; k < n; ++k)
                z.angle.push_back(std::fmod(a + z.total * k / n, z.total));
            std::sort(z.angle.begin(), z.angle.end());
            z.crease.assign(n, 0);
            z.pole = n != 4;
            return;
        }
        // The quarter turns between neighbouring creases: each angle rounded, then the roundings furthest off moved until
        // they add up to the whole angle's. A crease that only bends runs straight on.
        const size_t nc = creases.size();
        const bool line = nc == 2 && mS.feature[v] != FeatureKind::Corner;
        std::vector<double> span(nc);
        std::vector<int> quarters(nc), least(nc, 1);
        // A cover counts as the half turn its mirror image would leave there, and the surface has a half turn at least: with
        // less, a quad would meet its own mirror image along two edges.
        std::vector<uint8_t> closedOver(nc, 0);
        int sum = 0;
        if (mRim[v])
        {
            for (size_t k = 0; k < nc; ++k)
                closedOver[k] = covered(triangleOf(v, z.ring[creases[k]], z.ring[(creases[k] + 1) % z.ring.size()]));
            for (size_t k = 0; k < nc; ++k)
                if (closedOver[k] || (closedOver[(k + 1) % nc] && closedOver[(k + nc - 1) % nc]))
                    least[k] = 2;
        }
        for (size_t k = 0; k < nc; ++k)
        {
            span[k] = k + 1 < nc ? z.ringAngle[creases[k + 1]] - z.ringAngle[creases[k]] : z.total - z.ringAngle[creases[k]] + z.ringAngle[creases[0]];
            quarters[k] = line || closedOver[k] ? 2 : std::max(least[k], int(std::lround(span[k] / kQuarterTurn)));
            sum += quarters[k];
        }
        int fewest = 0;
        double whole = 0.0;
        for (size_t k = 0; k < nc; ++k)
        {
            fewest += least[k];
            whole += closedOver[k] ? 2.0 * kQuarterTurn : span[k];
        }
        const int want = std::max(fewest, int(std::lround((mRim[v] ? whole : z.total) / kQuarterTurn)));
        while (!line && sum != want)
        {
            int pick = -1;
            double worst = -kInf;
            for (size_t k = 0; k < nc; ++k)
            {
                const double off = (quarters[k] - span[k] / kQuarterTurn) * (sum > want ? 1.0 : -1.0);
                if (!closedOver[k] && (sum < want || quarters[k] > least[k]) && off > worst)
                {
                    worst = off;
                    pick = int(k);
                }
            }
            if (pick < 0)
                break;
            const int step = sum > want ? -1 : 1;
            quarters[pick] += step;
            sum += step;
        }
        std::vector<std::pair<double, uint8_t>> all;
        for (size_t k = 0; k < nc; ++k)
            for (int j = 0; j < quarters[k]; ++j)
                all.push_back({std::fmod(z.ringAngle[creases[k]] + span[k] * j / quarters[k], z.total), uint8_t(j == 0)});
        std::sort(all.begin(), all.end());
        for (const auto& [a, c] : all)
        {
            z.angle.push_back(a);
            z.crease.push_back(c);
        }
        for (int k : creases)
            mTaken[v].push_back({k, nearestSlot(v, z.ringAngle[k]), -1});
    }

    /** Whether lines to neighbours a and b (either may be absent) by the given slots keep the point's lines in slot order. */
    bool fits(Index v, Index a, int slotA, Index b, int slotB) const
    {
        std::array<std::pair<int, int>, 16> all;
        size_t n = 0;
        for (const Taken& t : mTaken[v])
        {
            if (n + 2 >= all.size() || (a != kInvalid && t.slot == slotA) || (b != kInvalid && t.slot == slotB))
                return false;
            all[n++] = {t.ring, t.slot};
        }
        if (a != kInvalid)
            all[n++] = {ringOf(v, a), slotA};
        if (b != kInvalid)
            all[n++] = {ringOf(v, b), slotB};
        if (n < 2)
            return true;
        std::sort(all.begin(), all.begin() + n);
        int descents = 0;
        for (size_t k = 0; k < n; ++k)
        {
            const auto& x = all[k];
            const auto& y = all[(k + 1) % n];
            if (x.first == y.first)
                return false;
            descents += y.second <= x.second;
        }
        return descents == 1;
    }

    /** Whether one curve runs through both points, so an edge between them would cut a sliver off beside it. */
    bool shareLine(Index x, Index y) const
    {
        for (const Taken& a : mTaken[x])
            if (a.curve >= 0)
                for (const Taken& b : mTaken[y])
                    if (a.curve == b.curve)
                        return true;
        return false;
    }

    /** A new slot at x for the edge to y, just after the slot of the line before that edge, and a line of its own in it. */
    void addSlot(Index x, Index y)
    {
        Slots& z = mSlots[x];
        const int ring = ringOf(x, y), n = int(z.ring.size());
        int slot = 0, nearest = n + 1;
        for (const Taken& t : mTaken[x])
            if (const int back = (ring - t.ring + n) % n; back < nearest)
            {
                nearest = back;
                slot = t.slot + 1;
            }
        for (Taken& t : mTaken[x])
            t.slot += t.slot >= slot;
        z.angle.insert(z.angle.begin() + slot, z.ringAngle[ring]);
        z.crease.insert(z.crease.begin() + slot, 0);
        mTaken[x].push_back({ring, slot, mCurves});
    }

    int freeSlotToward(Index x, Index y, int except) const
    {
        const Slots& z = mSlots[x];
        const double a = z.ringAngle[ringOf(x, y)];
        int best = -1;
        double off = kInf;
        for (size_t k = 0; k < z.angle.size(); ++k)
            if (int(k) != except && !z.crease[k] && slotFree(x, int(k)))
                if (const double d = std::abs(std::remainder(a - z.angle[k], z.total)); d < off)
                {
                    off = d;
                    best = int(k);
                }
        return best;
    }

    const Surface& mS;
    const std::vector<glm::dvec3>& mQ;
    const std::vector<double>& mSize;
    const std::vector<uint8_t>& mCover;
    std::vector<uint8_t> mRim; // per point
    std::vector<std::vector<Index>> mAround;
    std::unordered_map<uint64_t, Index> mEdgeOf;
    std::vector<glm::dvec3> mTriDir;
    std::vector<Slots> mSlots;
    std::vector<std::vector<Taken>> mTaken;
    std::vector<int> mCurveOfEdge;
    std::vector<uint8_t> mCrease;
    int mCurves = 0;
    std::pair<Index, int> mLastEnd{kInvalid, 0};
    bool mClosed = true;
};

/** The overlay as a planar graph: nodes joined by lines, and the cells between. Half-line 2i runs along line i, 2i + 1 back. */
struct CellGraph
{
    struct Line
    {
        std::vector<Index> points;
        bool crease = false;
        bool rim = false; // along the cut of a half
        double quads = 0.0;
        std::array<int, 2> node{-1, -1};
        std::array<int, 2> cell{-1, -1}; // left of half-line 2i, and of 2i + 1
    };
    struct Node
    {
        Index v = kInvalid;
        std::vector<int> out;     // half-lines leaving, counter-clockwise
        std::vector<int> quarter; // per half-line out, the quarter turns to the next one round
        bool keep = false;        // a tip that must stay a point of the result
        bool pole = false;
    };
    std::vector<Line> lines;
    std::vector<Node> nodes;
    std::vector<int> placeOut; // per half-line, its place among its start node's
    std::vector<int> cellOfTri;
    std::vector<std::vector<int>> cellLines; // per cell, half-lines with it on their left
    std::vector<double> cellQuads;           // per cell, its area in quads
    std::vector<uint8_t> cover;              // per cell, whether it is a cover: no patch
    int cells = 0;

    int from(int h) const { return lines[h >> 1].node[h & 1]; }
    int to(int h) const { return lines[h >> 1].node[(h & 1) ^ 1]; }
    int left(int h) const { return lines[h >> 1].cell[h & 1]; }
    int right(int h) const { return lines[h >> 1].cell[(h & 1) ^ 1]; }
};

/** extraNodes are points on lines given a node each, beyond the ones where lines meet. */
CellGraph buildCells(const Surface& s, const std::vector<double>& size, const Overlay& o, const std::vector<Index>& extraNodes = {})
{
    LILA_ZONE();

    CellGraph g;
    const std::vector<int>& curve = o.curveOfEdge();
    auto isLine = [&](Index e) { return s.edgeFeature[e] || curve[e] >= 0; };
    // Cells: triangles joined across edges no line runs along.
    std::vector<std::vector<Index>> beside(s.tris.size());
    for (size_t e = 0; e < s.edges.size(); ++e)
        if (!isLine(Index(e)))
        {
            beside[s.edgeTris[e][0]].push_back(s.edgeTris[e][1]);
            beside[s.edgeTris[e][1]].push_back(s.edgeTris[e][0]);
        }
    g.cellOfTri.assign(s.tris.size(), -1);
    for (Index t0 = 0; t0 < Index(s.tris.size()); ++t0)
    {
        if (g.cellOfTri[t0] >= 0)
            continue;
        std::vector<Index> stack{t0};
        g.cellOfTri[t0] = g.cells;
        g.cover.push_back(o.covered(t0));
        while (!stack.empty())
        {
            const Index t = stack.back();
            stack.pop_back();
            for (Index u : beside[t])
                if (g.cellOfTri[u] < 0)
                {
                    g.cellOfTri[u] = g.cells;
                    stack.push_back(u);
                }
        }
        ++g.cells;
    }
    g.cellLines.resize(g.cells);
    g.cellQuads.assign(g.cells, 0.0);
    for (size_t t = 0; t < s.tris.size(); ++t)
    {
        const double z = (size[s.tris[t][0]] + size[s.tris[t][1]] + size[s.tris[t][2]]) / 3.0;
        g.cellQuads[g.cellOfTri[t]] += s.triArea[t] / (z * z);
    }
    // Nodes: where lines meet, end or turn a corner.
    std::unordered_map<Index, int> nodeOf;
    auto addNode = [&](Index v) {
        if (!nodeOf.try_emplace(v, int(g.nodes.size())).second)
            return;
        g.nodes.push_back({});
        g.nodes.back().v = v;
        g.nodes.back().keep = s.feature[v] == FeatureKind::Corner && !o.onCrease(v);
        g.nodes.back().pole = o.slots(v).pole;
    };
    for (Index v = 0; v < s.vertexCount(); ++v)
    {
        const std::vector<Taken>& taken = o.taken(v);
        if (!taken.empty() && !(taken.size() == 2 && o.slots(v).angle.size() == 4 && std::abs(taken[0].slot - taken[1].slot) == 2))
            addNode(v);
    }
    for (Index v : extraNodes)
        addNode(v);
    std::vector<uint8_t> walked(s.edges.size(), 0);
    std::unordered_map<uint64_t, int> halfAt; // (node point, next point) -> half-line
    auto walk = [&](Index v, Index u) {
        CellGraph::Line line;
        line.points = {v};
        const Index e0 = o.edgeBetween(v, u);
        line.crease = s.edgeFeature[e0] != 0;
        line.rim = o.onRim(e0);
        for (Index at = v, next = u;;)
        {
            line.points.push_back(next);
            walked[o.edgeBetween(at, next)] = 1;
            line.quads += glm::distance(s.pos[at], s.pos[next]) / (0.5 * (size[at] + size[next]));
            const Index prev = at;
            at = next;
            // A long crease gets nodes along it too, for a round patch to put its corners on.
            if (line.crease && line.quads > 1.5)
                addNode(at);
            if (nodeOf.contains(at))
                break;
            for (const Taken& t : o.taken(at))
                if (const Index y = o.slots(at).ring[t.ring]; y != prev)
                    next = y;
        }
        const int id = int(g.lines.size());
        const std::vector<Index>& p = line.points;
        line.node = {nodeOf.at(p.front()), nodeOf.at(p.back())};
        halfAt[(uint64_t(p.front()) << 32) | p[1]] = 2 * id;
        halfAt[(uint64_t(p.back()) << 32) | p[p.size() - 2]] = 2 * id + 1;
        // The cell left of the first step has its two points in this order.
        for (Index t : s.edgeTris[e0])
            for (int k = 0; k < 3; ++k)
                if (s.tris[t][k] == v && s.tris[t][(k + 1) % 3] == u)
                    line.cell[0] = g.cellOfTri[t];
                else if (s.tris[t][k] == u && s.tris[t][(k + 1) % 3] == v)
                    line.cell[1] = g.cellOfTri[t];
        g.lines.push_back(std::move(line));
    };
    size_t next = 0;
    auto walkFromNodes = [&]() {
        for (; next < g.nodes.size(); ++next)
        {
            const Index v = g.nodes[next].v;
            for (const Taken& t : o.taken(v))
                if (const Index u = o.slots(v).ring[t.ring]; !walked[o.edgeBetween(v, u)])
                    walk(v, u);
        }
    };
    walkFromNodes();
    // Loops nothing meets.
    for (size_t e = 0; e < s.edges.size(); ++e)
        if (isLine(Index(e)) && !walked[e])
        {
            addNode(s.edges[e][0]);
            walkFromNodes();
        }
    g.placeOut.assign(2 * g.lines.size(), -1);
    for (CellGraph::Node& node : g.nodes)
    {
        std::vector<Taken> taken = o.taken(node.v);
        std::sort(taken.begin(), taken.end(), [](const Taken& a, const Taken& b) { return a.ring < b.ring; });
        const int slots = int(o.slots(node.v).angle.size());
        for (size_t k = 0; k < taken.size(); ++k)
        {
            const int h = halfAt.at((uint64_t(node.v) << 32) | o.slots(node.v).ring[taken[k].ring]);
            g.placeOut[h] = int(node.out.size());
            node.out.push_back(h);
            const int turn = ((taken[(k + 1) % taken.size()].slot - taken[k].slot) % slots + slots) % slots;
            node.quarter.push_back(turn == 0 ? slots : turn);
        }
    }
    for (int h = 0; h < 2 * int(g.lines.size()); ++h)
        g.cellLines[g.left(h)].push_back(h);
    return g;
}

/** A set of cells joined into one patch, as its border sees it. */
struct Shape
{
    double cost = kInf;
    std::vector<double> sides; // lengths in quads, between corners
    int inward = 0;            // corners turning inwards
};

/**
 * Chooses which cells to join. A patch costs the poles its corner count needs, the stretch its opposite sides' lengths
 * force on its quads, and a lot for a corner turning inwards; a pole that stays a point of the layout costs one. The
 * cells start apart, the join saving most goes first, and then the layout is taken apart again a few patches at a time
 * and joined afresh in shuffled orders, keeping what comes out cheaper.
 */
class CellJoiner
{
public:
    CellJoiner(const CellGraph& g, const LayoutChoice& choice)
        : mG(g), mMismatch(choice.mismatch), mRandom(choice.seed), mPatchOf(g.cells), mVersion(g.cells, 0), mMark(g.cells, 0), mNodeMark(g.nodes.size(), 0), mAllowed(g.cells, 0)
    {
        for (int c = 0; c < g.cells; ++c)
        {
            mPatchOf[c] = c;
            mCells.push_back({c});
            mCost.push_back(evaluate(mCells[c]).cost);
        }
    }

    /** Per cell, the patch it is in: the number of one of the patch's cells. */
    const std::vector<int>& patchOf() const { return mPatchOf; }
    const std::vector<int>& cellsOf(int p) const { return mCells[p]; }

    double total() const
    {
        double sum = 0.0;
        for (size_t p = 0; p < mCells.size(); ++p)
            if (!mCells[p].empty())
                sum += mCost[p];
        return sum;
    }

    /** The joint shape of some cells; infinite cost when they don't make one disc. */
    Shape evaluate(const std::vector<int>& cells)
    {
        Shape out;
        ++mStamp;
        for (int c : cells)
        {
            if (mG.cover[c])
            {
                out.cost = cells.size() == 1 ? 0.0 : kInf;
                return out;
            }
            mMark[c] = mStamp;
        }
        auto in = [&](int c) { return mMark[c] == mStamp; };
        int inner = 0, border = 0, first = -1, innerNodes = 0;
        double joinedPoles = 0.0, area = 0.0;
        for (int c : cells)
        {
            area += mG.cellQuads[c];
            for (int h : mG.cellLines[c])
            {
                if (!in(mG.right(h)))
                {
                    ++border;
                    first = first < 0 ? h : std::min(first, h);
                }
                else if (mG.lines[h >> 1].crease)
                    return out;
                else
                    ++inner;
                const int n = mG.from(h);
                if (mNodeMark[n] == mStamp)
                    continue;
                mNodeMark[n] = mStamp;
                bool whole = true;
                for (int o : mG.nodes[n].out)
                    whole = whole && in(mG.left(o));
                if (!whole)
                    continue;
                if (mG.nodes[n].keep)
                    return out;
                ++innerNodes;
                // A pole joined into a patch is paid for by the patch's corner count.
                joinedPoles += mG.nodes[n].pole;
            }
        }
        if (first < 0 || int(cells.size()) - inner / 2 + innerNodes != 1)
            return out;
        // Once round the border, summing each side.
        double run = 0.0, head = -1.0, around = 0.0, offRim = 0.0;
        int h = first, steps = 0;
        do
        {
            run += mG.lines[h >> 1].quads;
            around += mG.lines[h >> 1].quads;
            offRim += mG.lines[h >> 1].rim ? 0.0 : mG.lines[h >> 1].quads;
            const CellGraph::Node& node = mG.nodes[mG.to(h)];
            const int n = int(node.out.size()), start = mG.placeOut[h ^ 1];
            int place = start, turn = 0;
            do
            {
                place = (place + n - 1) % n;
                turn += node.quarter[place];
            } while (place != start && in(mG.right(node.out[place])));
            h = node.out[place];
            if (turn == 1)
            {
                if (head < 0.0)
                    head = run;
                else
                    out.sides.push_back(run);
                run = 0.0;
            }
            else if (turn > 2)
                ++out.inward;
            ++steps;
        } while (h != first && steps <= border);
        if (steps != border)
            return out;
        if (head >= 0.0)
            out.sides.push_back(head + run);
        // A round patch is given its corners off the cut, so it needs a side there.
        if (out.sides.size() < 2 && offRim <= 0.0)
            return out;
        out.cost = shapeCost(out.sides, area, around) + kInward * out.inward - joinedPoles;
        return out;
    }

    /** Joins patches among those given while that saves anything; shake above 0 shuffles the order. */
    void join(const std::vector<int>& among, double shake)
    {
        struct Move
        {
            double saves;
            std::vector<int> patches, version;
            bool operator<(const Move& o) const { return saves != o.saves ? saves < o.saves : patches > o.patches; }
        };
        ++mAllowStamp;
        for (int p : among)
            mAllowed[p] = mAllowStamp;
        std::priority_queue<Move> heap;
        auto offer = [&](std::vector<int> ps) {
            std::sort(ps.begin(), ps.end());
            ps.erase(std::unique(ps.begin(), ps.end()), ps.end());
            if (ps.size() < 2)
                return;
            std::vector<int> cells;
            double now = 0.0;
            for (int p : ps)
            {
                if (mAllowed[p] != mAllowStamp)
                    return;
                cells.insert(cells.end(), mCells[p].begin(), mCells[p].end());
                now += mCost[p];
            }
            double saves = now - evaluate(cells).cost;
            if (saves <= 1e-9)
                return;
            if (shake > 0.0)
                saves *= 1.0 + shake * (random() - 0.5);
            Move move{saves, ps, {}};
            for (int p : ps)
                move.version.push_back(mVersion[p]);
            heap.push(std::move(move));
        };
        auto offerRound = [&](int p) {
            std::vector<int> beside, nodes, spans;
            for (int c : mCells[p])
                for (int h : mG.cellLines[c])
                {
                    const int other = mPatchOf[mG.right(h)];
                    if (other == p)
                        continue;
                    nodes.push_back(mG.from(h));
                    if (mG.lines[h >> 1].crease)
                        continue;
                    beside.push_back(other);
                    if (mG.nodes[mG.from(h)].pole || mG.nodes[mG.to(h)].pole)
                        spans.push_back(h);
                }
            std::sort(beside.begin(), beside.end());
            beside.erase(std::unique(beside.begin(), beside.end()), beside.end());
            for (int other : beside)
                offer({p, other});
            std::sort(nodes.begin(), nodes.end());
            nodes.erase(std::unique(nodes.begin(), nodes.end()), nodes.end());
            auto around = [&](std::initializer_list<int> ns) {
                std::vector<int> ps;
                for (int n : ns)
                    for (int h : mG.nodes[n].out)
                        ps.push_back(mPatchOf[mG.left(h)]);
                offer(std::move(ps));
            };
            for (int n : nodes)
                around({n});
            // A line out of a pole: the patches round both its ends, so a pair of poles can go together.
            for (int h : spans)
                around({mG.from(h), mG.to(h)});
        };
        for (int p : among)
            offerRound(p);
        while (!heap.empty())
        {
            const Move move = heap.top();
            heap.pop();
            bool current = true;
            for (size_t k = 0; k < move.patches.size(); ++k)
                current = current && !mCells[move.patches[k]].empty() && mVersion[move.patches[k]] == move.version[k];
            if (!current)
                continue;
            const int into = move.patches.front();
            for (size_t k = 1; k < move.patches.size(); ++k)
            {
                const int p = move.patches[k];
                for (int c : mCells[p])
                    mPatchOf[c] = into;
                mCells[into].insert(mCells[into].end(), mCells[p].begin(), mCells[p].end());
                mCells[p].clear();
                ++mVersion[p];
            }
            ++mVersion[into];
            mCost[into] = evaluate(mCells[into]).cost;
            offerRound(into);
        }
    }

    /** The patches that cost anything beyond being there: only round these can another go do better. */
    std::vector<int> costly() const
    {
        std::vector<int> out;
        for (int p = 0; p < mG.cells; ++p)
            if (!mCells[p].empty() && mCost[p] > 0.6)
                out.push_back(p);
        return out;
    }

    /** One go at doing better round patch p0: it and up to reach patches beside it taken apart and joined again. */
    bool retry(int p0, int reach, double shake)
    {
        std::vector<int> group{p0};
        std::unordered_set<int> has{p0};
        for (size_t k = 0; k < group.size() && int(group.size()) < reach; ++k)
        {
            const std::vector<int> mine = mCells[group[k]];
            for (int c : mine)
                for (int h : mG.cellLines[c])
                    if (const int other = mPatchOf[mG.right(h)]; !mG.lines[h >> 1].crease && int(group.size()) < reach && has.insert(other).second)
                        group.push_back(other);
        }
        double before = 0.0;
        std::vector<std::vector<int>> kept;
        std::vector<double> keptCost;
        std::vector<int> cells;
        for (int p : group)
        {
            before += mCost[p];
            kept.push_back(mCells[p]);
            keptCost.push_back(mCost[p]);
            cells.insert(cells.end(), mCells[p].begin(), mCells[p].end());
        }
        if (cells.size() < 3)
            return false;
        for (int p : group)
            mCells[p].clear();
        for (int c : cells)
        {
            mCells[c] = {c};
            mPatchOf[c] = c;
            ++mVersion[c];
        }
        for (int c : cells)
            mCost[c] = evaluate(mCells[c]).cost;
        join(cells, shake);
        double after = 0.0;
        for (int c : cells)
            if (!mCells[c].empty())
                after += mCost[c];
        if (after <= before + 1e-9)
            return after < before - 1e-9;
        for (int c : cells)
            mCells[c].clear();
        for (size_t k = 0; k < group.size(); ++k)
        {
            mCells[group[k]] = kept[k];
            mCost[group[k]] = keptCost[k];
            ++mVersion[group[k]];
            for (int c : kept[k])
                mPatchOf[c] = group[k];
        }
        return false;
    }

private:
    static constexpr double kInward = 6.0;

    /** What a patch with these sides costs: poles, and quads' worth of stretch. */
    double shapeCost(const std::vector<double>& sides, double area, double around) const
    {
        const int n = int(sides.size());
        // Every patch a little, so fewer win when nothing else decides.
        double cost = 0.05 + std::abs(n - 4) + (n == 2 ? 1.5 : n == 6 ? 0.6 : 0.0) + (n > 6 ? 12.0 * (n - 6) : 0.0);
        auto stretch = [](double have, double want) {
            const double r = std::log(std::max(have, 0.02) / want);
            return r * r;
        };
        if (n == 4)
        {
            const double ku = std::max(1.0, 0.5 * (sides[0] + sides[2])), kv = std::max(1.0, 0.5 * (sides[1] + sides[3]));
            const double quads = ku * kv;
            // Sides far from equal are taken up by a pair of poles instead.
            auto pair = [&](double a, double c, double k) {
                return std::min(0.5 * quads * (stretch(a, k) + stretch(c, k)), mMismatch + mMismatch * std::abs(a - c));
            };
            cost += pair(sides[0], sides[2], ku) + pair(sides[1], sides[3], kv);
            // Bent or pinched between its sides: less or more area than the sides make.
            const double full = 0.25 * (sides[0] + sides[2]) * (sides[1] + sides[3]);
            return cost + 0.5 * quads * stretch(area, std::max(full, 0.05));
        }
        // Spokes from the pole to each side: half an alternating sum of the sides, a quad at least.
        auto at = [&](int i) { return sides[((i % n) + n) % n]; };
        double lacking = 0.0;
        for (int i = 0; i < n; ++i)
        {
            double twice = 2.0;
            if (n == 2)
                twice = at(i + 1);
            else if (n == 3)
                twice = at(i + 1) + at(i + 2) - at(i);
            else if (n == 5)
                twice = at(i + 1) - at(i + 3) + at(i) - at(i + 2) + at(i + 4);
            else if (n == 6)
                twice = at(i + 1) - at(i + 3) + at(i + 5);
            lacking += std::max(0.0, 2.0 - twice);
        }
        cost += 0.67 * mMismatch * lacking;
        const double width = 2.0 * area / std::max(around, 1e-9);
        return width < 0.6 ? cost + around * stretch(width, 0.6) : cost;
    }

    double random()
    {
        mRandom += 0x9e3779b97f4a7c15ull;
        uint64_t z = mRandom;
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
        z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
        return double((z ^ (z >> 31)) >> 11) / double(uint64_t(1) << 53);
    }

    const CellGraph& mG;
    double mMismatch;
    uint64_t mRandom;
    std::vector<int> mPatchOf;
    std::vector<std::vector<int>> mCells;
    std::vector<double> mCost;
    std::vector<int> mVersion;
    std::vector<unsigned> mMark, mNodeMark, mAllowed;
    unsigned mStamp = 0, mAllowStamp = 0;
};

/** Per cell, whether it can't stand as a patch: its triangles don't make a disc, or a line only it touches cuts it in a ring. */
std::vector<uint8_t> brokenCells(const Surface& s, const CellGraph& g, const Overlay& o)
{
    // Euler's count of each cell without its border: triangles less the edges inside plus the points inside.
    std::vector<long> euler(g.cells, 0);
    for (int c : g.cellOfTri)
        ++euler[c];
    std::vector<int> cellAt(s.vertexCount(), -1);
    for (size_t t = 0; t < s.tris.size(); ++t)
        for (Index v : s.tris[t])
            cellAt[v] = g.cellOfTri[t];
    for (size_t e = 0; e < s.edges.size(); ++e)
        if (!s.edgeFeature[e] && o.curveOfEdge()[e] < 0)
            --euler[g.cellOfTri[s.edgeTris[e][0]]];
    for (Index v = 0; v < s.vertexCount(); ++v)
        if (cellAt[v] >= 0 && o.taken(v).empty())
            ++euler[cellAt[v]];
    CellJoiner joiner(g, {});
    std::vector<uint8_t> bad(g.cells, 0);
    for (int c = 0; c < g.cells; ++c)
        bad[c] = !g.cover[c] && (euler[c] != 1 || joiner.evaluate({c}).cost >= kInf);
    return bad;
}

/** Directions out of a pole in triangle t along which the field points straight out from it, sampled round it. */
std::vector<glm::dvec3> poleDirections(const Surface& s, const std::vector<glm::dvec3>& q, Index t, int count)
{
    constexpr int kSamples = 360;
    const auto& f = s.tris[t];
    const glm::dvec3 n = s.triNormal[t], u = anyTangent(n), w = glm::cross(n, u);
    // Each corner's field as a fourth power, blended over the triangle: where that vanishes is the pole.
    std::array<std::complex<double>, 3> z;
    for (int k = 0; k < 3; ++k)
        z[k] = std::polar(1.0, 4.0 * std::atan2(glm::dot(q[f[k]], w), glm::dot(q[f[k]], u)));
    const std::complex<double> a = z[1] - z[0], b = z[2] - z[0], r = -z[0];
    const double det = a.real() * b.imag() - a.imag() * b.real();
    double b1 = 1.0 / 3.0, b2 = 1.0 / 3.0;
    if (std::abs(det) > 1e-12)
    {
        b1 = std::clamp((r.real() * b.imag() - r.imag() * b.real()) / det, 0.05, 0.9);
        b2 = std::clamp((a.real() * r.imag() - a.imag() * r.real()) / det, 0.05, 0.95 - b1);
    }
    const glm::dvec3 e1 = s.pos[f[1]] - s.pos[f[0]], e2 = s.pos[f[2]] - s.pos[f[0]];
    const double d11 = glm::dot(e1, e1), d12 = glm::dot(e1, e2), d22 = glm::dot(e2, e2), den = std::max(d11 * d22 - d12 * d12, 1e-300);
    const double radius = 0.02 * std::sqrt(d11);
    std::vector<double> miss(kSamples);
    for (int i = 0; i < kSamples; ++i)
    {
        const double phi = 2.0 * kLayoutPi * i / kSamples;
        const glm::dvec3 ex = b1 * e1 + b2 * e2 + radius * (std::cos(phi) * u + std::sin(phi) * w);
        const double p1 = glm::dot(ex, e1), p2 = glm::dot(ex, e2);
        const double c1 = (d22 * p1 - d12 * p2) / den, c2 = (d11 * p2 - d12 * p1) / den;
        const std::complex<double> here = (1.0 - c1 - c2) * z[0] + c1 * z[1] + c2 * z[2];
        miss[i] = std::abs(std::remainder(std::arg(here) - 4.0 * phi, 2.0 * kLayoutPi));
    }
    std::vector<std::pair<double, int>> minima;
    for (int i = 0; i < kSamples; ++i)
        if (miss[i] <= miss[(i + kSamples - 1) % kSamples] && miss[i] < miss[(i + 1) % kSamples])
            minima.push_back({miss[i], i});
    std::sort(minima.begin(), minima.end());
    std::vector<double> taken;
    for (const auto& [m, i] : minima)
    {
        const double phi = 2.0 * kLayoutPi * i / kSamples;
        bool clear = int(taken.size()) < count;
        for (double o : taken)
            clear = clear && std::abs(std::remainder(phi - o, 2.0 * kLayoutPi)) > kLayoutPi / count;
        if (clear)
            taken.push_back(phi);
    }
    // Evenly spread when the triangle is too skewed to read them.
    if (int(taken.size()) < count)
    {
        const double first = taken.empty() ? 0.0 : taken.front();
        taken.clear();
        for (int k = 0; k < count; ++k)
            taken.push_back(first + 2.0 * kLayoutPi * k / count);
    }
    std::vector<glm::dvec3> out;
    for (double phi : taken)
        out.push_back(std::cos(phi) * u + std::sin(phi) * w);
    return out;
}

/** Per triangle, the width in quads of the piece of surface between creases it lies on, as a strip's: twice its area over its border. */
std::vector<double> sheetWidths(const Surface& s, const std::vector<double>& size)
{
    std::vector<std::vector<Index>> beside(s.tris.size());
    for (size_t e = 0; e < s.edges.size(); ++e)
        if (!s.edgeFeature[e])
        {
            beside[s.edgeTris[e][0]].push_back(s.edgeTris[e][1]);
            beside[s.edgeTris[e][1]].push_back(s.edgeTris[e][0]);
        }
    std::vector<double> width(s.tris.size(), -1.0);
    for (Index t0 = 0; t0 < Index(s.tris.size()); ++t0)
    {
        if (width[t0] >= 0.0)
            continue;
        std::vector<Index> sheet{t0};
        width[t0] = 0.0;
        double area = 0.0, border = 0.0;
        for (size_t k = 0; k < sheet.size(); ++k)
        {
            const auto& f = s.tris[sheet[k]];
            const double z = (size[f[0]] + size[f[1]] + size[f[2]]) / 3.0;
            area += s.triArea[sheet[k]] / (z * z);
            for (int c = 0; c < 3; ++c)
                border += glm::distance(s.pos[f[c]], s.pos[f[(c + 1) % 3]]) / z;
            for (Index u : beside[sheet[k]])
            {
                // Its inner edges count from both sides, and come off again.
                double shared = 0.0;
                for (int c = 0; c < 3; ++c)
                {
                    const Index a = f[c], b = f[(c + 1) % 3];
                    const auto& g = s.tris[u];
                    if ((g[0] == a || g[1] == a || g[2] == a) && (g[0] == b || g[1] == b || g[2] == b))
                        shared = glm::distance(s.pos[a], s.pos[b]) / z;
                }
                border -= shared;
                if (width[u] < 0.0)
                {
                    width[u] = 0.0;
                    sheet.push_back(u);
                }
            }
        }
        for (Index t : sheet)
            width[t] = border > 1e-9 ? 2.0 * area / border : kInf;
    }
    return width;
}

/** Where a line could start: a point, one of its slots, the way the field runs from there, and where it is bent to end. */
struct Seed
{
    Index v = kInvalid;
    int slot = 0;
    Streamline way;
    Index target = kInvalid;
};

constexpr double kLongest = 80.0; // quads a line runs at most

/** Points a line would do well to end on: poles, and crease corners a line has to leave. */
class Targets
{
public:
    Targets(const Surface& s, const std::vector<double>& size, const std::vector<Index>& points) : mS(s), mSize(size)
    {
        std::vector<double> sorted = size;
        std::nth_element(sorted.begin(), sorted.begin() + sorted.size() / 2, sorted.end());
        mCell = 2.0 * sorted[sorted.size() / 2];
        for (Index v : points)
            mGrid[keyOf(cellOf(s.pos[v]))].push_back(v);
    }

    /** The nearest target abreast of place k of a streamline out of from, within reach quads; kInvalid if none. */
    std::pair<Index, double> beside(const Streamline& c, size_t k, Index from, double reach) const
    {
        Index best = kInvalid;
        const glm::ivec3 at = cellOf(c.pts[k]);
        for (int x = -1; x <= 1; ++x)
            for (int y = -1; y <= 1; ++y)
                for (int z = -1; z <= 1; ++z)
                    if (const auto it = mGrid.find(keyOf(at + glm::ivec3(x, y, z))); it != mGrid.end())
                        for (Index v : it->second)
                        {
                            const glm::dvec3 d = mS.pos[v] - c.pts[k];
                            if (v == from || std::abs(glm::dot(d, c.heading[k])) > 0.35 * mSize[v] || std::abs(glm::dot(d, mS.normal[v])) > 0.3 * mSize[v])
                                continue;
                            if (const double off = glm::length(d) / mSize[v]; off < reach)
                            {
                                reach = off;
                                best = v;
                            }
                        }
        return {best, reach};
    }

private:
    glm::ivec3 cellOf(const glm::dvec3& p) const { return glm::ivec3(glm::floor(p / mCell)); }
    static uint64_t keyOf(const glm::ivec3& c)
    {
        return (uint64_t(uint32_t(c.x) & 0x1fffff) << 42) | (uint64_t(uint32_t(c.y) & 0x1fffff) << 21) | uint64_t(uint32_t(c.z) & 0x1fffff);
    }

    const Surface& mS;
    const std::vector<double>& mSize;
    double mCell = 1.0;
    std::unordered_map<uint64_t, std::vector<Index>> mGrid;
};

/**
 * Follows the field from a seed. A line that would pass a pole or a concave corner closer than most of a quad is bent
 * just enough to end there: beside it, it would only make a sliver.
 */
void aim(const Surface& s, const std::vector<double>& size, const Overlay& o, const Targets& targets, Seed& seed)
{
    constexpr double kSnap = 0.7;
    const double angle = o.slots(seed.v).angle[seed.slot];
    seed.way = o.follow(seed.v, angle, 0.0, kLongest);
    for (size_t k = 1; k < seed.way.pts.size() && seed.way.quads[k] < 25.0; ++k)
    {
        if (seed.way.quads[k] < 0.8)
            continue;
        const auto [near, off] = targets.beside(seed.way, k, seed.v, kSnap);
        if (near == kInvalid)
            continue;
        const int arrive = o.nearestSlot(near, o.angleOf(near, -seed.way.heading[k]));
        if (o.slots(near).crease[arrive] || !o.slotFree(near, arrive))
            continue;
        // The bend that brings it closest: spread over the likely range, then halved in on.
        const double most = std::min(0.35, 1.6 * off / seed.way.quads[k]);
        auto bent = [&](double bend, size_t& place) {
            Streamline way = o.follow(seed.v, angle, bend, seed.way.quads[k] + 1.5);
            double best = kInf;
            for (size_t j = 1; j < way.pts.size(); ++j)
                if (const double d = glm::distance(way.pts[j], s.pos[near]); d < best)
                {
                    best = d;
                    place = j;
                }
            return std::make_pair(best, std::move(way));
        };
        double best = kInf, bend = 0.0;
        auto attempt = [&](double t) {
            size_t place = 0;
            if (const double d = bent(t, place).first; d < best)
            {
                best = d;
                bend = t;
            }
        };
        for (int j = -12; j <= 12; ++j)
            attempt(most * j / 12.0);
        for (double step = most / 24.0; step > most / 1000.0; step *= 0.5)
        {
            const double middle = bend;
            attempt(middle - step);
            attempt(middle + step);
        }
        if (best > 0.25 * size[near])
            continue;
        size_t place = 0;
        seed.way = bent(bend, place).second;
        seed.way.pts.resize(place + 1);
        seed.way.heading.resize(place + 1);
        seed.way.edge.resize(place + 1);
        seed.way.quads.resize(place + 1);
        seed.target = near;
        return;
    }
}

/** Lays lines into cell c from points spread along its border, along the field; returns how many went in. */
int cutAlongField(const CellGraph& g, Overlay& o, int c, int round)
{
    std::vector<Seed> seeds;
    for (int h : g.cellLines[c])
    {
        std::vector<Index> p = g.lines[h >> 1].points;
        if (h & 1)
            std::reverse(p.begin(), p.end());
        if (p.size() < 3)
            continue;
        const int want = std::clamp(int(g.lines[h >> 1].quads / 4.0), 1, 6);
        for (int k = 0; k < want; ++k)
        {
            const double place = std::fmod((k + 0.5) / want + 0.17 * round, 1.0);
            const size_t i = std::clamp<size_t>(size_t(place * double(p.size())), 1, p.size() - 2);
            // Into the cell on the left: a quarter turn on from the way the border runs there.
            const int ahead = o.nearestSlot(p[i], o.slots(p[i]).ringAngle[o.ringOf(p[i], p[i + 1])]);
            const int slot = (ahead + 1) % int(o.slots(p[i]).angle.size());
            if (!o.slots(p[i]).pole && !o.slots(p[i]).crease[slot] && o.slotFree(p[i], slot))
                seeds.push_back({p[i], slot, o.follow(p[i], o.slots(p[i]).angle[slot], 0.0, kLongest), kInvalid});
        }
    }
    std::stable_sort(seeds.begin(), seeds.end(), [](const Seed& a, const Seed& b) { return a.way.quads.back() < b.way.quads.back(); });
    const int most = 4 + int(g.cellLines[c].size()) / 4;
    int made = 0;
    for (const Seed& seed : seeds)
        if (made < most && o.layThrough(seed.v, seed.slot, seed.way, 12.0))
            ++made;
    return made;
}

/** Per cell, the nodes it turns inwards at, as half-lines leaving them with the cell on their left. */
std::vector<std::vector<int>> inwardCorners(const CellGraph& g)
{
    std::vector<std::vector<int>> out(g.cells);
    for (const CellGraph::Node& node : g.nodes)
        for (size_t k = 0; k < node.out.size(); ++k)
            if (node.quarter[k] > 2 && node.out.size() > 1)
                out[g.left(node.out[k])].push_back(node.out[k]);
    return out;
}

/** Lays a line out of a corner cell c turns inwards at, along the field or bent off it when that is blocked. */
bool cutInwardCorner(const CellGraph& g, Overlay& o, int h)
{
    const CellGraph::Node& node = g.nodes[g.from(h)];
    const Slots& z = o.slots(node.v);
    const int n = int(z.angle.size()), quarters = node.quarter[g.placeOut[h]];
    const int first = o.nearestSlot(node.v, z.ringAngle[o.ringOf(node.v, g.lines[h >> 1].points[(h & 1) ? g.lines[h >> 1].points.size() - 2 : 1])]);
    // The middle slots first: they leave the fewest quarter turns either side.
    std::vector<int> slots;
    for (int k = 1; k < quarters; ++k)
        slots.push_back(k);
    std::stable_sort(slots.begin(), slots.end(), [&](int a, int b) { return std::abs(2 * a - quarters) < std::abs(2 * b - quarters); });
    for (double bend : {0.0, 0.15, -0.15, 0.35, -0.35, 0.6, -0.6})
        for (int k : slots)
        {
            const int slot = (first + k) % n;
            if (o.slotFree(node.v, slot) && !z.crease[slot] && o.lay(node.v, slot, o.follow(node.v, z.angle[slot], bend, kLongest)))
                return true;
        }
    return false;
}

/**
 * Lays the shortest runs across cell c, between its border loops when it has several; returns how many went in. Late on
 * one always does.
 */
int cutShortest(const Surface& s, const CellGraph& g, Overlay& o, int c, int round)
{
    std::unordered_map<Index, int> loopOf;
    std::vector<Index> rim;
    for (int h : g.cellLines[c])
        for (Index v : g.lines[h >> 1].points)
            if (loopOf.emplace(v, -1).second)
                rim.push_back(v);
    int loops = 0;
    for (Index r : rim)
    {
        if (loopOf[r] >= 0)
            continue;
        std::vector<Index> stack{r};
        loopOf[r] = loops;
        while (!stack.empty())
        {
            const Index x = stack.back();
            stack.pop_back();
            for (const Taken& t : o.taken(x))
                if (const auto it = loopOf.find(o.slots(x).ring[t.ring]); it != loopOf.end() && it->second < 0)
                {
                    it->second = loops;
                    stack.push_back(it->first);
                }
        }
        ++loops;
    }
    const size_t stride = std::max<size_t>(1, rim.size() / 32);
    std::vector<std::pair<double, std::vector<Index>>> runs;
    for (size_t i = size_t(round) % stride; i < rim.size(); i += stride)
    {
        const Index from = rim[i];
        std::unordered_map<Index, double> dist{{from, 0.0}};
        std::unordered_map<Index, Index> parent;
        Heap heap;
        heap.push({0.0, from});
        while (!heap.empty())
        {
            const auto [d, x] = heap.top();
            heap.pop();
            if (d > dist[x])
                continue;
            if (const auto it = loopOf.find(x); x != from && it != loopOf.end())
            {
                if (loops > 1 && it->second == loopOf[from])
                    continue;
                std::vector<Index> way{x};
                while (way.back() != from)
                    way.push_back(parent[way.back()]);
                runs.push_back({d, std::move(way)});
                break;
            }
            for (Index k = s.adjStart[x]; k < s.adjStart[x + 1]; ++k)
            {
                const Index y = s.adj[k], e = s.adjEdge[k];
                if (s.edgeFeature[e] || o.curveOfEdge()[e] >= 0 || g.cellOfTri[s.edgeTris[e][0]] != c || g.cellOfTri[s.edgeTris[e][1]] != c)
                    continue;
                const double then = d + glm::distance(s.pos[x], s.pos[y]);
                if (auto it = dist.find(y); it == dist.end() || then < it->second)
                {
                    dist[y] = then;
                    parent[y] = x;
                    heap.push({then, y});
                }
            }
        }
    }
    std::sort(runs.begin(), runs.end());
    int made = 0;
    for (const auto& [d, way] : runs)
        if (made < 2 && o.layRun(way))
            ++made;
    // Every quarter turn where a run could go is taken: the shortest is laid regardless, at the price of a pole or two.
    constexpr int kForce = 9;
    if (made == 0 && round >= kForce && !runs.empty())
    {
        o.forceRun(runs.front().second);
        ++made;
    }
    return made;
}

/**
 * Where a patch with two corners (the ones after border places `at`) takes two more: half way along each side, or both on
 * the longer one when that is much the longer, as far from its ends as leaves it as long as the other. None when it is
 * too small for any.
 */
std::vector<Index> cornersOnLens(const Surface& s, const CellGraph& g, const std::vector<std::pair<int, bool>>& border, const std::vector<size_t>& at)
{
    constexpr double kSmallest = 0.5;
    std::array<std::vector<Index>, 2> side;
    std::array<double, 2> length{0.0, 0.0}; // quads
    std::array<double, 2> span{0.0, 0.0};
    for (size_t k = 0; k < 2; ++k)
    {
        for (size_t i = (at[k] + 1) % border.size();; i = (i + 1) % border.size())
        {
            const int h = border[i].first;
            std::vector<Index> p = g.lines[h >> 1].points;
            if (h & 1)
                std::reverse(p.begin(), p.end());
            side[k].insert(side[k].end(), p.begin() + (side[k].empty() ? 0 : 1), p.end());
            length[k] += g.lines[h >> 1].quads;
            if (i == at[1 - k])
                break;
        }
        for (size_t i = 0; i + 1 < side[k].size(); ++i)
            span[k] += glm::distance(s.pos[side[k][i]], s.pos[side[k][i + 1]]);
    }
    // The inner point of side k nearest a share of the way along it.
    auto pointAt = [&](size_t k, double share) {
        double run = 0.0, off = kInf;
        Index best = kInvalid;
        for (size_t i = 1; i + 1 < side[k].size(); ++i)
        {
            run += glm::distance(s.pos[side[k][i - 1]], s.pos[side[k][i]]);
            if (const double d = std::abs(run - share * span[k]); d < off)
            {
                off = d;
                best = side[k][i];
            }
        }
        return best;
    };
    std::vector<Index> out;
    const size_t longer = length[1] > length[0] ? 1 : 0;
    if (length[1 - longer] < kSmallest)
        return out;
    if (length[longer] > 1.6 * length[1 - longer] && length[longer] > length[1 - longer] + 1.0)
    {
        const double in = 0.5 * (1.0 - length[1 - longer] / length[longer]);
        out = {pointAt(longer, in), pointAt(longer, 1.0 - in)};
    }
    else
        out = {pointAt(0, 0.5), pointAt(1, 0.5)};
    if (out[0] == kInvalid || out[1] == kInvalid || out[0] == out[1])
        out.clear();
    return out;
}

/** The chosen patches with the lines left between them run together, and corners given to round ones. */
/**
 * lensCorners, when given, gets the points two-cornered patches should have their two further corners at, per patch; those
 * already in it are used as corners where the graph has nodes there.
 */
PatchLayout readLayout(const Surface& s, const CellGraph& g, const CellJoiner& joiner, std::map<int, std::vector<Index>>* lensCorners = nullptr)
{
    PatchLayout out;
    const std::vector<int>& patchOf = joiner.patchOf();
    std::unordered_map<int, int> number;
    std::vector<int> patches;
    for (int c = 0; c < g.cells; ++c)
        if (g.cover[c])
            number[patchOf[c]] = -1;
        else if (number.emplace(patchOf[c], int(patches.size())).second)
            patches.push_back(patchOf[c]);
    out.patchOf.resize(s.tris.size());
    for (size_t t = 0; t < s.tris.size(); ++t)
        out.patchOf[t] = number.at(patchOf[g.cellOfTri[t]]);
    auto lives = [&](int h) { return g.lines[h >> 1].crease || patchOf[g.left(h)] != patchOf[g.right(h)]; };
    // The next half-line round the patch left of h, and the quarter turns the patch spans between them.
    auto turnAfter = [&](int h) {
        const CellGraph::Node& node = g.nodes[g.to(h)];
        const int n = int(node.out.size());
        int place = g.placeOut[h ^ 1], turn = 0;
        do
        {
            place = (place + n - 1) % n;
            turn += node.quarter[place];
        } while (!lives(node.out[place]));
        return std::make_pair(node.out[place], turn);
    };
    // A node stays when lines other than two meet there, or a patch has a corner there.
    std::vector<uint8_t> stays(g.nodes.size(), 0);
    for (size_t n = 0; n < g.nodes.size(); ++n)
    {
        int live = 0;
        bool corner = false;
        for (int h : g.nodes[n].out)
            if (lives(h))
            {
                ++live;
                corner = corner || turnAfter(h ^ 1).second != 2;
            }
        stays[n] = live > 0 && (live != 2 || corner);
    }
    // Corners for a patch on the cut of a half with two or fewer. None goes on the cut: a quad there would meet its own
    // mirror image along two edges. They go at even places along what lies off it, a half one in from each end, so that
    // half a disc and its mirror image get the four corners of a whole one.
    std::vector<uint8_t> given(g.nodes.size(), 0);
    auto cornersOffRim = [&](std::vector<std::pair<int, bool>>& border) {
        const size_t n = border.size();
        const auto rim = [&](size_t i) { return g.lines[border[i % n].first >> 1].rim; };
        int have = 0;
        double length = 0.0;
        for (size_t i = 0; i < n; ++i)
        {
            have += border[i].second;
            length += rim(i) ? 0.0 : g.lines[border[i].first >> 1].quads;
        }
        const int more = 4 - have;
        // Two corners stay two where a grid has no room.
        if (have == 2 && length < 3.0)
            return;
        size_t start = 0;
        while (!rim(start))
            ++start;
        std::vector<size_t> added;
        for (int k = 0; k < more; ++k)
        {
            const double want = length * (k + 0.5) / more;
            double run = 0.0, off = have == 2 ? 0.25 * length : kInf;
            size_t best = n;
            for (size_t j = 0; j < n; ++j)
            {
                const size_t i = (start + j) % n;
                run += rim(i) ? 0.0 : g.lines[border[i].first >> 1].quads;
                const double d = std::abs(run - want) + (given[g.to(border[i].first)] ? length : 0.0);
                if (!rim(i) && !rim(i + 1) && !border[i].second && std::find(added.begin(), added.end(), i) == added.end() && d < off)
                {
                    off = d;
                    best = i;
                }
            }
            if (best < n)
                added.push_back(best);
        }
        if (have == 2 && added.size() < 2)
            return;
        for (size_t i : added)
        {
            border[i].second = true;
            stays[g.to(border[i].first)] = given[g.to(border[i].first)] = 1;
        }
    };
    std::vector<std::vector<std::pair<int, bool>>> borderOf(patches.size()); // per patch: half-line, and whether a corner follows
    for (size_t p = 0; p < patches.size(); ++p)
    {
        int first = -1;
        for (int c : joiner.cellsOf(patches[p]))
            for (int h : g.cellLines[c])
                if (lives(h) && (first < 0 || h < first))
                    first = h;
        auto& border = borderOf[p];
        int h = first;
        do
        {
            const auto [next, turn] = turnAfter(h);
            border.push_back({h, turn == 1});
            h = next;
        } while (h != first && border.size() <= 2 * g.lines.size());
        // No fill has more than six corners: past that, the one between the two shortest sides becomes a bend.
        auto cornerPlaces = [&]() {
            std::vector<size_t> at;
            for (size_t i = 0; i < border.size(); ++i)
                if (border[i].second)
                    at.push_back(i);
            return at;
        };
        for (std::vector<size_t> at = cornerPlaces(); at.size() > 6; at = cornerPlaces())
        {
            std::vector<double> side(at.size(), 0.0); // up to each corner from the one before
            for (size_t k = 0; k < at.size(); ++k)
                for (size_t i = (at[(k + at.size() - 1) % at.size()] + 1) % border.size();; i = (i + 1) % border.size())
                {
                    side[k] += g.lines[border[i].first >> 1].quads;
                    if (i == at[k])
                        break;
                }
            size_t best = 0;
            for (size_t k = 0; k < at.size(); ++k)
                if (side[k] + side[(k + 1) % at.size()] < side[best] + side[(best + 1) % at.size()])
                    best = k;
            border[at[best]].second = false;
        }
        const int corners = int(std::count_if(border.begin(), border.end(), [](const auto& b) { return b.second; }));
        if (corners > 2)
            continue;
        if (std::any_of(border.begin(), border.end(), [&](const auto& b) { return g.lines[b.first >> 1].rim; }))
        {
            cornersOffRim(border);
            continue;
        }
        if (corners == 2)
        {
            // A lens: a corner half way along each side makes a grid of it, where a star would crowd its rows round two poles.
            const std::vector<size_t> at = cornerPlaces();
            if (lensCorners)
            {
                const auto known = lensCorners->find(patches[p]);
                if (known == lensCorners->end())
                    (*lensCorners)[patches[p]] = cornersOnLens(s, g, border, at);
                else
                    for (auto& [line, corner] : border)
                        if (const int n = g.to(line); !corner && std::find(known->second.begin(), known->second.end(), g.nodes[n].v) != known->second.end())
                            corner = stays[n] = true;
                continue;
            }
            std::vector<size_t> middle;
            double shorter = kInf;
            for (size_t k = 0; k < 2; ++k)
            {
                std::vector<std::pair<double, size_t>> run; // along the side after corner k
                double length = 0.0;
                for (size_t i = (at[k] + 1) % border.size();; i = (i + 1) % border.size())
                {
                    length += g.lines[border[i].first >> 1].quads;
                    if (i == at[1 - k])
                        break;
                    run.push_back({length, i});
                }
                size_t best = border.size();
                double off = 0.3 * length;
                for (const auto& [x, i] : run)
                    if (const double d = std::abs(x - 0.5 * length); d < off)
                    {
                        off = d;
                        best = i;
                    }
                shorter = std::min(shorter, length);
                if (best < border.size())
                    middle.push_back(best);
            }
            const bool grid = middle.size() == 2 && shorter > 2.0;
            out.lenses += !grid && !cornersOnLens(s, g, border, at).empty();
            if (grid)
                for (size_t i : middle)
                {
                    border[i].second = true;
                    stays[g.to(border[i].first)] = 1;
                }
            continue;
        }
        // A round patch: corners at the nodes nearest four even places round it, from the one it has.
        double around = 0.0, from = 0.0;
        for (const auto& [x, corner] : border)
        {
            around += g.lines[x >> 1].quads;
            if (corner)
                from = around;
        }
        for (int k = corners; k < 4; ++k)
        {
            const double want = std::fmod(from + around * k / 4.0, around);
            double run = 0.0, off = kInf;
            size_t best = border.size();
            for (size_t i = 0; i < border.size(); ++i)
            {
                run += g.lines[border[i].first >> 1].quads;
                if (const double d = std::abs(std::remainder(run - want, around)); !border[i].second && d < off)
                {
                    off = d;
                    best = i;
                }
            }
            if (best < border.size())
            {
                border[best].second = true;
                stays[g.to(border[best].first)] = 1;
            }
        }
    }
    std::vector<int> lineOf(2 * g.lines.size(), -1);
    std::vector<uint8_t> back(2 * g.lines.size(), 0);
    auto walk = [&](int h) {
        PatchLayout::Line line;
        line.crease = g.lines[h >> 1].crease;
        line.rim = g.lines[h >> 1].rim;
        while (h >= 0)
        {
            std::vector<Index> p = g.lines[h >> 1].points;
            if (h & 1)
                std::reverse(p.begin(), p.end());
            line.points.insert(line.points.end(), p.begin() + (line.points.empty() ? 0 : 1), p.end());
            line.crease = line.crease && g.lines[h >> 1].crease;
            lineOf[h] = lineOf[h ^ 1] = int(out.lines.size());
            back[h ^ 1] = 1;
            const int n = g.to(h), came = h ^ 1;
            h = -1;
            if (!stays[n])
                for (int x : g.nodes[n].out)
                    if (lives(x) && x != came)
                        h = x;
        }
        out.lines.push_back(std::move(line));
    };
    for (size_t n = 0; n < g.nodes.size(); ++n)
        if (stays[n])
            for (int h : g.nodes[n].out)
                if (lives(h) && lineOf[h] < 0)
                    walk(h);
    // A loop no other line meets keeps one node.
    for (int h = 0; h < 2 * int(g.lines.size()); h += 2)
        if (lives(h) && lineOf[h] < 0)
        {
            stays[g.from(h)] = 1;
            walk(h);
        }
    out.borders.resize(patches.size());
    for (size_t p = 0; p < patches.size(); ++p)
    {
        const auto& border = borderOf[p];
        size_t start = 0;
        while (start < border.size() && !stays[g.to(border[start].first)])
            ++start;
        for (size_t k = 1; k <= border.size(); ++k)
        {
            const auto& [h, corner] = border[(start + k) % border.size()];
            if (!stays[g.to(h)])
                continue;
            out.borders[p].lines.push_back({lineOf[h], back[h] != 0});
            out.borders[p].cornerAfter.push_back(corner);
        }
    }
    return out;
}
} // namespace

PatchLayout layOutPatches(const Surface& s, const std::vector<glm::dvec3>& field, const std::vector<double>& size, const std::vector<uint8_t>& cover,
                          const LayoutChoice& choice)
{
    LILA_ZONE();

    const auto began = std::chrono::steady_clock::now();
    auto lap = [&](const char* what) {
        if (layoutLogging())
            std::fprintf(stderr, "layout: %.2fs after %s\n", std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count(), what);
    };
    PatchLayout out;
    if (std::any_of(s.edgeTriCount.begin(), s.edgeTriCount.end(), [](uint8_t n) { return n != 2; }))
    {
        out.error = "the working triangles aren't closed";
        return out;
    }
    Overlay o(s, field, size, cover);
    if (!o.closed())
    {
        out.error = "the working triangles pinch at a point";
        return out;
    }
    // Each pole on a point of its triangle no crease has. One with no such point is left to the patch it falls in.
    std::vector<FieldSingularity> turns = fieldSingularities(s, field);
    std::erase_if(turns, [&](const FieldSingularity& p) { return o.covered(p.tri); });
    const std::vector<FieldSingularity> poles = cancelClosePoles(s, turns, size, 1.0);
    // Nor does one in a strip narrower than a quad mean anything: no row of quads there has room to turn.
    const std::vector<double> widths = sheetWidths(s, size);
    std::vector<Index> targetPoints;
    for (const FieldSingularity& p : poles)
    {
        if (widths[p.tri] < 0.9)
            continue;
        const int count = 4 - p.index;
        Index at = kInvalid;
        for (Index v : s.tris[p.tri])
            if (at == kInvalid && !o.onCrease(v) && !o.slots(v).pole && int(o.slots(v).ring.size()) >= count)
                at = v;
        if (at == kInvalid || count < 1 || count > 8)
            continue;
        o.addPole(at, poleDirections(s, field, p.tri, count));
        targetPoints.push_back(at);
    }
    const size_t usedPoles = targetPoints.size();
    // Seeds: every way out of a pole, and every quarter turn between creases more than a half turn apart.
    std::vector<Seed> seeds;
    for (Index v = 0; v < s.vertexCount(); ++v)
    {
        if (o.inCover(v))
            continue;
        const Slots& z = o.slots(v);
        const int n = int(z.angle.size());
        if (z.pole && !o.onCrease(v))
            for (int k = 0; k < n; ++k)
                seeds.push_back({v, k, {}, kInvalid});
        if (!o.onCrease(v))
            continue;
        const size_t before = seeds.size();
        for (int k = 0; k < n; ++k)
        {
            if (!z.crease[k])
                continue;
            int span = 1;
            while (!z.crease[(k + span) % n])
                ++span;
            for (int j = 1; span > 2 && j < span; ++j)
                seeds.push_back({v, (k + j) % n, {}, kInvalid});
        }
        if (seeds.size() > before)
            targetPoints.push_back(v);
    }
    const Targets targets(s, size, targetPoints);
    for (Seed& seed : seeds)
        aim(s, size, o, targets, seed);
    // The ones ending on a pole or corner first, then the shortest first.
    std::stable_sort(seeds.begin(), seeds.end(), [](const Seed& a, const Seed& b) {
        const bool ta = a.target != kInvalid, tb = b.target != kInvalid;
        return ta != tb ? ta : a.way.quads.back() < b.way.quads.back();
    });
    int joined = 0, laid = 0, blocked = 0;
    for (Seed& seed : seeds)
    {
        if (!o.slotFree(seed.v, seed.slot))
            continue;
        if (seed.target != kInvalid)
        {
            if (o.lay(seed.v, seed.slot, seed.way, seed.target))
            {
                ++joined;
                continue;
            }
            seed.way = o.follow(seed.v, o.slots(seed.v).angle[seed.slot], 0.0, kLongest);
        }
        ++(o.lay(seed.v, seed.slot, seed.way) ? laid : blocked);
    }
    lap("curves");
    // Cells that aren't discs are cut until none is left: along the field while that goes in, else the shortest way.
    CellGraph g;
    int cuts = 0, shortest = 0, inwardCuts = 0, enriching = 0, enriched = 0;
    for (int round = 0;; ++round)
    {
        Budget::checkpoint();
        g = buildCells(s, size, o);
        const std::vector<uint8_t> bad = brokenCells(s, g, o);
        const int count = int(std::count(bad.begin(), bad.end(), uint8_t(1)));
        if (layoutLogging())
            std::fprintf(stderr, "layout: round %d, %d cells, %d not discs\n", round, g.cells, count);
        // A corner turning inwards can't be filled: a line leaves it, now that the others are there to end on.
        const std::vector<std::vector<int>> inward = inwardCorners(g);
        int turned = 0;
        for (int c = 0; c < g.cells && round < 6; ++c)
            for (int h : inward[c])
                turned += cutInwardCorner(g, o, h);
        inwardCuts += turned;
        if (count == 0 && turned == 0)
        {
            // A cell that would stretch its quads badly, or is large, gets more lines across it for the joining to choose
            // from: where the field has few poles, few lines came of them.
            if (++enriched > 2)
                break;
            CellJoiner alone(g, choice);
            int more = 0;
            for (int c = 0; c < g.cells; ++c)
                if (!g.cover[c] && g.cellQuads[c] > 4.0 && (alone.evaluate({c}).cost > 1.5 || g.cellQuads[c] > 60.0))
                    more += cutAlongField(g, o, c, enriched);
            enriching += more;
            if (more == 0)
                break;
            continue;
        }
        if (round == 16)
        {
            if (layoutLogging())
                for (int c = 0; c < g.cells; ++c)
                    if (bad[c])
                    {
                        std::fprintf(stderr, "layout: cell %d of %ld triangles, %.2f quads:", c, long(std::count(g.cellOfTri.begin(), g.cellOfTri.end(), c)), g.cellQuads[c]);
                        for (int h : g.cellLines[c])
                            std::fprintf(stderr, " [%u>%u %zu%s%s q%d]", unsigned(g.nodes[g.from(h)].v), unsigned(g.nodes[g.to(h)].v), g.lines[h >> 1].points.size(),
                                         g.lines[h >> 1].crease ? "c" : "", g.right(h) == c ? " self" : "", g.nodes[g.from(h)].quarter[g.placeOut[h]]);
                        std::fprintf(stderr, "\n");
                    }
            // A crease with one of these cells on both sides only gets in the way.
            for (size_t e = 0; e < s.edges.size(); ++e)
                if (const int c = g.cellOfTri[s.edgeTris[e][0]]; s.edgeFeature[e] && bad[c] && g.cellOfTri[s.edgeTris[e][1]] == c)
                    out.blocking.push_back(Index(e));
            out.error = std::to_string(count) + " cells of the layout can't be cut into discs";
            return out;
        }
        for (int c = 0; c < g.cells; ++c)
        {
            if (!bad[c])
                continue;
            const int along = round < 8 ? cutAlongField(g, o, c, round) : 0;
            cuts += along;
            if (along == 0)
                shortest += cutShortest(s, g, o, c, round);
        }
    }
    // Every cell gets nodes enough for four corners, should it stay a patch by itself and be round.
    std::vector<Index> extra;
    for (int round = 0; round < 3; ++round)
    {
        const size_t before = extra.size();
        for (int c = 0; c < g.cells; ++c)
            if (g.cellLines[c].size() < 6 && !g.cover[c])
                for (int h : g.cellLines[c])
                    if (const std::vector<Index>& p = g.lines[h >> 1].points; p.size() > 2)
                        extra.push_back(p[p.size() / 2]);
        if (extra.size() == before)
            break;
        std::sort(extra.begin(), extra.end());
        extra.erase(std::unique(extra.begin(), extra.end()), extra.end());
        g = buildCells(s, size, o, extra);
    }
    lap("cuts");
    CellJoiner joiner(g, choice);
    const double apart = joiner.total();
    std::vector<int> all(g.cells);
    for (int c = 0; c < g.cells; ++c)
        all[c] = c;
    joiner.join(all, 0.0);
    const double greedy = joiner.total();
    lap("joining");
    // Round after round over the costly patches, until a few rounds find little.
    int better = 0, tries = 0;
    for (int round = 0, idle = 0; round < 24 && idle < 3; ++round)
    {
        Budget::checkpoint();
        const double before = joiner.total();
        for (int c : joiner.costly())
        {
            better += joiner.retry(joiner.patchOf()[c], 3 + (round + tries) % 6, 0.4 + 0.8 * (tries % 3));
            ++tries;
        }
        idle = joiner.total() > 0.995 * before ? idle + 1 : 0;
    }
    lap("retries");
    if (layoutLogging())
    {
        int inward = 0;
        std::array<int, 9> byCorners{};
        for (int p = 0; p < g.cells; ++p)
            if (!joiner.cellsOf(p).empty())
            {
                const Shape shape = joiner.evaluate(joiner.cellsOf(p));
                ++byCorners[std::min<size_t>(8, shape.sides.size())];
                inward += shape.inward;
            }
        std::vector<std::pair<double, int>> worst;
        for (int p = 0; p < g.cells; ++p)
            if (!joiner.cellsOf(p).empty())
                worst.push_back({joiner.evaluate(joiner.cellsOf(p)).cost, p});
        std::sort(worst.rbegin(), worst.rend());
        for (size_t k = 0; k < std::min<size_t>(12, worst.size()); ++k)
        {
            const Shape shape = joiner.evaluate(joiner.cellsOf(worst[k].second));
            glm::dvec3 at(0.0);
            double quads = 0.0;
            for (int c : joiner.cellsOf(worst[k].second))
            {
                quads += g.cellQuads[c];
                at = s.pos[g.nodes[g.from(g.cellLines[c][0])].v];
            }
            std::fprintf(stderr, "layout: worst %.1f at %.2f %.2f %.2f, %zu cells, %.1f quads, %d inward, sides", shape.cost, at.x, at.y, at.z,
                         joiner.cellsOf(worst[k].second).size(), quads, shape.inward);
            for (double x : shape.sides)
                std::fprintf(stderr, " %.1f", x);
            std::fprintf(stderr, "\n");
        }
        std::fprintf(stderr, "layout: %zu poles (%zu used), %zu seeds, %d joined up, %d laid, %d blocked, %d cuts, %d shortest, %d out of inward corners, %d across poor cells\n", poles.size(), usedPoles,
                     seeds.size(), joined, laid, blocked, cuts, shortest, inwardCuts, enriching);
        std::fprintf(stderr, "layout: cost %.1f apart, %.1f greedy, %.1f after %d retries (%d better), %d inward, corners", apart, greedy, joiner.total(),
                     tries, better, inward);
        for (int k = 0; k < 9; ++k)
            std::fprintf(stderr, " %d:%d", k, byCorners[k]);
        std::fprintf(stderr, "\n");
    }
    if (!choice.gridLenses)
        return readLayout(s, g, joiner);
    std::map<int, std::vector<Index>> lensCorners;
    readLayout(s, g, joiner, &lensCorners);
    for (const auto& [patch, points] : lensCorners)
        extra.insert(extra.end(), points.begin(), points.end());
    std::sort(extra.begin(), extra.end());
    extra.erase(std::unique(extra.begin(), extra.end()), extra.end());
    // More nodes leave the cells and their numbers as they are.
    const CellGraph noded = buildCells(s, size, o, extra);
    return readLayout(s, noded, joiner, &lensCorners);
}
} // namespace lila::retopo::detail
