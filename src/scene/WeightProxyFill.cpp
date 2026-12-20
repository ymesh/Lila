#include "scene/WeightProxyFill.h"

#include "core/Profile.h"
#include "geo/Bvh.h"
#include "retopo/Patch.h"

#include <Eigen/Sparse>
#include <Eigen/SparseLU>

#include <algorithm>
#include <cmath>
#include <numbers>
#include <numeric>
#include <queue>
#include <unordered_map>
#include <unordered_set>

namespace lila::scene::weightproxy::cage
{
namespace
{
using Id = uint32_t;
constexpr Id kNone = ~Id(0);

uint64_t key(Id a, Id b) { return (uint64_t(std::min(a, b)) << 32) | std::max(a, b); }

double distanceToLoop(const std::vector<glm::dvec3>& loop, const glm::dvec3& p)
{
    double best = 1e300;
    for (size_t i = 0; i < loop.size(); ++i)
    {
        const glm::dvec3 a = loop[i], d = loop[(i + 1) % loop.size()] - a;
        const double l = glm::dot(d, d);
        best = std::min(best, glm::length(p - (a + d * (l > 0.0 ? std::clamp(glm::dot(p - a, d) / l, 0.0, 1.0) : 0.0))));
    }
    return best;
}

/** The area a ring goes round. */
struct Disc
{
    glm::dvec3 centre{0.0}, u{0.0}, v{0.0};
    double reach = 0.0;
    std::vector<glm::dvec2> rim;

    explicit Disc(const FillRing& ring)
    {
        for (const glm::dvec3& p : ring.loop)
            centre += p / double(ring.loop.size());
        u = glm::normalize(glm::cross(ring.normal, std::abs(ring.normal.x) < 0.9 ? glm::dvec3(1, 0, 0) : glm::dvec3(0, 1, 0)));
        v = glm::cross(ring.normal, u);
        for (const glm::dvec3& p : ring.loop)
        {
            reach = std::max(reach, glm::length(p - centre));
            rim.push_back(flat(p));
        }
    }

    glm::dvec2 flat(const glm::dvec3& p) const { return {glm::dot(p - centre, u), glm::dot(p - centre, v)}; }

    bool contains(const glm::dvec3& p) const
    {
        const glm::dvec2 q = flat(p);
        bool in = false;
        for (size_t i = 0, j = rim.size() - 1; i < rim.size(); j = i++)
            if ((rim[i].y > q.y) != (rim[j].y > q.y) && q.x < (rim[j].x - rim[i].x) * (q.y - rim[i].y) / (rim[j].y - rim[i].y) + rim[i].x)
                in = !in;
        return in;
    }
};

class Region
{
public:
    Region(const Triangles& surface, const std::vector<FillRing>& rings, double edge, const Flow& flow, bool trim)
        : mRings(rings), mDiscs(rings.begin(), rings.end()), mEdge(edge), mFlow(flow), mTrim(trim)
    {
        gather(surface);
    }

    Fill run()
    {
        for (size_t r = 0; r < mRings.size(); ++r)
            cutRing(int(r));
        if (!isolate() || !closeHoles() || !checkShape())
            return std::move(mOut);
        refine();
        if (!placeRings())
            return std::move(mOut);
        if (mRings.size() > 1 && !openSeams())
            return std::move(mOut);
        if (!fillDiscs())
            return std::move(mOut);
        relax();
        return std::move(mOut);
    }

private:
    enum class Cross : char
    {
        Ring,
        /** The ring's plane meets surface the ring doesn't follow: a garment's lining inside it, a flap beside it. */
        Stray
    };

    std::vector<glm::dvec3> mP;
    std::vector<std::array<Id, 3>> mT;
    const std::vector<FillRing>& mRings;
    /** The surface's triangles the rings' planes cut, and the one each of mT came from. */
    std::unordered_map<Id, std::vector<std::pair<int, Cross>>> mCuts;
    std::vector<Id> mFrom;
    std::vector<Disc> mDiscs;
    double mEdge;
    Flow mFlow;
    /** Edges along each seam, and for a flow how many of them lie beside each ring's own rows of quads. */
    std::vector<int> mSegments, mRows;
    /** Also cut off surface that crosses a ring's plane beside the ring. */
    bool mTrim;
    Fill mOut;
    /** Edges on a ring, by ring; kStray for those cut off apart from it. */
    std::unordered_map<uint64_t, int> mWall;
    static constexpr int kStray = -1;
    /** Edges on a seam between rings. */
    std::unordered_set<uint64_t> mSeam;
    /** Vertices that carry a point of the result, and which. */
    std::unordered_map<Id, uint32_t> mMark;
    std::vector<std::vector<Id>> mRingVerts;
    std::vector<size_t> mFirst;
    /** Where each ring's seams to the ring before and after leave it, as indices into its points. */
    std::vector<int> mToPrev, mToNext;

    bool fail(std::string why)
    {
        mOut.error = std::move(why);
        return false;
    }

    double height(int r, const glm::dvec3& p) const { return glm::dot(p - mRings[size_t(r)].origin, mRings[size_t(r)].normal); }

    /** The corner alone on its side of ring r's plane, or 3 when the plane misses the triangle. */
    size_t loneCorner(int r, const std::array<glm::dvec3, 3>& p) const
    {
        const bool s0 = height(r, p[0]) >= 0.0, s1 = height(r, p[1]) >= 0.0, s2 = height(r, p[2]) >= 0.0;
        return s0 == s1 && s1 == s2 ? 3 : s1 == s2 ? 0 : s0 == s2 ? 1 : 2;
    }

    glm::dvec3 crossing(int r, const glm::dvec3& a, const glm::dvec3& b) const
    {
        const double da = height(r, a), db = height(r, b);
        return glm::mix(a, b, da / (da - db));
    }

    /** The triangles ring r's plane cuts, a whole loop of them at a time: neighbours that overlap can lie partly inside the ring. */
    void findCuts(const Triangles& surface, int r)
    {
        std::unordered_map<Id, glm::dvec3> mids;
        std::vector<Id> order;
        for (Id t = 0; t < surface.faces.size(); ++t)
        {
            const auto& f = surface.faces[t];
            const std::array<glm::dvec3, 3> p{surface.points[f[0]], surface.points[f[1]], surface.points[f[2]]};
            if (const size_t k = loneCorner(r, p); k < 3)
            {
                mids[t] = 0.5 * (crossing(r, p[k], p[(k + 1) % 3]) + crossing(r, p[k], p[(k + 2) % 3]));
                order.push_back(t);
            }
        }
        const Disc& d = mDiscs[size_t(r)];
        std::unordered_set<Id> seen;
        std::vector<std::vector<Id>> loops;
        size_t ring = 0, most = 0;
        for (Id s : order)
        {
            if (!seen.insert(s).second)
                continue;
            std::vector<Id> loop{s};
            for (size_t i = 0; i < loop.size(); ++i)
                for (size_t k = 0; k < 3; ++k)
                {
                    const auto& f = surface.faces[loop[i]];
                    const Id o = surface.across[loop[i]][k];
                    const bool cut = (height(r, surface.points[f[k]]) >= 0.0) != (height(r, surface.points[f[(k + 1) % 3]]) >= 0.0);
                    if (cut && o != kNone && seen.insert(o).second)
                        loop.push_back(o);
                }
            const size_t on = size_t(std::count_if(loop.begin(), loop.end(), [&](Id t) {
                return glm::length(mids[t] - d.centre) <= 1.01 * d.reach && distanceToLoop(mRings[size_t(r)].loop, mids[t]) <= 1e-5 * d.reach;
            }));
            if (on > most)
            {
                most = on;
                ring = loops.size();
            }
            loops.push_back(std::move(loop));
        }
        for (size_t i = 0; i < loops.size(); ++i)
        {
            const auto& l = loops[i];
            const bool isRing = most > 0 && i == ring;
            const bool stray = mTrim ? std::any_of(l.begin(), l.end(), [&](Id t) { return glm::length(mids[t] - d.centre) < 2.0 * d.reach; })
                                     : std::all_of(l.begin(), l.end(), [&](Id t) { return d.contains(mids[t]); });
            if (isRing || stray)
                for (Id t : l)
                    mCuts[t].push_back({r, isRing ? Cross::Ring : Cross::Stray});
        }
    }

