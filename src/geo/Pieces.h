#pragma once

#include "core/Export.h"

#include "geo/CapJoint.h"
#include "geo/Mesh.h"

#include <functional>
#include <string_view>
#include <vector>

namespace lila::geo
{
/**
 * Pieces: one mesh shaded and modified as a whole, then split into parts a game shows and hides on their own (the top
 * half of a door in a top-down game, a character's head). Each face carries its piece in a face int layer; faces without
 * the layer are piece 0.
 */
namespace pieces
{
inline constexpr std::string_view kLayer = "piece";
/** Face bool layer marking the faces a cap made (the cap and, with a profile, its rim), so later modifiers can find them. */
inline constexpr std::string_view kCapLayer = "lila:pieceCap";
/** Edge bool layer on a cap's rim: bevels leave these edges alone, so the rim meets the piece beside it unchanged. */
inline constexpr std::string_view kKeepSharpLayer = "lila:keepSharp";

/** Crease of the edges caps hold in place: a subdivision takes 1 off per level, and they have to last through all of them. */
inline constexpr float kRimCrease = 10.0f;

/** A cap's shape: inset from the border, then raised along the cap's normal (negative sinks it). Zero for a flat cap. */
struct CapProfile
{
    double inset = 0.0;
    double height = 0.0;
};

/** Face bool layer on a cap that closes a joint (CapJoint). */
inline constexpr std::string_view kJointLayer = "lila:pieceJoint";

/**
 * Marks every edge between a cap (kCapLayer) and the piece beside it as sharp: hard, fully creased and left alone by
 * bevels. A joint's own folds too, as the halves only fit while both keep its shape. Modifiers that rebuild edges drop those marks, so run it again after each.
 */
LILA_SCENE_API void keepRimsSharp(Mesh& mesh);

/** The face's piece, 0 without the layer. */
LILA_SCENE_API int pieceOf(const Mesh& mesh, Index face);
/** The pieces the mesh's faces use, sorted. {0} for a mesh without the layer, empty for one without faces. */
LILA_SCENE_API std::vector<int> used(const Mesh& mesh);
/** Faces per piece id, indexed by id (ids past the largest used are absent). */
LILA_SCENE_API std::vector<size_t> faceCounts(const Mesh& mesh);
/** Sets the faces' piece, adding the layer when missing. */
LILA_SCENE_API void assign(Mesh& mesh, std::span<const Index> faces, int piece);

/** Edges between faces of different pieces. */
LILA_SCENE_API std::vector<Index> seamEdges(const Mesh& mesh);

/** Whether a cap's uvs found no room in the uv tile of the faces beside it and lie outside it. */
LILA_SCENE_API bool capUvsOutside(const Mesh& mesh);

struct SplitOptions
{
    /** Pieces whose open border along a seam gets a cap. */
    std::function<bool(int piece)> capped;
    /** The shape of each capped piece's cap; flat when unset. */
    std::function<CapProfile(int piece)> profile;
    /** Seams cutJoints stepped: caps on either side of one follow it instead of their profile. */
    std::vector<CapJoint> joints;
    /** Store MikkTSpace tangents from uv0, computed on the whole mesh, in the corner tangent layer. */
    bool tangents = false;
    /** Compute and store the whole mesh's normals per corner first. Off when the pieces go on through other modifiers. */
    bool bakeNormals = true;
};

struct Piece
{
    int id = 0;
    Mesh mesh;
    /** The whole mesh's point each point of mesh came from. */
    std::vector<Index> source;
    /** Faces the caps added. */
    Index capFaces = 0;
};

/**
 * Splits the mesh into one mesh per piece. Normals (and tangents when asked) are computed on the whole mesh first and
 * stored per corner, so the pieces shade as the whole did across every seam. A cap reuses the border points, so skin
 * weights and morph offsets carried through `source` follow it; it shades flat and unfolds into one uv island of
 * its own in every uv set, at the texel density of the faces along its border, in space the whole mesh leaves free.
 */
LILA_SCENE_API std::vector<Piece> split(const Mesh& mesh, const SplitOptions& opts = {});

/** The pieces split and joined back as one mesh of disconnected parts, as a viewport shows them. hidden pieces are left out. */
LILA_SCENE_API Mesh splitJoined(const Mesh& mesh, const SplitOptions& opts, const std::function<bool(int piece)>& hidden = {});

/**
 * Moves the faces on the normal side of a plane into piece `above`, and faces of `above` behind it into `below`. With cut,
 * faces crossing the plane are cut along it first; without, they go by their centre. within (optional) limits the plane to the
 * points it accepts, such as a rectangle: faces whose centre it rejects stay as they are. Returns the faces left crossing it.
 */
LILA_SCENE_API size_t assignByPlane(Mesh& mesh, const glm::dvec3& origin, const glm::dvec3& normal, int above, int below, bool cut,
                                    double tolerance = 1e-3, const std::function<bool(const glm::dvec3&)>& within = {});

/**
 * Replaces face f by a flat ring and an inner face, its outline offset inward by inset. The offset is a true polygon
 * offset, so it stays clean where the outline has short edges such as bevelled corners. Returns the inner face, or
 * kInvalid (f left as it was) when the inset is wider than the face.
 */
LILA_SCENE_API Index insetFace(Mesh& mesh, Index f, double inset);

/**
 * Appends part (a cap made on its own) to into and joins each of its open border loops to the open border loop of the
 * given piece with as many points and the nearest centre, point for point: the cap takes the rim's points, so it closes
 * the piece exactly even where the two were shaped a little differently. The joined edges turn hard and creased, and a part without
 * stored normals gets its own where into has them.
 */
LILA_SCENE_API void attach(Mesh& into, const Mesh& part, int piece);

/**
 * Runs fn on the faces `inside` marks (per face capacity) as a mesh of their own and joins its result back to the other
 * faces, welding points that land on the others' points where the part was cut out. For a modifier on one piece, or on a
 * cap.
 */
LILA_SCENE_API Mesh applyToFaces(const Mesh& mesh, const std::vector<char>& inside, const std::function<Mesh(const Mesh&)>& fn);

/**
 * Per point weight confining a morph to one piece: 1 on points only that piece's faces use, 0 on points of other pieces.
 * Seam points weigh 0 with lockSeam (1 without), and with lockSeam the weight ramps up over `rings` edge rings inside the
 * piece so the change doesn't step at the seam. Point capacity long.
 */
LILA_SCENE_API std::vector<float> scopeWeights(const Mesh& mesh, int piece, bool lockSeam, int rings);
} // namespace pieces
} // namespace lila::geo
