#include "geo/CapUvs.h"

#include "core/Profile.h"
#include "geo/Attribute.h"
#include "geo/Pieces.h"

#include <algorithm>
#include <cmath>
#include <deque>
#include <limits>
#include <map>
#include <numeric>
#include <optional>
#include <unordered_map>

namespace lila::geo::pieces
{
namespace
{
using Layout = std::unordered_map<Index, glm::dvec2>; // per corner, cm

/** The direction of the border's longest edge, or of the one nearest to axis where several are as long. */
glm::dvec3 levelAxis(const Mesh& m, const CapFaces& cap, const std::vector<char>& inCap, const glm::dvec3& n)
{
    const glm::dvec3 a = std::abs(n.x) < 0.9 ? glm::dvec3(1, 0, 0) : glm::dvec3(0, 0, 1);
    const glm::dvec3 axis = glm::normalize(a - n * glm::dot(a, n));
    std::vector<glm::dvec3> edges;
    double longest = 0.0;
    for (Index f : cap.all)
        m.forEachFaceCorner(f, [&](Index c) {
            const Index r = m.cornerRadial(c);
            if (r != c && inCap[m.cornerFace(r)])
                return;
            glm::dvec3 e = m.position(m.cornerNextPoint(c)) - m.position(m.cornerPoint(c));
            e -= n * glm::dot(e, n);
            edges.push_back(e);
            longest = std::max(longest, glm::length(e));
        });
    glm::dvec3 best = axis;
    double bestDot = -1.0;
    for (const glm::dvec3& e : edges)
        if (const double len = glm::length(e); len > 1e-9 && len >= 0.99 * longest)
            if (const double d = glm::dot(e, axis) / len; std::abs(d) > bestDot + 1e-6)
            {
                bestDot = std::abs(d);
                best = e * ((d < 0.0 ? -1.0 : 1.0) / len);
            }
    return best;
}

/** The cap opened out flat, in cm: the top as it is, the faces around it folded down into its plane. */
Layout unfold(const Mesh& m, const CapFaces& cap)
{
    std::vector<char> inCap(m.faceCapacity(), 0), placed(m.faceCapacity(), 0);
    for (Index f : cap.all)
        inCap[f] = 1;
    Layout at;
    glm::dvec3 n(0.0);
    for (Index f : cap.root)
        n += m.faceNormal(f);
    n = glm::length(n) > 1e-9 ? glm::normalize(n) : glm::dvec3(0, 1, 0);
    const glm::dvec3 u = levelAxis(m, cap, inCap, n), v = glm::cross(n, u);
    const glm::dvec3 o = m.faceCentroid(cap.root.front());
    std::deque<Index> queue;
    for (Index f : cap.root)
    {
        m.forEachFaceCorner(f, [&](Index c) {
            const glm::dvec3 d = m.position(m.cornerPoint(c)) - o;
            at[c] = {glm::dot(d, u), glm::dot(d, v)};
        });
        placed[f] = 1;
        queue.push_back(f);
    }
    while (!queue.empty())
    {
        const Index f = queue.front();
        queue.pop_front();
        m.forEachFaceCorner(f, [&](Index c) {
            const Index r = m.cornerRadial(c);
            const Index g = r != c ? m.cornerFace(r) : kInvalid;
            if (g == kInvalid || !inCap[g] || placed[g])
                return;
            // r runs the shared edge the other way, so it starts where c ends.
            const glm::dvec3 a = m.position(m.cornerPoint(r)), b = m.position(m.cornerNextPoint(r));
            const glm::dvec2 a2 = at[m.cornerNext(c)], b2 = at[c];
            if (glm::length(b - a) < 1e-9 || glm::length(b2 - a2) < 1e-9)
                return;
            const glm::dvec3 e = glm::normalize(b - a), w = glm::cross(m.faceNormal(g), e);
            const glm::dvec2 e2 = glm::normalize(b2 - a2), w2(-e2.y, e2.x);
            m.forEachFaceCorner(g, [&](Index k) {
                const glm::dvec3 d = m.position(m.cornerPoint(k)) - a;
                at[k] = a2 + e2 * glm::dot(d, e) + w2 * glm::dot(d, w);
            });
            placed[g] = 1;
            queue.push_back(g);
        });
    }
    return at;
}

/** Closes the unfolded cap's gaps at gentle and inward corners, by sharing them out, and leaves it cut at sharp ones. */
void closeGaps(const Mesh& m, const CapFaces& cap, Layout& at)
{
    double height = 0.0;
    const glm::dvec3 n = m.faceNormal(cap.root.front()), o = m.faceCentroid(cap.root.front());
    for (Index f : cap.all)
        m.forEachFaceCorner(f, [&](Index c) { height = std::max(height, std::abs(glm::dot(m.position(m.cornerPoint(c)) - o, n))); });
    // Two sides this high, folded down either side of a corner that turns 30 degrees, stand this far apart.
    const double gentle = 2.0 * height * std::sin(glm::radians(15.0)) + 1e-6;

    std::unordered_map<Index, Index> parent;
    for (const auto& [c, p] : at)
        parent[c] = c;
    auto find = [&](Index c) {
        while (parent[c] != c)
            c = parent[c] = parent[parent[c]];
        return c;
    };
    auto centre = [&](Index f) {
        glm::dvec2 sum(0.0);
        int k = 0;
        m.forEachFaceCorner(f, [&](Index c) {
            sum += at[c];
            ++k;
        });
        return sum / double(std::max(k, 1));
    };
    for (Index f : cap.all)
        m.forEachFaceCorner(f, [&](Index c) {
            const Index r = m.cornerRadial(c);
            if (r == c || !at.contains(c) || !at.contains(r))
                return;
            const Index pairs[2][2] = {{c, m.cornerNext(r)}, {m.cornerNext(c), r}};
            const glm::dvec2 across = centre(m.cornerFace(r)) - centre(f);
            bool close = true;
            for (const auto& [a, b] : pairs)
            {
                const glm::dvec2 gap = at[b] - at[a];
                close = close && (glm::length(gap) <= gentle || glm::dot(gap, across) < 0.0);
            }
            if (close)
                for (const auto& [a, b] : pairs)
                    parent[find(a)] = find(b);
        });
    std::unordered_map<Index, std::pair<glm::dvec2, int>> sum;
    for (const auto& [c, p] : at)
    {
        auto& s = sum[find(c)];
        s.first += p;
        ++s.second;
    }
    for (auto& [c, p] : at)
    {
        const auto& s = sum[find(c)];
        p = s.first / double(s.second);
    }
}

double uvArea(const Mesh& m, std::span<const glm::vec2> uv, Index f)
{
    double a = 0.0;
    m.forEachFaceCorner(f, [&](Index c) {
        const glm::dvec2 p(uv[c]), q(uv[m.cornerNext(c)]);
        a += p.x * q.y - p.y * q.x;
    });
    return std::abs(a) * 0.5;
}

double area(const Mesh& m, Index f)
{
    glm::dvec3 a(0.0);
    const glm::dvec3 o = m.faceCentroid(f);
    m.forEachFaceCorner(f, [&](Index c) { a += glm::cross(m.position(m.cornerPoint(c)) - o, m.position(m.cornerNextPoint(c)) - o); });
    return glm::length(a) * 0.5;
}

/** Uv units per cm over the faces, by area; 0 where they have none. */
double uvScale(const Mesh& m, std::span<const glm::vec2> uv, std::span<const Index> faces)
{
    double a2 = 0.0, a3 = 0.0;
    for (Index f : faces)
    {
        a2 += uvArea(m, uv, f);
        a3 += area(m, f);
    }
    return a3 > 0.0 ? std::sqrt(a2 / a3) : 0.0;
}

glm::dvec2 uvCentre(const Mesh& m, std::span<const glm::vec2> uv, Index f)
{
    glm::dvec2 sum(0.0);
    int k = 0;
    m.forEachFaceCorner(f, [&](Index c) {
        sum += glm::dvec2(uv[c]);
        ++k;
    });
    return sum / double(std::max(k, 1));
}

/** Which cells of one uv tile are taken. */
class Tile
{
public:
    static constexpr int kCells = 512;
    /** Cells kept clear around a cap: 4 pixels of a 1024 texture. */
    static constexpr int kMargin = 2;

