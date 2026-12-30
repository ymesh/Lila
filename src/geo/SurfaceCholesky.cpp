#include "geo/SurfaceCholesky.h"

#include "core/Profile.h"

#include <tbb/blocked_range.h>
#include <tbb/parallel_for.h>
#include <tbb/parallel_invoke.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <limits>

namespace lila::geo
{
using Matrix = Eigen::MatrixXd;

/** A block of unknowns eliminated together: the points between its two halves, or a small patch with no halves. */
struct SurfaceCholesky::Node
{
    /** Its places in the elimination order are [first, first + count); its halves' come before, from start. */
    int start = 0, first = 0, count = 0;
    /** The later places it is coupled to, ascending. */
    std::vector<int> below;
    /** Its columns of the factor: its own rows, then those of below. */
    Matrix l;
    std::unique_ptr<Node> halves[2];

    int size() const { return first + count - start; }
};

namespace
{
using CholeskyNode = SurfaceCholesky::Node;
using Sparse = Eigen::SparseMatrix<double>;

/** Patches this small are eliminated as one dense block. */
constexpr int kPatch = 24;
/** Subtrees with fewer unknowns run on one thread. */
constexpr int kSerial = 2000;
/** A block coupled to more places than this would need too much memory and time. */
constexpr int kMostRows = 24000;
constexpr int kTile = 128;

template <class A, class B> void both(bool parallel, A&& a, B&& b)
{
    if (parallel)
        tbb::parallel_invoke(a, b);
    else
    {
        a();
        b();
    }
}

struct Split
{
    const Sparse& a;
    std::span<const glm::dvec3> at;
    std::vector<int>& order;
    /** Which half of which split each unknown went to last. Subtrees share no edges, so each reads only its own marks. */
    std::vector<uint64_t> mark;

    std::unique_ptr<CholeskyNode> run(int begin, int end, uint64_t path)
    {
        auto node = std::make_unique<CholeskyNode>();
        node->start = begin;
        node->first = begin;
        node->count = end - begin;
        if (end - begin <= kPatch)
            return node;

        glm::dvec3 lo(std::numeric_limits<double>::max()), hi(-std::numeric_limits<double>::max());
        for (int i = begin; i < end; ++i)
        {
            lo = glm::min(lo, at[size_t(order[size_t(i)])]);
            hi = glm::max(hi, at[size_t(order[size_t(i)])]);
        }
        const glm::dvec3 d = hi - lo;
        const int axis = d.x >= d.y && d.x >= d.z ? 0 : d.y >= d.z ? 1 : 2;
        const int middle = begin + (end - begin) / 2;
        const auto it = [&](int i) { return order.begin() + i; };
        std::nth_element(it(begin), it(middle), it(end), [&](int x, int y) {
            const double px = at[size_t(x)][axis], py = at[size_t(y)][axis];
            return px != py ? px < py : x < y;
        });
        for (int i = begin; i < end; ++i)
            mark[size_t(order[size_t(i)])] = path * 2 + (i >= middle);
        auto touches = [&](int v, uint64_t side) {
            for (Sparse::InnerIterator e(a, v); e; ++e)
                if (mark[size_t(e.row())] == side)
                    return true;
            return false;
        };
        const auto left = std::stable_partition(it(begin), it(middle), [&](int v) { return !touches(v, path * 2 + 1); });
        const auto right = std::stable_partition(it(middle), it(end), [&](int v) { return !touches(v, path * 2); });
        // The points of one half that touch the other separate the two. The half with fewer of them gives them up.
        int split = middle, last = end;
        if (it(middle) - left <= it(end) - right)
        {
            split = int(left - order.begin());
            last = split + (end - middle);
            std::rotate(left, it(middle), it(end));
        }
        else
            last = int(right - order.begin());
        node->first = last;
        node->count = end - last;
        both(end - begin > kSerial, [&] { node->halves[0] = run(begin, split, path * 2); }, [&] { node->halves[1] = run(split, last, path * 2 + 1); });
        return node;
    }
};

struct Eliminate
{
    const Sparse& a;
    const std::vector<int>& order;
    const std::vector<int>& place;
    std::atomic<bool> failed = false;

