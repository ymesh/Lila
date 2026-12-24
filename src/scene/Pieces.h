#pragma once

#include "core/Export.h"

#include "scene/Node.h"

#include <glm/glm.hpp>

#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace lila::geo
{
class Mesh;
}

namespace lila::scene
{
class Graph;

/**
 * Pieces: a mesh modified and shaded as one, exported as parts a game hides on their own (a door's top half under a
 * top-down camera, a character's head). Faces carry their piece in the geo::pieces layer; a piecesModifier, last but for
 * modifiers scoped to a piece or its cap,
 * in the stack, holds each piece's name and settings and shows the split in the viewport. Exporters split by the layer.
 */
namespace pieces
{
/** One piece's settings, its index the piece id. */
struct PieceInfo
{
    std::string name;
    /** Close its border along seams with a face. */
    bool cap = false;
    /** The cap's shape: inset from the border, then raised along its normal, cm. */
    double capInset = 0.0;
    double capHeight = 0.0;
    /**
     * Inset the cap from the outline's two long sides only, so it runs out flush through both ends, and notch the piece
     * across the seam to fit over it. Needs an inset and a height.
     */
    bool capLongSides = false;
    /** Gets the mesh's simple collision on export. */
    bool collision = true;
    /** Left out of the viewport to preview the game hiding it; exports keep it. */
    bool hidden = false;
};

struct LILA_SCENE_API PieceTable final : Data
{
    std::vector<PieceInfo> pieces;
    const char* kind() const override { return "pieceTable"; }
    json toJson() const override;
    static DataPtr fromJson(const json& j);
};

/** How exports write a mesh with pieces. */
enum class Layout : int64_t
{
    SeparateMeshes, // one mesh per piece, named <mesh>_<piece>
    Sections,       // one mesh, a material slot per piece and material (<material>_<piece>)
};

LILA_SCENE_API bool isPieces(const Node& n);
/** Whether a piecesModifier caps any piece. */
LILA_SCENE_API bool capsAny(const Node& n);
/** Whether a piecesModifier hides any piece in the viewport. */
LILA_SCENE_API bool hidesAny(const Node& n);
/**
 * Applying Pieces: the stack under it and its split (caps, a split plane's cut) become the base mesh, every piece kept,
 * hidden ones included. The modifier stays with its names and settings, so exports still write the pieces. Undoable.
 */
LILA_SCENE_API void commit(Graph& g, NodeId modifier);
/**
 * Applying a modifier under Pieces bakes it into the base, where caps could no longer run through it. capsThrough, before
 * the bake, gives the capped pieces as shaped up to and including it (null when nothing is capped or it isn't under this
 * Pieces); storeCaps, after, has Pieces go on from them until the base, the cap settings or the split plane change.
 */
LILA_SCENE_API MeshPtr capsThrough(Graph& g, NodeId modifier, NodeId applied);
LILA_SCENE_API void storeCaps(Graph& g, NodeId modifier, MeshPtr caps);
/** The mesh's piecesModifier, or kNoNode. */
LILA_SCENE_API NodeId find(Graph& g, NodeId mesh);
/**
 * The edges a viewport draws a mesh's wire from: its cage, but for a mesh with pieces the cage as Pieces shows it, cut and
 * capped and without the hidden pieces, so nothing that isn't there gets a line. The result itself when no modifier
 * under Pieces adds edges to it.
 */
LILA_SCENE_API MeshPtr wireCage(Graph& g, NodeId mesh);
/** The pieces set to capLongSides whose seam can't take it, so their caps are inset from all sides. */
LILA_SCENE_API std::vector<int> jointsFailed(Graph& g, NodeId modifier);
/**
 * The mesh a modifier under Pieces bakes to when it is applied, when a seam is stepped (capLongSides): the base with the
 * joint's lines cut in, through the modifiers up to it. Null without one.
 */
LILA_SCENE_API MeshPtr jointedThrough(Graph& g, NodeId modifier, NodeId applied);
/** Whether a shown cap's uvs found no room beside the mesh's own and lie outside their uv tile. */
LILA_SCENE_API bool capUvsOutside(Graph& g, NodeId modifier);
/** The piece table of a piecesModifier, never null: missing entries are filled with default names. */
LILA_SCENE_API std::vector<PieceInfo> table(Graph& g, NodeId modifier, size_t atLeast = 0);
LILA_SCENE_API Layout layout(Graph& g, NodeId modifier);

/** A split plane a piecesModifier follows, in its mesh's object space: faces on the normal side go to piece above. */
struct PlaneSplit
{
    glm::dvec3 origin{0.0};
    glm::dvec3 normal{0.0, 1.0, 0.0};
    int above = 1;
    /** Mesh object space to the plane's own space, where a bounded plane spans x and z within half its width and length. */
    glm::dmat4 toPlane{1.0};
    double width = 0.0, length = 0.0;
    bool unbound = true;
    /** Whether a mesh-space point on the plane lies within its rectangle (always, unbound). */
    bool contains(const glm::dvec3& p) const
    {
        if (unbound)
            return true;
        const glm::dvec3 q = glm::dvec3(toPlane * glm::dvec4(p, 1.0));
        return std::abs(q.x) <= width * 0.5 && std::abs(q.z) <= length * 0.5;
    }
};
/** The modifier's split plane, from the current evaluation; nullopt when none is assigned. */
LILA_SCENE_API std::optional<PlaneSplit> planeSplit(Graph& g, NodeId modifier);
/** A piece's name ("Piece 3" for one without an entry). */
LILA_SCENE_API std::string pieceName(const std::vector<PieceInfo>& t, int piece);

/**
 * The piece and pieceFaces attrs a modifier gets to work on one piece (or only its cap) instead of the whole mesh. Above
 * a Pieces modifier, where the pieces and caps exist.
 */
LILA_SCENE_API std::vector<AttrDef> scopeAttrs();
/**
 * Whether an editor shows the attr: a modifier's or morph target's piece scope only on a mesh with a Pieces modifier, or
 * while it is set, so it can be cleared. True for every other attr.
 */
LILA_SCENE_API bool showsAttr(Graph& g, const Node& n, const std::string& attr);
/** fn on the part of in the modifier's piece scope picks, joined back to the rest; fn on all of in without a scope. */
LILA_SCENE_API geo::Mesh scoped(const geo::Mesh& in, const Node& modifier, const std::function<geo::Mesh(const geo::Mesh&)>& fn);

LILA_SCENE_API void registerTypes();
/** splitPieces, piecesFromSelection, combineAsPieces, splitPlane, assignSplitPlane, addPieceModifier, editPiece, pieces. */
LILA_SCENE_API void registerCommands();
} // namespace pieces
} // namespace lila::scene
