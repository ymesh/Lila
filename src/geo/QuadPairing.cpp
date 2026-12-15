#include "geo/QuadPairing.h"

#include "core/Profile.h"

#include <glm/gtc/constants.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <numeric>

namespace lila::geo::detail
{
namespace
{
constexpr double kTriangleCost = 3.0;
constexpr double kValenceCost = 0.6;
constexpr int kMaxValenceError = 3;
constexpr double kMinGain = 1e-6;
/** A pass of longer chains that could take more steps than this is skipped. */
constexpr size_t kMaxDeepSteps = 4'000'000;

/** The pairing as a matching between triangles, improved by re-pairing chains of them while that lowers the cost. */
class TrianglePairing
{
public:
    TrianglePairing(const Mesh& mesh, const std::vector<QuadCandidate>& candidates) : mCandidates(candidates)
    {
        mOptions.resize(mesh.faceCapacity(), {kInvalid, kInvalid, kInvalid});
        mMatch.resize(mesh.faceCapacity(), kInvalid);
        mVisited.resize(mesh.faceCapacity(), 0);
        mTarget.resize(mesh.pointCapacity(), 4);
        mValence.resize(mesh.pointCapacity(), 0);
        for (Index i = 0; i < Index(candidates.size()); ++i)
        {
            mEnds.push_back({mesh.edgePoint(candidates[i].edge, 0), mesh.edgePoint(candidates[i].edge, 1)});
            for (Index f : candidates[i].faces)
                *std::find(mOptions[f].begin(), mOptions[f].end(), kInvalid) = i;
        }
        setTargets(mesh);
    }

    std::vector<Index> solve()
    {
        std::vector<Index> work(mCandidates.size());
        std::iota(work.begin(), work.end(), Index(0));
        std::stable_sort(work.begin(), work.end(), [&](Index a, Index b) { return mCandidates[a].shape < mCandidates[b].shape; });
        for (Index i : work)
            if (mMatch[mCandidates[i].faces[0]] == kInvalid && mMatch[mCandidates[i].faces[1]] == kInvalid)
                toggle(i);
        // Few defects are left once short chains stop helping, so longer ones are affordable then.
        constexpr std::array<std::pair<int, int>, 3> kEffort = {{{64, 24}, {512, 64}, {4096, 160}}};
        size_t level = 0;
        for (int pass = 0; pass < 24 && level < kEffort.size(); ++pass)
        {
            work = besideDefects();
            if (level > 0 && work.size() * size_t(kEffort[level].first) > kMaxDeepSteps)
                break;
            bool improved = false;
            for (Index i : work)
                improved |= improve(i, kEffort[level].first, kEffort[level].second);
            if (!improved)
                ++level;
        }
        std::vector<Index> out;
        for (Index i = 0; i < Index(mCandidates.size()); ++i)
            if (matched(i))
                out.push_back(mCandidates[i].edge);
        return out;
    }

private:
    /** Inside, 4 edges per vertex. On a border, what its angle takes at 90 degrees per face. */
    void setTargets(const Mesh& mesh)
    {
        std::vector<double> angle(mesh.pointCapacity(), 0.0);
        std::vector<uint8_t> border(mesh.pointCapacity(), 0);
        for (Index e = 0; e < mesh.edgeCapacity(); ++e)
        {
            if (!mesh.edgeValid(e))
                continue;
            const bool open = !mesh.isManifoldEdge(e);
            for (int k = 0; k < 2; ++k)
            {
                ++mValence[mesh.edgePoint(e, k)];
                border[mesh.edgePoint(e, k)] |= uint8_t(open);
            }
        }
        for (Index f = 0; f < mesh.faceCapacity(); ++f)
        {
            if (!mesh.faceValid(f))
                continue;
            const Index first = mesh.faceCorner(f);
            Index c = first;
            do
            {
                const Index p = mesh.cornerPoint(c);
                const glm::dvec3 a = mesh.position(mesh.cornerPoint(mesh.cornerNext(c))) - mesh.position(p);
                const glm::dvec3 b = mesh.position(mesh.cornerPoint(mesh.cornerPrev(c))) - mesh.position(p);
                angle[p] += std::atan2(glm::length(glm::cross(a, b)), glm::dot(a, b));
                c = mesh.cornerNext(c);
            } while (c != first);
        }
        for (Index p = 0; p < mesh.pointCapacity(); ++p)
            if (border[p])
                mTarget[p] = 1 + std::max(1, int(std::lround(angle[p] / glm::half_pi<double>())));
    }

    bool matched(Index i) const { return mMatch[mCandidates[i].faces[0]] == i; }
    int valenceError(Index p) const { return std::min(std::abs(mValence[p] - mTarget[p]), kMaxValenceError); }
    Index across(Index i, Index f) const { return mCandidates[i].faces[mCandidates[i].faces[0] == f ? 1 : 0]; }

