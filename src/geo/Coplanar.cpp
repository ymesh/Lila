#include "geo/Coplanar.h"

#include "core/Profile.h"

#include <algorithm>
#include <array>
#include <map>
#include <cmath>
#include <numeric>
#include <set>
#include <unordered_map>

namespace lila::geo
{
namespace
{
using Flat2 = glm::dvec2;

/** Connected parts by shared points. */
std::vector<int> shellOfFaces(const Mesh& m, int& count)
{
    std::vector<Index> parent(m.pointCapacity());
    std::iota(parent.begin(), parent.end(), Index(0));
    auto find = [&](Index p) {
        while (parent[p] != p)
            p = parent[p] = parent[parent[p]];
        return p;
    };
    for (Index f = 0; f < m.faceCapacity(); ++f)
        if (m.faceValid(f))
        {
            const std::vector<Index> pts = m.facePoints(f);
            for (size_t k = 1; k < pts.size(); ++k)
                parent[find(pts[k])] = find(pts[0]);
        }
    std::unordered_map<Index, int> ids;
    std::vector<int> shell(m.faceCapacity(), -1);
    for (Index f = 0; f < m.faceCapacity(); ++f)
        if (m.faceValid(f))
        {
            const Index root = find(m.facePoints(f)[0]);
            auto [it, added] = ids.try_emplace(root, int(ids.size()));
            shell[f] = it->second;
        }
    count = int(ids.size());
    return shell;
}

double area2(const std::vector<Flat2>& p)
{
    double a = 0.0;
    for (size_t i = 0; i < p.size(); ++i)
        a += p[i].x * p[(i + 1) % p.size()].y - p[(i + 1) % p.size()].x * p[i].y;
    return 0.5 * a;
}

/** The area two convex polygons share (Sutherland-Hodgman). */
double overlapArea(std::vector<Flat2> subject, std::vector<Flat2> clipper)
{
    if (area2(subject) < 0.0)
        std::reverse(subject.begin(), subject.end());
    if (area2(clipper) < 0.0)
        std::reverse(clipper.begin(), clipper.end());
    for (size_t i = 0; i < clipper.size() && !subject.empty(); ++i)
    {
        const Flat2 a = clipper[i], b = clipper[(i + 1) % clipper.size()];
        auto inside = [&](Flat2 p) { return (b.x - a.x) * (p.y - a.y) - (b.y - a.y) * (p.x - a.x) >= -1e-9; };
        std::vector<Flat2> out;
        for (size_t k = 0; k < subject.size(); ++k)
        {
            const Flat2 p = subject[k], q = subject[(k + 1) % subject.size()];
            auto cut = [&] {
                const Flat2 r = q - p, s = b - a;
                const double den = r.x * s.y - r.y * s.x;
                if (std::abs(den) < 1e-15)
                    return q;
                const double t = ((a.x - p.x) * s.y - (a.y - p.y) * s.x) / den;
                return p + r * t;
            };
            if (inside(q))
            {
                if (!inside(p))
                    out.push_back(cut());
                out.push_back(q);
            }
            else if (inside(p))
                out.push_back(cut());
        }
        subject = std::move(out);
    }
    return subject.size() < 3 ? 0.0 : std::abs(area2(subject));
}

struct PlaneTri
{
    Index face;
    std::array<glm::dvec3, 3> p;
    glm::dvec3 n;
    double d;
};
} // namespace

std::vector<CoplanarOverlap> coplanarOverlaps(const Mesh& m, double tolerance, double minArea)
{
    LILA_ZONE();

    int shellCount = 0;
    const std::vector<int> shell = shellOfFaces(m, shellCount);
    std::vector<PlaneTri> tris;
    for (Index f = 0; f < m.faceCapacity(); ++f)
    {
        if (!m.faceValid(f))
            continue;
        const std::vector<Index> pts = m.facePoints(f);
        for (size_t k = 1; k + 1 < pts.size(); ++k)
        {
            const glm::dvec3 a = m.position(pts[0]), b = m.position(pts[k]), c = m.position(pts[k + 1]);
            glm::dvec3 n = glm::cross(b - a, c - a);
            const double l = glm::length(n);
            if (l < 1e-9)
                continue;
            n /= l;
            tris.push_back({f, {a, b, c}, n, glm::dot(n, a)});
        }
    }
    // Buckets by direction and plane offset; a neighbouring offset bucket is looked in too, so planes on a bucket edge meet.
    auto key = [&](const glm::dvec3& n, double d) {
        const int64_t nx = std::llround(n.x * 100.0), ny = std::llround(n.y * 100.0), nz = std::llround(n.z * 100.0);
        const int64_t dd = int64_t(std::floor(d / std::max(tolerance * 2.0, 1e-6)));
        return std::array<int64_t, 4>{nx, ny, nz, dd};
    };
    std::map<std::array<int64_t, 4>, std::vector<uint32_t>> buckets;
    for (uint32_t i = 0; i < tris.size(); ++i)
        buckets[key(tris[i].n, tris[i].d)].push_back(i);

    std::vector<CoplanarOverlap> out;
    std::set<std::pair<Index, Index>> seen;
    for (const auto& [k, idx] : buckets)
    {
        std::vector<uint32_t> group = idx;
        if (auto next = buckets.find({k[0], k[1], k[2], k[3] + 1}); next != buckets.end())
            group.insert(group.end(), next->second.begin(), next->second.end());
        if (group.size() < 2)
            continue;
        const glm::dvec3 n = tris[group[0]].n;
        glm::dvec3 u = glm::cross(n, std::abs(n.y) < 0.9 ? glm::dvec3(0, 1, 0) : glm::dvec3(1, 0, 0));
        u = glm::normalize(u);
        const glm::dvec3 v = glm::cross(n, u);
        std::vector<std::vector<Flat2>> flat(group.size());
        std::vector<std::array<double, 4>> box(group.size());
        for (size_t i = 0; i < group.size(); ++i)
        {
            const PlaneTri& t = tris[group[i]];
            Flat2 lo(1e300), hi(-1e300);
            for (const glm::dvec3& p : t.p)
            {
                const Flat2 q(glm::dot(p, u), glm::dot(p, v));
                flat[i].push_back(q);
                lo = glm::min(lo, q), hi = glm::max(hi, q);
            }
            box[i] = {lo.x, lo.y, hi.x, hi.y};
        }
        std::vector<size_t> order(group.size());
        std::iota(order.begin(), order.end(), size_t(0));
        std::sort(order.begin(), order.end(), [&](size_t a, size_t b) { return box[a][0] < box[b][0]; });
        for (size_t ia = 0; ia < order.size(); ++ia)
            for (size_t ib = ia + 1; ib < order.size(); ++ib)
            {
                const size_t a = order[ia], b = order[ib];
                if (box[b][0] >= box[a][2])
                    break;
                const PlaneTri &ta = tris[group[a]], &tb = tris[group[b]];
                if (box[b][1] >= box[a][3] || box[a][1] >= box[b][3] || shell[ta.face] == shell[tb.face] || ta.face == tb.face)
                    continue;
                if (glm::dot(ta.n, tb.n) < 0.999 || std::abs(ta.d - tb.d) > tolerance)
                    continue;
                const double area = overlapArea(flat[a], flat[b]);
                if (area <= minArea)
                    continue;
                const auto pair = std::minmax(ta.face, tb.face);
                if (!seen.insert({pair.first, pair.second}).second)
                    continue;
                out.push_back({ta.face, tb.face, shell[ta.face], shell[tb.face], area, ta.n});
            }
    }
    return out;
}

int separateCoplanar(Mesh& m, double offset, int passes)
{
    LILA_ZONE();

    std::set<int> movedShells;
    for (int pass = 0; pass < passes; ++pass)
    {
        const std::vector<CoplanarOverlap> found = coplanarOverlaps(m);
        if (found.empty())
            break;
        int count = 0;
        const std::vector<int> shell = shellOfFaces(m, count);
        std::vector<glm::dvec3> lo(size_t(count), glm::dvec3(1e300)), hi(size_t(count), glm::dvec3(-1e300));
        for (Index f = 0; f < m.faceCapacity(); ++f)
            if (m.faceValid(f))
                for (Index p : m.facePoints(f))
                {
                    lo[size_t(shell[f])] = glm::min(lo[size_t(shell[f])], m.position(p));
                    hi[size_t(shell[f])] = glm::max(hi[size_t(shell[f])], m.position(p));
                }
        auto size = [&](int s) {
            const glm::dvec3 e = hi[size_t(s)] - lo[size_t(s)];
            return e.x * e.y + e.y * e.z + e.z * e.x;
        };
        // One move per shell per pass: the sum of the normals it has to clear, normalised. A normal against the sum so far
        // (a part flush on both faces, front and back) is left out: moving along either clears both.
        std::unordered_map<int, glm::dvec3> push;
        for (const CoplanarOverlap& o : found)
        {
            const int s = size(o.shellA) <= size(o.shellB) ? o.shellA : o.shellB;
            glm::dvec3& sum = push.try_emplace(s, glm::dvec3(0.0)).first->second;
            if (glm::dot(sum, o.normal) >= 0.0)
                sum += o.normal;
        }
        std::vector<glm::dvec3> delta(size_t(count), glm::dvec3(0.0));
        for (const auto& [s, n] : push)
            if (glm::length(n) > 1e-9)
            {
                delta[size_t(s)] = glm::normalize(n) * offset;
                movedShells.insert(s);
            }
        std::vector<char> done(m.pointCapacity(), 0);
        for (Index f = 0; f < m.faceCapacity(); ++f)
            if (m.faceValid(f) && glm::length(delta[size_t(shell[f])]) > 0.0)
                for (Index p : m.facePoints(f))
                    if (!done[p])
                    {
                        done[p] = 1;
                        m.setPosition(p, m.position(p) + delta[size_t(shell[f])]);
                    }
    }
    return int(movedShells.size());
}
} // namespace lila::geo
