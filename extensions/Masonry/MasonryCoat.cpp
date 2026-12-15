// The render coat on a wall's outer faces and loose plaster slabs: a field of coat thickness over each run's face,
// meshed with surface nets so the coat bridges joints and ends in a thick, rounded, broken edge.

#include "MasonryRuin.h"

#include <lila/MeshOps.h>
#include <lila/Profile.h>
#include <lila/SurfaceNets.h>

#include <algorithm>
#include <cmath>
#include <functional>
#include <limits>
#include <map>

namespace masonry
{
namespace
{
constexpr float kUnset = std::numeric_limits<float>::quiet_NaN();

double smooth01(double t) { return t * t * (3.0 - 2.0 * t); }

/** Value noise in [0, 1], seeded. */
double coatNoise(const glm::dvec3& p, uint64_t seed)
{
    const glm::dvec3 f = glm::floor(p), t = p - f;
    auto at = [&](int dx, int dy, int dz) {
        return unitRandom(mixKey(seed, uint64_t(int64_t(f.x) + dx), uint64_t(int64_t(f.y) + dy), uint64_t(int64_t(f.z) + dz), 991));
    };
    const double sx = smooth01(t.x), sy = smooth01(t.y), sz = smooth01(t.z);
    auto mix = [](double a, double b, double s) { return a + (b - a) * s; };
    return mix(mix(mix(at(0, 0, 0), at(1, 0, 0), sx), mix(at(0, 1, 0), at(1, 1, 0), sx), sy),
               mix(mix(at(0, 0, 1), at(1, 0, 1), sx), mix(at(0, 1, 1), at(1, 1, 1), sx), sy), sz);
}

/** Two octaves of coatNoise, in [0, 1]. */
double coatFbm(const glm::dvec3& p, uint64_t seed) { return 0.7 * coatNoise(p, seed) + 0.3 * coatNoise(p * 2.7 + 13.1, seed + 1); }

/**
 * A coat over a 2D grid of face points (t along the face, y up), vox cm apart. depth is the face's offset along its
 * outward normal at each point (NaN where there is no face), covered where the coat is.
 */
struct CoatField
{
    int nt = 0, ny = 0;
    double vox = 1.0;
    std::vector<float> depth;
    std::vector<char> covered;

