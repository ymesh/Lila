#pragma once

#include "scene/MeshNodes.h"

namespace lila::scene
{
/**
 * An ffd deformer's control lattice: a mesh, so its points are edited with every component tool. Its divisions can change
 * at any time. inMesh keeps the points as last edited, and outMesh is that shape at the current divisions, so raising or
 * lowering them loses nothing until a point is edited.
 */
class LILA_SCENE_API LatticeNode : public MeshNode
{
public:
    enum Attr
    {
        kDivisionsX = MeshNode::kCount,
        kDivisionsY,
        kDivisionsZ,
        kDivisionsFromPoints,
    };

    static constexpr int kMaxDivisions = 31;

    void compute(const EvalContext& ctx) override;
    void beforeSet(Graph& g, const PlugRef& p, const PlugValue& v) override;
    static NodeType makeType(const NodeType& mesh);

private:
    MeshPtr mSource, mResampled;
};

namespace lattice
{
/** Points per axis at the lattice's current divisions. */
LILA_SCENE_API glm::ivec3 pointsPerAxis(const Node& lattice);
/** Sets the divisions (cells per axis). */
LILA_SCENE_API void setDivisions(Graph& g, NodeId lattice, const glm::ivec3& cells);
/** Stores the shape at the current divisions in inMesh, for an edit or a modifier that is about to take it. Does nothing to other nodes. */
LILA_SCENE_API void settle(Graph& g, NodeId node);
} // namespace lattice
} // namespace lila::scene
