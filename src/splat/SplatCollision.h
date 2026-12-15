#pragma once

#include "core/Export.h"

#include <glm/glm.hpp>

#include <string>
#include <vector>

namespace lila::scene
{
class Graph;
class Node;
} // namespace lila::scene

namespace lila::splat
{
struct WorldSplats;

struct CollisionOptions
{
    /** Voxel size the surfaces are found at, cm. */
    double cell = 10.0;
    /** Wall and ceiling thickness, cm; floors go this far down from their surface. */
    double thickness = 20.0;
    /** Gaps in a surface narrower than this are closed, cm. Doorways stay open. */
    double fillHoles = 30.0;
    /** Summed opacity a voxel needs to count as solid. */
    double minDensity = 0.5;
    /** Splats larger than this (longest axis standard deviation, cm) are blur, not surface. */
    double maxSplatSize = 40.0;
    /** Smallest wall, floor or ceiling, square metres. */
    double minPlaneArea = 0.5;
    /** Boxes for what isn't wall, floor or ceiling: furniture, cars, steps, kerbs. */
    bool objects = true;
    /** Voxel size of those boxes, cm. */
    double objectCell = 30.0;
    /** Object clusters smaller than this many objectCell voxels are dropped. */
    int minObjectVoxels = 8;
    /** An object that needs more boxes than this is boxed again with coarser cells. */
    int maxBoxesPerObject = 12;
    /** 0 Y up, else Z up. */
    bool zUp = false;
};

/** An oriented box in world space: centre, half sizes along its axes (columns of axes). */
struct CollisionBox
{
    glm::dvec3 center{0.0};
    glm::dvec3 half{0.0};
    glm::dmat3 axes{1.0};
    /** floor, ceiling, wall or object. */
    std::string kind;
};

struct CollisionStats
{
    size_t voxels = 0;
    size_t planes = 0;
    size_t floors = 0, ceilings = 0, walls = 0, objects = 0;
    /** Clusters dropped as noise: small ones touching no floor or wall, ones under a floor, and faint ones. */
    size_t dropped = 0;
};

/** How well a set of boxes fits a capture. */
struct CollisionReport
{
    size_t boxes = 0;
    /** Share of the capture's surface splats (small, flat, opaque) within 10 cm of a box. */
    double coverage = 0.0;
    /** Share of points 50 to 150 cm over floors of a square metre or more that no box other than a floor holds. */
    double freeSpace = 0.0;
};
LILA_SCENE_API CollisionReport collisionReport(const WorldSplats& w, const std::vector<CollisionBox>& boxes, bool zUp);

/** Collision for a capture: walls, floors and ceilings as thin boxes, the rest as solid object boxes. Axis-aligned in world. */
LILA_SCENE_API std::vector<CollisionBox> collisionBoxes(const WorldSplats& w, const CollisionOptions& o, CollisionStats* stats = nullptr);

/** One shape of a collision mesh, in world space: a box where the shell is a box, else its points for a convex hull. */
struct CollisionShape
{
    bool isBox = false;
    CollisionBox box;
    std::vector<glm::dvec3> hull;
};

/** The UCX_ mesh splatCollision made under the splat; null when there is none. */
LILA_SCENE_API scene::Node* collisionNode(scene::Graph& g, const scene::Node& splat);
/** Its shells as shapes, world space. */
LILA_SCENE_API std::vector<CollisionShape> collisionShapes(scene::Graph& g, const scene::Node& mesh);

void registerCollisionCommand();
} // namespace lila::splat
