#pragma once

#include "core/Export.h"

#include "geo/FoldEdges.h"
#include "scene/Components.h"
#include "scene/Node.h"

#include <optional>
#include <vector>

namespace lila::geo
{
class PickMap;
}

namespace lila::scene
{
class Graph;

/**
 * The faces or edges an extrudeModifier extrudes, remembered well enough to find them again after the mesh under it
 * changes: by id while the topology is the one they were taken on (the capacities), else faces by centre and edges by
 * geo::EdgeMatcher. Components found nowhere are dropped.
 */
struct LILA_SCENE_API ExtrudeComponents final : Data
{
    struct FaceRef
    {
        geo::Index face = geo::kInvalid;
        glm::dvec3 centre{0.0};
    };

    bool edges = false;
    std::vector<FaceRef> faces;
    std::vector<geo::EdgeRef> edgeRefs;
    geo::Index pointCount = 0;
    geo::Index edgeCount = 0;
    geo::Index faceCount = 0;

    const char* kind() const override { return "extrudeComponents"; }
    json toJson() const override;
    size_t bytes() const override { return sizeof(*this) + faces.size() * sizeof(FaceRef) + edgeRefs.size() * sizeof(geo::EdgeRef); }
    static DataPtr fromJson(const json& j);
    /** Remembers ids (faces, or edges when `edges`) on `mesh`. */
    static std::shared_ptr<ExtrudeComponents> take(const geo::Mesh& mesh, bool edges, const std::vector<geo::Index>& ids);
};

namespace extrudeModifier
{
LILA_SCENE_API bool isExtrude(const Node& n);

/** What a modifier extrudes on its current input. No stored components means every face. */
struct Resolved
{
    MeshPtr input;
    ComponentMode kind = ComponentMode::Face;
    std::vector<geo::Index> ids;
    /** Stored components found nowhere on the input. */
    int lost = 0;
};
/** Evaluates the graph. Empty when the modifier has no input. */
LILA_SCENE_API std::optional<Resolved> resolve(Graph& g, NodeId modifier);

/**
 * Finds stored components on m; none stored means every face. With a modifier, the marks markComponents left for it stand
 * in when some can't be found exactly, so they come through a subdivision or bevel under it.
 */
LILA_SCENE_API Resolved resolveComponents(const geo::Mesh& m, const ExtrudeComponents* c, NodeId modifier = kNoNode);

/** The components a modifier stores (extrude, split rings), or null. */
LILA_SCENE_API const ExtrudeComponents* storedComponents(const Node& modifier);

/** Marks on m, in a layer of the modifier's own, where each of its stored components is: attributes follow topology changes. */
LILA_SCENE_API void markComponents(geo::Mesh& m, const Node& modifier);
LILA_SCENE_API bool hasMarks(const geo::Mesh& m, NodeId modifier);
/** Whether m holds marks for any modifier. */
LILA_SCENE_API bool hasMarks(const geo::Mesh& m);
LILA_SCENE_API void removeMarks(geo::Mesh& m);

/** The mesh's selected faces, or edges in edge mode, with their mirror images under symmetry; null in object mode or with none. */
LILA_SCENE_API DataPtr selectedComponents(Graph& g, NodeId mesh);

/** Whether every stored component is on m, exactly where it was. */
LILA_SCENE_API bool allFound(const geo::Mesh& m, const ExtrudeComponents& c);
/** c, taken on before, on the edges or faces of base an edit left in place of its own; null when c is null. */
LILA_SCENE_API DataPtr followComponents(const ExtrudeComponents* c, const geo::PickMap& follow, const geo::Mesh& before, const geo::Mesh& base);
/** A direct edit of the mesh under an extrudeModifier: its components follow. Records undo with the edit. */
LILA_SCENE_API void baseRemapped(Graph& g, Node& modifier, const geo::PickMap& follow, const geo::Mesh& before, const geo::Mesh& base);
/** Drops the stored components (extrude, split rings) found nowhere on the modifier's input. Returns how many. */
LILA_SCENE_API int dropLost(Graph& g, Node& modifier);
/** Stored components moved with a mesh whose points were transformed; null when there are none. */
LILA_SCENE_API DataPtr transformComponents(const ExtrudeComponents* c, const glm::dmat4& m);
/** The mesh's points were transformed: an extrudeModifier's components move with them. Records undo. */
LILA_SCENE_API void baseTransformed(Graph& g, Node& modifier, const glm::dmat4& m);

LILA_SCENE_API void registerTypes();
} // namespace extrudeModifier
} // namespace lila::scene
