#pragma once

#include "core/Export.h"

#include "geo/Mesh.h"

#include <span>
#include <unordered_map>
#include <vector>

/**
 * Debevel: finds bevels baked into a mesh (strips of narrow quads between two larger faces, and the corner patches
 * where strips meet) and collapses them back to the sharp edges they rounded off.
 */
namespace lila::geo
{
struct DebevelOptions
{
    /** Widest bevel to remove, measured across the strip, cm. */
    double maxWidth = 2.0;
    /** Smallest fold to restore, degrees between the faces either side of a strip. */
    double minAngle = 20.0;
    /**
     * How far a strip may turn more than the fold it rounds, as a fraction of that fold: 0 needs a clean one-way turn,
     * higher accepts wavier strips. Ridges and grooves turn far more than they fold, so they stay.
     */
    double tolerance = 0.5;
    /** Mark the restored edges hard. */
    bool hardEdges = true;
    /** Faces taken as bevel faces whatever the rules say. */
    std::span<const Index> addFaces;
    /** Faces never taken as bevel faces; a strip running into one is left alone. */
    std::span<const Index> removeFaces;
};

struct DebevelResult
{
    /** Input faces removed as bevel strips or corner patches. Sorted. */
    std::vector<Index> faces;
    /** Input faces that looked like a strip but failed the rules. Sorted. */
    std::vector<Index> skippedFaces;
    /** Strip cross-sections collapsed, and those skipped. */
    int strips = 0;
    int skipped = 0;
    /** Restored sharp edges, ids on the output mesh. Sorted. */
    std::vector<Index> edges;
    /** Measured bevel: median width from the restored edge in each face, faces across, and 0.25 straight or 0.5 round. */
    double width = 0.0;
    int segments = 0;
    double profile = 0.5;
};

/** Collapses the mesh's bevels. The result is compacted; custom normals are dropped once anything collapses. */
LILA_SCENE_API Mesh debevel(const Mesh& in, const DebevelOptions& opts = {}, DebevelResult* result = nullptr);

/** Remembers one face well enough to find it again in a changed mesh. */
struct FaceRef
{
    Index face = kInvalid;
    Index size = 0;
    glm::dvec3 centroid{0.0};
    /** How far the centroid may have moved and still find the face: a quarter of its shortest edge. */
    double radius = 0.0;
};

LILA_SCENE_API FaceRef faceRef(const Mesh& mesh, Index f);

/** Finds remembered faces: by id when the topology is unchanged, else the face of the same size nearest the old centroid. */
class LILA_SCENE_API FaceMatcher
{
public:
    explicit FaceMatcher(const Mesh& mesh);
    Index find(const FaceRef& ref, bool sameTopology) const;

private:
    const Mesh& mMesh;
    double mCell = 1.0;
    std::vector<glm::dvec3> mCentroids;
    std::unordered_multimap<uint64_t, Index> mGrid;
};
} // namespace lila::geo
