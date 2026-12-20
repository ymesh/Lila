#include "scene/Lattice.h"

#include "core/Profile.h"
#include "deform/Deform.h"
#include "geo/Mesh.h"
#include "scene/Graph.h"

#include <algorithm>
#include <optional>
#include <stdexcept>

namespace lila::scene
{
NodeType LatticeNode::makeType(const NodeType& mesh)
{
    NodeType t;
    t.name = "lattice";
    t.icon = "grid-dots";
    t.base = &mesh;
    t.dag = true;
    t.doc = "The control lattice of an ffd deformer. Move its points (vertex mode) to reshape the meshes it deforms.";
    for (char axis : {'X', 'Y', 'Z'})
    {
        AttrDef a{.name = std::string("divisions") + axis, .type = PlugType::Int, .defaultValue = int64_t(1),
                  .flags = AttrInput | AttrStorable | AttrChannelBox,
                  .doc = std::string("Cells along ") + char(axis - 'X' + 'x') + ". Changing it keeps the lattice's shape.",
                  .minValue = 1.0, .maxValue = double(kMaxDivisions), .softMax = 8.0};
        t.ownAttrs.push_back(std::move(a));
    }
    AttrDef fromPoints{.name = "divisionsFromPoints", .type = PlugType::Bool, .defaultValue = false,
                       .flags = AttrInput | AttrStorable | AttrHidden,
                       .doc = "The next mesh set on inMesh sets the divisions to its own. On for lattices in files that store no divisions."};
    fromPoints.fileDefault = true;
    t.ownAttrs.push_back(std::move(fromPoints));
    t.create = [] { return std::make_unique<LatticeNode>(); };
    return t;
}

void LatticeNode::compute(const EvalContext& ctx)
{
    LILA_ZONE();

    MeshNode::compute(ctx);
    const MeshPtr in = as<MeshPtr>(kOutMesh);
    const std::optional<glm::ivec3> from = in ? deform::latticePoints(*in) : std::nullopt;
    const glm::ivec3 to = lattice::pointsPerAxis(*this);
    if (!from || *from == to)
    {
        mSource.reset();
        mResampled.reset();
        return;
    }
    // Reused while only the transform moves, so the topology keeps its identity.
    const std::optional<glm::ivec3> had = mResampled ? deform::latticePoints(*mResampled) : std::nullopt;
    if (mSource != in || had != to)
    {
        mResampled = std::make_shared<geo::Mesh>(deform::resampleLattice(*in, *from, to));
        mSource = in;
    }
    setOutput(kOutMesh, mResampled);
}

void LatticeNode::beforeSet(Graph& g, const PlugRef& p, const PlugValue& v)
{
    MeshNode::beforeSet(g, p, v);
    if (p.attr >= kDivisionsX && p.attr <= kDivisionsZ)
    {
        const int64_t* cells = std::get_if<int64_t>(&v);
        if (cells && *cells != as<int64_t>(p.attr) && g.source({id(), kInMesh, -1}))
            throw std::invalid_argument(path() + ": its points come from a deformer or modifier, so its divisions can't change");
        return;
    }
    if (p.attr != kInMesh || !as<bool>(kDivisionsFromPoints))
        return;
    if (const MeshPtr* m = std::get_if<MeshPtr>(&v); m && *m)
        if (const std::optional<glm::ivec3> n = deform::latticePoints(**m))
        {
            lattice::setDivisions(g, id(), *n - 1);
            g.setValue({id(), kDivisionsFromPoints, -1}, false);
        }
}

namespace lattice
{
glm::ivec3 pointsPerAxis(const Node& lattice)
{
    glm::ivec3 n;
    for (int k = 0; k < 3; ++k)
        n[k] = int(std::clamp<int64_t>(lattice.as<int64_t>(LatticeNode::kDivisionsX + k), 1, LatticeNode::kMaxDivisions)) + 1;
    return n;
}

void setDivisions(Graph& g, NodeId lattice, const glm::ivec3& cells)
{
    for (int k = 0; k < 3; ++k)
        g.setValue({lattice, LatticeNode::kDivisionsX + k, -1}, int64_t(std::clamp(cells[k], 1, LatticeNode::kMaxDivisions)));
}

void settle(Graph& g, NodeId node)
{
    const Node* n = g.node(node);
    const PlugRef in{node, MeshNode::kInMesh, -1};
    if (!n || !n->type().isA("lattice") || g.source(in))
        return;
    const MeshPtr shown = std::get<MeshPtr>(g.value({node, MeshNode::kOutMesh, -1}));
    if (shown && shown != std::get<MeshPtr>(g.storedValue(in)))
        g.setValue(in, shown);
}
} // namespace lattice
} // namespace lila::scene