    /** Joins or parts candidate i's triangles and returns the change in cost. */
    double toggle(Index i)
    {
        const bool on = !matched(i);
        double delta = (on ? 1.0 : -1.0) * (mCandidates[i].shape - 2.0 * kTriangleCost);
        for (Index p : mEnds[i])
        {
            const int before = valenceError(p);
            mValence[p] += on ? -1 : 1;
            delta += kValenceCost * (valenceError(p) - before);
        }
        for (Index f : mCandidates[i].faces)
            mMatch[f] = on ? i : kInvalid;
        return delta;
    }

    double push(Index i)
    {
        mLog.push_back(i);
        return toggle(i);
    }

    void rollback(size_t size)
    {
        while (mLog.size() > size)
        {
            toggle(mLog.back());
            mLog.pop_back();
        }
    }

    /** Joins i, parting what its triangles were joined to, and returns the change in cost. The parted triangles go on loose. */
    double force(Index i, std::vector<Index>& loose)
    {
        double delta = 0.0;
        for (Index f : mCandidates[i].faces)
            if (const Index old = mMatch[f]; old != kInvalid)
            {
                loose.push_back(across(old, f));
                delta += push(old);
            }
        return delta + push(i);
    }

    /** Depth first over the ways to re-pair the loose triangles, keeping the cheapest state met. */
    void search(std::vector<Index> loose, double delta, int depth)
    {
        std::erase_if(loose, [&](Index f) { return mMatch[f] != kInvalid; });
        if (delta < mBest - kMinGain)
        {
            mBest = delta;
            mBestLog = mLog;
        }
        if (loose.empty() || depth == 0)
            return;
        const Index f = loose.back();
        loose.pop_back();
        std::array<std::pair<double, Index>, 3> moves;
        size_t count = 0;
        for (Index i : mOptions[f])
        {
            if (i == kInvalid || mVisited[across(i, f)])
                continue;
            const size_t mark = mLog.size();
            std::vector<Index> freed;
            moves[count++] = {force(i, freed), i};
            rollback(mark);
        }
        std::sort(moves.begin(), moves.begin() + count);
        for (size_t k = 0; k < count && mBudget > 0; ++k)
        {
            --mBudget;
            const Index i = moves[k].second;
            const Index other = across(i, f);
            const size_t mark = mLog.size();
            std::vector<Index> next = loose;
            const double cost = force(i, next);
            const uint8_t wasVisited = mVisited[f];
            mVisited[f] = mVisited[other] = 1;
            search(std::move(next), delta + cost, depth - 1);
            mVisited[f] = wasVisited;
            mVisited[other] = 0;
            rollback(mark);
        }
        if (!loose.empty() && mBudget > 0)
            search(std::move(loose), delta, depth - 1);
    }

    bool improve(Index i, int budget, int depth)
    {
        if (matched(i))
            return false;
        mLog.clear();
        mBestLog.clear();
        mBest = 0.0;
        mBudget = budget;
        std::vector<Index> loose;
        const double delta = force(i, loose);
        for (Index f : mCandidates[i].faces)
            mVisited[f] = 1;
        search(std::move(loose), delta, depth);
        for (Index f : mCandidates[i].faces)
            mVisited[f] = 0;
        rollback(0);
        for (Index k : mBestLog)
            toggle(k);
        return !mBestLog.empty();
    }

    /** Candidates whose triangles are left over or touch a vertex with the wrong number of edges. */
    std::vector<Index> besideDefects() const
    {
        std::vector<Index> out;
        for (Index i = 0; i < Index(mCandidates.size()); ++i)
        {
            bool defect = false;
            for (Index f : mCandidates[i].faces)
            {
                defect |= mMatch[f] == kInvalid;
                for (Index k : mOptions[f])
                    defect |= k != kInvalid && (valenceError(mEnds[k][0]) > 0 || valenceError(mEnds[k][1]) > 0);
            }
            if (defect)
                out.push_back(i);
        }
        return out;
    }

    const std::vector<QuadCandidate>& mCandidates;
    std::vector<std::array<Index, 2>> mEnds;
    std::vector<std::array<Index, 3>> mOptions;
    std::vector<Index> mMatch;
    std::vector<uint8_t> mVisited;
    std::vector<int> mTarget;
    std::vector<int> mValence;
    std::vector<Index> mLog;
    std::vector<Index> mBestLog;
    double mBest = 0.0;
    int mBudget = 0;
};
} // namespace

std::vector<Index> pairTriangles(const Mesh& mesh, const std::vector<QuadCandidate>& candidates)
{
    LILA_ZONE();

    return TrianglePairing(mesh, candidates).solve();
}
} // namespace lila::geo::detail