    /** Factors the subtree and returns what it takes off the places below it (lower triangle). */
    Matrix run(CholeskyNode& n)
    {
        Matrix taken[2];
        if (n.halves[0])
            both(n.size() > kSerial, [&] { taken[0] = run(*n.halves[0]); }, [&] { taken[1] = run(*n.halves[1]); });
        if (failed)
            return {};
        const int end = n.first + n.count;
        for (int i = n.first; i < end; ++i)
            for (Sparse::InnerIterator e(a, order[size_t(i)]); e; ++e)
                if (const int p = place[size_t(e.row())]; p >= end)
                    n.below.push_back(p);
        for (const auto& h : n.halves)
            if (h)
                n.below.insert(n.below.end(), std::lower_bound(h->below.begin(), h->below.end(), end), h->below.end());
        std::sort(n.below.begin(), n.below.end());
        n.below.erase(std::unique(n.below.begin(), n.below.end()), n.below.end());

        const int k = n.count, b = int(n.below.size());
        if (k + b > kMostRows)
        {
            failed = true;
            return {};
        }
        auto rowOf = [&](int p) { return p < end ? p - n.first : k + int(std::lower_bound(n.below.begin(), n.below.end(), p) - n.below.begin()); };
        n.l = Matrix::Zero(k + b, k);
        Matrix rest = Matrix::Zero(b, b);
        for (int i = n.first; i < end; ++i)
            for (Sparse::InnerIterator e(a, order[size_t(i)]); e; ++e)
                if (const int p = place[size_t(e.row())]; p >= i)
                    n.l(rowOf(p), i - n.first) = e.value();
        std::vector<int> rows;
        for (int h = 0; h < 2; ++h)
        {
            if (!n.halves[h])
                continue;
            const std::vector<int>& from = n.halves[h]->below;
            rows.resize(from.size());
            for (size_t i = 0; i < from.size(); ++i)
                rows[i] = rowOf(from[i]);
            // Both lists ascend, so the lower triangle stays the lower triangle.
            for (size_t c = 0; c < from.size(); ++c)
                for (size_t r = c; r < from.size(); ++r)
                    (rows[c] < k ? n.l(rows[r], rows[c]) : rest(rows[r] - k, rows[c] - k)) += taken[h](Eigen::Index(r), Eigen::Index(c));
            taken[h].resize(0, 0);
        }
        if (k == 0)
            return rest;

        Eigen::Ref<Matrix> own = n.l.topRows(k);
        if (Eigen::LLT<Eigen::Ref<Matrix>> llt(own); llt.info() != Eigen::Success)
        {
            failed = true;
            return {};
        }
        const int tiles = (b + kTile - 1) / kTile;
        auto each = [&](int count, auto&& f) {
            if (double(k) * b * b > 4e6)
                tbb::parallel_for(0, count, f);
            else
                for (int i = 0; i < count; ++i)
                    f(i);
        };
        auto tile = [&](int t) { return n.l.middleRows(k + t * kTile, std::min(kTile, b - t * kTile)); };
        each(tiles, [&](int t) { own.triangularView<Eigen::Lower>().transpose().solveInPlace<Eigen::OnTheRight>(tile(t)); });
        each(tiles * (tiles + 1) / 2, [&](int pair) {
            int r = int((std::sqrt(8.0 * pair + 1.0) - 1.0) / 2.0);
            while (r * (r + 1) / 2 > pair)
                --r;
            while ((r + 1) * (r + 2) / 2 <= pair)
                ++r;
            const int c = pair - r * (r + 1) / 2;
            rest.block(r * kTile, c * kTile, tile(r).rows(), tile(c).rows()).noalias() -= tile(r) * tile(c).transpose();
        });
        return rest;
    }
};

/** Solves L y = x down the subtree in place and returns what it takes off the places below it. */
Matrix forward(const CholeskyNode& n, Matrix& x)
{
    const int k = n.count;
    Matrix taken = Matrix::Zero(Eigen::Index(n.below.size()), x.cols());
    if (n.halves[0])
    {
        Matrix from[2];
        both(n.size() > kSerial, [&] { from[0] = forward(*n.halves[0], x); }, [&] { from[1] = forward(*n.halves[1], x); });
        for (int h = 0; h < 2; ++h)
        {
            const std::vector<int>& below = n.halves[h]->below;
            size_t at = 0;
            for (size_t i = 0; i < below.size(); ++i)
            {
                if (below[i] < n.first + k)
                {
                    x.row(below[i]) += from[h].row(Eigen::Index(i));
                    continue;
                }
                while (n.below[at] < below[i])
                    ++at;
                taken.row(Eigen::Index(at)) += from[h].row(Eigen::Index(i));
            }
        }
    }
    if (k > 0)
    {
        auto own = x.middleRows(n.first, k);
        n.l.topRows(k).triangularView<Eigen::Lower>().solveInPlace(own);
        taken.noalias() -= n.l.bottomRows(taken.rows()) * own;
    }
    return taken;
}

/** Solves L^T x = y in place, the later places first. */
void backward(const CholeskyNode& n, Matrix& x)
{
    if (n.count > 0)
    {
        auto own = x.middleRows(n.first, n.count);
        Matrix later(Eigen::Index(n.below.size()), x.cols());
        for (size_t i = 0; i < n.below.size(); ++i)
            later.row(Eigen::Index(i)) = x.row(n.below[i]);
        own.noalias() -= n.l.bottomRows(later.rows()).transpose() * later;
        n.l.topRows(n.count).triangularView<Eigen::Lower>().transpose().solveInPlace(own);
    }
    if (n.halves[0])
        both(n.size() > kSerial, [&] { backward(*n.halves[0], x); }, [&] { backward(*n.halves[1], x); });
}
} // namespace

bool SurfaceCholesky::compute(const Sparse& a, std::span<const glm::dvec3> at)
{
    LILA_ZONE();

    const int n = int(a.rows());
    mOrder.resize(size_t(n));
    for (int i = 0; i < n; ++i)
        mOrder[size_t(i)] = i;
    std::shared_ptr<Node> root = Split{a, at, mOrder, std::vector<uint64_t>(size_t(n), 0)}.run(0, n, 1);
    std::vector<int> place(static_cast<size_t>(n));
    for (int i = 0; i < n; ++i)
        place[size_t(mOrder[size_t(i)])] = i;
    Eliminate e{a, mOrder, place};
    e.run(*root);
    if (e.failed)
        return false;
    mRoot = std::move(root);
    return true;
}

Matrix SurfaceCholesky::solve(const Matrix& b) const
{
    LILA_ZONE();

    Matrix x(b.rows(), b.cols());
    for (size_t i = 0; i < mOrder.size(); ++i)
        x.row(Eigen::Index(i)) = b.row(mOrder[i]);
    forward(*mRoot, x);
    backward(*mRoot, x);
    Matrix out(b.rows(), b.cols());
    for (size_t i = 0; i < mOrder.size(); ++i)
        out.row(mOrder[i]) = x.row(Eigen::Index(i));
    return out;
}
} // namespace lila::geo