    /** Takes the triangles the rings run through and those between them. */
    void gather(const Triangles& surface)
    {
        for (int r = 0; r < int(mRings.size()); ++r)
            findCuts(surface, r);
        std::vector<char> state(surface.faces.size(), 0);
        std::vector<Id> todo, taken;
        for (const auto& [t, cuts] : mCuts)
        {
            state[t] = 1;
            taken.push_back(t);
        }
        auto visit = [&](Id o) {
            if (o != kNone && !state[o])
            {
                state[o] = 1;
                todo.push_back(o);
                taken.push_back(o);
            }
        };
        for (const auto& [t, cuts] : mCuts)
            for (size_t k = 0; k < 3; ++k)
            {
                const auto& f = surface.faces[t];
                bool inside = true;
                for (const auto& [r, kind] : cuts)
                    for (Id v : {f[k], f[(k + 1) % 3]})
                        inside = inside && (height(r, surface.points[v]) >= 0.0) == mRings[size_t(r)].ahead;
                if (inside)
                    visit(surface.across[t][k]);
            }
        while (!todo.empty())
        {
            const Id t = todo.back();
            todo.pop_back();
            for (Id o : surface.across[t])
                visit(o);
        }
        std::sort(taken.begin(), taken.end());
        std::unordered_map<Id, Id> map;
        for (Id t : taken)
        {
            std::array<Id, 3> f = surface.faces[t];
            for (Id& v : f)
            {
                const auto [it, added] = map.try_emplace(v, Id(mP.size()));
                if (added)
                    mP.push_back(surface.points[v]);
                v = it->second;
            }
            mT.push_back(f);
            mFrom.push_back(t);
        }
    }

    /** Splits the triangles a ring runs through along it. */
    void cutRing(int r)
    {
        std::unordered_map<uint64_t, Id> at;
        auto point = [&](Id a, Id b) {
            const auto [it, added] = at.try_emplace(key(a, b), Id(mP.size()));
            if (added)
            {
                const glm::dvec3 x = crossing(r, mP[a], mP[b]);
                mP.push_back(x);
            }
            return it->second;
        };
        const size_t n = mT.size();
        for (size_t t = 0; t < n; ++t)
        {
            const auto cuts = mCuts.find(mFrom[t]);
            if (cuts == mCuts.end())
                continue;
            const auto cut = std::find_if(cuts->second.begin(), cuts->second.end(), [&](const auto& c) { return c.first == r; });
            if (cut == cuts->second.end())
                continue;
            const std::array<Id, 3> v = mT[t];
            const size_t k = loneCorner(r, {mP[v[0]], mP[v[1]], mP[v[2]]});
            if (k == 3)
                continue;
            const Id a = v[k], b = v[(k + 1) % 3], c = v[(k + 2) % 3];
            const Id p = point(a, b), q = point(a, c);
            mT[t] = {a, p, q};
            mT.push_back({p, b, c});
            mT.push_back({p, c, q});
            mFrom.insert(mFrom.end(), 2, mFrom[t]);
            mWall[key(p, q)] = cut->second == Cross::Ring ? r : kStray;
        }
    }

    std::unordered_map<uint64_t, std::array<Id, 2>> edgeFaces(const std::vector<std::array<Id, 3>>& faces, bool* manifold = nullptr) const
    {
        std::unordered_map<uint64_t, std::array<Id, 2>> out;
        out.reserve(faces.size() * 2);
        for (size_t t = 0; t < faces.size(); ++t)
            for (size_t k = 0; k < 3; ++k)
            {
                auto [it, added] = out.try_emplace(key(faces[t][k], faces[t][(k + 1) % 3]), std::array<Id, 2>{Id(t), kNone});
                if (!added && it->second[1] == kNone)
                    it->second[1] = Id(t);
                else if (!added && manifold)
                    *manifold = false;
            }
        return out;
    }

    /** Keeps what the rings close in. */
    bool isolate()
    {
        const auto edges = edgeFaces(mT);
        std::vector<char> in(mT.size(), 0);
        std::vector<Id> todo;
        std::vector<char> seen(mRings.size(), 0);
        for (const auto& [e, r] : mWall)
        {
            if (r == kStray)
                continue;
            const auto it = edges.find(e);
            if (it == edges.end())
                continue;
            for (Id t : it->second)
            {
                if (t == kNone || in[t])
                    continue;
                // The corner off the ring tells the side; a sliver's middle may not.
                const Id a = Id(e >> 32), b = Id(e & 0xffffffffu);
                const Id off = mT[t][0] != a && mT[t][0] != b ? mT[t][0] : mT[t][1] != a && mT[t][1] != b ? mT[t][1] : mT[t][2];
                if ((height(r, mP[off]) >= 0.0) != mRings[size_t(r)].ahead)
                    continue;
                in[t] = 1;
                todo.push_back(t);
                seen[size_t(r)] = 1;
            }
        }
        if (std::find(seen.begin(), seen.end(), 0) != seen.end())
            return fail("a ring doesn't lie on the surface");
        while (!todo.empty())
        {
            const Id t = todo.back();
            todo.pop_back();
            for (size_t k = 0; k < 3; ++k)
            {
                const uint64_t e = key(mT[t][k], mT[t][(k + 1) % 3]);
                if (mWall.contains(e))
                    continue;
                for (Id o : edges.at(e))
                    if (o != kNone && !in[o])
                    {
                        in[o] = 1;
                        todo.push_back(o);
                    }
            }
        }
        for (const auto& [e, r] : mWall)
            if (const auto it = edges.find(e); r != kStray && it != edges.end() && it->second[1] != kNone && in[it->second[0]] && in[it->second[1]])
                return fail("the rings don't close it off");
        std::vector<std::array<Id, 3>> kept;
        for (size_t t = 0; t < mT.size(); ++t)
            if (in[t])
                kept.push_back(mT[t]);
        mT = std::move(kept);
        compact();
        return true;
    }

    void compact()
    {
        std::vector<Id> map(mP.size(), kNone);
        std::vector<glm::dvec3> p;
        for (auto& t : mT)
            for (Id& v : t)
            {
                if (map[v] == kNone)
                {
                    map[v] = Id(p.size());
                    p.push_back(mP[v]);
                }
                v = map[v];
            }
        std::unordered_map<uint64_t, int> wall;
        for (const auto& [e, r] : mWall)
            if (const Id a = map[size_t(e >> 32)], b = map[size_t(e & 0xffffffffu)]; a != kNone && b != kNone)
                wall[key(a, b)] = r;
        mP = std::move(p);
        mWall = std::move(wall);
    }