    explicit Tile(glm::ivec2 tile) : mOrigin(tile), mTaken(size_t(kCells) * kCells, 0) {}

    void take(const Mesh& m, std::span<const glm::vec2> uv, Index f)
    {
        std::vector<glm::dvec2> p;
        m.forEachFaceCorner(f, [&](Index c) { p.push_back((glm::dvec2(uv[c]) - glm::dvec2(mOrigin)) * double(kCells)); });
        for (size_t i = 2; i < p.size(); ++i)
            triangle(p[0], p[i - 1], p[i]);
    }
    void takeBox(glm::dvec2 lo, glm::dvec2 size)
    {
        const glm::dvec2 a = (lo - glm::dvec2(mOrigin)) * double(kCells), b = a + size * double(kCells);
        for (int y = clampCell(a.y); y <= clampCell(b.y); ++y)
            for (int x = clampCell(a.x); x <= clampCell(b.x); ++x)
                mTaken[size_t(y) * kCells + x] = 1;
    }
    double covered() const { return double(std::accumulate(mTaken.begin(), mTaken.end(), int64_t(0))) / (double(kCells) * kCells); }

    /** The lowest free place for a box of this size, clear of everything taken and of the tile's border. */
    std::optional<glm::dvec2> place(glm::dvec2 size) const
    {
        const int w = int(std::ceil(size.x * kCells)) + 2 * kMargin, h = int(std::ceil(size.y * kCells)) + 2 * kMargin;
        if (w > kCells || h > kCells)
            return std::nullopt;
        constexpr size_t row = kCells + 1;
        std::vector<int> sum(row * row, 0);
        for (int y = 0; y < kCells; ++y)
            for (int x = 0; x < kCells; ++x)
                sum[(y + 1) * row + x + 1] = mTaken[size_t(y) * kCells + x] + sum[y * row + x + 1] + sum[(y + 1) * row + x] - sum[y * row + x];
        for (int y = 0; y + h <= kCells; ++y)
            for (int x = 0; x + w <= kCells; ++x)
                if (sum[(y + h) * row + x + w] - sum[y * row + x + w] - sum[(y + h) * row + x] + sum[y * row + x] == 0)
                    return glm::dvec2(mOrigin) + glm::dvec2(x + kMargin, y + kMargin) / double(kCells);
        return std::nullopt;
    }

private:
    static int clampCell(double v) { return int(std::clamp(std::floor(v), 0.0, double(kCells - 1))); }

