#pragma once

#include "core/Export.h"
#include "core/Registry.h"

#include <functional>
#include <vector>

#include <glm/glm.hpp>

namespace lila::geo
{
class Mesh;
}

namespace lila::render
{
struct FrameState;
struct VolumeDraw;
}

namespace lila::ui::volumeDisplay
{
/** A mesh whose material is a volume: it draws as the medium filling it, not as a surface. */
LILA_UI_API bool isVolumeMesh(const geo::Mesh& mesh);

/**
 * The scene's volumes into the frame: each visible mesh with a volume material, as its geometry nodes' density grid when it
 * has one, else filled from its closed surface. Grids are cut down to the renderer's size limit.
 */
LILA_UI_API void apply(render::FrameState& s);

/**
 * Volumes an extension draws that are not meshes with a volume material (a smoke simulation, a cache read from disk):
 * called once a frame after the scene's meshes, appending to the frame's volumes. Register with
 * ctx.add(volumeDisplay::providers(), "volumeProviders", id, provider). Draws past render::kMaxVolumes are dropped.
 */
struct Provider
{
    std::function<void(std::vector<render::VolumeDraw>& out)> collect;
};
LILA_UI_API Registry<Provider>& providers();

/**
 * A density grid cut to the renderer's size limit (about 160 voxels across the longest side) by averaging whole voxels,
 * with the matrix moved to match. Returns the reduced dims and writes the values; heat, when given, is reduced alike.
 */
LILA_UI_API glm::ivec3 reduceGrid(const glm::ivec3& dims, const float* values, const float* heat, glm::dmat4& indexToWorld,
                                  std::vector<float>& outValues, std::vector<float>* outHeat, float& peak);
} // namespace lila::ui::volumeDisplay
