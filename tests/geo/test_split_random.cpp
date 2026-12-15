#include "TestUtil.h"

#include "geo/Primitives.h"
#include "geo/SplitRandom.h"

#include <doctest/doctest.h>

using namespace lila::geo;

namespace
{
std::vector<Index> liveFaces(const Mesh& m)
{
    std::vector<Index> out;
    for (Index f = 0; f < m.faceCapacity(); ++f)
        if (m.faceValid(f))
            out.push_back(f);
    return out;
}
} // namespace

TEST_CASE("splitFacesRandom cuts every quad of a cube and keeps it closed")
{
    Mesh m = makeCube();
    RandomSplitOptions o;
    o.seed = 4;
    const std::vector<Index> pieces = splitFacesRandom(m, liveFaces(m), o);
    CHECK(pieces.size() > 6);
    CHECK(m.numFaces() == Index(pieces.size()));
    CHECK(m.validate().empty());
    for (Index e = 0; e < m.edgeCapacity(); ++e)
        if (m.edgeValid(e))
            CHECK(m.edgeFaceCount(e) == 2);
}

TEST_CASE("splitFacesRandom is the same for a seed and leaves faces that aren't quads whole")
{
    auto run = [](uint32_t seed) {
        Mesh m = makeCube();
        RandomSplitOptions o;
        o.seed = seed;
        splitFacesRandom(m, liveFaces(m), o);
        return m.numFaces();
    };
    CHECK(run(1) == run(1));

    Mesh m = makeCube();
    const Index f = liveFaces(m)[0];
    const std::vector<Index> pts = m.facePoints(f);
    m.splitEdge(m.findEdge(pts[0], pts[1]), 0.5);
    const Index tri[] = {f};
    CHECK(splitFacesRandom(m, tri, {}).size() == 1);
}