    /** Takes every cell the triangle touches. */
    void triangle(glm::dvec2 a, glm::dvec2 b, glm::dvec2 c)
    {
        if ((b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x) < 0.0)
            std::swap(b, c);
        const glm::dvec2 lo = glm::min(a, glm::min(b, c)), hi = glm::max(a, glm::max(b, c));
        if (hi.x < 0.0 || hi.y < 0.0 || lo.x >= kCells || lo.y >= kCells)
            return;
        const glm::dvec2 p[3] = {a, b, c};
        for (int y = clampCell(lo.y); y <= clampCell(hi.y); ++y)
            for (int x = clampCell(lo.x); x <= clampCell(hi.x); ++x)
            {
                bool touches = true;
                for (int i = 0; i < 3 && touches; ++i)
                {
                    const glm::dvec2 e = p[(i + 1) % 3] - p[i], d = glm::dvec2(x + 0.5, y + 0.5) - p[i];
                    touches = e.x * d.y - e.y * d.x >= -0.5 * (std::abs(e.x) + std::abs(e.y)) - 1e-9;
                }
                if (touches)
                    mTaken[size_t(y) * kCells + x] = 1;
            }
    }

    glm::ivec2 mOrigin;
    std::vector<uint8_t> mTaken;
};

/** The uv tiles a set's caps go to, with what the mesh already covers there. */
class Space
{
public:
    Space(const Mesh& whole, std::span<const glm::vec2> uv) : mWhole(whole), mUv(uv)
    {
        for (Index f = 0; f < whole.faceCapacity() && !mShared; ++f)
        {
            if (!whole.faceValid(f))
                continue;
            glm::dvec2 lo(std::numeric_limits<double>::max()), hi(-std::numeric_limits<double>::max());
            whole.forEachFaceCorner(f, [&](Index c) {
                lo = glm::min(lo, glm::dvec2(uv[c]));
                hi = glm::max(hi, glm::dvec2(uv[c]));
            });
            const glm::dvec2 tile = glm::floor((lo + hi) * 0.5);
            mShared = glm::any(glm::lessThan(lo, tile - 1e-4)) || glm::any(glm::greaterThan(hi, tile + 1.0 + 1e-4));
        }
    }

    /** Whether the uvs run across tiles or lie several deep, as they do for a tiling material or trim sheet. */
    bool shared(glm::ivec2 tile) { return mShared || at(tile).stacked; }
    Tile& tile(glm::ivec2 tile) { return at(tile).cells; }
    /** Where the next cap that doesn't fit the tile goes. */
    glm::dvec2 outside(glm::ivec2 tile, glm::dvec2 size)
    {
        double& right = at(tile).right;
        const glm::dvec2 out(right, double(tile.y) + double(Tile::kMargin) / Tile::kCells);
        right += size.x + double(Tile::kMargin) / Tile::kCells;
        return out;
    }

private:
    struct Entry
    {
        Tile cells;
        double right = 0.0;
        bool stacked = false;
    };
    Entry& at(glm::ivec2 tile)
    {
        const auto [it, made] = mTiles.try_emplace({tile.x, tile.y}, Entry{Tile(tile)});
        Entry& e = it->second;
        if (!made)
            return e;
        double total = 0.0;
        for (Index f = 0; f < mWhole.faceCapacity(); ++f)
            if (mWhole.faceValid(f))
            {
                e.cells.take(mWhole, mUv, f);
                if (glm::ivec2(glm::floor(uvCentre(mWhole, mUv, f))) == tile)
                    total += uvArea(mWhole, mUv, f);
            }
        e.right = double(tile.x) + 1.0 + double(Tile::kMargin) / Tile::kCells;
        // Twice is a mirrored half sharing its texture, which still needs its caps apart.
        e.stacked = total > 2.5 * e.cells.covered();
        return e;
    }

