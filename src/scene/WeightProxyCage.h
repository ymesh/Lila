#pragma once

#include "geo/Mesh.h"

#include <glm/glm.hpp>

#include <string>
#include <vector>

/**
 * The weight proxy's mesh, laid out from the skeleton: a ring of quads round each limb at every joint, rings between
 * them for falloff, more where a span would leave long faces, quad patches where limbs branch and caps at the ends.
 */
namespace lila::scene::weightproxy::cage
{
struct Joint
{
    glm::dvec3 pos{0.0};
    int parent = -1;
    std::string name;
    /** Part of a hand the builder laid out: its bone is known to run inside the mesh. */
    bool hand = false;
    /** The bone from the parent only joins a finger to the palm, so no ring goes on it. */
    bool web = false;
    /** The ring's plane here when the bones either side don't say; zero otherwise. */
    glm::dvec3 ringNormal{0.0};
};

struct Options
{
    /** Rings between one joint's ring and the next. */
    int loopsPerBone = 1;
    /** Edges round the median limb; thicker limbs get more, at the same edge length. */
    int edgesAround = 8;
    /** Longest a face may run along a limb, in multiples of its width; longer spans get more rings. */
    double maxAspect = 3.0;
    /** Mirror the result across X = 0 or Z = 0 when the skeleton is symmetric there. */
    bool symmetry = true;
};

struct Result
{
    geo::Mesh mesh;
    int rings = 0;
    int patches = 0;
    /** Hands (or feet with toes) laid out with a tube per finger. */
    int hands = 0;
    double edgeLength = 0.0;
    /** The axis mirrored across (0 X, 2 Z), -1 when not mirrored. */
    int symmetricAxis = -1;
    std::vector<std::string> notes;
    std::string error;
    bool ok() const { return error.empty(); }
};

/**
 * Builds the proxy over surface, a closed mesh in the joints' space. skin is the meshes as they are: hands are cut from it,
 * since fingers fuse in a closed shape, and the finished points are drawn onto it where it lies within snap.
 */
Result build(const geo::Mesh& surface, const geo::Mesh& skin, double snap, const std::vector<Joint>& joints, const Options& o);
} // namespace lila::scene::weightproxy::cage
