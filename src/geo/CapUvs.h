#pragma once
#include "core/Export.h"
#include "geo/Mesh.h"

#include <span>
#include <string_view>
#include <vector>

namespace lila::geo::pieces
{
/** One cap's faces: root, the flat top everything unfolds from, and all of them. */
struct CapFaces
{
    std::vector<Index> root, all;
    /** Faces of the piece along the cap's border, whose uv scale and tile the cap takes. */
    std::vector<Index> sides;
};

/** A cap in the mesh it was added to. */
struct PlacedCap
{
    Mesh* mesh = nullptr;
    const CapFaces* faces = nullptr;
};

/**
 * Gives caps uvs in every uv set: each unfolds from its top into one island at the scale of the faces along its border,
 * cut only at sharp corners, its longest side level in u, and goes to free space in the tile those faces use. whole is the
 * mesh before it was split, whose uvs stay where they are. A cap that doesn't fit goes to the right of its tile; where the
 * uvs tile or stack on purpose, so space is no concern, it goes over the border faces' own.
 */
void layOutCaps(const Mesh& whole, std::span<const PlacedCap> caps);
} // namespace lila::geo::pieces
