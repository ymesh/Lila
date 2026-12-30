#pragma once

#include "core/Export.h"

#include <Eigen/Dense>
#include <Eigen/Sparse>
#include <glm/glm.hpp>

#include <memory>
#include <span>
#include <vector>

namespace lila::geo
{
/**
 * Exact Cholesky factorisation of a large sparse system over a surface's points, on all cores. It splits the points in half
 * again and again (nested dissection), so the halves factor side by side and only the points between them come after both.
 * The result does not depend on the number of threads.
 */
class LILA_SCENE_API SurfaceCholesky
{
public:
    /**
     * a is symmetric with both triangles stored; at places each unknown in space, which only steers the splitting. False when a
     * is not positive definite or its points have no small splits: use a general solver then.
     */
    bool compute(const Eigen::SparseMatrix<double>& a, std::span<const glm::dvec3> at);
    Eigen::MatrixXd solve(const Eigen::MatrixXd& b) const;

    struct Node;

private:
    std::shared_ptr<const Node> mRoot;
    std::vector<int> mOrder; // the unknown eliminated at each place
};
} // namespace lila::geo
