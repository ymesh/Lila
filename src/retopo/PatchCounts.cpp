#include "retopo/PatchCounts.h"

#include "core/Profile.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <queue>
#include <utility>

namespace lila::retopo::detail
{
namespace
{
constexpr double kNever = 1e9;

/**
 * Counts change along walks: a walk crosses from patch to patch over their shared lines and changes each line it crosses
 * by one, so every patch it passes through keeps an even total. The counts start rounded, patches with odd totals are
 * joined in pairs by the cheapest walks, and then closed walks that lower the cost are taken while there are any.
 */
class Counter
{
public:
    Counter(const std::vector<CountedLine>& lines, const std::vector<CountedPatch>& patches, const std::vector<char>& fixedNode, double mismatch)
        : mMismatch(mismatch), mLines(lines), mPatches(patches), mFixed(fixedNode), mCount(lines.size()), mUse(lines.size())
    {
        for (size_t a = 0; a < lines.size(); ++a)
        {
            mCount[a] = std::max({lines[a].fewest, lines[a].least, int(std::lround(lines[a].quads))});
            mUse[a] = {Use{-1, -1}, Use{-1, -1}};
        }
        mTotals.resize(patches.size());
        for (size_t p = 0; p < patches.size(); ++p)
        {
            for (size_t k = 0; k < patches[p].sides.size(); ++k)
                for (int a : patches[p].sides[k])
                    (mUse[a][0].patch < 0 ? mUse[a][0] : mUse[a][1]) = {int(p), int(k)};
            retotal(int(p));
        }
        for (size_t a = 0; a < lines.size(); ++a)
            if (mUse[a][0].patch >= 0 && mUse[a][1].patch < 0)
                mOpen.push_back(int(a));
    }

    std::vector<int> run()
    {
        pairOdd();
        int walks = 0;
        // A walk that crosses a patch twice costs other than its steps say, so the search can miss ones that pay: before
        // it gives up it looks again with the steps' costs shaken.
        constexpr int kGiveUp = 24;
        for (int round = 0, idle = 0; round < 4000 && idle < kGiveUp; ++round)
        {
            const int took = improve(idle == 0 ? 0.0 : 0.05 * (1 + idle % 6));
            walks += took;
            idle = took > 0 ? 0 : idle + 1;
        }
        if (std::getenv("LILA_STAGE_LOG"))
        {
            double patchSum = 0.0, lineSum = 0.0;
            int unequal = 0, vanished = 0;
            for (size_t p = 0; p < mPatches.size(); ++p)
            {
                const double c = patchCost(mTotals[p]);
                patchSum += c;
                unequal += c > 0.0;
                if (c >= 100.0 || odd(int(p)))
                {
                    std::fprintf(stderr, "counts: patch %zu can't be filled, sides", p);
                    for (size_t k = 0; k < mTotals[p].size(); ++k)
                    {
                        double quads = 0.0;
                        for (int a : mPatches[p].sides[k])
                            quads += mLines[a].quads;
                        std::fprintf(stderr, " %d (%.2f in %zu)", mTotals[p][k], quads, mPatches[p].sides[k].size());
                    }
                    std::fprintf(stderr, "\n");
                }
            }
            for (size_t a = 0; a < mLines.size(); ++a)
            {
                lineSum += lineCost(int(a), mCount[a]);
                vanished += mCount[a] == 0;
            }
            std::fprintf(stderr, "counts: %zu lines, %zu patches, %d walks, stretch %.1f, patches %.1f (%d not regular), %d lines vanished\n", mLines.size(),
                         mPatches.size(), walks, lineSum, patchSum, unequal, vanished);
        }
        return mCount;
    }

private:
    /** When a walk is taken: only if it pays, or unless it leaves a patch nothing fills, or whatever it does. */
    enum class Take
    {
        IfCheaper,
        IfFillable,
        Regardless,
    };

    struct Use
    {
        int patch, side;
    };

    void retotal(int p)
    {
        mTotals[p].assign(mPatches[p].sides.size(), 0);
        for (size_t k = 0; k < mPatches[p].sides.size(); ++k)
            for (int a : mPatches[p].sides[k])
                mTotals[p][k] += mCount[a];
    }