    const Mesh& mWhole;
    std::span<const glm::vec2> mUv;
    std::map<std::pair<int, int>, Entry> mTiles;
    bool mShared = false;
};
} // namespace

void layOutCaps(const Mesh& whole, std::span<const PlacedCap> caps)
{
    if (caps.empty())
        return;
    LILA_ZONE();

    std::vector<Layout> flat;
    for (const PlacedCap& cap : caps)
    {
        flat.push_back(unfold(*cap.mesh, *cap.faces));
        closeGaps(*cap.mesh, *cap.faces, flat.back());
    }
    for (size_t l = 0; l < whole.cornerAttrs().layerCount(); ++l)
    {
        const Attribute& layer = whole.cornerAttrs().layer(l);
        if (layer.type() != AttrType::Float2)
            continue;
        const std::string name(layer.name());
        const std::span<const glm::vec2> wholeUv = whole.cornerAttrs().get<glm::vec2>(name);
        if (wholeUv.size() != whole.cornerCapacity())
            continue;
        Space space(whole, wholeUv);
        for (size_t i = 0; i < caps.size(); ++i)
        {
            Mesh& m = *caps[i].mesh;
            const std::vector<Index>& sides = caps[i].faces->sides;
            std::span<glm::vec2> uv = m.cornerAttrs().get<glm::vec2>(name);
            if (uv.size() != m.cornerCapacity() || flat[i].empty() || sides.empty())
                continue;
            double scale = uvScale(m, uv, sides);
            const bool mapped = scale > 1e-9;
            if (!mapped)
                scale = 0.01;
            glm::dvec2 lo(std::numeric_limits<double>::max()), hi(-std::numeric_limits<double>::max());
            for (const auto& [c, p] : flat[i])
            {
                lo = glm::min(lo, p);
                hi = glm::max(hi, p);
            }
            const glm::dvec2 size = (hi - lo) * scale;
            glm::dvec2 middle(0.0);
            for (Index f : sides)
                middle += uvCentre(m, uv, f) / double(sides.size());
            // A tile one of the border faces is in: their middle can fall in a tile none of them use.
            const glm::ivec2 tile(glm::floor(uvCentre(m, uv, sides.front())));

            glm::dvec2 to = middle - size * 0.5;
            bool turned = false;
            if (mapped && !space.shared(tile))
            {
                std::optional<glm::dvec2> spot = space.tile(tile).place(size);
                if (!spot)
                {
                    spot = space.tile(tile).place({size.y, size.x});
                    turned = spot.has_value();
                }
                to = spot ? *spot : space.outside(tile, size);
                if (spot)
                    space.tile(tile).takeBox(*spot, turned ? glm::dvec2(size.y, size.x) : size);
            }
            for (const auto& [c, p] : flat[i])
            {
                const glm::dvec2 d = (p - lo) * scale;
                uv[c] = glm::vec2(to + (turned ? glm::dvec2(size.y - d.y, d.x) : d));
            }
        }
    }
}

bool capUvsOutside(const Mesh& mesh)
{
    const std::span<const bool> cap = mesh.faceAttrs().get<bool>(kCapLayer);
    if (cap.empty())
        return false;
    for (size_t l = 0; l < mesh.cornerAttrs().layerCount(); ++l)
    {
        const Attribute& layer = mesh.cornerAttrs().layer(l);
        if (layer.type() != AttrType::Float2)
            continue;
        const std::span<const glm::vec2> uv = mesh.cornerAttrs().get<glm::vec2>(layer.name());
        if (uv.size() != mesh.cornerCapacity())
            continue;
        std::map<std::pair<int, int>, int> tiles; // bit 1: the mesh's own faces, bit 2: caps
        for (Index f = 0; f < mesh.faceCapacity(); ++f)
            if (mesh.faceValid(f))
            {
                const glm::dvec2 t = glm::floor(uvCentre(mesh, uv, f));
                tiles[{int(t.x), int(t.y)}] |= cap[f] ? 2 : 1;
            }
        if (std::ranges::any_of(tiles, [](const auto& t) { return t.second == 2; }))
            return true;
    }
    return false;
}
} // namespace lila::geo::pieces