    /** Edges with one face, as loops. simple turns false where they cross or the surface isn't a clean sheet. */
    std::vector<std::vector<Id>> borderLoops(const std::vector<std::array<Id, 3>>& faces, bool* simple) const
    {
        const auto edges = edgeFaces(faces, simple);
        std::unordered_map<Id, Id> next;
        for (const auto& t : faces)
            for (size_t k = 0; k < 3; ++k)
            {
                const Id a = t[k], b = t[(k + 1) % 3];
                if (edges.at(key(a, b))[1] == kNone && !next.try_emplace(a, b).second)
                    *simple = false;
            }
        std::vector<std::vector<Id>> loops;
        std::unordered_set<Id> used;
        // From the lowest vertex, so the same shape always gives the same loops.
        std::vector<Id> starts;
        for (const auto& [a, b] : next)
            starts.push_back(a);
        std::sort(starts.begin(), starts.end());
        for (Id s : starts)
        {
            if (used.contains(s))
                continue;
            std::vector<Id> loop;
            for (Id v = s; used.insert(v).second;)
            {
                loop.push_back(v);
                const auto it = next.find(v);
                if (it == next.end())
                {
                    *simple = false;
                    break;
                }
                v = it->second;
            }
            loops.push_back(std::move(loop));
        }
        return loops;
    }

    /** Covers openings the mesh has of its own, such as a glove's wrist. */
    bool closeHoles()
    {
        bool simple = true;
        for (const auto& loop : borderLoops(mT, &simple))
        {
            if (const auto it = mWall.find(key(loop[0], loop[1 % loop.size()])); it != mWall.end() && it->second != kStray)
                continue;
            glm::dvec3 c(0.0);
            for (Id v : loop)
                c += mP[v] / double(loop.size());
            const Id centre = Id(mP.size());
            mP.push_back(c);
            for (size_t i = 0; i < loop.size(); ++i)
                mT.push_back({loop[(i + 1) % loop.size()], loop[i], centre});
        }
        return simple || fail("the surface there isn't a clean sheet");
    }

    /** One piece with a border per ring and no tunnel through it. */
    bool checkShape()
    {
        std::unordered_set<Id> v;
        for (const auto& t : mT)
            v.insert(t.begin(), t.end());
        bool manifold = true;
        const auto edges = edgeFaces(mT, &manifold);
        if (!manifold)
            return fail("the surface there isn't a clean sheet");
        const long long euler = (long long)v.size() - (long long)edges.size() + (long long)mT.size(), want = 2 - (long long)mRings.size();
        if (euler == want)
            return true;
        return fail(euler > want ? "the surface there is in separate pieces" : "parts of the surface there touch, leaving a hole through it");
    }

    /** Splits long edges until the region is finer than the quads that will lie on it. */
    void refine()
    {
        const double limit = 0.35 * mEdge;
        for (int pass = 0; pass < 6 && mT.size() < 40000; ++pass)
        {
            std::unordered_map<uint64_t, Id> mid;
            for (const auto& t : mT)
                for (size_t k = 0; k < 3; ++k)
                {
                    const Id a = t[k], b = t[(k + 1) % 3], m = Id(mP.size());
                    if (glm::length(mP[a] - mP[b]) <= limit || !mid.try_emplace(key(a, b), m).second)
                        continue;
                    mP.push_back(0.5 * (mP[a] + mP[b]));
                    if (const auto it = mWall.find(key(a, b)); it != mWall.end())
                    {
                        const int r = it->second;
                        mWall.erase(it);
                        mWall[key(a, m)] = r;
                        mWall[key(m, b)] = r;
                    }
                }
            if (mid.empty())
                return;
            std::vector<std::array<Id, 3>> out;
            out.reserve(mT.size() * 3);
            for (const auto& t : mT)
            {
                std::array<Id, 3> m;
                int n = 0;
                for (size_t k = 0; k < 3; ++k)
                {
                    const auto it = mid.find(key(t[k], t[(k + 1) % 3]));
                    m[k] = it == mid.end() ? kNone : it->second;
                    n += it != mid.end();
                }
                if (n == 0)
                    out.push_back(t);
                else if (n == 3)
                {
                    out.push_back({t[0], m[0], m[2]});
                    out.push_back({m[0], t[1], m[1]});
                    out.push_back({m[2], m[1], t[2]});
                    out.push_back({m[0], m[1], m[2]});
                }
                else if (n == 1)
                {
                    const size_t k = m[0] != kNone ? 0 : m[1] != kNone ? 1 : 2;
                    const Id a = t[k], b = t[(k + 1) % 3], c = t[(k + 2) % 3];
                    out.push_back({a, m[k], c});
                    out.push_back({m[k], b, c});
                }
                else
                {
                    // Turned so the whole edge runs from the third corner to the first.
                    const size_t k = m[2] == kNone ? 0 : m[0] == kNone ? 1 : 2;
                    const Id a = t[k], b = t[(k + 1) % 3], c = t[(k + 2) % 3], x = m[k], y = m[(k + 1) % 3];
                    out.push_back({x, b, y});
                    if (glm::length(mP[a] - mP[y]) < glm::length(mP[x] - mP[c]))
                    {
                        out.push_back({a, x, y});
                        out.push_back({a, y, c});
                    }
                    else
                    {
                        out.push_back({a, x, c});
                        out.push_back({x, y, c});
                    }
                }
            }
            mT = std::move(out);
        }
    }

    /** Gives each ring point its vertex on the region's border. */
    bool placeRings()
    {
        bool simple = true;
        const auto loops = borderLoops(mT, &simple);
        if (!simple || loops.size() != mRings.size())
            return fail("the rings don't close it off");
        uint32_t first = 0;
        for (size_t r = 0; r < mRings.size(); ++r)
        {
            mFirst.push_back(first);
            const std::vector<Id>* loop = nullptr;
            for (const auto& l : loops)
                if (const auto it = mWall.find(key(l[0], l[1])); it != mWall.end() && it->second == int(r))
                    loop = &l;
            const auto& pts = mRings[r].points;
            if (!loop || loop->size() < pts.size())
                return fail("a ring doesn't lie on the surface");
            const size_t n = loop->size();
            auto vert = [&](size_t start, int dir, size_t i) { return (*loop)[dir > 0 ? (start + i) % n : (start + n - i % n) % n]; };
            size_t start = 0;
            for (size_t i = 1; i < n; ++i)
                if (glm::length(mP[(*loop)[i]] - pts[0]) < glm::length(mP[(*loop)[start]] - pts[0]))
                    start = i;
            // The ring's points may run either way round the border.
            double bestCost = 1e300;
            std::vector<Id> best;
            for (int dir : {1, -1})
            {
                std::vector<Id> v{(*loop)[start]};
                double cost = 0.0;
                size_t at = 0;
                for (size_t k = 1; k < pts.size(); ++k)
                {
                    // The nearest vertex ahead that leaves one for each point still to come.
                    size_t pick = at + 1;
                    for (size_t i = at + 1; i + (pts.size() - k) <= n; ++i)
                        if (glm::length(mP[vert(start, dir, i)] - pts[k]) < glm::length(mP[vert(start, dir, pick)] - pts[k]))
                            pick = i;
                    at = pick;
                    v.push_back(vert(start, dir, at));
                    cost += glm::length(mP[v.back()] - pts[k]);
                }
                if (cost < bestCost)
                {
                    bestCost = cost;
                    best = std::move(v);
                }
            }
            for (size_t k = 0; k < best.size(); ++k)
                mMark[best[k]] = first + uint32_t(k);
            mRingVerts.push_back(std::move(best));
            first += uint32_t(pts.size());
        }
        return true;
    }

