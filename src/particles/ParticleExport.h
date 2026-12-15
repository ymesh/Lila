#pragma once

#include "particles/ParticleCache.h"

/** Particle simulations to USD and Alembic, and back for checking. Lila's axes (Y up, cm) in both; the files say so. */
namespace lila::particles
{
/**
 * A .usda text layer: a UsdGeomPoints prim (or with instancer, a UsdGeomPointInstancer of a unit sphere) with a time
 * sample per frame of points or positions, ids, velocities, widths (diameters), the instancer's orientations,
 * scales and angularVelocities, and primvars displayColor, displayOpacity, age, lifetime and mass.
 */
LILA_SCENE_API void writeUsd(const Frames& frames, const fs::path& file, bool instancer = false);

/** An Alembic OPoints with positions, ids, velocities and widths per frame, and Cd, Alpha, age and orient as arbitrary parameters. */
LILA_SCENE_API void writeAlembic(const Frames& frames, const fs::path& file);

/** What a reader found per frame: ids and positions. */
struct ReadFrame
{
    double time = 0.0; // frame number (USD time code) or seconds (Alembic)
    std::vector<int64_t> ids;
    std::vector<glm::dvec3> positions;
};

/** Reads back the points files writeUsd writes (its own layout, not general USD). Throws std::runtime_error. */
LILA_SCENE_API std::vector<ReadFrame> readUsd(const fs::path& file);
/** Reads the first OPoints of an Alembic archive. Throws std::runtime_error. */
LILA_SCENE_API std::vector<ReadFrame> readAlembic(const fs::path& file);
} // namespace lila::particles
