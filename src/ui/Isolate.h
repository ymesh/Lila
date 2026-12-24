#pragma once

#include "core/Export.h"

#include "geo/Bvh.h"
#include "scene/Isolation.h"
#include "ui/MeshCache.h"

#include <memory>
#include <optional>

/**
 * What a view's isolation leaves of a node for drawing and picking. A null or inactive set hides nothing, so callers
 * pass scene::isolation::active() when they act in the active view rather than one view of their own.
 */
namespace lila::ui::isolate
{
using scene::isolation::Set;

LILA_UI_API bool shows(const Set* set, scene::NodeId id);
/**
 * The subset of renderMeshFor(drawn) to draw and raycast, or null when every face of the node shows. drawn is the node's
 * cage, its outMesh, or its outMesh after smooth levels of smooth preview; meshes whose faces no longer match the
 * cage's ids (topology-changing modifiers) show whole. cageWire keeps only the smoothed wire along the cage's edges.
 */
LILA_UI_API std::shared_ptr<const MaskedMesh> masked(const Set* set, scene::NodeId id, const scene::MeshPtr& drawn, int smooth = 0, bool tangents = false,
                                                     const SmoothCage* cageWire = nullptr);
/** Which components of the node's cage show, cached per isolation change. */
LILA_UI_API std::shared_ptr<const scene::isolation::Visibility> visibility(const Set* set, scene::NodeId id, const scene::MeshPtr& cage);
/** raycast against what shows of the node's mesh (smoothed by smooth levels of its outMesh); nullopt for a node the set hides. */
LILA_UI_API std::optional<RayHit> raycast(const Set* set, scene::NodeId id, const scene::MeshPtr& mesh, const glm::dmat4& world, const glm::dvec3& origin,
                                          const glm::dvec3& dir, int smooth = 0);
/** Keeps a tool's own BVH of a cage to what a view shows of it, rebuilding only when that changes. Hits carry the cage's face ids. */
class LILA_UI_API ShownBvh
{
public:
    /** The world-space tree over the faces of the node's cage that set shows; empty when the node is hidden. */
    const geo::MeshBvh& get(const Set* set, scene::NodeId id, const scene::MeshPtr& cage, const glm::dmat4& world);

private:
    geo::MeshBvh mBvh;
    scene::MeshPtr mCage;
    glm::dmat4 mWorld{1.0};
    std::shared_ptr<const scene::isolation::Visibility> mVisibility;
};
} // namespace lila::ui::isolate
