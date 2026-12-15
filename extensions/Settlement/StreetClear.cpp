// Settlement: building envelopes kept off the streets and off each other.

#include "SettlementCore.h"

#include <tbb/parallel_for.h>

#include <lila/Profile.h>

#include <algorithm>
#include <cmath>
#include <unordered_map>

namespace settlement
{
namespace
{
struct Corridors
{
    std::vector<std::vector<Vec2>> rings;
    std::vector<int> cls; // the street class each ring belongs to
    std::vector<std::pair<Vec2, Vec2>> boxes;
    std::unordered_map<int64_t, std::vector<uint32_t>> bins;
    static constexpr double kCell = 2000.0;

    static int64_t key(int x, int z) { return (int64_t(x) << 32) ^ int64_t(uint32_t(z)); }

    void add(std::vector<Vec2> ring, int c)
    {
        Vec2 lo(1e30), hi(-1e30);
        for (const Vec2& p : ring)
            lo = glm::min(lo, p), hi = glm::max(hi, p);
        const uint32_t id = uint32_t(rings.size());
        rings.push_back(std::move(ring));
        cls.push_back(c);
        boxes.push_back({lo, hi});
        for (int x = int(std::floor(lo.x / kCell)); x <= int(std::floor(hi.x / kCell)); ++x)
            for (int z = int(std::floor(lo.y / kCell)); z <= int(std::floor(hi.y / kCell)); ++z)
                bins[key(x, z)].push_back(id);
    }