    uint32_t ringPoints() const { return uint32_t(mFirst.back() + mRings.back().points.size()); }

    std::vector<std::vector<std::pair<Id, double>>> neighbours() const
    {
        std::vector<std::vector<std::pair<Id, double>>> out(mP.size());
        for (const auto& [e, f] : edgeFaces(mT))
        {
            const Id a = Id(e >> 32), b = Id(e & 0xffffffffu);
            const double l = glm::length(mP[a] - mP[b]);
            out[a].push_back({b, l});
            out[b].push_back({a, l});
        }
        for (auto& n : out)
            std::sort(n.begin(), n.end());
        return out;
    }

    /** Distances from a vertex over the surface; a shut vertex can be reached but not passed. */
    void walk(Id from, const std::vector<std::vector<std::pair<Id, double>>>& near, const std::vector<char>& shut, std::vector<double>& dist,
              std::vector<Id>& back) const
    {
        dist.assign(mP.size(), 1e300);
        back.assign(mP.size(), kNone);
        std::priority_queue<std::pair<double, Id>, std::vector<std::pair<double, Id>>, std::greater<>> q;
        dist[from] = 0.0;
        q.push({0.0, from});
        while (!q.empty())
        {
            const auto [d, v] = q.top();
            q.pop();
            if (d > dist[v] || (shut[v] && v != from))
                continue;
            for (auto [o, l] : near[v])
                if (d + l < dist[o])
                {
                    dist[o] = d + l;
                    back[o] = v;
                    q.push({d + l, o});
                }
        }
    }

    /** Seams between each ring and the next, leaving each ring at two places well apart, as short as they can be together. */
    bool openSeams()
    {
        const size_t d = mRings.size();
        const auto near = neighbours();
        std::vector<char> shut(mP.size(), 0);
        for (const auto& [e, r] : mWall)
            if (r != kStray)
                shut[size_t(e >> 32)] = shut[size_t(e & 0xffffffffu)] = 1;
        std::vector<std::vector<std::vector<double>>> cost(d);
        std::vector<double> dist;
        std::vector<Id> back;
        for (size_t i = 0; i < d; ++i)
            for (Id v : mRingVerts[i])
            {
                walk(v, near, shut, dist, back);
                std::vector<double> row;
                for (Id o : mRingVerts[(i + 1) % d])
                    row.push_back(dist[o]);
                cost[i].push_back(std::move(row));
            }
        mToNext.assign(d, 0);
        mToPrev.assign(d, 0);
        if (mFlow.kind != Flow::Kind::Any)
        {
            chooseSides(cost);
            return laySeams(near, shut);
        }
        auto count = [&](size_t i) { return int(mRingVerts[i].size()); };
        auto apart = [&](size_t i, int a, int b) {
            const int n = count(i), k = ((b - a) % n + n) % n, m = std::min(k, n - k);
            // Half way round from each other is best; under a quarter isn't allowed.
            return m < std::max(1, n / 4) ? 1e6 : 0.25 * mEdge * double(n / 2 - m);
        };
        for (size_t i = 0; i < d; ++i)
        {
            double best = 1e300;
            for (int a = 0; a < count(i); ++a)
                for (int b = 0; b < count((i + 1) % d); ++b)
                    if (cost[i][size_t(a)][size_t(b)] < best)
                    {
                        best = cost[i][size_t(a)][size_t(b)];
                        mToNext[i] = a;
                        mToPrev[(i + 1) % d] = b;
                    }
        }
        // One ring at a time until none can move for the better.
        for (int pass = 0; pass < 20; ++pass)
        {
            bool moved = false;
            for (size_t i = 0; i < d; ++i)
            {
                const size_t n = (i + 1) % d, p = (i + d - 1) % d;
                double best = 1e300;
                int a = mToPrev[i], b = mToNext[i];
                for (int x = 0; x < count(i); ++x)
                    for (int y = 0; y < count(i); ++y)
                        if (const double c = cost[p][size_t(mToNext[p])][size_t(x)] + cost[i][size_t(y)][size_t(mToPrev[n])] + apart(i, x, y);
                            c < best - 1e-9)
                        {
                            best = c;
                            a = x;
                            b = y;
                        }
                moved = moved || a != mToPrev[i] || b != mToNext[i];
                mToPrev[i] = a;
                mToNext[i] = b;
            }
            if (!moved)
                break;
        }

        return laySeams(near, shut);
    }

    /** Which of each ring's two seam points faces the ring before and which the one after. */
    void chooseSides(const std::vector<std::vector<std::vector<double>>>& cost)
    {
        const size_t d = mRings.size();
        double best = 1e300;
        for (size_t bits = 0; bits < (size_t(1) << d); ++bits)
        {
            auto end = [&](size_t r, bool next) { return ((bits >> r) & 1) == size_t(next) ? size_t(0) : mRingVerts[r].size() / 2; };
            double sum = 0.0;
            for (size_t r = 0; r < d; ++r)
                sum += cost[r][end(r, true)][end((r + 1) % d, false)];
            if (sum >= best)
                continue;
            best = sum;
            for (size_t r = 0; r < d; ++r)
            {
                mToPrev[r] = int(end(r, false));
                mToNext[r] = int(end(r, true));
            }
        }
    }

    /** Rows of quads beside each ring before its edges part ways, so the seams come out near their length over the edge wanted. */
    std::vector<int> flowSegments(const std::vector<double>& length, double depth)
    {
        const size_t d = mRings.size();
        auto wanted = [&](double l) { return std::max(1, int(std::lround(l / mEdge))); };
        mRows.assign(d, 0);
        std::vector<int> out(d);
        if (mFlow.kind == Flow::Kind::Cross)
        {
            const int low = wanted(0.5 * (length[0] + length[3])), high = wanted(0.5 * (length[1] + length[2]));
            const int side = std::clamp(high / 2, 1, std::max(1, low - 1));
            mRows = {low - side, side, std::max(0, high - side), side};
            for (size_t i = 0; i < d; ++i)
                out[i] = mRows[i] + mRows[(i + 1) % d];
            return out;
        }
        // The same rows on every limb, as few as the tightest gap asks for.
        int rows = 100;
        for (size_t w = 0; w + 2 < d; ++w)
            rows = std::min(rows, std::max(0, (wanted(length[w + 1]) - mFlow.gap[w]) / 2));
        // Between the sides' length and the middle's: a chest is deep in front and short at the armpits.
        const int side = wanted(0.25 * (length[0] + length[d - 1]) + 0.5 * depth);
        rows = std::min(rows, std::max(0, side - 1));
        for (size_t i = 1; i < d; ++i)
            mRows[i] = rows;
        mRows[0] = std::max(1, side - rows);
        out[0] = out[d - 1] = mRows[0] + rows;
        for (size_t w = 0; w + 2 < d; ++w)
            out[w + 1] = mFlow.gap[w] + 2 * rows;
        return out;
    }

