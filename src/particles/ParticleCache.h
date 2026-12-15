#pragma once

#include "core/Export.h"

#include "geo/Mesh.h"
#include "scene/Plug.h"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace lila::scene
{
class Graph;
}

/** A particle simulation sampled frame by frame, and the files made from it: cache textures for Unreal, USD, Alembic. */
namespace lila::particles
{
namespace fs = std::filesystem;

struct Frames
{
    int64_t first = 1;
    double fps = 24.0;
    /** One point cloud per frame from first, in the owner's local space (bakes apply world); empty where nothing lived. */
    std::vector<std::shared_ptr<const geo::Mesh>> clouds;
    /** The owning mesh's world matrix at the first frame. */
    glm::dmat4 world{1.0};
    std::string name;
};

/**
 * The point cloud the last geometry nodes modifier of `mesh` ends in, at every frame from first to last (main thread;
 * the scene time is restored). Throws std::invalid_argument when the mesh runs no such modifier.
 */
LILA_SCENE_API Frames sampleFrames(scene::Graph& g, scene::NodeId mesh, int64_t first, int64_t last);

/** What bakeTextures wrote. */
struct TextureBake
{
    fs::path position, orient, color, layout;
    int rows = 0, frames = 0, blocks = 1, rowsPerBlock = 0, width = 0, height = 0;
    glm::dvec3 boundsMin{0.0}, boundsMax{0.0};
};

/** Largest texture side bakeTextures writes; rows past it wrap into further blocks of columns. */
inline constexpr int kMaxTextureRows = 8192;
inline constexpr int kMaxTextureWidth = 16384;

/**
 * Writes the simulation as textures: one row per particle id (in id order), one column per frame, 32-bit float RGBA.
 * position: rgb the position inside the bounds (0 to 1), a the radius (0 while the particle isn't alive). orient: the
 * quaternion xyzw. color: Cd and Alpha. With unrealAxes the positions, bounds and rotations are in Unreal's axes (cm,
 * Z up). A JSON layout beside them holds counts, frame rate, bounds and each row's id and first and last frame.
 * Throws std::invalid_argument when the frames and particles don't fit kMaxTextureWidth.
 */
LILA_SCENE_API TextureBake bakeTextures(const Frames& frames, const fs::path& folder, const std::string& name, bool unrealAxes = true);

/** The cache's position at a row and frame read back from the textures, in the layout's axes; for tests and checks. */
LILA_SCENE_API bool readBakedPosition(const TextureBake& bake, int row, int frame, glm::dvec3& out, double* radius = nullptr);

void registerParticleCommands();
} // namespace lila::particles