    size_t at(int i, int j) const { return size_t(i) + size_t(nt) * size_t(j); }
};

/** Signed distance to the covered region's edge per grid point, cm: positive inside, negative outside, capped at cap. */
std::vector<float> edgeDistance(const CoatField& f, double cap)
{
    const size_t n = f.covered.size();
    auto chamfer = [&](bool inside) {
        std::vector<float> d(n, float(cap));
        for (size_t k = 0; k < n; ++k)
            if (bool(f.covered[k]) != inside)
                d[k] = 0.0f;
        const float a = float(f.vox), b = float(f.vox * std::sqrt(2.0));
        auto relax = [&](int i, int j, int di, int dj, float w) {
            const int x = i + di, y = j + dj;
            if (x >= 0 && y >= 0 && x < f.nt && y < f.ny)
                d[f.at(i, j)] = std::min(d[f.at(i, j)], d[f.at(x, y)] + w);
        };
        for (int j = 0; j < f.ny; ++j)
            for (int i = 0; i < f.nt; ++i)
            {
                relax(i, j, -1, 0, a);
                relax(i, j, 0, -1, a);
                relax(i, j, -1, -1, b);
                relax(i, j, 1, -1, b);
            }
        for (int j = f.ny - 1; j >= 0; --j)
            for (int i = f.nt - 1; i >= 0; --i)
            {
                relax(i, j, 1, 0, a);
                relax(i, j, 0, 1, a);
                relax(i, j, 1, 1, b);
                relax(i, j, -1, 1, b);
            }
        return d;
    };
    const std::vector<float> in = chamfer(true), out = chamfer(false);
    std::vector<float> e(n);
    for (size_t k = 0; k < n; ++k)
        e[k] = f.covered[k] ? in[k] - float(f.vox * 0.5) : -(out[k] - float(f.vox * 0.5));
    return e;
}

/**
 * The coat as a closed mesh: from inset behind the face to thick in front of it, falling to the face in a quarter round
 * of radius thick at the coat's edge. place maps (t, y, w) of the grid, w along the outward normal, into the world.
 */
geo::Mesh coatMesh(const CoatField& f, double thick, double inset, double tMin, double yMin,
                   const std::function<glm::dvec3(double, double, double)>& place)
{
    LILA_ZONE_N("Masonry coat mesh");
    if (f.nt < 2 || f.ny < 2)
        return {};
    const std::vector<float> edge = edgeDistance(f, thick * 4.0);
    float lo = std::numeric_limits<float>::max(), hi = -lo;
    for (size_t k = 0; k < f.depth.size(); ++k)
        if (f.covered[k])
        {
            lo = std::min(lo, f.depth[k]);
            hi = std::max(hi, f.depth[k]);
        }
    if (lo > hi)
        return {};
    // One empty layer around everything, so the coat closes where it meets the grid's border.
    const double wMin = double(lo) - inset - 2.0 * f.vox;
    const int nw = int(std::ceil((double(hi) + thick - wMin) / f.vox)) + 3;
    const glm::ivec3 dims(f.nt + 2, f.ny + 2, nw);
    std::vector<float> values(size_t(dims.x) * size_t(dims.y) * size_t(dims.z), 1.0f);
    for (int j = 0; j < f.ny; ++j)
        for (int i = 0; i < f.nt; ++i)
        {
            const size_t k = f.at(i, j);
            const float d = f.depth[k];
            if (std::isnan(d))
                continue;
            const double e = edge[k];
            double top = e >= thick ? thick : (e > 0.0 ? thick * std::sqrt(1.0 - (1.0 - e / thick) * (1.0 - e / thick)) : e);
            // A hand-laid coat is uneven, thinner and thicker in soft swells.
            if (top > 0.0)
                top *= 0.8 + 0.4 * coatNoise(glm::dvec3(i, j, 0.0) * (f.vox / (thick * 6.0)), 71);
            for (int w = 1; w + 1 < nw; ++w)
            {
                const double at = wMin + w * f.vox;
                const double v = std::max(double(d) - inset - at, at - (double(d) + top));
                values[size_t(i + 1) + size_t(dims.x) * (size_t(j + 1) + size_t(dims.y) * size_t(w))] = float(v);
            }
        }
    const geo::SurfaceNets nets = geo::surfaceNets({dims, values});
    if (nets.numQuads() == 0)
        return {};
    std::vector<glm::dvec3> pts(nets.cells.size());
    for (size_t p = 0; p < pts.size(); ++p)
    {
        const glm::dvec3 g = nets.point(p);
        pts[p] = place(tMin + (g.x - 1.0) * f.vox, yMin + (g.y - 1.0) * f.vox, wMin + g.z * f.vox);
    }
    // The grid's t, y, w axes may map to a left-handed frame, which turns every quad inside out.
    const glm::dvec3 o = place(tMin, yMin, 0.0);
    const double handed = glm::dot(glm::cross(place(tMin + 1.0, yMin, 0.0) - o, place(tMin, yMin + 1.0, 0.0) - o), place(tMin, yMin, 1.0) - o);
    std::vector<geo::Index> sizes(nets.numQuads(), 4), idx(nets.quads.begin(), nets.quads.end());
    if (handed < 0.0)
        for (size_t q = 0; q < sizes.size(); ++q)
            std::reverse(idx.begin() + std::ptrdiff_t(q * 4), idx.begin() + std::ptrdiff_t(q * 4 + 4));
    geo::Mesh m = geo::Mesh::fromPolygons(pts, sizes, idx);
    geo::ReduceOptions ro;
    ro.ratio = 0.12;
    ro.quads = true;
    geo::ReduceResult r = geo::reduceMesh(m, ro);
    return r.mesh.numFaces() > 0 ? std::move(r.mesh) : m;
}

bool coatedFace(const Stone& s)
{
    return s.t1 >= s.t0 && s.face != Face::Inner && s.role != Role::Rubble && s.role != Role::Slab && s.role != Role::Paving;
}

double typicalHeight(std::span<const Stone> stones)
{
    std::vector<double> h;
    for (const Stone& s : stones)
        h.push_back(s.size.y);
    if (h.empty())
        return 10.0;
    std::nth_element(h.begin(), h.begin() + std::ptrdiff_t(h.size() / 2), h.end());
    return std::max(1.0, h[h.size() / 2]);
}

/** Box-projected UVs at tile cm per unit, and the plaster slot. */
void finishPlaster(geo::Mesh& out, double tile)
{
    std::span<glm::vec2> uv = out.cornerAttrs().getOrAdd<glm::vec2>(geo::attr::uvName(0));
    for (geo::Index f = 0; f < out.faceCapacity(); ++f)
        if (out.faceValid(f))
        {
            const glm::dvec3 n = glm::abs(out.faceNormal(f));
            const int axis = n.x >= n.y && n.x >= n.z ? 0 : (n.y >= n.z ? 1 : 2);
            for (geo::Index c : out.faceCorners(f))
            {
                const glm::dvec3 q = out.position(out.cornerPoint(c));
                uv[c] = axis == 0 ? glm::vec2(float(q.z / tile), float(q.y / tile))
                                  : (axis == 1 ? glm::vec2(float(q.x / tile), float(q.z / tile)) : glm::vec2(float(q.x / tile), float(q.y / tile)));
            }
        }
    lila::scene::materials::assign(out, kPlasterSlot, {});
}

/** The coat on one run's outer face stones, laid out along the run's centre line so curved runs and towers work too. */
geo::Mesh runCoat(std::span<const Stone> stones, std::span<const int> members, std::span<const float> height, const AgeParams& p, double thick,
                  double joint, double patch)
{
    double tLo = 1e300, tHi = -1e300, yLo = 1e300, yHi = -1e300;
    for (int k : members)
    {
        const Stone& s = stones[size_t(k)];
        tLo = std::min(tLo, s.t0);
        tHi = std::max(tHi, s.t1);
        yLo = std::min(yLo, s.center.y - s.size.y * 0.5);
        yHi = std::max(yHi, s.center.y + s.size.y * 0.5);
    }
    const double margin = joint + thick;
    tLo -= margin;
    tHi += margin;
    yLo -= margin;
    yHi += margin;
    // Fine enough for the rounded edge, coarse enough that a long wall stays a few million samples.
    double vox = std::max(thick * 0.5, 0.25);
    const double layers = (thick * 2.0 + 8.0 * vox) / vox;
    while ((tHi - tLo) / vox * (yHi - yLo) / vox * layers > 6e6)
        vox *= 1.25;

    CoatField f;
    f.vox = vox;
    f.nt = int(std::ceil((tHi - tLo) / vox)) + 1;
    f.ny = int(std::ceil((yHi - yLo) / vox)) + 1;
    const size_t n = size_t(f.nt) * size_t(f.ny);
    f.depth.assign(n, kUnset);
    f.covered.assign(n, 0);
    std::vector<int> owner(n, -1);

    // Each column's centre line point, outward normal and direction along the face, averaged over the stones on it.
    std::vector<glm::dvec3> centre(size_t(f.nt), glm::dvec3(0.0)), outward(size_t(f.nt), glm::dvec3(0.0)), along(size_t(f.nt), glm::dvec3(0.0));
    std::vector<double> weight(size_t(f.nt), 0.0);
    auto faceAt = [&](const Stone& s, double t) {
        const double u = s.t1 > s.t0 ? std::clamp((t - s.t0) / (s.t1 - s.t0), 0.0, 1.0) : 0.5;
        return s.center + s.frame[0] * ((u - 0.5) * s.size.x) - s.frame[2] * (s.size.z * 0.5);
    };
    for (int k : members)
    {
        const Stone& s = stones[size_t(k)];
        const int i0 = std::max(0, int(std::ceil((s.t0 - tLo) / vox))), i1 = std::min(f.nt - 1, int(std::floor((s.t1 - tLo) / vox)));
        for (int i = i0; i <= i1; ++i)
        {
            const glm::dvec3 q = faceAt(s, tLo + i * vox);
            centre[size_t(i)] += glm::dvec3(q.x, 0.0, q.z);
            outward[size_t(i)] += -s.frame[2];
            along[size_t(i)] += s.frame[0];
            weight[size_t(i)] += 1.0;
        }
    }
    int first = -1;
    for (int i = 0; i < f.nt; ++i)
        if (weight[size_t(i)] > 0.0)
        {
            centre[size_t(i)] /= weight[size_t(i)];
            outward[size_t(i)] = glm::normalize(glm::dvec3(outward[size_t(i)].x, 0.0, outward[size_t(i)].z));
            along[size_t(i)] = glm::normalize(glm::dvec3(along[size_t(i)].x, 0.0, along[size_t(i)].z));
            if (first < 0)
                first = i;
        }
    if (first < 0)
        return {};
    // Columns with no stone take the line between their neighbours, or run straight on past the ends.
    for (int i = 0; i < f.nt; ++i)
    {
        if (weight[size_t(i)] > 0.0)
            continue;
        int a = i - 1, b = i + 1;
        while (a >= 0 && weight[size_t(a)] <= 0.0)
            --a;
        while (b < f.nt && weight[size_t(b)] <= 0.0)
            ++b;
        if (a >= 0 && b < f.nt)
        {
            const double u = double(i - a) / double(b - a);
            centre[size_t(i)] = glm::mix(centre[size_t(a)], centre[size_t(b)], u);
            outward[size_t(i)] = glm::normalize(glm::mix(outward[size_t(a)], outward[size_t(b)], u));
            along[size_t(i)] = glm::normalize(glm::mix(along[size_t(a)], along[size_t(b)], u));
        }
        else
        {
            const int from = a >= 0 ? a : b;
            centre[size_t(i)] = centre[size_t(from)] + along[size_t(from)] * (double(i - from) * vox);
            outward[size_t(i)] = outward[size_t(from)];
            along[size_t(i)] = along[size_t(from)];
        }
    }

    for (int k : members)
    {
        const Stone& s = stones[size_t(k)];
        const int i0 = std::max(0, int(std::ceil((s.t0 - tLo) / vox))), i1 = std::min(f.nt - 1, int(std::floor((s.t1 - tLo) / vox)));
        const int j0 = std::max(0, int(std::ceil((s.center.y - s.size.y * 0.5 - yLo) / vox)));
        const int j1 = std::min(f.ny - 1, int(std::floor((s.center.y + s.size.y * 0.5 - yLo) / vox)));
        for (int i = i0; i <= i1; ++i)
        {
            const glm::dvec3 q = faceAt(s, tLo + i * vox);
            const float d = float(glm::dot(glm::dvec3(q.x, 0.0, q.z) - centre[size_t(i)], outward[size_t(i)]));
            for (int j = j0; j <= j1; ++j)
            {
                const size_t c = f.at(i, j);
                if (std::isnan(f.depth[c]) || d > f.depth[c])
                {
                    f.depth[c] = d;
                    owner[c] = k;
                }
            }
        }
    }
    // The coat bridges the joints: empty points next to faces take their neighbours' depth and stone.
    const int reach = int(std::ceil((joint + 0.5) / vox)) + 1;
    for (int pass = 0; pass < reach; ++pass)
    {
        std::vector<float> grown = f.depth;
        std::vector<int> grownOwner = owner;
        for (int j = 0; j < f.ny; ++j)
            for (int i = 0; i < f.nt; ++i)
            {
                const size_t c = f.at(i, j);
                if (!std::isnan(f.depth[c]))
                    continue;
                for (const glm::ivec2 dir : {glm::ivec2(1, 0), glm::ivec2(-1, 0), glm::ivec2(0, 1), glm::ivec2(0, -1)})
                {
                    const int x = i + dir.x, y = j + dir.y;
                    if (x < 0 || y < 0 || x >= f.nt || y >= f.ny)
                        continue;
                    const size_t o = f.at(x, y);
                    if (!std::isnan(f.depth[o]) && (std::isnan(grown[c]) || f.depth[o] > grown[c]))
                    {
                        grown[c] = f.depth[o];
                        grownOwner[c] = owner[o];
                    }
                }
            }
        f.depth = std::move(grown);
        owner = std::move(grownOwner);
    }

    auto place = [&](double t, double y, double w) {
        const double x = std::clamp((t - tLo) / vox, 0.0, double(f.nt - 1));
        const int i = std::min(int(x), f.nt - 2);
        const double u = x - i;
        const glm::dvec3 c = glm::mix(centre[size_t(i)], centre[size_t(i + 1)], u);
        const glm::dvec3 o = glm::normalize(glm::mix(outward[size_t(i)], outward[size_t(i + 1)], u));
        // Past the grid's ends the face runs straight on.
        const double beyond = t - (tLo + x * vox);
        return c + glm::mix(along[size_t(i)], along[size_t(i + 1)], u) * beyond + o * w + glm::dvec3(0.0, y, 0.0);
    };
    // Peels where it is high up, damaged or just weak, in patches that ignore the joints. plaster is the share of the
    // face left covered, so the threshold is that quantile of the peel values.
    std::vector<float> peel(n, std::numeric_limits<float>::max());
    std::vector<float> ranked;
    for (int j = 0; j < f.ny; ++j)
        for (int i = 0; i < f.nt; ++i)
        {
            const size_t c = f.at(i, j);
            if (std::isnan(f.depth[c]))
                continue;
            const int k = owner[c];
            const glm::dvec3 at = place(tLo + i * vox, yLo + j * vox, double(f.depth[c]));
            const double high = k >= 0 && size_t(k) < height.size() ? double(height[size_t(k)]) : 0.5;
            const double damage = k >= 0 ? double(stones[size_t(k)].damage) : 0.0;
            peel[c] = float(0.6 * coatFbm(at / patch, p.seed + 31) + 0.25 * high + 0.35 * damage + 0.08 * coatNoise(at / (patch * 0.2), p.seed + 37));
            ranked.push_back(peel[c]);
        }
    if (ranked.empty())
        return {};
    const size_t keep = size_t(std::clamp(p.plaster, 0.0, 1.0) * double(ranked.size()));
    if (keep == 0)
        return {};
    std::nth_element(ranked.begin(), ranked.begin() + std::ptrdiff_t(keep - 1), ranked.end());
    const float threshold = ranked[keep - 1];
    for (size_t c = 0; c < n; ++c)
        f.covered[c] = peel[c] <= threshold ? 1 : 0;
    return coatMesh(f, thick, std::max(vox * 1.5, thick * 0.5), tLo, yLo, place);
}
} // namespace

geo::Mesh plasterMesh(std::span<const Stone> stones, std::span<const float> height, const AgeParams& p, double joint)
{
    LILA_ZONE_N("Masonry plaster");
    const double unit = typicalHeight(stones);
    const double thick = p.plasterThickness > 0.0 ? p.plasterThickness : unit / 3.0;
    const double patch = p.plasterPatch > 0.0 ? p.plasterPatch : unit * 5.0;
    std::map<std::pair<int, int>, std::vector<int>> runs;
    for (size_t k = 0; k < stones.size(); ++k)
        if (coatedFace(stones[k]))
            runs[{stones[k].wall, stones[k].run}].push_back(int(k));
    geo::Mesh out;
    for (const auto& [key, members] : runs)
        out.append(runCoat(stones, members, height, p, thick, std::max(0.0, joint), patch));
    if (out.numFaces() > 0)
        finishPlaster(out, unit * 15.0);
    return out;
}

geo::Mesh plasterSlab(const glm::dvec2& size, double thickness, uint32_t seed)
{
    LILA_ZONE_N("Masonry plaster slab");
    const double thick = std::max(thickness, 0.1);
    const double vox = std::max(thick * 0.5, std::max(size.x, size.y) / 300.0);
    CoatField f;
    f.vox = vox;
    const double margin = thick * 2.0;
    f.nt = int(std::ceil((size.x + 2.0 * margin) / vox)) + 1;
    f.ny = int(std::ceil((size.y + 2.0 * margin) / vox)) + 1;
    const size_t n = size_t(f.nt) * size_t(f.ny);
    f.depth.assign(n, 0.0f);
    f.covered.assign(n, 0);
    const glm::dvec2 half = size * 0.5;
    const double scale = std::max(std::min(size.x, size.y) * 0.35, 1.0);
    for (int j = 0; j < f.ny; ++j)
        for (int i = 0; i < f.nt; ++i)
        {
            const glm::dvec2 q(-half.x - margin + i * vox, -half.y - margin + j * vox);
            // A superellipse with a ragged rim: inside where its radius, pushed about by noise, still reaches.
            const glm::dvec2 u = q / glm::max(half, glm::dvec2(1e-3));
            const double r = std::pow(std::pow(std::abs(u.x), 3.0) + std::pow(std::abs(u.y), 3.0), 1.0 / 3.0);
            const double rim = 0.72 + 0.4 * coatFbm(glm::dvec3(q / scale, 0.0), seed) + 0.08 * coatNoise(glm::dvec3(q / (scale * 0.25), 0.0), seed + 5);
            f.covered[f.at(i, j)] = r <= rim ? 1 : 0;
        }
    // Flat behind (no inset): the slab is a piece to lay on any surface.
    geo::Mesh m = coatMesh(f, thick, 0.0, -half.x - margin, -half.y - margin,
                           [](double t, double y, double w) { return glm::dvec3(t, y, w); });
    if (m.numFaces() > 0)
        finishPlaster(m, std::max(size.x, size.y));
    return m;
}
} // namespace masonry
