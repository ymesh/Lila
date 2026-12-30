#include <doctest/doctest.h>

#include "geo/SurfaceCholesky.h"

#include <tbb/global_control.h>

#include <cmath>

using namespace lila;
using Sparse = Eigen::SparseMatrix<double>;

namespace
{
/** A bumpy n x n sheet's points, each coupled to its eight neighbours; shift is added to the diagonal. */
Sparse sheet(int n, double shift, std::vector<glm::dvec3>& at)
{
    std::vector<Eigen::Triplet<double>> t;
    at.clear();
    for (int j = 0; j < n; ++j)
        for (int i = 0; i < n; ++i)
        {
            at.push_back({i, 4.0 * std::sin(i * 0.2) * std::cos(j * 0.3), j});
            double sum = shift;
            for (int dj = -1; dj <= 1; ++dj)
                for (int di = -1; di <= 1; ++di)
                {
                    if ((!di && !dj) || i + di < 0 || i + di >= n || j + dj < 0 || j + dj >= n)
                        continue;
                    const double w = 1.0 + 0.3 * std::sin(double(2 * i + di) * 0.7) * std::cos(double(2 * j + dj) * 0.9);
                    sum += w;
                    t.emplace_back(j * n + i, (j + dj) * n + i + di, -w);
                }
            t.emplace_back(j * n + i, j * n + i, sum);
        }
    Sparse a(n * n, n * n);
    a.setFromTriplets(t.begin(), t.end());
    return a;
}
} // namespace

TEST_CASE("surface cholesky solves a large sheet, the same on one thread as on all")
{
    std::vector<glm::dvec3> at;
    const Sparse a = sheet(150, 1e-3, at);
    Eigen::MatrixXd x(a.rows(), 3);
    for (Eigen::Index i = 0; i < x.rows(); ++i)
        x.row(i) << std::sin(double(i) * 0.01), 1.0, double(i % 7);
    const Eigen::MatrixXd b = a * x;
    geo::SurfaceCholesky all;
    REQUIRE(all.compute(a, at));
    const Eigen::MatrixXd got = all.solve(b);
    CHECK((got - x).cwiseAbs().maxCoeff() < 1e-7);

    tbb::global_control one(tbb::global_control::max_allowed_parallelism, 1);
    geo::SurfaceCholesky single;
    REQUIRE(single.compute(a, at));
    CHECK(single.solve(b) == got);

    // Points all in one place give no direction to split in, but still solve.
    geo::SurfaceCholesky heap;
    const Sparse small = sheet(12, 1e-3, at);
    REQUIRE(heap.compute(small, std::vector<glm::dvec3>(at.size(), glm::dvec3(0.0))));
    const Eigen::MatrixXd ones = Eigen::MatrixXd::Ones(small.rows(), 1);
    CHECK((heap.solve(small * ones) - ones).cwiseAbs().maxCoeff() < 1e-9);

    // Not positive definite: refused, so the caller uses another solver.
    geo::SurfaceCholesky bad;
    CHECK_FALSE(bad.compute(sheet(40, -5.0, at), at));
}