    /** Rings whose box meets the polygon's. */
    std::vector<uint32_t> near(const Polygon& p) const
    {
        Vec2 lo(1e30), hi(-1e30);
        for (const Vec2& q : p.pts)
            lo = glm::min(lo, q), hi = glm::max(hi, q);
        std::vector<uint32_t> out;
        for (int x = int(std::floor(lo.x / kCell)); x <= int(std::floor(hi.x / kCell)); ++x)
            for (int z = int(std::floor(lo.y / kCell)); z <= int(std::floor(hi.y / kCell)); ++z)
                if (auto it = bins.find(key(x, z)); it != bins.end())
                    for (uint32_t i : it->second)
                        if (boxes[i].first.x <= hi.x && boxes[i].second.x >= lo.x && boxes[i].first.y <= hi.y && boxes[i].second.y >= lo.y)
                            out.push_back(i);
        std::sort(out.begin(), out.end());
        out.erase(std::unique(out.begin(), out.end()), out.end());
        return out;
    }
};

std::vector<Vec2> disc(Vec2 c, double r)
{
    std::vector<Vec2> out;
    for (int k = 0; k < 24; ++k)
        out.push_back(c + Vec2(std::cos(k * kPi / 12.0), std::sin(k * kPi / 12.0)) * r);
    return out;
}

/** Every street at its full width, round at its junctions and with a turning head where it ends. */
Corridors corridorsOf(const Layout& l)
{
    const StreetGraph& g = l.graph;
    Corridors out;
    std::vector<double> nodeHalf(g.nodes.size(), 1e30);
    std::vector<int> degree(g.nodes.size(), 0), endClass(g.nodes.size(), 0);
    std::vector<Vec2> endDir(g.nodes.size(), Vec2(0.0));
    for (size_t e = 0; e < g.edges.size(); ++e)
    {
        const StreetEdge& x = g.edges[e];
        if (!g.isStreet(int(e)))
            continue;
        const Vec2 a = g.nodes[size_t(x.a)].p, b = g.nodes[size_t(x.b)].p;
        const double len = glm::length(b - a), half = 0.5 * edgeWidth(l, int(e));
        if (len < 1e-6)
            continue;
        const Vec2 d = (b - a) / len, n(-d.y, d.x);
        out.add({a + n * half, b + n * half, b - n * half, a - n * half}, int(x.cls));
        for (const int nd : {x.a, x.b})
        {
            nodeHalf[size_t(nd)] = std::min(nodeHalf[size_t(nd)], half);
            ++degree[size_t(nd)];
            endClass[size_t(nd)] = int(x.cls);
            endDir[size_t(nd)] = nd == x.a ? -d : d;
        }
    }
    for (size_t nd = 0; nd < g.nodes.size(); ++nd)
    {
        if (degree[nd] == 0)
            continue;
        const double half = nodeHalf[nd];
        const Vec2 p = g.nodes[nd].p;
        // A street ending at the edge of town runs on out of it as a dirt track, 20 m long.
        const bool runsOut = l.outline.size() >= 3 && (!contains(l.outline.pts, p) || boundaryDistance(l.outline.pts, p) < 3000.0);
        if (degree[nd] == 1 && runsOut)
        {
            const Vec2 d = endDir[nd], n(-d.y, d.x), q = p + d * 2000.0;
            out.add({p + n * half, q + n * half, q - n * half, p - n * half}, endClass[nd]);
            out.add(disc(p, half), endClass[nd]);
            continue;
        }
        const bool stops = endClass[nd] == int(StreetClass::Alley) || endClass[nd] == int(StreetClass::Path);
        out.add(disc(p, degree[nd] == 1 && !stops ? std::max(half + 250.0, 1.6 * half) : half), endClass[nd]);
    }
    return out;
}

/** Overlap of a polygon with rings, cm2, by sampling: enough to tell a building standing on a street from one touching it. */
double overlapArea(const Polygon& p, const Corridors& c, const std::vector<uint32_t>& near)
{
    Vec2 lo(1e30), hi(-1e30);
    for (const Vec2& q : p.pts)
        lo = glm::min(lo, q), hi = glm::max(hi, q);
    const double step = std::max(25.0, std::max(hi.x - lo.x, hi.y - lo.y) / 40.0);
    double hit = 0.0;
    for (double x = lo.x + 0.5 * step; x < hi.x; x += step)
        for (double z = lo.y + 0.5 * step; z < hi.y; z += step)
        {
            const Vec2 q(x, z);
            if (!contains(p.pts, q))
                continue;
            for (uint32_t i : near)
                if (contains(c.rings[i], q))
                {
                    hit += step * step;
                    break;
                }
        }
    return hit;
}

/** New sides' indices into the old ones (-1 for a side cut along a street), matched by where their middles lie. */
std::vector<int> sidesFrom(const std::vector<Vec2>& now, const std::vector<Vec2>& before)
{
    std::vector<int> out(now.size(), -1);
    for (size_t k = 0; k < now.size(); ++k)
    {
        const Vec2 m = 0.5 * (now[k] + now[(k + 1) % now.size()]);
        for (size_t s = 0; s < before.size(); ++s)
        {
            const Vec2 u = before[s], v = before[(s + 1) % before.size()];
            const double len2 = glm::dot(v - u, v - u);
            if (len2 < 1e-6)
                continue;
            const double t = std::clamp(glm::dot(m - u, v - u) / len2, 0.0, 1.0);
            if (glm::length(u + (v - u) * t - m) < 1.0)
            {
                out[k] = int(s);
                break;
            }
        }
    }
    return out;
}

/**
 * Same winding as the original, so outlines keep the orientation the rest of the layout expects, and its corners where
 * they were: the booleans round every point a little, which would leave a side shared with a neighbour just off it.
 */
void windLike(Polygon& p, const Polygon& like)
{
    if ((signedArea(p.pts) >= 0.0) != (signedArea(like.pts) >= 0.0))
        std::reverse(p.pts.begin(), p.pts.end());
    for (Vec2& q : p.pts)
        for (const Vec2& o : like.pts)
            if (glm::length(q - o) < 0.05)
            {
                q = o;
                break;
            }
}
} // namespace

void keepOffStreets(Layout& l)
{
    LILA_ZONE();

    const Corridors c = corridorsOf(l);
    if (c.rings.empty())
        return;
    // A cut-back piece must keep at least this share of its outline, else the building it would hold is left out.
    constexpr double kKeep = 0.5;
    // Overlaps up to this share of the outline (a corner touching a sidewalk's edge) are left as they are.
    constexpr double kTouch = 0.02;
    // An envelope cut back by rings: false when too little of it is left to stand.
    auto cutEnvelope = [&](Envelope& env, const std::vector<std::vector<Vec2>>& rings) {
        const double whole = area(env.footprint);
        Polygon cut = largestOutside(env.footprint, rings);
        windLike(cut, env.footprint);
        if (cut.size() < 3 || area(cut) < kKeep * whole)
            return false;
        const std::vector<int> from = sidesFrom(cut.pts, env.footprint.pts);
        cut.tag.resize(cut.size());
        std::vector<int> party(cut.size(), -1);
        for (size_t k = 0; k < cut.size(); ++k)
        {
            const bool old = from[k] >= 0 && size_t(from[k]) < env.footprint.tag.size();
            cut.tag[k] = old ? env.footprint.tag[size_t(from[k])] : 0;
            party[k] = old && size_t(from[k]) < env.partyWith.size() ? env.partyWith[size_t(from[k])] : -1;
        }
        for (Envelope::Tier& t : env.tiers)
        {
            Polygon tier = largestInside(t.footprint, cut);
            windLike(tier, t.footprint);
            const std::vector<int> tierFrom = sidesFrom(tier.pts, t.footprint.pts);
            tier.tag.resize(tier.size());
            for (size_t k = 0; k < tier.size(); ++k)
                tier.tag[k] = tierFrom[k] >= 0 && size_t(tierFrom[k]) < t.footprint.tag.size() ? t.footprint.tag[size_t(tierFrom[k])] : 0;
            t.footprint = std::move(tier);
        }
        std::erase_if(env.tiers, [](const Envelope::Tier& t) { return t.footprint.size() < 3; });
        if (env.tiers.empty())
            return false;
        std::erase_if(env.entrances, [&](Vec2 q) {
            double best = 1e30;
            for (size_t k = 0; k < cut.size(); ++k)
            {
                const Vec2 u = cut.pts[k], v = cut.pts[(k + 1) % cut.size()];
                const double t = std::clamp(glm::dot(q - u, v - u) / std::max(glm::dot(v - u, v - u), 1e-9), 0.0, 1.0);
                best = std::min(best, glm::length(u + (v - u) * t - q));
            }
            return best > 100.0;
        });
        if (env.entrances.empty())
        {
            // The middle of the longest side facing a street.
            double longest = 0.0;
            for (size_t k = 0; k < cut.size(); ++k)
                if (const double len = glm::length(cut.pts[(k + 1) % cut.size()] - cut.pts[k]); cut.tag[k] == 0 && len > longest)
                {
                    longest = len;
                    env.entrances = {0.5 * (cut.pts[k] + cut.pts[(k + 1) % cut.size()])};
                }
        }
        env.footprint = std::move(cut);
        env.partyWith = std::move(party);
        return true;
    };

    // Each envelope against the streets on its own, in parallel; the kept ones stay in order.
    std::vector<char> stands(l.envelopes.size(), 1);
    tbb::parallel_for(size_t(0), l.envelopes.size(), [&](size_t k) {
        Envelope& env = l.envelopes[k];
        const std::vector<uint32_t> near = env.footprint.size() >= 3 ? c.near(env.footprint) : std::vector<uint32_t>{};
        if (near.empty() || overlapArea(env.footprint, c, near) <= kTouch * area(env.footprint))
            return;
        std::vector<std::vector<Vec2>> rings;
        for (uint32_t i : near)
            rings.push_back(c.rings[i]);
        stands[k] = cutEnvelope(env, rings) ? 1 : 0;
    });
    std::vector<Envelope> kept;
    kept.reserve(l.envelopes.size());
    for (size_t k = 0; k < l.envelopes.size(); ++k)
        if (stands[k])
            kept.push_back(std::move(l.envelopes[k]));

    // Envelopes the data draws over each other: the larger stands, the smaller is cut back to clear it.
    std::sort(kept.begin(), kept.end(), [](const Envelope& a, const Envelope& b) { return area(a.footprint) > area(b.footprint); });
    Corridors standing;
    std::vector<Envelope> clear;
    clear.reserve(kept.size());
    for (Envelope& env : kept)
    {
        const std::vector<uint32_t> near = standing.near(env.footprint);
        if (!near.empty() && overlapArea(env.footprint, standing, near) > kTouch * area(env.footprint))
        {
            std::vector<std::vector<Vec2>> rings;
            for (uint32_t i : near)
                rings.push_back(standing.rings[i]);
            if (!cutEnvelope(env, rings))
                continue;
        }
        standing.add(env.footprint.pts, 0);
        clear.push_back(std::move(env));
    }
    std::sort(clear.begin(), clear.end(), [](const Envelope& a, const Envelope& b) { return a.lot < b.lot; });
    l.envelopes = std::move(clear);
}
} // namespace settlement