    bool laySeams(const std::vector<std::vector<std::pair<Id, double>>>& near, std::vector<char>& shut)
    {
        const size_t d = mRings.size();
        std::vector<double> dist;
        std::vector<Id> back;
        auto count = [&](size_t i) { return int(mRingVerts[i].size()); };
        std::vector<std::vector<Id>> seams(d);
        std::vector<int> segments(d);
        std::vector<double> length(d);
        int total = 0;
        for (size_t i = 0; i < d; ++i)
        {
            const Id a = mRingVerts[i][size_t(mToNext[i])], b = mRingVerts[(i + 1) % d][size_t(mToPrev[(i + 1) % d])];
            walk(a, near, shut, dist, back);
            if (dist[b] > 1e299)
                return fail("its seams cross");
            for (Id v = b; v != kNone; v = back[v])
                seams[i].push_back(v);
            std::reverse(seams[i].begin(), seams[i].end());
            for (size_t k = 1; k < seams[i].size(); ++k)
            {
                mSeam.insert(key(seams[i][k - 1], seams[i][k]));
                shut[seams[i][k]] = 1;
            }
            length[i] = dist[b];
            if (mFlow.kind != Flow::Kind::Any)
                continue;
            segments[i] = std::clamp(int(std::lround(length[i] / mEdge)), 1, int(seams[i].size()) - 1);
            const int n = count(i);
            total += segments[i] + ((mToNext[i] - mToPrev[i]) % n + n) % n;
        }
        if (mFlow.kind != Flow::Kind::Any)
        {
            double depth = 0.0;
            for (size_t i = 1; i + 1 < d; ++i)
                depth += glm::length(mP[seams[i][seams[i].size() / 2]] - mDiscs[0].centre) / double(d - 2);
            segments = flowSegments(length, depth);
            for (size_t i = 0; i < d; ++i)
                if (segments[i] >= int(seams[i].size()))
                    return fail("its seams are too short for the rings");
            mSegments = segments;
            total = 0;
        }
        // Quads need an even number of edges round them; the seam with most to spare takes the odd one.
        if (total % 2)
        {
            size_t best = d;
            double score = -1e300;
            for (size_t i = 0; i < d; ++i)
                if (const double s = length[i] / mEdge - segments[i]; segments[i] + 1 < int(seams[i].size()) && s > score)
                {
                    score = s;
                    best = i;
                }
            if (best == d)
                return fail("its seams are too short for the rings");
            ++segments[best];
        }
        for (size_t i = 0; i < d; ++i)
        {
            std::vector<double> at{0.0};
            for (size_t k = 1; k < seams[i].size(); ++k)
                at.push_back(at.back() + glm::length(mP[seams[i][k]] - mP[seams[i][k - 1]]));
            size_t k = 0;
            for (int s = 1; s < segments[i]; ++s)
            {
                const double want = at.back() * double(s) / double(segments[i]);
                const size_t last = seams[i].size() - 1 - size_t(segments[i] - s);
                ++k;
                while (k < last && std::abs(at[k + 1] - want) < std::abs(at[k] - want))
                    ++k;
                mMark[seams[i][k]] = ringPoints() + uint32_t(mOut.points.size());
                mOut.points.push_back(mP[seams[i][k]]);
            }
        }
        return true;
    }

    bool fillDiscs()
    {
        const auto edges = edgeFaces(mT);
        std::vector<int> disc(mT.size(), -1);
        int discs = 0;
        for (size_t s = 0; s < mT.size(); ++s)
        {
            if (disc[s] >= 0)
                continue;
            std::vector<Id> todo{Id(s)};
            disc[s] = discs;
            while (!todo.empty())
            {
                const Id t = todo.back();
                todo.pop_back();
                for (size_t k = 0; k < 3; ++k)
                {
                    const uint64_t e = key(mT[t][k], mT[t][(k + 1) % 3]);
                    if (mSeam.contains(e))
                        continue;
                    for (Id o : edges.at(e))
                        if (o != kNone && disc[o] < 0)
                        {
                            disc[o] = discs;
                            todo.push_back(o);
                        }
                }
            }
            ++discs;
        }
        if (discs != (mRings.size() > 1 ? 2 : 1))
            return fail("its seams don't divide it in two");
        for (int k = 0; k < discs; ++k)
        {
            std::vector<std::array<Id, 3>> faces;
            for (size_t t = 0; t < mT.size(); ++t)
                if (disc[t] == k)
                    faces.push_back(mT[t]);
            if (!fillDisc(faces))
                return false;
        }
        return true;
    }

    /** Ways to split the disc's border points into sides for the quads to run between, each as the corners' places. */
    std::vector<std::vector<int>> sideLayouts(const std::vector<Id>& marks) const
    {
        const int n = int(marks.size());
        std::vector<std::vector<int>> out;
        // Four even sides, turned each way.
        for (int k = 0; k < std::max(1, n / 4); ++k)
            out.push_back({k, k + n / 4, k + n / 2, k + n / 2 + n / 4});
        if (mRings.size() == 1)
            return out;
        auto places = [&](const std::vector<Id>& at) {
            std::vector<int> c;
            for (Id v : at)
                if (const auto it = std::find(marks.begin(), marks.end(), v); it != marks.end())
                    c.push_back(int(it - marks.begin()));
            std::sort(c.begin(), c.end());
            c.erase(std::unique(c.begin(), c.end()), c.end());
            return c;
        };
        const size_t d = mRings.size();
        std::vector<Id> ends;
        for (size_t r = 0; r < d; ++r)
        {
            // This ring a side, the seams leaving it two more, all the rest the fourth: a waist's edges run into the legs.
            const size_t next = (r + 1) % d, prev = (r + d - 1) % d;
            out.push_back(places({mRingVerts[r][size_t(mToPrev[r])], mRingVerts[r][size_t(mToNext[r])], mRingVerts[next][size_t(mToPrev[next])],
                                  mRingVerts[prev][size_t(mToNext[prev])]}));
            ends.push_back(mRingVerts[r][size_t(mToPrev[r])]);
            ends.push_back(mRingVerts[r][size_t(mToNext[r])]);
        }
        if (d <= 3)
            out.push_back(places(ends));
        return out;
    }

    /** How uneven the quads are: their edges against the size wanted, their corners against square. */
    double unevenness(const retopo::PatchResult& patch) const
    {
        double sum = 0.0, worst = 0.0;
        for (const auto& f : patch.faces)
        {
            double face = 0.0;
            for (size_t k = 0; k < f.size(); ++k)
            {
                const glm::dvec3 p = patch.positions[f[k]], u = patch.positions[f[(k + 1) % f.size()]] - p, v = patch.positions[f[(k + 3) % f.size()]] - p;
                const double lu = std::max(glm::length(u), 1e-6 * mEdge), lv = std::max(glm::length(v), 1e-6 * mEdge);
                const double size = std::log(lu / mEdge), cosine = glm::dot(u, v) / (lu * lv);
                face += 0.25 * (size * size + cosine * cosine);
            }
            sum += face;
            worst = std::max(worst, face);
        }
        return patch.faces.empty() ? 1e300 : sum / double(patch.faces.size()) + 0.15 * worst;
    }

    /** The most even quads of every layout and pattern. */
    retopo::PatchResult bestPatch(const std::vector<Id>& marks) const
    {
        retopo::PatchBoundary b;
        for (Id v : marks)
            b.points.push_back(mP[v]);
        retopo::PatchResult best;
        best.error = "no pattern fits";
        double score = 1e300;
        for (std::vector<int>& corners : sideLayouts(marks))
        {
            b.corners = std::move(corners);
            retopo::PatchOptions o;
            int variants = 1;
            for (o.variant = 0; o.variant < std::min(variants, 6); ++o.variant)
            {
                retopo::PatchResult p = retopo::fillPatch(b, o);
                if (!p.ok())
                    break;
                variants = p.variants;
                if (const double s = unevenness(p); s < score)
                {
                    score = s;
                    best = std::move(p);
                }
            }
        }
        return best;
    }

