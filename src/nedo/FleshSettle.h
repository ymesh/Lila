#pragma once

#include "core/Export.h"
#include "nedo/Deformable.h"

namespace lila::nedo
{
/**
 * Where flesh comes to rest over a pose: the static balance of a tet lattice whose held nodes stay put and whose free
 * nodes start at `posed`. Each tet resists stretch and shear against its rest shape (corotated elasticity), and keeps
 * its volume. A pose that is rigid everywhere returns unchanged, and inverted tets recover. Stiffness doesn't enter,
 * since nothing but the flesh itself pushes back.
 */
class LILA_SCENE_API FleshSettle
{
public:
    /** held: per lattice node, 1 to keep it at its posed place. poisson: 0.5 keeps volume exactly. */
    FleshSettle(const TetLattice& lattice, std::vector<char> held, float poisson = 0.45f);
    std::vector<glm::vec3> solve(const std::vector<glm::vec3>& posed, int iterations) const;

private:
    struct Tet
    {
        std::array<int, 4> v{};
        glm::mat3 dmInv{1.f};
        float shearCompliance = 0.f;
        float volumeCompliance = 0.f;
    };
    std::vector<Tet> mTets;
    std::vector<char> mHeld;
};
} // namespace lila::nedo
