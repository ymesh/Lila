#include "nedo/FleshSettle.h"

#include "core/Profile.h"

#include <glm/gtc/quaternion.hpp>

#include <algorithm>
#include <cmath>

namespace lila::nedo
{
namespace
{
/** The rotation nearest F, refined from q (Mueller et al. 2016). Holds for inverted F, where a plain polar split flips. */
void refineRotation(const glm::mat3& F, glm::quat& q)
{
    for (int k = 0; k < 8; ++k)
    {
        const glm::mat3 R = glm::mat3_cast(q);
        const glm::vec3 turn = (glm::cross(R[0], F[0]) + glm::cross(R[1], F[1]) + glm::cross(R[2], F[2])) /
                               (std::abs(glm::dot(R[0], F[0]) + glm::dot(R[1], F[1]) + glm::dot(R[2], F[2])) + 1e-9f);
        const float angle = glm::length(turn);
        if (angle < 1e-6f)
            return;
        q = glm::normalize(glm::angleAxis(angle, turn / angle) * q);
    }
}
} // namespace

FleshSettle::FleshSettle(const TetLattice& lattice, std::vector<char> held, float poisson) : mHeld(std::move(held))
{
    mHeld.resize(lattice.points.size(), 0);
    // How far a node may move per sweep, against its own stiffness: small enough to stay stable, and gone at rest.
    constexpr float kDrag = 0.2f;
    const float nu = std::clamp(poisson, 0.f, 0.49f);
    const float volumeOverShear = 2.f * nu / (1.f - 2.f * nu); // lambda / mu
    for (const auto& v : lattice.tets)
    {
        const glm::vec3 p0 = lattice.points[size_t(v[0])];
        const glm::mat3 Dm(lattice.points[size_t(v[1])] - p0, lattice.points[size_t(v[2])] - p0, lattice.points[size_t(v[3])] - p0);
        const float volume = std::abs(glm::determinant(Dm)) / 6.f;
        if (volume < 1e-15f || (mHeld[size_t(v[0])] && mHeld[size_t(v[1])] && mHeld[size_t(v[2])] && mHeld[size_t(v[3])]))
            continue;
        const float drag = kDrag * std::cbrt(6.f * volume) / volume;
        mTets.push_back({v, glm::inverse(Dm), drag / 2.f, drag / std::max(volumeOverShear, 1e-3f)});
    }
}

std::vector<glm::vec3> FleshSettle::solve(const std::vector<glm::vec3>& posed, int iterations) const
{
    LILA_ZONE();

    std::vector<glm::vec3> x = posed;
    std::vector<glm::quat> turn(mTets.size(), glm::quat(1.f, 0.f, 0.f, 0.f));
    const auto deformation = [&](const Tet& t) {
        const glm::vec3 p0 = x[size_t(t.v[0])];
        return glm::mat3(x[size_t(t.v[1])] - p0, x[size_t(t.v[2])] - p0, x[size_t(t.v[3])] - p0) * t.dmInv;
    };
    // Moves the tet's free corners down one energy term: C its value, dF its slope by the deformation.
    const auto relax = [&](const Tet& t, float C, const glm::mat3& dF, float compliance) {
        const glm::mat3 slope = dF * glm::transpose(t.dmInv);
        const glm::vec3 grad[4] = {-(slope[0] + slope[1] + slope[2]), slope[0], slope[1], slope[2]};
        float sum = compliance;
        for (int k = 0; k < 4; ++k)
            if (!mHeld[size_t(t.v[size_t(k)])])
                sum += glm::dot(grad[k], grad[k]);
        for (int k = 0; k < 4; ++k)
            if (!mHeld[size_t(t.v[size_t(k)])])
                x[size_t(t.v[size_t(k)])] -= grad[k] * (C / sum);
    };
    for (int it = 0; it < iterations; ++it)
        for (size_t n = 0; n < mTets.size(); ++n)
        {
            // Alternate directions, so no end of the lattice always gets the last word.
            const size_t i = it % 2 ? mTets.size() - 1 - n : n;
            const Tet& t = mTets[i];
            glm::mat3 F = deformation(t);
            refineRotation(F, turn[i]);
            const glm::mat3 off = F - glm::mat3_cast(turn[i]);
            const float shear = std::sqrt(glm::dot(off[0], off[0]) + glm::dot(off[1], off[1]) + glm::dot(off[2], off[2]));
            if (shear > 1e-5f)
                relax(t, shear, off / shear, t.shearCompliance);
            F = deformation(t);
            const glm::mat3 cofactor(glm::cross(F[1], F[2]), glm::cross(F[2], F[0]), glm::cross(F[0], F[1]));
            const float volume = glm::dot(F[0], cofactor[0]) - 1.f;
            if (std::abs(volume) > 1e-5f)
                relax(t, volume, cofactor, t.volumeCompliance);
        }
    return x;
}
} // namespace lila::nedo