    /** Turns the border so it runs along the first ring from its seam with the last, then on through the rings in order. */
    bool startAtFirstRing(std::vector<Id>& border) const
    {
        const Id from = mRingVerts[0][size_t(mToPrev[0])];
        for (int pass = 0; pass < 2; ++pass)
        {
            const auto at = std::find(border.begin(), border.end(), from);
            if (at == border.end())
                return false;
            std::rotate(border.begin(), at, border.end());
            const auto next = std::find_if(border.begin() + 1, border.end(), [&](Id v) { return mMark.contains(v); });
            if (next != border.end() && mMark.at(*next) < mRings[0].points.size())
                return true;
            std::reverse(border.begin(), border.end());
        }
        return false;
    }

    using Line = std::vector<geo::Index>;

    static Line reversed(Line l)
    {
        std::reverse(l.begin(), l.end());
        return l;
    }

    static Line part(const Line& l, int from, int to) { return Line(l.begin() + from, l.begin() + to + 1); }

    /** New points between two, count edges in all. */
    static Line line(retopo::PatchResult& out, geo::Index a, geo::Index b, int count)
    {
        Line l{a};
        for (int i = 1; i < count; ++i)
        {
            l.push_back(geo::Index(out.positions.size()));
            out.positions.push_back(glm::dvec3(0.0));
        }
        l.push_back(b);
        return l;
    }

    static geo::Index point(retopo::PatchResult& out)
    {
        out.positions.push_back(glm::dvec3(0.0));
        return geo::Index(out.positions.size() - 1);
    }

    /** Quads between two facing lines, running the same way, and the two that join their starts and their ends. */
    static void grid(retopo::PatchResult& out, const Line& bottom, const Line& top, const Line& left, const Line& right)
    {
        if (left.size() < 2 || bottom.size() < 2)
            return;
        if (bottom.size() != top.size() || left.size() != right.size())
        {
            out.error = "its edges don't match up";
            return;
        }
        Line below = bottom;
        for (size_t r = 1; r < left.size(); ++r)
        {
            const Line above = r + 1 == left.size() ? top : line(out, left[r], right[r], int(bottom.size()) - 1);
            for (size_t k = 0; k + 1 < below.size(); ++k)
                out.faces.push_back({below[k], below[k + 1], above[k + 1], above[k]});
            below = above;
        }
    }

    /** A plain grid, its middle line running between the points a quarter and three quarters round: front to back of a limb. */
    retopo::PatchResult capPatch(const std::vector<Id>& marks) const
    {
        const int n = int(marks.size()), half = n / 2;
        int across = std::max(1, int(std::lround(0.25 * n)));
        across += (across ^ half) & 1;
        if (n % 2 || across >= half)
            return bestPatch(marks);
        retopo::PatchResult out;
        for (Id v : marks)
            out.positions.push_back(mP[v]);
        auto run = [&](int from, int to) {
            Line l;
            for (int i = from; i <= to; ++i)
                l.push_back(geo::Index(i % n));
            return l;
        };
        const int a = (half - across) / 2, b = a + across, c = a + half, d = c + across;
        grid(out, run(a, b), reversed(run(c, d)), reversed(run(d, a + n)), run(b, c));
        return out;
    }

    /** The flow's quads, over the border's points first. */
    retopo::PatchResult flowPatch(const std::vector<Id>& marks) const
    {
        retopo::PatchResult out;
        const size_t d = mRings.size(), n = marks.size();
        for (Id v : marks)
            out.positions.push_back(mP[v]);
        std::vector<Line> ring(d), seam(d);
        size_t at = 0;
        auto take = [&](size_t count) {
            Line l;
            for (size_t i = 0; i <= count; ++i)
                l.push_back(geo::Index((at + i) % n));
            at += count;
            return l;
        };
        for (size_t r = 0; r < d; ++r)
        {
            ring[r] = take(mRings[r].points.size() / 2);
            seam[r] = take(size_t(mSegments[r]));
        }
        if (at != n)
        {
            out.error = "its edges don't match up";
            return out;
        }
        if (mFlow.kind == Flow::Kind::Cross)
            cross(out, ring, seam);
        else
            split(out, ring, seam);
        return out;
    }

    void cross(retopo::PatchResult& out, const std::vector<Line>& ring, const std::vector<Line>& seam) const
    {
        // A pole between each ring and the next, where the edges that turn the corner leave those that run straight on.
        std::array<geo::Index, 4> pole{};
        std::array<int, 4> before{}, after{};
        std::array<Line, 4> left, right, inner;
        for (size_t r = 0; r < 4; ++r)
        {
            before[r] = mFlow.turn[(r + 3) % 4];
            after[r] = int(ring[r].size()) - 1 - mFlow.turn[r];
        }
        for (size_t r = 0; r < 4; ++r)
        {
            const size_t next = (r + 1) % 4;
            pole[r] = mRows[r] == 0 ? ring[r][size_t(after[r])] : mRows[next] == 0 ? ring[next][size_t(before[next])] : point(out);
        }
        for (size_t r = 0; r < 4; ++r)
        {
            const geo::Index a = ring[r][size_t(before[r])], b = ring[r][size_t(after[r])];
            left[r] = mRows[r] ? line(out, a, pole[(r + 3) % 4], mRows[r]) : Line{a};
            right[r] = mRows[r] ? line(out, b, pole[r], mRows[r]) : Line{b};
            const Line own = part(ring[r], before[r], after[r]);
            inner[r] = mRows[r] ? line(out, pole[(r + 3) % 4], pole[r], after[r] - before[r]) : own;
            grid(out, own, inner[r], left[r], right[r]);
        }
        for (size_t r = 0; r < 4; ++r)
        {
            const size_t next = (r + 1) % 4;
            Line top = right[r];
            const Line down = reversed(left[next]);
            top.insert(top.end(), down.begin() + 1, down.end());
            grid(out, seam[r], top, reversed(part(ring[r], after[r], int(ring[r].size()) - 1)), part(ring[next], 0, before[next]));
        }
        grid(out, inner[0], reversed(inner[2]), reversed(inner[3]), inner[1]);
    }

    void split(retopo::PatchResult& out, const std::vector<Line>& ring, const std::vector<Line>& seam) const
    {
        const size_t d = ring.size();
        const int trunkRows = mRows[0], rows = mRows[1];
        Line across;
        Line left = part(seam[0], trunkRows, trunkRows + rows);
        for (size_t leg = 1; leg < d; ++leg)
        {
            const bool last = leg + 1 == d;
            const int first = leg == 1 ? 0 : mFlow.turn[leg - 2], end = int(ring[leg].size()) - 1 - (last ? 0 : mFlow.turn[leg - 1]);
            const geo::Index b = ring[leg][size_t(end)];
            const Line right = last ? reversed(part(seam[d - 1], 0, rows)) : rows ? line(out, point(out), b, rows) : Line{b};
            const Line own = part(ring[leg], first, end), top = rows ? line(out, left.front(), right.front(), end - first) : own;
            grid(out, top, own, left, right);
            across.insert(across.end(), top.begin() + (leg > 1), top.end());
            if (last)
                break;
            const geo::Index a = ring[leg + 1][size_t(mFlow.turn[leg - 1])];
            left = rows ? line(out, point(out), a, rows) : Line{a};
            const Line path = line(out, right.front(), left.front(), mFlow.gap[leg - 1]);
            Line over = reversed(right);
            over.insert(over.end(), path.begin() + 1, path.end());
            over.insert(over.end(), left.begin() + 1, left.end());
            grid(out, over, seam[leg], part(ring[leg], end, int(ring[leg].size()) - 1), reversed(part(ring[leg + 1], 0, mFlow.turn[leg - 1])));
            across.insert(across.end(), path.begin() + 1, path.end());
        }
        grid(out, reversed(ring[0]), across, part(seam[0], 0, trunkRows), reversed(part(seam[d - 1], rows, rows + trunkRows)));
    }