    double lineCost(int a, int n) const
    {
        const CountedLine& l = mLines[a];
        if (n < 0 || (n == 0 && !l.mayVanish))
            return kNever;
        double cost = n < l.least ? 10.0 * (l.least - n) * (l.least - n) : 0.0;
        if (n > 0 && n < l.fewest)
            cost += 500.0 * (l.fewest - n);
        if (n == 0)
            return cost + l.depth * l.quads * l.quads;
        const double q = std::max(l.quads, 0.05), r = std::log(n / q);
        return cost + l.depth * q * r * r;
    }

    /** The poles a patch's fill needs beyond its own corners', and far more for sides nothing fills. */
    double patchCost(const std::vector<int>& n) const
    {
        const int m = int(n.size());
        double cost = 0.0;
        int total = 0, fewest = 1 << 20;
        for (int x : n)
        {
            if (x < 1)
                cost += 500.0 * (1 - x);
            total += x;
            fewest = std::min(fewest, x);
        }
        if (total < 4)
            cost += 200.0;
        if (m == 4)
        {
            const int off = std::abs(n[0] - n[2]) + std::abs(n[1] - n[3]);
            if (off > 0)
                cost += mMismatch * off + (fewest == 1 ? 3.0 * off : 0.0);
            return cost;
        }
        auto at = [&](int i) { return n[((i % m) + m) % m]; };
        for (int i = 0; i < m; ++i)
        {
            int twice = 2;
            if (m == 2)
                twice = at(i + 1);
            else if (m == 3)
                twice = at(i + 1) + at(i + 2) - at(i);
            else if (m == 5)
                twice = at(i + 1) - at(i + 3) + at(i) - at(i + 2) + at(i + 4);
            else if (m == 6)
                twice = at(i + 1) - at(i + 3) + at(i + 5);
            if (twice < 2)
                cost += 0.67 * mMismatch * (2 - twice);
            else if (twice % 2 != 0)
                cost += 0.6 * mMismatch;
        }
        return cost;
    }

    double patchDelta(int p, int sideA, int da, int sideB, int db) const
    {
        const double before = patchCost(mTotals[p]);
        std::vector<int>& n = mScratch;
        n = mTotals[p];
        n[sideA] += da;
        n[sideB] += db;
        return patchCost(n) - before;
    }

    /** Applies a walk's changes if they lower the cost truly; a walk may pass a patch twice, which its steps can't see. */
    bool apply(const std::vector<std::pair<int, int>>& steps, Take take)
    {
        std::vector<int> touched, lines;
        for (const auto& [a, d] : steps)
        {
            lines.push_back(a);
            for (const Use& u : mUse[a])
                if (u.patch >= 0)
                    touched.push_back(u.patch);
        }
        auto tidy = [](std::vector<int>& v) {
            std::sort(v.begin(), v.end());
            v.erase(std::unique(v.begin(), v.end()), v.end());
        };
        tidy(touched);
        tidy(lines);
        auto cost = [&]() {
            double sum = 0.0;
            for (int p : touched)
                sum += patchCost(mTotals[p]);
            for (int a : lines)
                sum += lineCost(a, mCount[a]);
            return sum;
        };
        const double before = cost();
        std::vector<int> kept;
        for (int a : lines)
            kept.push_back(mCount[a]);
        for (const auto& [a, d] : steps)
            mCount[a] += d;
        for (int p : touched)
            retotal(p);
        const bool sane = std::all_of(lines.begin(), lines.end(), [&](int a) { return mCount[a] >= 0; }) && !joinsFixed(lines);
        const double after = sane ? cost() : kNever;
        if (take == Take::Regardless || (sane && (take == Take::IfFillable ? after < before + 100.0 : after < before - 1e-7)))
            return true;
        for (size_t i = 0; i < lines.size(); ++i)
            mCount[lines[i]] = kept[i];
        for (int p : touched)
            retotal(p);
        return false;
    }

