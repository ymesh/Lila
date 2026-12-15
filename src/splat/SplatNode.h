#pragma once

#include "core/Export.h"
#include "scene/Transform.h"
#include "splat/SplatData.h"

#include <array>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace lila::scene
{
class Graph;
}

namespace lila::splat
{
/**
 * gaussianSplat: a captured scene as 3D Gaussians, read from its file and cleaned by the node's filters. Splats are in the
 * node's space in cm (the file's units times unitScale, in the file's axes); the node's transform levels and places them.
 */
class LILA_SCENE_API GaussianSplat : public scene::Transform
{
public:
    enum Attr
    {
        kFile = scene::Transform::kCount,
        kUnitScale,
        kMinOpacity,
        kMaxSize,
        kFloaters,
        kShDegree,
        kSplatScale,
        kClipBoxes,
        kClipMode,
        kCount
    };
    enum ClipMode
    {
        ClipOff,
        ClipInside,
        ClipOutside,
    };
};

/** A node's splats after its filters: shared by every node with the same file and settings. */
struct Prepared
{
    std::shared_ptr<const SplatSet> set;
    /** Changes whenever the splats do: the GPU copy is kept by it. */
    uint64_t key = 0;
    size_t read = 0;      // in the file
    size_t faint = 0;     // under minOpacity
    size_t oversized = 0; // over maxSize
    size_t floaters = 0;  // in small detached clusters
    glm::vec3 boundsMin{0.0f}, boundsMax{0.0f}; // node space, cm
    std::string error;
};

/** The node's prepared splats, read now when they are not loaded yet. Null with a logged warning when the file can't be read. */
LILA_SCENE_API std::shared_ptr<const Prepared> splatsOf(const scene::Node& n);
/**
 * The node's prepared splats when they are loaded; else null, and a worker starts reading them. onLoaded runs on the
 * worker when it finishes, for a redraw.
 */
LILA_SCENE_API std::shared_ptr<const Prepared> splatsIfReady(const scene::Node& n);
LILA_SCENE_API void setLoadedCallback(std::function<void()> onLoaded);
/** A file the worker could not read, by node; empty when it read or has not finished. */
LILA_SCENE_API std::string loadError(const scene::Node& n);

/** The clip boxes the node names (pointCloudClip nodes), as world-to-box matrices; disabled ones left out. */
LILA_SCENE_API std::vector<glm::dmat4> clipBoxes(scene::Graph& g, const scene::Node& n);
/** Whether a world position survives the node's clip boxes and mode. */
LILA_SCENE_API bool keptByClips(const std::vector<glm::dmat4>& boxes, int64_t mode, const glm::dvec3& world);

/** The rotation that turns a file's axes into the scene's up axis (Y or Z up). */
LILA_SCENE_API glm::dmat4 frameToScene(Frame frame, bool sceneZUp);

/**
 * The splats in world space after clip boxes: positions, world covariance (upper triangle), colour and opacity. What
 * collision and the Unreal send work from.
 */
struct WorldSplats
{
    std::vector<glm::dvec3> position;
    std::vector<std::array<float, 6>> covariance;
    std::vector<glm::vec3> color;
    std::vector<float> opacity;
    /** Unit normal (the smallest axis) and how flat the splat is: smallest over middle size, 0 a disc, 1 round. */
    std::vector<glm::vec3> normal;
    std::vector<float> flatness;
    /** Largest standard deviation, cm. */
    std::vector<float> size;
};
LILA_SCENE_API WorldSplats worldSplats(scene::Graph& g, const scene::Node& n, bool clip = true);

LILA_SCENE_API void registerTypes();
/** importGaussianSplat, splatInfo, splatLevel, splatClipBox, exportGaussianSplat, splatCollision. */
LILA_SCENE_API void registerCommands();
} // namespace lila::splat
