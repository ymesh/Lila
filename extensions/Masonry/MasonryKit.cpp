// A modular kit in a wall's look: a few generic pieces (panels with broken outlines, loose stones, plaster slabs) that
// level artists combine by hand, each one merged mesh.

#include "MasonryKit.h"
#include "MasonryRuin.h"

#include <lila/Profile.h>

#include <algorithm>
#include <cmath>
#include <numeric>

namespace masonry
{
namespace
{
/** Value noise in [0, 1], seeded. */
double kitNoise(const glm::dvec2& p, uint64_t seed)
{
    const glm::dvec2 f = glm::floor(p), t = p - f;
    auto at = [&](int dx, int dy) { return unitRandom(mixKey(seed, uint64_t(int64_t(f.x) + dx), uint64_t(int64_t(f.y) + dy), 4049)); };
    const glm::dvec2 w = t * t * (3.0 - 2.0 * t);
    const double a = at(0, 0) + (at(1, 0) - at(0, 0)) * w.x, b = at(0, 1) + (at(1, 1) - at(0, 1)) * w.x;
    return a + (b - a) * w.y;
}

/** The stones whose boxes touch (within gap cm) the largest group of touching stones, so a panel is one piece. */
std::vector<int> largestTouching(std::span<const Stone> stones, std::span<const int> keep, double gap)
{
    std::vector<int> group(keep.size(), -1);
    std::vector<glm::dvec3> half(keep.size());
    for (size_t k = 0; k < keep.size(); ++k)
        half[k] = halfExtentAabb(stones[size_t(keep[k])]);
    auto touching = [&](size_t a, size_t b) {
        const glm::dvec3 d = glm::abs(stones[size_t(keep[a])].center - stones[size_t(keep[b])].center) - half[a] - half[b];
        return d.x <= gap && d.y <= gap && d.z <= gap;
    };
    std::vector<int> best;
    for (size_t seed = 0; seed < keep.size(); ++seed)
    {
        if (group[seed] >= 0)
            continue;
        std::vector<size_t> open = {seed};
        std::vector<int> members;
        group[seed] = int(seed);
        while (!open.empty())
        {
            const size_t a = open.back();
            open.pop_back();
            members.push_back(keep[a]);
            for (size_t b = 0; b < keep.size(); ++b)
                if (group[b] < 0 && touching(a, b))
                {
                    group[b] = int(seed);
                    open.push_back(b);
                }
        }
        if (members.size() > best.size())
            best = std::move(members);
    }
    std::sort(best.begin(), best.end());
    return best;
}

/** Turns a piece half round about Y, so its stones' outer faces look down +Z. */
void faceForward(std::vector<geo::Mesh>& levels)
{
    for (geo::Mesh& m : levels)
        for (glm::dvec3& q : m.positions())
            q = glm::dvec3(-q.x, q.y, -q.z);
}

KitPiece panel(const BuildOptions& o, const KitOptions& kit, int index, double width, double height, double thickness)
{
    LILA_ZONE_N("Masonry kit panel");
    auto rnd = [&](int n) { return unitRandom(mixKey(kit.seed, uint64_t(index), uint64_t(n), 811)); };
    BuildOptions po = o;
    po.lods = true;
    po.wall.height = height * (0.6 + 0.4 * rnd(0));
    po.wall.thickness = thickness;
    po.wall.openings.clear();
    po.wall.bands.clear();
    po.wall.cornice = 0;
    po.wall.batter = 0.0;
    po.wall.seed = uint32_t(hash64(uint64_t(o.wall.seed) * 7919ull + uint64_t(kit.seed) * 31ull + uint64_t(index)));
    const double w = width * (0.6 + 0.4 * rnd(1));
    Footprint fp;
    fp.points = {{0.0, 0.0, 0.0}, {w, 0.0, 0.0}};
    Layout l = layoutWall(fp, po.wall, 0);

    // A rounded outline with a ragged rim: stones whose centre is inside stay.
    const glm::dvec2 half(w * 0.5, po.wall.height * 0.5);
    const double scale = std::max(std::min(half.x, half.y) * 0.6, 1.0);
    const uint64_t noiseSeed = mixKey(kit.seed, uint64_t(index), 97);
    std::vector<int> inside;
    for (size_t k = 0; k < l.stones.size(); ++k)
    {
        const glm::dvec2 c(l.stones[k].center.x, l.stones[k].center.y);
        const glm::dvec2 u = (c - half) / half;
        const double r = std::pow(std::pow(std::abs(u.x), 2.6) + std::pow(std::abs(u.y), 2.6), 1.0 / 2.6);
        const double rim = 0.62 + 0.42 * kitNoise(c / scale, noiseSeed) + 0.12 * kitNoise(c / (scale * 0.3), noiseSeed + 1);
        if (r <= rim)
            inside.push_back(int(k));
    }
    const std::vector<int> kept = largestTouching(l.stones, inside, po.wall.stone.joint * 1.5 + 0.5);

    Built b;
    for (int k : kept)
        b.stones.push_back(l.stones[size_t(k)]);
    makeMeshes(b, po);
    // Mortar behind each stone, filling its joints but recessed from its faces, so the core follows the broken outline.
    geo::Mesh core;
    if (kit.core)
        for (const Stone& s : b.stones)
        {
            const double j = po.wall.stone.joint;
            const glm::dvec3 h((s.size.x + j) * 0.5, (s.size.y + j) * 0.5, std::max(s.size.z * 0.5 - po.wall.recess, s.size.z * 0.25));
            std::array<glm::dvec3, 8> c;
            for (int i = 0; i < 8; ++i)
                c[size_t(i)] = s.center + s.frame * glm::dvec3((i & 1) ? h.x : -h.x, (i & 2) ? h.y : -h.y, (i & 4) ? h.z : -h.z);
            core.append(hexMesh(c));
        }
    if (core.numFaces() > 0)
        lila::scene::materials::assign(core, kMortarSlot, {});

    const glm::dvec3 origin(w * 0.5, 0.0, 0.0);
    std::vector<int> all(b.stones.size());
    std::iota(all.begin(), all.end(), 0);
    KitPiece p;
    p.kind = "panel";
    p.stones = int(b.stones.size());
    for (int lod = 0; lod < 3; ++lod)
    {
        geo::Mesh m = mergeStones(b, all, lod, origin);
        geo::Mesh c = core;
        for (glm::dvec3& q : c.positions())
            q -= origin;
        m.append(c);
        p.levels.push_back(std::move(m));
    }
    glm::dvec3 out(0.0);
    for (const Stone& s : b.stones)
        if (s.face != Face::Inner)
            out -= s.frame[2];
    if (out.z < 0.0)
        faceForward(p.levels);
    // The mortar around the bottom course reaches half a joint below the ground; the piece stands on its lowest point.
    const double ground = p.levels[0].bounds().min.y;
    for (geo::Mesh& m : p.levels)
        for (glm::dvec3& q : m.positions())
            q.y -= ground;
    return p;
}

KitPiece brick(const BuildOptions& o, const KitOptions& kit, int index)
{
    auto rnd = [&](int n) { return unitRandom(mixKey(kit.seed, uint64_t(index), uint64_t(n), 823)); };
    StoneShape shape;
    shape.size = o.wall.stone.length > 0.0 ? glm::dvec3(o.wall.stone.length, o.wall.stone.height, o.wall.stone.depth) : glm::dvec3(21.5, 6.5, 10.25);
    // Every third one a half stone, and each more broken than the last.
    if (index % 3 == 2)
        shape.size.x *= 0.5;
    shape.bevel = o.bevel;
    shape.wear = o.wear;
    shape.seed = uint32_t(hash64(uint64_t(kit.seed) * 1000003ull + uint64_t(index) + 17));
    shape.tile = o.tile;
    shape.roundness = o.roundness;
    shape.chipSize = o.chipSize;
    shape.chips = std::min(1.0, std::max(o.chips, 0.15) * (1.0 + 0.6 * index));
    const std::array<geo::Mesh, 3> lods = stoneLods(shape);
    KitPiece p;
    p.kind = "brick";
    p.stones = 1;
    for (const geo::Mesh& level : lods)
    {
        geo::Mesh m = level;
        for (glm::dvec3& q : m.positions())
            q.y += shape.size.y * 0.5;
        lila::geo::colors::add(m, kStoneColorSet, glm::vec4(float(rnd(0)), 0.5f, 0.0f, 0.0f));
        std::span<glm::vec2> uv2 = m.cornerAttrs().getOrAdd<glm::vec2>(geo::attr::uvName(2));
        std::fill(uv2.begin(), uv2.end(), glm::vec2(0.0f, float(std::min(1.0, 0.3 * index))));
        p.levels.push_back(std::move(m));
    }
    return p;
}

KitPiece slab(const KitOptions& kit, int index, double width, double height, double thickness)
{
    auto rnd = [&](int n) { return unitRandom(mixKey(kit.seed, uint64_t(index), uint64_t(n), 829)); };
    const glm::dvec2 size(width * (0.45 + 0.45 * rnd(0)), height * (0.45 + 0.45 * rnd(1)));
    geo::Mesh m = plasterSlab(size, thickness, uint32_t(mixKey(kit.seed, uint64_t(index), 5)));
    if (m.numFaces() > 0)
    {
        const geo::Bounds bb = m.bounds();
        const glm::dvec3 shift(-(bb.min.x + bb.max.x) * 0.5, -bb.min.y, 0.0);
        for (glm::dvec3& q : m.positions())
            q += shift;
    }
    KitPiece p;
    p.kind = "slab";
    p.levels.push_back(std::move(m));
    return p;
}
} // namespace

std::vector<KitPiece> makeKit(const BuildOptions& o, const KitOptions& kit)
{
    LILA_ZONE();
    const Units& u = o.wall.stone;
    const double width = kit.panelWidth > 0.0 ? kit.panelWidth : (u.length + u.joint) * 6.0;
    const double height = kit.panelHeight > 0.0 ? kit.panelHeight : (u.height + u.joint) * 10.0;
    const double thickness = kit.thickness > 0.0 ? kit.thickness : u.depth;
    const double slabThickness = kit.slabThickness > 0.0 ? kit.slabThickness : u.height * 0.5;
    std::vector<KitPiece> out;
    for (int k = 0; k < std::max(0, kit.panels); ++k)
        out.push_back(panel(o, kit, k, width, height, thickness));
    for (int k = 0; k < std::max(0, kit.bricks); ++k)
        out.push_back(brick(o, kit, k));
    for (int k = 0; k < std::max(0, kit.slabs); ++k)
        out.push_back(slab(kit, k, width, height, slabThickness));
    for (KitPiece& p : out)
        if (!p.levels.empty() && p.levels[0].numPoints() > 0)
        {
            const geo::Bounds bb = p.levels[0].bounds();
            p.size = bb.max - bb.min;
        }
    return out;
}
} // namespace masonry