    /** Lays the disc's inner vertices flat inside its rim, given. Mean value weights are always positive, so it can't fold. */
    bool flatten(const std::vector<std::array<Id, 3>>& faces, std::unordered_map<Id, glm::dvec2>& flat) const
    {
        std::unordered_map<Id, int> row;
        std::vector<Id> inner;
        for (const auto& t : faces)
            for (Id v : t)
                if (!flat.contains(v) && row.try_emplace(v, int(inner.size())).second)
                    inner.push_back(v);
        if (inner.empty())
            return true;
        std::vector<Eigen::Triplet<double>> a;
        Eigen::MatrixXd rhs = Eigen::MatrixXd::Zero(Eigen::Index(inner.size()), 2);
        auto add = [&](Id v, Id o, double w) {
            const auto it = row.find(v);
            if (it == row.end())
                return;
            a.emplace_back(it->second, it->second, w);
            if (const auto c = row.find(o); c != row.end())
                a.emplace_back(it->second, c->second, -w);
            else
            {
                const glm::dvec2 p = flat.at(o);
                rhs(it->second, 0) += w * p.x;
                rhs(it->second, 1) += w * p.y;
            }
        };
        for (const auto& t : faces)
            for (size_t k = 0; k < 3; ++k)
            {
                const Id v = t[k], x = t[(k + 1) % 3], y = t[(k + 2) % 3];
                const glm::dvec3 ex = mP[x] - mP[v], ey = mP[y] - mP[v];
                const double lx = std::max(glm::length(ex), 1e-9), ly = std::max(glm::length(ey), 1e-9);
                const double half = std::tan(0.5 * std::acos(std::clamp(glm::dot(ex, ey) / (lx * ly), -0.9999, 0.9999))) + 1e-6;
                add(v, x, half / lx);
                add(v, y, half / ly);
            }
        Eigen::SparseMatrix<double> m(Eigen::Index(inner.size()), Eigen::Index(inner.size()));
        m.setFromTriplets(a.begin(), a.end());
        Eigen::SparseLU<Eigen::SparseMatrix<double>> lu(m);
        if (lu.info() != Eigen::Success)
            return false;
        const Eigen::MatrixXd x = lu.solve(rhs);
        for (size_t i = 0; i < inner.size(); ++i)
            flat[inner[i]] = {x(Eigen::Index(i), 0), x(Eigen::Index(i), 1)};
        return true;
    }

    bool fillDisc(const std::vector<std::array<Id, 3>>& faces)
    {
        bool simple = true;
        const auto loops = borderLoops(faces, &simple);
        if (!simple || loops.size() != 1)
            return fail("its seams cross");
        std::vector<Id> border = loops[0];
        const auto start = mRings.size() == 1 ? std::find(border.begin(), border.end(), mRingVerts[0][0])
                                             : std::find_if(border.begin(), border.end(), [&](Id v) { return mMark.contains(v); });
        if (start == border.end())
            return fail("its seams cross");
        std::rotate(border.begin(), start, border.end());
        if (mFlow.kind != Flow::Kind::Any && !startAtFirstRing(border))
            return fail("its seams cross");
        std::vector<Id> marks;
        for (Id v : border)
            if (mMark.contains(v))
                marks.push_back(v);

        const retopo::PatchResult patch = mRings.size() == 1 ? capPatch(marks) : mFlow.kind == Flow::Kind::Any ? bestPatch(marks) : flowPatch(marks);
        if (!patch.ok())
            return fail(patch.error);

        // The disc and the quads are both laid out flat inside the same circle, and the quads read back off the disc.
        const size_t n = marks.size();
        auto circle = [&](size_t k) {
            const double a = 2.0 * std::numbers::pi * double(k) / double(n);
            return glm::dvec2(std::cos(a), std::sin(a));
        };
        std::unordered_map<Id, glm::dvec2> flat;
        for (size_t m = 0, at = 0; m < n; ++m)
        {
            std::vector<Id> run;
            do
            {
                run.push_back(border[at]);
                at = (at + 1) % border.size();
            } while (!mMark.contains(border[at]));
            run.push_back(border[at]);
            std::vector<double> len{0.0};
            for (size_t i = 1; i < run.size(); ++i)
                len.push_back(len.back() + glm::length(mP[run[i]] - mP[run[i - 1]]));
            // Straight between marks, as the quads' own border is.
            for (size_t i = 0; i + 1 < run.size(); ++i)
                flat[run[i]] = glm::mix(circle(m), circle(m + 1), len.back() > 0.0 ? len[i] / len.back() : double(i) / double(run.size() - 1));
        }
        if (!flatten(faces, flat))
            return fail("it couldn't be laid out flat");

        std::vector<glm::dvec2> at(patch.positions.size(), glm::dvec2(0.0));
        for (size_t i = 0; i < n; ++i)
            at[i] = circle(i);
        std::vector<std::vector<uint32_t>> near(at.size());
        for (const auto& f : patch.faces)
            for (size_t k = 0; k < f.size(); ++k)
            {
                near[f[k]].push_back(uint32_t(f[(k + 1) % f.size()]));
                near[f[(k + 1) % f.size()]].push_back(uint32_t(f[k]));
            }
        for (int pass = 0; pass < 1500; ++pass)
            for (size_t i = n; i < at.size(); ++i)
            {
                glm::dvec2 s(0.0);
                for (uint32_t o : near[i])
                    s += at[o];
                at[i] = s / std::max(1.0, double(near[i].size()));
            }

        std::vector<uint32_t> map;
        for (Id v : marks)
            map.push_back(mMark.at(v));
        for (size_t i = n; i < at.size(); ++i)
        {
            double best = -1e300;
            glm::dvec3 p(0.0);
            for (const auto& t : faces)
            {
                const glm::dvec2 a = flat.at(t[0]), u = flat.at(t[1]) - a, v = flat.at(t[2]) - a, w = at[i] - a;
                const double det = u.x * v.y - u.y * v.x;
                if (std::abs(det) < 1e-30)
                    continue;
                const double s = (w.x * v.y - w.y * v.x) / det, r = (u.x * w.y - u.y * w.x) / det, inside = std::min({s, r, 1.0 - s - r});
                if (inside <= best)
                    continue;
                best = inside;
                p = mP[t[0]] * (1.0 - s - r) + mP[t[1]] * s + mP[t[2]] * r;
                if (inside >= 0.0)
                    break;
            }
            map.push_back(ringPoints() + uint32_t(mOut.points.size()));
            mOut.points.push_back(p);
        }
        for (const auto& f : patch.faces)
        {
            std::vector<uint32_t> face;
            for (auto i : f)
                face.push_back(map[i]);
            mOut.faces.push_back(std::move(face));
        }
        return true;
    }