    /** Whether vanished lines join two fixed nodes, starting from the ones just changed. */
    bool joinsFixed(const std::vector<int>& changed)
    {
        if (mAtNode.empty())
        {
            mAtNode.resize(mFixed.size());
            for (size_t a = 0; a < mLines.size(); ++a)
                for (int n : mLines[a].node)
                    mAtNode[n].push_back(int(a));
        }
        for (int a : changed)
        {
            if (mCount[a] != 0)
                continue;
            std::vector<int> reach{mLines[a].node[0]};
            int fixed = 0;
            for (size_t k = 0; k < reach.size(); ++k)
            {
                fixed += mFixed[reach[k]] != 0;
                for (int b : mAtNode[reach[k]])
                    if (mCount[b] == 0)
                        for (int n : mLines[b].node)
                            if (std::find(reach.begin(), reach.end(), n) == reach.end())
                                reach.push_back(n);
            }
            if (fixed > 1)
                return true;
        }
        return false;
    }

    // A state is a line just changed by one up or down on the way into one of its two patches.
    int state(int line, int end, int up) const { return 4 * line + 2 * end + up; }

    /**
     * The state of a walk that has left over a line only one patch has: it may come back in over any other, as nothing
     * there keeps count.
     */
    int outside() const { return 4 * int(mLines.size()); }

    template <class F>
    void eachStep(int st, F&& f) const
    {
        if (st == outside())
        {
            for (int b : mOpen)
                for (int up = 0; up < 2; ++up)
                    if (const double change = lineCost(b, mCount[b] + (up ? 1 : -1)) - lineCost(b, mCount[b]); change < 1e6)
                        f(state(b, 0, up), change);
            return;
        }
        const int a = st >> 2, end = (st >> 1) & 1, da = (st & 1) ? 1 : -1;
        const Use in = mUse[a][end];
        if (in.patch < 0)
        {
            f(outside(), 0.0);
            return;
        }
        const auto& sides = mPatches[in.patch].sides;
        for (int k = 0; k < int(sides.size()); ++k)
            for (int up = 0; up < 2; ++up)
            {
                const double through = patchDelta(in.patch, in.side, da, k, up ? 1 : -1);
                if (through > 100.0)
                    continue;
                for (int b : sides[k])
                {
                    if (b == a)
                        continue;
                    const double change = lineCost(b, mCount[b] + (up ? 1 : -1)) - lineCost(b, mCount[b]);
                    if (change > 1e6)
                        continue;
                    f(state(b, mUse[b][0].patch == in.patch ? 1 : 0, up), through + change);
                }
            }
    }

    bool odd(int p) const
    {
        int sum = 0;
        for (int x : mTotals[p])
            sum += x;
        return sum % 2 != 0;
    }

    void pairOdd()
    {
        const int states = 4 * int(mLines.size()) + (mOpen.empty() ? 0 : 1);
        for (int p0 = 0; p0 < int(mPatches.size()); ++p0)
        {
            if (!odd(p0))
                continue;
            std::vector<double> dist(states, kNever);
            std::vector<int> parent(states, -1);
            using Item = std::pair<double, int>;
            std::priority_queue<Item, std::vector<Item>, std::greater<>> heap;
            for (const auto& side : mPatches[p0].sides)
                for (int a : side)
                    for (int up = 0; up < 2; ++up)
                    {
                        const double change = lineCost(a, mCount[a] + (up ? 1 : -1)) - lineCost(a, mCount[a]);
                        const int st = state(a, mUse[a][0].patch == p0 ? 1 : 0, up);
                        const double d = std::max(change, 0.0) + 0.02;
                        if (change < 1e6 && d < dist[st])
                        {
                            dist[st] = d;
                            heap.push({d, st});
                        }
                    }
            int found = -1;
            while (!heap.empty() && found < 0)
            {
                const auto [d, st] = heap.top();
                heap.pop();
                if (d > dist[st])
                    continue;
                if (st == outside())
                {
                    found = st;
                    break;
                }
                const int into = mUse[st >> 2][(st >> 1) & 1].patch;
                if (into >= 0 && into != p0 && odd(into))
                {
                    found = st;
                    break;
                }
                eachStep(st, [&](int next, double w) {
                    const double then = d + std::max(w, 0.0) + 0.02;
                    if (then < dist[next])
                    {
                        dist[next] = then;
                        parent[next] = st;
                        heap.push({then, next});
                    }
                });
            }
            if (found < 0)
                continue;
            std::vector<std::pair<int, int>> steps;
            for (int st = found == outside() ? parent[found] : found; st >= 0; st = parent[st])
                steps.push_back({st >> 2, (st & 1) ? 1 : -1});
            if (!apply(steps, Take::IfFillable))
            {
                // Upwards only never leaves a line without an edge.
                for (auto& [a, d] : steps)
                    d = 1;
                apply(steps, Take::Regardless);
            }
        }
    }

