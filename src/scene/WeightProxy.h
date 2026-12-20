#pragma once

#include "core/Export.h"

#include "scene/Node.h"

#include <string>
#include <vector>

/**
 * Weight proxies: a light, single-sided stand-in mesh for painting the weights of heavy or thick render meshes (a coat
 * with lining, buttons and cuffs). It has a ring of quads at every joint and rings between for falloff, so smoothing
 * carries cleanly. Weights move between it and its render meshes only when asked (push and pull).
 */
namespace lila::scene::weightproxy
{
struct Options
{
    /** Rings between one joint's ring and the next. */
    int loopsPerBone = 1;
    /** Edges round the median limb; thicker limbs get more at the same edge length. */
    int edgesAround = 8;
    /** Longest a face may run along a limb, in multiples of its width; longer spans get more rings. */
    double maxAspect = 3.0;
    /** Voxels along the longest side when the render meshes are fused; lower fills more detail. */
    int resolution = 128;
    /** Joints to bind to when the render meshes aren't skinned. */
    std::vector<NodeId> joints;
    std::string name;
};

/** Builds and binds a proxy for the meshes at the top of the outliner, pulling their weights when they are skinned. */
LILA_SCENE_API NodeId create(Graph& g, const std::vector<NodeId>& meshes, const Options& o);

/** The render meshes a proxy stands in for; empty when the node isn't a proxy. */
LILA_SCENE_API std::vector<NodeId> targetsOf(Graph& g, NodeId proxy);
/** The proxy standing in for a mesh, or kNoNode. */
LILA_SCENE_API NodeId proxyOf(Graph& g, NodeId mesh);

/**
 * Weights for the destination skin's points from the closest point on any of the source skins' surfaces, blended
 * across that face. Influences match by joint (missing ones are added with the source's bind). Locked destination
 * joints keep their weights; an automatic source weight stays automatic. Returns the points written. Undoable.
 */
LILA_SCENE_API size_t transfer(Graph& g, const std::vector<NodeId>& fromSkins, NodeId toSkin);

/** createWeightProxy, pushProxyWeights, pullProxyWeights, weightProxyInfo. */
LILA_SCENE_API void registerCommands();
} // namespace lila::scene::weightproxy
