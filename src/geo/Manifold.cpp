#include "geo/Manifold.h"

#include "core/Profile.h"

#include <tbb/blocked_range.h>
#include <tbb/parallel_for.h>

#include <algorithm>
#include <cstdint>

namespace lila::geo
{
namespace
{
/** Whether p's faces, joined across its two-face edges, fall into more than one fan. */
bool severalFans(const Mesh& m, Index p, std::vector<Index>& faces, std::vector<Index>& parent)
{
    faces.clear();
    m.forEachPointCorner(p, [&](Index c) { faces.push_back(m.cornerFace(c)); });
    if (faces.size() < 2)
        return false;
    parent.resize(faces.size());
    for (size_t i = 0; i < parent.size(); ++i)
        parent[i] = Index(i);
    auto root = [&](Index i) {
        while (parent[i] != i)
            i = parent[i] = parent[parent[i]];
        return i;
    };
    auto slot = [&](Index f) { return Index(std::find(faces.begin(), faces.end(), f) - faces.begin()); };
    m.forEachPointEdge(p, [&](Index e) {
        if (m.edgeFaceCount(e) != 2)
            return;
        const Index c = m.edgeCorner(e);
        const Index a = slot(m.cornerFace(c)), b = slot(m.cornerFace(m.cornerRadial(c)));
        if (a < parent.size() && b < parent.size())
            parent[root(a)] = root(b);
    });
    size_t fans = 0;
    for (size_t i = 0; i < parent.size(); ++i)
        fans += root(Index(i)) == Index(i) ? 1 : 0;
    return fans > 1;
}
} // namespace

NonManifold findNonManifold(const Mesh& m)
{
    LILA_ZONE();

    NonManifold out;
    // 1 = on a non-manifold edge, 2 = several fans.
    std::vector<uint8_t> edgeBad(m.edgeCapacity(), 0), pointBad(m.pointCapacity(), 0);
    tbb::parallel_for(tbb::blocked_range<Index>(0, m.edgeCapacity(), 4096), [&](const tbb::blocked_range<Index>& r) {
        for (Index e = r.begin(); e < r.end(); ++e)
            edgeBad[e] = m.edgeValid(e) && m.edgeFaceCount(e) > 2;
    });
    for (Index e = 0; e < m.edgeCapacity(); ++e)
        if (edgeBad[e])
        {
            out.edges.push_back(e);
            pointBad[m.edgePoint(e, 0)] = pointBad[m.edgePoint(e, 1)] = 1;
        }
    tbb::parallel_for(tbb::blocked_range<Index>(0, m.pointCapacity(), 4096), [&](const tbb::blocked_range<Index>& r) {
        std::vector<Index> faces, parent;
        for (Index p = r.begin(); p < r.end(); ++p)
            if (!pointBad[p] && m.pointValid(p) && m.pointEdge(p) != kInvalid && severalFans(m, p, faces, parent))
                pointBad[p] = 2;
    });
    for (Index p = 0; p < m.pointCapacity(); ++p)
        if (pointBad[p])
        {
            out.points.push_back(p);
            out.touching += pointBad[p] == 2;
        }
    return out;
}
} // namespace lila::geo
