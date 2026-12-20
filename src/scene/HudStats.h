#pragma once

#include "core/Export.h"

#include "scene/Graph.h"

#include <cstdint>
#include <functional>
#include <string_view>

namespace lila::geo
{
class Mesh;
}

namespace lila::scene::isolation
{
struct Set;
}

/** The counts behind the viewport's heads-up display, cheap enough to ask for every frame. */
namespace lila::scene::hud
{
struct PolyCount
{
    uint64_t verts = 0;
    uint64_t edges = 0;
    uint64_t faces = 0;
    uint64_t tris = 0;
    uint64_t uvs = 0;

    PolyCount& operator+=(const PolyCount& o);
    bool operator==(const PolyCount&) const = default;
};

/** Maya's three Poly Count columns. */
struct PolyStats
{
    PolyCount scene;      // every visible mesh
    PolyCount objects;    // visible meshes that are selected or under a selected transform
    PolyCount components; // selected components of the current mode; faces also give their triangles
    /** Triangles of scene and objects with a mesh shared by several objects (instances) counted once. */
    uint64_t uniqueTris = 0;
    uint64_t uniqueObjectTris = 0;
    /** Some uv counts were carried over from a mesh's previous snapshot; ask again shortly for exact ones. */
    bool pending = false;
};

/**
 * Distinct uvs of a uv set, numbered the way Maya numbers map uvs: one per point per different uv among the point's
 * corners, so a seam point counts once for each side. 0 when the set is missing.
 */
LILA_SCENE_API uint64_t countUvs(const geo::Mesh& mesh, std::string_view uvSet);

/** One mesh's counts, uncached. */
LILA_SCENE_API PolyCount countMesh(const geo::Mesh& mesh, std::string_view uvSet);

/** Faults the HUD counts on a mesh. As checks, nonzero means look for it. */
struct LILA_SCENE_API MeshFaults
{
    uint64_t nonManifoldEdges = 0;
    /** Points where parts touch at a single vertex, on no non-manifold edge. Found by the nonManifoldEdges check. */
    uint64_t nonManifoldPoints = 0;
    uint64_t lamina = 0;
    uint64_t flipped = 0;
    uint64_t ngons = 0;
    uint64_t zeroAreaFaces = 0;
    uint64_t zeroLengthEdges = 0;

    MeshFaults& operator+=(const MeshFaults& o);
    bool operator==(const MeshFaults&) const = default;
    /** Only the faults that moving points can make or fix. */
    MeshFaults shapeOnly() const;
    /** Only the faults that depend on how the mesh is connected. */
    MeshFaults topologyOnly() const;
};

/** One mesh's counts of the faults set in checks, uncached. The rest stay 0. */
LILA_SCENE_API MeshFaults countFaults(const geo::Mesh& mesh, const MeshFaults& checks);

/** effectivelyVisible() under the inherit visibility preference, as the viewports draw it. */
LILA_SCENE_API bool visibleInHierarchy(const Graph& g, NodeId id);

/**
 * Counts for the HUD. Meshes are immutable snapshots, so each mesh's counts are cached per snapshot; a new snapshot
 * with the same element counts (a deform or drag) carries its uv count over until it settles. shown narrows the scene
 * further to the meshes a view draws; null shows everything. partial is the view's isolation: of a mesh it isolates by
 * components, only the faces it shows count, with their edges, points and uvs, and only the selected components on
 * them. Instances sharing one mesh count once each.
 *
 * Results are reused until the scene, the component selection, the isolation or the settings they read change. A shown
 * filter is opaque, so a call passing one is reused only with a nonzero shownKey, which the caller changes whenever the
 * filter's answers may have; calls with different keys keep separate results.
 */
LILA_SCENE_API PolyStats polyStats(Graph& g, std::string_view uvSet = "uv0", const std::function<bool(NodeId)>& shown = {},
                                   const isolation::Set* partial = nullptr, uint64_t shownKey = 0);
} // namespace lila::scene::hud