    /** Looks for closed walks that lower the cost and takes the ones that do; returns how many. */
    int improve(double shake)
    {
        const int states = 4 * int(mLines.size()) + (mOpen.empty() ? 0 : 1);
        std::vector<double> dist(states, 0.0);
        std::vector<int> parent(states, -1);
        std::vector<std::vector<std::pair<int, double>>> steps(states);
        for (int st = 0; st < states; ++st)
            eachStep(st, [&](int next, double w) { steps[st].push_back({next, w + (shake > 0.0 ? shake * (random() - 0.5) : 0.0)}); });
        int took = 0;
        std::vector<char> busy(mPatches.size(), 0);
        for (int pass = 0; pass < 40; ++pass)
        {
            bool changed = false;
            for (int st = 0; st < states; ++st)
                for (const auto& [next, w] : steps[st])
                    if (dist[st] + w < dist[next] - 1e-7)
                    {
                        dist[next] = dist[st] + w;
                        parent[next] = st;
                        changed = true;
                    }
            if (!changed)
                break;
            if (pass % 3 != 2)
                continue;
            // Cycles among the parents are walks that pay.
            std::vector<int> mark(states, -1);
            for (int s0 = 0; s0 < states; ++s0)
            {
                int st = s0;
                while (st >= 0 && mark[st] < 0)
                {
                    mark[st] = s0;
                    st = parent[st];
                }
                if (st < 0 || mark[st] != s0)
                    continue;
                std::vector<std::pair<int, int>> walk;
                std::vector<int> through;
                bool clear = true;
                int at = st;
                do
                {
                    if (at == outside())
                    {
                        at = parent[at];
                        continue;
                    }
                    walk.push_back({at >> 2, (at & 1) ? 1 : -1});
                    for (const Use& u : mUse[at >> 2])
                        if (u.patch >= 0)
                        {
                            clear = clear && !busy[u.patch];
                            through.push_back(u.patch);
                        }
                    at = parent[at];
                } while (at != st);
                if (clear && apply(walk, Take::IfCheaper))
                {
                    ++took;
                    for (int p : through)
                        busy[p] = 1;
                }
            }
            if (took > 0)
                break;
        }
        return took;
    }

    double random()
    {
        mRandom = mRandom * 6364136223846793005ull + 1442695040888963407ull;
        return double(mRandom >> 33) / double(uint64_t(1) << 31);
    }

    uint64_t mRandom = 11;
    double mMismatch;
    const std::vector<CountedLine>& mLines;
    const std::vector<CountedPatch>& mPatches;
    const std::vector<char>& mFixed;
    std::vector<int> mCount;
    std::vector<std::array<Use, 2>> mUse;
    std::vector<int> mOpen; // lines only one patch has
    std::vector<std::vector<int>> mTotals;
    std::vector<std::vector<int>> mAtNode;
    mutable std::vector<int> mScratch;
};
} // namespace

std::vector<int> solveLineCounts(const std::vector<CountedLine>& lines, const std::vector<CountedPatch>& patches, const std::vector<char>& fixedNode,
                                double mismatch)
{
    LILA_ZONE();

    return Counter(lines, patches, fixedNode, mismatch).run();
}
} // namespace lila::retopo::detail