    /** Evens the quads out over the region, seams included; the rings stay. */
    void relax()
    {
        const geo::Mesh region = sheet({mP, mT, {}});
        const geo::MeshBvh bvh(region);
        const size_t first = ringPoints();
        std::vector<glm::dvec3> p;
        for (const FillRing& r : mRings)
            p.insert(p.end(), r.points.begin(), r.points.end());
        p.insert(p.end(), mOut.points.begin(), mOut.points.end());
        std::vector<std::vector<uint32_t>> near(p.size());
        auto link = [&](uint32_t a, uint32_t b) {
            if (std::find(near[a].begin(), near[a].end(), b) == near[a].end())
                near[a].push_back(b);
        };
        for (const auto& f : mOut.faces)
            for (size_t k = 0; k < f.size(); ++k)
            {
                link(f[k], f[(k + 1) % f.size()]);
                link(f[(k + 1) % f.size()], f[k]);
            }
        // Round each point its own quads' normal: a step through the solid, then back to the nearest surface, would drag points
        // into creases and pile them up there.
        std::vector<std::vector<uint32_t>> round(p.size());
        for (size_t f = 0; f < mOut.faces.size(); ++f)
            for (uint32_t i : mOut.faces[f])
                round[i].push_back(uint32_t(f));
        std::vector<glm::dvec3> normals(mOut.faces.size()), next = p;
        for (int pass = 0; pass < 300; ++pass)
        {
            for (size_t f = 0; f < normals.size(); ++f)
            {
                const auto& v = mOut.faces[f];
                normals[f] = glm::cross(p[v[v.size() / 2]] - p[v[0]], p[v.back()] - p[v[1]]);
            }
            for (size_t i = first; i < p.size(); ++i)
            {
                if (near[i].empty())
                    continue;
                glm::dvec3 s(0.0), n(0.0);
                for (uint32_t o : near[i])
                    s += p[o];
                for (uint32_t f : round[i])
                    n += (glm::dot(normals[f], normals[round[i][0]]) < 0.0 ? -1.0 : 1.0) * normals[f];
                glm::dvec3 move = 0.5 * (s / double(near[i].size()) - p[i]);
                if (const double l = glm::dot(n, n); l > 1e-24)
                    move -= n * (glm::dot(move, n) / l);
                geo::BvhClosest hit;
                next[i] = bvh.closestPoint(p[i] + move, hit) ? hit.point : p[i] + move;
            }
            std::swap(p, next);
        }
        std::copy(p.begin() + std::ptrdiff_t(first), p.end(), mOut.points.begin());
    }
};
} // namespace

Triangles triangles(const geo::Mesh& mesh)
{
    Triangles out;
    const geo::MeshBvh bvh(mesh);
    const auto& t = bvh.triangles();
    for (geo::Index p = 0; p < mesh.pointCapacity(); ++p)
        out.points.push_back(mesh.pointValid(p) ? mesh.position(p) : glm::dvec3(0.0));
    for (size_t k = 0; k + 2 < t.corners.size(); k += 3)
        out.faces.push_back({uint32_t(mesh.cornerPoint(t.corners[k])), uint32_t(mesh.cornerPoint(t.corners[k + 1])),
                             uint32_t(mesh.cornerPoint(t.corners[k + 2]))});
    out.across.assign(out.faces.size(), {kNone, kNone, kNone});

    std::unordered_map<uint64_t, std::vector<std::pair<Id, int>>> edges;
    edges.reserve(out.faces.size() * 2);
    for (Id f = 0; f < out.faces.size(); ++f)
        for (int k = 0; k < 3; ++k)
            edges[key(out.faces[f][size_t(k)], out.faces[f][size_t((k + 1) % 3)])].push_back({f, k});
    auto join = [&](std::pair<Id, int> a, std::pair<Id, int> b) {
        out.across[a.first][size_t(a.second)] = b.first;
        out.across[b.first][size_t(b.second)] = a.first;
    };
    bool pinched = false;
    for (const auto& [e, uses] : edges)
    {
        if (uses.size() == 2)
            join(uses[0], uses[1]);
        if (uses.size() <= 2)
            continue;
        pinched = true;
        // Each triangle goes with the next one round the edge through the solid, so the edge parts into one per wedge of it.
        const Id a = Id(e >> 32), b = Id(e & 0xffffffffu);
        const glm::dvec3 axis = glm::normalize(out.points[b] - out.points[a]);
        auto arm = [&](std::pair<Id, int> u) {
            const glm::dvec3 d = out.points[out.faces[u.first][size_t((u.second + 2) % 3)]] - out.points[a];
            return d - axis * glm::dot(d, axis);
        };
        std::vector<char> used(uses.size(), 0);
        for (size_t i = 0; i < uses.size(); ++i)
        {
            if (out.faces[uses[i].first][size_t(uses[i].second)] != a)
                continue;
            const glm::dvec3 u = arm(uses[i]), v = glm::cross(axis, u);
            size_t best = uses.size();
            double turn = 1e300;
            for (size_t j = 0; j < uses.size(); ++j)
                if (!used[j] && out.faces[uses[j].first][size_t(uses[j].second)] == b)
                {
                    // Counterclockwise seen from outside, the solid lies clockwise round the edge from this triangle.
                    const glm::dvec3 w = arm(uses[j]);
                    double angle = std::atan2(-glm::dot(w, v), glm::dot(w, u));
                    if (angle <= 0.0)
                        angle += 2.0 * std::numbers::pi;
                    if (angle < turn)
                    {
                        turn = angle;
                        best = j;
                    }
                }
            if (best < uses.size())
            {
                used[best] = 1;
                join(uses[i], uses[best]);
            }
        }
    }
    if (!pinched)
        return out;

    // Corners joined over an edge share a point; the others at that point get their own.
    std::vector<Id> root(out.faces.size() * 3);
    std::iota(root.begin(), root.end(), Id(0));
    auto find = [&](Id x) {
        while (root[x] != x)
            x = root[x] = root[root[x]];
        return x;
    };
    for (Id f = 0; f < out.faces.size(); ++f)
        for (Id k = 0; k < 3; ++k)
            if (const Id o = out.across[f][k]; o != kNone)
                for (Id c : {k, (k + 1) % 3})
                    for (Id j = 0; j < 3; ++j)
                        if (out.faces[o][j] == out.faces[f][c])
                            root[find(f * 3 + c)] = find(o * 3 + j);
    std::vector<char> taken(out.points.size(), 0);
    std::unordered_map<Id, Id> own;
    for (Id f = 0; f < out.faces.size(); ++f)
        for (Id k = 0; k < 3; ++k)
        {
            Id& v = out.faces[f][k];
            const auto [it, added] = own.try_emplace(find(f * 3 + k), v);
            if (added && taken[v])
            {
                it->second = Id(out.points.size());
                out.points.push_back(out.points[v]);
            }
            else if (added)
                taken[v] = 1;
            v = it->second;
        }
    return out;
}

geo::Mesh sheet(const Triangles& t)
{
    std::vector<geo::Index> sizes(t.faces.size(), 3), points;
    for (const auto& f : t.faces)
        points.insert(points.end(), f.begin(), f.end());
    return geo::Mesh::fromPolygons(t.points, sizes, points);
}

Fill fillBetween(const Triangles& surface, const std::vector<FillRing>& rings, double edge, const Flow& flow)
{
    LILA_ZONE();
    Fill f;
    for (const Flow& way : {flow, Flow{}})
        for (bool trim : {false, true})
            if (Fill g = Region(surface, rings, edge, way, trim).run(); g.error.empty())
                return g;
            else if (f.error.empty())
                f = std::move(g);
    return f;
}
} // namespace lila::scene::weightproxy::cage
