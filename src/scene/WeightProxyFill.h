#pragma once

#include "geo/Mesh.h"

#include <glm/glm.hpp>

#include <array>
#include <string>
#include <vector>

/**
 * Fills the part of a surface between rings with quads: a limb's end beyond its last ring, or where several limbs meet. The
 * part is cut out of the surface itself, opened into discs along the shortest seams between the rings, and the quads are laid
 * on each disc one to one, so they can't fold or land on the far side of a thin part such as a palm.
 */
namespace lila::scene::weightproxy::cage
{
/** A surface as triangles, two to an edge: where more meet, it is parted so that pieces that only touch are separate. */
struct Triangles
{
    std::vector<glm::dvec3> points;
    std::vector<std::array<uint32_t, 3>> faces;
    /** The triangle over the edge from each corner to the next, or ~0 on a border. */
    std::vector<std::array<uint32_t, 3>> across;
};

Triangles triangles(const geo::Mesh& mesh);
geo::Mesh sheet(const Triangles& t);

struct FillRing
{
    glm::dvec3 origin{0.0}, normal{0.0};
    /** The plane's cut through the surface, closed and unrepeated, from these same triangles. */
    std::vector<glm::dvec3> loop;
    /** The ring's points, in order along the loop, an even number. */
    std::vector<glm::dvec3> points;
    /** The part to fill lies on the side the normal points to. */
    bool ahead = true;
};

/**
 * How edges run from ring to ring across a branch, front and back alike. Seams leave each ring at its first point and the
 * one half way round, so a half is the run of edges between them.
 */
struct Flow
{
    enum class Kind
    {
        /** Whichever layout comes out most even. */
        Any,
        /** Four rings: edges run from the first into the third (a spine into a neck), and from the second into the fourth. */
        Cross,
        /** Edges run from the first ring into all the others, side by side: a waist into legs, a palm into fingers. */
        Split
    };
    Kind kind = Kind::Any;
    /** Edges of each half that turn the corner into the next ring: by ring for Cross, by gap between limbs for Split. */
    std::vector<int> turn;
    /** For Split, the edges across each gap between limbs. */
    std::vector<int> gap;
};

struct Fill
{
    /** Points added; faces index the rings' points first, ring by ring, then these. */
    std::vector<glm::dvec3> points;
    std::vector<std::vector<uint32_t>> faces;
    std::string error;
};

/** Rings are given in order round the branch. edge is the size of quad wanted. A flow the surface can't take falls back to Any. */
Fill fillBetween(const Triangles& surface, const std::vector<FillRing>& rings, double edge, const Flow& flow = {});
} // namespace lila::scene::weightproxy::cage
