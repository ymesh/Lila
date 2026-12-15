#pragma once

#include "core/Export.h"

#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>

#include <filesystem>
#include <string>
#include <vector>

/** Gaussian splat files: 3DGS .ply (and the compressed .ply SuperSplat writes), .sog, .splat and .spz, read whole into memory. */
namespace lila::splat
{
/** The SH coefficients past the base colour for a degree: 0, 3, 8 or 15. */
constexpr int shRestCount(int degree)
{
    return (degree + 1) * (degree + 1) - 1;
}

/** 0th-order SH constant: base colour = 0.5 + kShC0 * f_dc. */
inline constexpr float kShC0 = 0.28209479177387814f;

/** The axes a file's splats are in, before the node's transform turns them into the scene's. */
enum class Frame
{
    YDown, // COLMAP and 3DGS training: X right, Y down, Z forward (.ply, .splat)
    YUp,   // OpenGL: X right, Y up, Z back (.spz)
    ZUp,
};

/**
 * Splats in structure-of-arrays form. Sizes are standard deviations along each splat's own axes (linear, not log), in
 * the same units as positions. Rotations are unit quaternions. Colour is the view-independent base colour (0 to 1 for
 * most splats); sh holds the higher-order coefficients, shRestCount(shDegree) RGB triples a splat, coefficient-major.
 */
struct LILA_SCENE_API SplatSet
{
    std::vector<glm::vec3> position;
    std::vector<glm::vec3> scale;
    std::vector<glm::quat> rotation;
    std::vector<float> opacity;
    std::vector<glm::vec3> color;
    int shDegree = 0;
    std::vector<float> sh;
    Frame frame = Frame::YDown;
    /** "3DGS PLY", "compressed PLY", "splat", "SPZ v2"... */
    std::string format;

    size_t size() const { return position.size(); }
    void resize(size_t n);
    /** Keeps the splats whose keep[i] is set, in order. */
    void filter(const std::vector<char>& keep);
    /** The splat's covariance, upper triangle: xx, xy, xz, yy, yz, zz. */
    void covariance(size_t i, float out[6]) const;
    /** Axis of the splat's smallest size: its surface normal when it is flat. */
    glm::vec3 normal(size_t i) const;
};

/** Whether a .ply's header names Gaussian splat properties (f_dc_0, or SuperSplat's packed_position). */
LILA_SCENE_API bool isSplatPly(const std::filesystem::path& path);
/** The extensions readSplats takes (.ply only when isSplatPly). */
LILA_SCENE_API bool readable(const std::filesystem::path& path);
/** Reads every splat, its SH cut to maxShDegree. Throws std::runtime_error naming the file's problem. */
LILA_SCENE_API SplatSet readSplats(const std::filesystem::path& path, int maxShDegree = 3);
/** Writes the standard 3DGS binary .ply that trainers and viewers read. Throws std::runtime_error. */
LILA_SCENE_API void writePly(const std::filesystem::path& path, const SplatSet& s);
} // namespace lila::splat
