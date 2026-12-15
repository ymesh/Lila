// The CPU gas solver: the reference the GPU kernels in shaders/plume_solver.slang follow step for step.

#include "Solver.h"

#include <tbb/parallel_for.h>
#include <tbb/parallel_reduce.h>

#include <algorithm>
#include <cmath>
#include <functional>

namespace plume
{
namespace
{
/** Vorticity confinement force per unit of strength, voxel size and swirl, per second. */
constexpr float kVorticityGain = 4.0f;
using glm::dvec3;
using glm::ivec3;
using glm::vec3;

template <class F> void forSlices(int nz, F&& f)
{
    tbb::parallel_for(0, nz, [&](int k) { f(k); });
}

size_t uIndex(const ivec3& d, int i, int j, int k) { return size_t(i) + size_t(d.x + 1) * (size_t(j) + size_t(d.y) * k); }
size_t vIndex(const ivec3& d, int i, int j, int k) { return size_t(i) + size_t(d.x) * (size_t(j) + size_t(d.y + 1) * k); }
size_t wIndex(const ivec3& d, int i, int j, int k) { return size_t(i) + size_t(d.x) * (size_t(j) + size_t(d.y) * k); }

/** A grid with values at offset + (i, j, k) in grid units (cells one unit apart). */
struct View
{
    const float* data;
    ivec3 n;      // samples per axis
    vec3 offset;  // grid position of sample (0, 0, 0)
    bool zeroOutside = false;

    size_t at(int i, int j, int k) const { return size_t(i) + size_t(n.x) * (size_t(j) + size_t(n.y) * k); }

    /** Trilinear at grid position g; clamped to the edges, or 0 past them when zeroOutside. */
    float sample(const vec3& g, float* lo = nullptr, float* hi = nullptr) const
    {
        vec3 x = g - offset;
        if (zeroOutside && (x.x < -0.5f || x.y < -0.5f || x.z < -0.5f || x.x > float(n.x) - 0.5f || x.y > float(n.y) - 0.5f || x.z > float(n.z) - 0.5f))
        {
            if (lo)
                *lo = *hi = 0.0f;
            return 0.0f;
        }
        // Written so a NaN lands on 0: the step reports instability, and until then nothing may read out of bounds.
        for (int a = 0; a < 3; ++a)
            x[a] = x[a] > 0.0f ? std::min(x[a], float(n[a] - 1)) : 0.0f;
        const ivec3 b = glm::min(ivec3(glm::floor(x)), glm::max(n - 2, ivec3(0)));
        const vec3 f = x - vec3(b);
        float sum = 0.0f, mn = 1e30f, mx = -1e30f;
        for (int c = 0; c < 8; ++c)
        {
            const ivec3 o = glm::min(b + ivec3(c & 1, (c >> 1) & 1, (c >> 2) & 1), n - 1);
            const float wgt = ((c & 1) ? f.x : 1.0f - f.x) * ((c & 2) ? f.y : 1.0f - f.y) * ((c & 4) ? f.z : 1.0f - f.z);
            const float val = data[at(o.x, o.y, o.z)];
            sum += val * wgt;
            mn = std::min(mn, val);
            mx = std::max(mx, val);
        }
        if (lo)
        {
            *lo = mn;
            *hi = mx;
        }
        return sum;
    }
};

struct Velocity
{
    View u, v, w;
    vec3 at(const vec3& g) const { return {u.sample(g), v.sample(g), w.sample(g)}; }
};

Velocity velocityOf(const State& s)
{
    const ivec3 d = s.dims;
    return {{s.u.data(), d + ivec3(1, 0, 0), vec3(0.0f, 0.5f, 0.5f)},
            {s.v.data(), d + ivec3(0, 1, 0), vec3(0.5f, 0.0f, 0.5f)},
            {s.w.data(), d + ivec3(0, 0, 1), vec3(0.5f, 0.5f, 0.0f)}};
}

/** Where the fluid at grid position g came from dt seconds ago (RK2). Velocity in cm/s, voxel in cm. */
vec3 trace(const Velocity& vel, const vec3& g, float dt, float invVoxel)
{
    const vec3 v0 = vel.at(g);
    const vec3 mid = g - 0.5f * dt * invVoxel * v0;
    return g - dt * invVoxel * vel.at(mid);
}

/** Whether grid position g is inside the domain by at least margin cells. */
bool insideBy(const vec3& g, const ivec3& d, float margin)
{
    return g.x >= margin && g.y >= margin && g.z >= margin && g.x <= float(d.x) - margin && g.y <= float(d.y) - margin && g.z <= float(d.z) - margin;
}

/** The share of velocity kept near an open face, so air drawn in through it can't build up: 1 from four cells in. */
float sponge(const Params& p, const ivec3& c)
{
    const ivec3 d = p.dims;
    int open = d.y - 1 - c.y;
    if (!p.closedFloor)
        open = std::min(open, c.y);
    if (!p.closedSides)
        open = std::min({open, c.x, c.z, d.x - 1 - c.x, d.z - 1 - c.z});
    return 1.0f - 0.2f * std::clamp(1.0f - float(open) / 4.0f, 0.0f, 1.0f);
}

uint64_t mix64(uint64_t x)
{
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdull;
    x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53ull;
    x ^= x >> 33;
    return x;
}

float smootherstep(float t) { return t * t * t * (t * (t * 6.0f - 15.0f) + 10.0f); }

double boxDistance(const dvec3& q, const dvec3& half)
{
    const dvec3 d = glm::abs(q) - half;
    return glm::length(glm::max(d, dvec3(0.0))) + std::min(std::max({d.x, d.y, d.z}), 0.0);
}

dvec3 cellCentre(const Params& p, int i, int j, int k) { return p.origin + (dvec3(i, j, k) + 0.5) * p.voxel; }

/** Coverage of a region over its voxel box: points take the most of any sphere, other shapes their own test. */
void coverageBox(const Region& r, const Params& p, const ivec3& lo, const ivec3& hi, std::vector<float>& out)
{
    const ivec3 n = hi - lo + 1;
    out.assign(size_t(n.x) * n.y * n.z, 0.0f);
    if (r.shape == Shape::Points)
    {
        for (const dvec3& q : r.points)
        {
            const ivec3 a = glm::max(ivec3(glm::floor((q - r.radius - p.origin) / p.voxel)) - 1, lo);
            const ivec3 b = glm::min(ivec3(glm::ceil((q + r.radius - p.origin) / p.voxel)) + 1, hi);
            for (int k = a.z; k <= b.z; ++k)
                for (int j = a.y; j <= b.y; ++j)
                    for (int i = a.x; i <= b.x; ++i)
                    {
                        const double d = glm::length(cellCentre(p, i, j, k) - q) - r.radius;
                        const float c = float(std::clamp(0.5 - d / p.voxel, 0.0, 1.0));
                        float& o = out[size_t(i - lo.x) + size_t(n.x) * (size_t(j - lo.y) + size_t(n.y) * (k - lo.z))];
                        o = std::max(o, c);
                    }
        }
        return;
    }
    tbb::parallel_for(lo.z, hi.z + 1, [&](int k) {
        for (int j = lo.y; j <= hi.y; ++j)
            for (int i = lo.x; i <= hi.x; ++i)
                out[size_t(i - lo.x) + size_t(n.x) * (size_t(j - lo.y) + size_t(n.y) * (k - lo.z))] = float(coverage(r, cellCentre(p, i, j, k), p.voxel));
    });
}

/** Seeded curl of three noise channels at p (cm) over scale, scaled so its typical length is about 1. */
vec3 curlNoise(uint64_t seed, const vec3& p, float scale, float time)
{
    const vec3 q = p / std::max(scale, 1e-3f) + vec3(0.0f, -time, 0.0f);
    const float e = 0.05f;
    auto n = [&](int c, const vec3& x) { return gradientNoise(seed * 3 + uint64_t(c), x + vec3(float(c) * 31.7f)); };
    const vec3 dx(e, 0, 0), dy(0, e, 0), dz(0, 0, e);
    const float d1y = (n(0, q + dy) - n(0, q - dy)), d1z = (n(0, q + dz) - n(0, q - dz));
    const float d2x = (n(1, q + dx) - n(1, q - dx)), d2z = (n(1, q + dz) - n(1, q - dz));
    const float d3x = (n(2, q + dx) - n(2, q - dx)), d3y = (n(2, q + dy) - n(2, q - dy));
    return vec3(d3y - d2z, d1z - d3x, d2x - d1y) / (2.0f * e);
}

double forceWeight(const Force& f, const dvec3& pos)
{
    if (f.radius <= 0.0)
        return 1.0;
    const double d = glm::length(pos - f.centre);
    if (d >= f.radius)
        return 0.0;
    const double inner = (1.0 - std::clamp(f.falloff, 0.0, 1.0)) * f.radius;
    if (d <= inner)
        return 1.0;
    const double t = (d - inner) / std::max(f.radius - inner, 1e-9);
    return 1.0 - t * t * (3.0 - 2.0 * t);
}

bool fluid(const State& s, int i, int j, int k) { return !s.solid[s.cell(i, j, k)]; }

// Multigrid --------------------------------------------------------------------------------------------------------

/** One level of the pressure solve: phi solves L phi = f with walls (Neumann) at solid cells and closed faces and
 *  phi = 0 past open faces. */
struct Level
{
    ivec3 n{0};
    double h = 1.0;
    std::vector<uint8_t> solid;
    std::vector<float> phi, f, r;
    size_t at(int i, int j, int k) const { return size_t(i) + size_t(n.x) * (size_t(j) + size_t(n.y) * k); }
};

struct Walls
{
    bool floor = true, sides = false;
};

/** phi_n of a neighbour and whether it counts toward the diagonal: open boundary (phi 0) counts, a wall doesn't. */
inline bool neighbour(const Level& L, const Walls& walls, int i, int j, int k, int axis, int dir, float& value)
{
    ivec3 c(i, j, k);
    c[axis] += dir;
    if (c[axis] < 0 || c[axis] >= L.n[axis])
    {
        const bool wall = axis == 1 ? (dir < 0 && walls.floor) : walls.sides;
        value = 0.0f;
        return !wall;
    }
    const size_t idx = L.at(c.x, c.y, c.z);
    if (L.solid[idx])
        return false;
    value = L.phi[idx];
    return true;
}

void smooth(Level& L, const Walls& walls, int sweeps)
{
    const float h2 = float(L.h * L.h);
    for (int s = 0; s < sweeps; ++s)
        for (int colour = 0; colour < 2; ++colour)
            tbb::parallel_for(0, L.n.z, [&](int k) {
                for (int j = 0; j < L.n.y; ++j)
                    for (int i = (j + k + colour) & 1; i < L.n.x; i += 2)
                    {
                        const size_t c = L.at(i, j, k);
                        if (L.solid[c])
                            continue;
                        float sum = 0.0f, val;
                        int diag = 0;
                        for (int axis = 0; axis < 3; ++axis)
                            for (int dir = -1; dir <= 1; dir += 2)
                                if (neighbour(L, walls, i, j, k, axis, dir, val))
                                {
                                    sum += val;
                                    ++diag;
                                }
                        L.phi[c] = diag ? (sum - h2 * L.f[c]) / float(diag) : 0.0f;
                    }
            });
}

double residual(Level& L, const Walls& walls)
{
    const float invH2 = float(1.0 / (L.h * L.h));
    std::vector<float> worst(size_t(L.n.z), 0.0f);
    tbb::parallel_for(0, L.n.z, [&](int k) {
        for (int j = 0; j < L.n.y; ++j)
            for (int i = 0; i < L.n.x; ++i)
            {
                const size_t c = L.at(i, j, k);
                if (L.solid[c])
                {
                    L.r[c] = 0.0f;
                    continue;
                }
                float sum = 0.0f, val;
                int diag = 0;
                for (int axis = 0; axis < 3; ++axis)
                    for (int dir = -1; dir <= 1; dir += 2)
                        if (neighbour(L, walls, i, j, k, axis, dir, val))
                        {
                            sum += val;
                            ++diag;
                        }
                L.r[c] = L.f[c] - (sum - float(diag) * L.phi[c]) * invH2;
                worst[size_t(k)] = std::max(worst[size_t(k)], std::abs(L.r[c]));
            }
    });
    return *std::max_element(worst.begin(), worst.end());
}

std::vector<Level> makeLevels(const State& s, double voxel)
{
    std::vector<Level> levels;
    Level top;
    top.n = s.dims;
    top.h = voxel;
    top.solid = s.solid;
    levels.push_back(std::move(top));
    while (levels.size() < 10)
    {
        const Level& fine = levels.back();
        // An odd side would leave the coarse grid overhanging the domain, its boundary in the wrong place: the cycle diverges.
        if (!canCoarsen(fine.n))
            break;
        Level c;
        c.n = (fine.n + 1) / 2;
        c.h = fine.h * 2.0;
        c.solid.assign(size_t(c.n.x) * c.n.y * c.n.z, 1);
        for (int k = 0; k < fine.n.z; ++k)
            for (int j = 0; j < fine.n.y; ++j)
                for (int i = 0; i < fine.n.x; ++i)
                    if (!fine.solid[fine.at(i, j, k)])
                        c.solid[c.at(i / 2, j / 2, k / 2)] = 0;
        levels.push_back(std::move(c));
    }
    for (Level& L : levels)
    {
        L.phi.assign(L.solid.size(), 0.0f);
        L.f.assign(L.solid.size(), 0.0f);
        L.r.assign(L.solid.size(), 0.0f);
    }
    return levels;
}

/**
 * The coarse correction at a fine cell, trilinear between the coarse centres around it. Solids and walls carry no value,
 * so their weight goes to the rest; past an open face phi is 0 and keeps its weight. Constant interpolation would
 * over-correct smooth error twofold against a coarse operator at twice the spacing, and the cycle would diverge.
 */
float interpolate(const Level& C, const Walls& walls, int i, int j, int k)
{
    const ivec3 fine(i, j, k), base = fine / 2;
    float sum = 0.0f, weight = 0.0f;
    for (int corner = 0; corner < 8; ++corner)
    {
        ivec3 c = base;
        float w = 1.0f;
        bool wall = false, open = false;
        for (int a = 0; a < 3; ++a)
        {
            if (!((corner >> a) & 1))
            {
                w *= 0.75f;
                continue;
            }
            w *= 0.25f;
            c[a] += (fine[a] & 1) ? 1 : -1;
            if (c[a] < 0 || c[a] >= C.n[a])
                ((a == 1 ? (c[a] < 0 && walls.floor) : walls.sides) ? wall : open) = true;
        }
        if (wall)
            continue;
        if (!open)
        {
            const size_t idx = C.at(c.x, c.y, c.z);
            if (C.solid[idx])
                continue;
            sum += w * C.phi[idx];
        }
        weight += w;
    }
    return weight > 0.0f ? sum / weight : 0.0f;
}

void vcycle(std::vector<Level>& levels, size_t l, const Walls& walls)
{
    Level& L = levels[l];
    if (l + 1 == levels.size())
    {
        smooth(L, walls, coarsestSweeps(L.n));
        return;
    }
    smooth(L, walls, 3);
    residual(L, walls);
    Level& C = levels[l + 1];
    std::fill(C.f.begin(), C.f.end(), 0.0f);
    std::fill(C.phi.begin(), C.phi.end(), 0.0f);
    std::vector<uint8_t> count(C.f.size(), 0);
    for (int k = 0; k < L.n.z; ++k)
        for (int j = 0; j < L.n.y; ++j)
            for (int i = 0; i < L.n.x; ++i)
            {
                const size_t c = L.at(i, j, k);
                if (L.solid[c])
                    continue;
                const size_t cc = C.at(i / 2, j / 2, k / 2);
                C.f[cc] += L.r[c];
                ++count[cc];
            }
    for (size_t i = 0; i < C.f.size(); ++i)
        if (count[i])
            C.f[i] /= float(count[i]);
    vcycle(levels, l + 1, walls);
    tbb::parallel_for(0, L.n.z, [&](int k) {
        for (int j = 0; j < L.n.y; ++j)
            for (int i = 0; i < L.n.x; ++i)
            {
                const size_t c = L.at(i, j, k);
                if (!L.solid[c])
                    L.phi[c] += interpolate(C, walls, i, j, k);
            }
    });
    smooth(L, walls, 3);
}
} // namespace

/** Domain-space bounds of a region, in voxels, clamped to the grid. False when it misses. */
bool regionVoxels(const Region& r, const Params& p, glm::ivec3& lo, glm::ivec3& hi)
{
    dvec3 mn(1e30), mx(-1e30);
    auto grow = [&](const dvec3& q) {
        mn = glm::min(mn, q);
        mx = glm::max(mx, q);
    };
    if (r.shape == Shape::Points)
    {
        for (const dvec3& q : r.points)
        {
            grow(q - dvec3(r.radius));
            grow(q + dvec3(r.radius));
        }
    }
    else
    {
        dvec3 half;
        switch (r.shape)
        {
        case Shape::Sphere: half = dvec3(r.radius); break;
        case Shape::Box: half = r.size * 0.5; break;
        case Shape::Cylinder: half = dvec3(r.radius, r.height * 0.5, r.radius); break;
        default:
        {
            if (!r.sdf || r.sdf->values.empty())
                return false;
            // The sdf's grid corners in shape space, plus the shell.
            const glm::dmat4 toLocal = glm::inverse(r.sdf->worldToIndex);
            dvec3 smn(1e30), smx(-1e30);
            for (int c = 0; c < 8; ++c)
            {
                const dvec3 corner((c & 1) ? r.sdf->dims.x - 1 : 0, (c & 2) ? r.sdf->dims.y - 1 : 0, (c & 4) ? r.sdf->dims.z - 1 : 0);
                const dvec3 q(toLocal * glm::dvec4(corner, 1.0));
                smn = glm::min(smn, q);
                smx = glm::max(smx, q);
            }
            const dvec3 centre = (smn + smx) * 0.5;
            half = (smx - smn) * 0.5 + dvec3(r.shape == Shape::MeshSurface ? r.radius / std::max(r.scale, 1e-9) : 0.0);
            const glm::dmat4 fromShape = glm::inverse(r.toShape);
            for (int c = 0; c < 8; ++c)
                grow(dvec3(fromShape * glm::dvec4(centre + half * dvec3((c & 1) ? 1 : -1, (c & 2) ? 1 : -1, (c & 4) ? 1 : -1), 1.0)));
            half = dvec3(-1.0);
        }
        }
        if (half.x >= 0.0)
        {
            const glm::dmat4 fromShape = glm::inverse(r.toShape);
            for (int c = 0; c < 8; ++c)
                grow(dvec3(fromShape * glm::dvec4(half * dvec3((c & 1) ? 1 : -1, (c & 2) ? 1 : -1, (c & 4) ? 1 : -1), 1.0)));
        }
    }
    if (mn.x > mx.x)
        return false;
    lo = glm::max(ivec3(glm::floor((mn - p.origin) / p.voxel)) - 1, ivec3(0));
    hi = glm::min(ivec3(glm::ceil((mx - p.origin) / p.voxel)) + 1, p.dims - 1);
    return lo.x <= hi.x && lo.y <= hi.y && lo.z <= hi.z;
}

float Sdf::sample(const glm::dvec3& local) const
{
    if (values.empty())
        return background;
    const dvec3 x = dvec3(worldToIndex * glm::dvec4(local, 1.0));
    if (x.x < 0.0 || x.y < 0.0 || x.z < 0.0 || x.x > dims.x - 1 || x.y > dims.y - 1 || x.z > dims.z - 1)
    {
        // Outside the grid: the distance to its box plus the edge value, a safe overestimate.
        const dvec3 c = glm::clamp(x, dvec3(0.0), dvec3(dims - 1));
        const glm::dmat3 lin = glm::inverse(glm::dmat3(worldToIndex));
        const View view{values.data(), dims, vec3(0.0f)};
        return view.sample(vec3(c)) + float(glm::length(lin * (x - c)));
    }
    const View view{values.data(), dims, vec3(0.0f)};
    return view.sample(vec3(x));
}

bool canCoarsen(const glm::ivec3& n)
{
    return n.x % 2 == 0 && n.y % 2 == 0 && n.z % 2 == 0 && std::min({n.x, n.y, n.z}) > 4;
}

int coarsestSweeps(const glm::ivec3& n) { return std::clamp(2 * std::max({n.x, n.y, n.z}), 40, 200); }

glm::ivec3 solverDims(const glm::ivec3& wanted)
{
    glm::ivec3 out;
    for (int a = 0; a < 3; ++a)
    {
        const int step = wanted[a] >= 96 ? 16 : 8;
        out[a] = std::max(1, (wanted[a] + step - 1) / step) * step;
    }
    return out;
}

void State::reset(const glm::ivec3& d)
{
    dims = d;
    const size_t n = size_t(d.x) * d.y * d.z;
    density.assign(n, 0.0f);
    temperature.assign(n, 0.0f);
    fuel.assign(n, 0.0f);
    flame.assign(n, 0.0f);
    custom.clear();
    pressure.assign(n, 0.0f);
    solid.assign(n, 0);
    u.assign(size_t(d.x + 1) * d.y * d.z, 0.0f);
    v.assign(size_t(d.x) * (d.y + 1) * d.z, 0.0f);
    w.assign(size_t(d.x) * d.y * (d.z + 1), 0.0f);
    seconds = 0.0;
    steps = 0;
}

size_t State::bytes() const
{
    return (density.size() + temperature.size() + fuel.size() + flame.size() + pressure.size() + u.size() + v.size() + w.size()) * sizeof(float) +
           solid.size();
}

std::vector<glm::vec3> State::cellVelocity() const
{
    std::vector<vec3> out(density.size());
    const ivec3 d = dims;
    forSlices(d.z, [&](int k) {
        for (int j = 0; j < d.y; ++j)
            for (int i = 0; i < d.x; ++i)
                out[cell(i, j, k)] = 0.5f * vec3(u[uIndex(d, i, j, k)] + u[uIndex(d, i + 1, j, k)], v[vIndex(d, i, j, k)] + v[vIndex(d, i, j + 1, k)],
                                                 w[wIndex(d, i, j, k)] + w[wIndex(d, i, j, k + 1)]);
    });
    return out;
}

float gradientNoise(uint64_t seed, const glm::vec3& p)
{
    const ivec3 b = ivec3(glm::floor(p));
    const vec3 f = p - vec3(b);
    const vec3 s(smootherstep(f.x), smootherstep(f.y), smootherstep(f.z));
    float corners[8];
    for (int c = 0; c < 8; ++c)
    {
        const ivec3 o = b + ivec3(c & 1, (c >> 1) & 1, (c >> 2) & 1);
        uint64_t h = mix64(seed ^ mix64(uint64_t(uint32_t(o.x)) | (uint64_t(uint32_t(o.y)) << 32)) ^ mix64(uint64_t(uint32_t(o.z)) * 0x9e3779b97f4a7c15ull));
        // One of the twelve cube edge directions.
        static const vec3 grads[12] = {{1, 1, 0}, {-1, 1, 0}, {1, -1, 0}, {-1, -1, 0}, {1, 0, 1}, {-1, 0, 1},
                                       {1, 0, -1}, {-1, 0, -1}, {0, 1, 1}, {0, -1, 1}, {0, 1, -1}, {0, -1, -1}};
        corners[c] = glm::dot(grads[h % 12], f - vec3(c & 1, (c >> 1) & 1, (c >> 2) & 1));
    }
    const float x00 = glm::mix(corners[0], corners[1], s.x), x10 = glm::mix(corners[2], corners[3], s.x);
    const float x01 = glm::mix(corners[4], corners[5], s.x), x11 = glm::mix(corners[6], corners[7], s.x);
    return std::clamp(glm::mix(glm::mix(x00, x10, s.y), glm::mix(x01, x11, s.y), s.z) * 1.1f, -1.0f, 1.0f);
}

double coverage(const Region& r, const glm::dvec3& p, double voxel)
{
    double d = 0.0;
    switch (r.shape)
    {
    case Shape::Points:
    {
        d = 1e30;
        for (const dvec3& q : r.points)
            d = std::min(d, glm::length(p - q) - r.radius);
        break;
    }
    default:
    {
        const dvec3 q(r.toShape * glm::dvec4(p, 1.0));
        switch (r.shape)
        {
        case Shape::Sphere: d = (glm::length(q) - r.radius) * r.scale; break;
        case Shape::Box: d = boxDistance(q, r.size * 0.5) * r.scale; break;
        case Shape::Cylinder:
        {
            const glm::dvec2 e(glm::length(glm::dvec2(q.x, q.z)) - r.radius, std::abs(q.y) - r.height * 0.5);
            d = (std::min(std::max(e.x, e.y), 0.0) + glm::length(glm::max(e, glm::dvec2(0.0)))) * r.scale;
            break;
        }
        case Shape::Mesh: d = r.sdf ? r.sdf->sample(q) * r.scale : 1e30; break;
        case Shape::MeshSurface: d = r.sdf ? std::abs(r.sdf->sample(q)) * r.scale - r.radius : 1e30; break;
        default: break;
        }
    }
    }
    return std::clamp(0.5 - d / voxel, 0.0, 1.0);
}

namespace stages
{
void markSolids(const Params& p, const Inputs& in, State& s)
{
    std::fill(s.solid.begin(), s.solid.end(), uint8_t(0));
    std::vector<float> cov;
    for (const Collider& c : in.colliders)
    {
        ivec3 lo, hi;
        if (!regionVoxels(c.region, p, lo, hi))
            continue;
        coverageBox(c.region, p, lo, hi, cov);
        const ivec3 n = hi - lo + 1;
        for (int k = lo.z; k <= hi.z; ++k)
            for (int j = lo.y; j <= hi.y; ++j)
                for (int i = lo.x; i <= hi.x; ++i)
                    if (cov[size_t(i - lo.x) + size_t(n.x) * (size_t(j - lo.y) + size_t(n.y) * (k - lo.z))] >= 0.5f)
                        s.solid[s.cell(i, j, k)] = 1;
    }
    for (size_t i = 0; i < s.solid.size(); ++i)
        if (s.solid[i])
            s.density[i] = s.temperature[i] = s.fuel[i] = s.flame[i] = 0.0f;
}

void emit(const Params& p, const Inputs& in, State& s, double dt)
{
    std::vector<float> cov;
    const ivec3 d = s.dims;
    for (const Emitter& e : in.emitters)
    {
        if (e.strength <= 0.0)
            continue;
        ivec3 lo, hi;
        if (!regionVoxels(e.region, p, lo, hi))
            continue;
        coverageBox(e.region, p, lo, hi, cov);
        const ivec3 n = hi - lo + 1;
        const float time = float(s.seconds * e.noiseSpeed);
        auto weight = [&](int i, int j, int k) -> float {
            float c = cov[size_t(i - lo.x) + size_t(n.x) * (size_t(j - lo.y) + size_t(n.y) * (k - lo.z))];
            if (c <= 0.0f)
                return 0.0f;
            if (e.noise > 0.0)
            {
                const vec3 q = vec3(cellCentre(p, i, j, k) / std::max(e.noiseScale, 1e-3)) + vec3(0.0f, -time, time * 0.37f);
                const float nz = 0.5f + 0.5f * gradientNoise(e.seed, q);
                // Breakup: the higher the noise, the more of the shape drops out where the noise is low.
                c *= std::clamp((nz - float(e.noise) * 0.6f) / std::max(1.0f - float(e.noise) * 0.6f, 0.05f), 0.0f, 1.0f);
            }
            return c * float(e.strength);
        };
        const float sdt = float(dt);
        tbb::parallel_for(lo.z, hi.z + 1, [&](int k) {
            for (int j = lo.y; j <= hi.y; ++j)
                for (int i = lo.x; i <= hi.x; ++i)
                {
                    const size_t c = s.cell(i, j, k);
                    if (s.solid[c])
                        continue;
                    const float wgt = weight(i, j, k);
                    if (wgt <= 0.0f)
                        continue;
                    if (e.add)
                    {
                        s.density[c] += float(e.smoke) * wgt * sdt;
                        s.fuel[c] += float(e.fuel) * wgt * sdt;
                        s.temperature[c] += float(e.temperature) * wgt * sdt;
                    }
                    else
                    {
                        s.density[c] = std::max(s.density[c], float(e.smoke) * wgt);
                        s.fuel[c] = std::max(s.fuel[c], float(e.fuel) * wgt);
                        s.temperature[c] = std::max(s.temperature[c], float(e.temperature) * wgt);
                    }
                }
        });
        if (glm::length(e.velocity) <= 0.0 && e.normalSpeed == 0.0)
            continue;
        // Velocity: faces inside the shape are pulled to the emitter's velocity by its coverage.
        const dvec3 centre = e.region.shape == Shape::Points ? dvec3(0.0) : dvec3(glm::inverse(e.region.toShape) * glm::dvec4(0, 0, 0, 1));
        auto target = [&](const dvec3& pos) {
            dvec3 out = e.velocity;
            if (e.normalSpeed != 0.0)
            {
                dvec3 from = centre;
                if (e.region.shape == Shape::Points)
                {
                    double best = 1e30;
                    for (const dvec3& q : e.region.points)
                        if (const double dd = glm::length(pos - q); dd < best)
                        {
                            best = dd;
                            from = q;
                        }
                }
                const dvec3 dir = pos - from;
                const double len = glm::length(dir);
                if (len > 1e-6)
                    out += dir / len * e.normalSpeed;
            }
            return out;
        };
        tbb::parallel_for(lo.z, hi.z + 1, [&](int k) {
            for (int j = lo.y; j <= hi.y; ++j)
                for (int i = lo.x; i <= hi.x; ++i)
                {
                    const float wgt = std::min(weight(i, j, k), 1.0f);
                    if (wgt <= 0.0f || s.solid[s.cell(i, j, k)])
                        continue;
                    const dvec3 t = target(cellCentre(p, i, j, k));
                    // Each cell drives its low faces, and the high ones on the region's last row.
                    auto pull = [&](float& f, double v) { f = glm::mix(f, float(v), wgt); };
                    pull(s.u[uIndex(d, i, j, k)], t.x);
                    pull(s.v[vIndex(d, i, j, k)], t.y);
                    pull(s.w[wIndex(d, i, j, k)], t.z);
                    if (i == hi.x)
                        pull(s.u[uIndex(d, i + 1, j, k)], t.x);
                    if (j == hi.y)
                        pull(s.v[vIndex(d, i, j + 1, k)], t.y);
                    if (k == hi.z)
                        pull(s.w[wIndex(d, i, j, k + 1)], t.z);
                }
        });
    }
}

void advect(const Params& p, State& s, double dt, const std::array<bool, 4>& carried)
{
    const ivec3 d = s.dims;
    const Velocity vel = velocityOf(s);
    const float invVoxel = float(1.0 / p.voxel), fdt = float(dt);
    const bool mac = p.advection == Advection::MacCormack;

    // MacCormack: a semi-Lagrangian step, then the same field carried forward again; half the round trip's error
    // corrects the first step, clamped to the values it was interpolated from so it never overshoots.
    auto carry = [&](std::vector<float>& field, const ivec3& n, const vec3& offset, bool zeroOutside, bool clampZero, bool scalarCells, bool mac) {
        const View src{field.data(), n, offset, zeroOutside};
        std::vector<float> hat(field.size()), lo(mac ? field.size() : 0), hi(mac ? field.size() : 0);
        forSlices(n.z, [&](int k) {
            for (int j = 0; j < n.y; ++j)
                for (int i = 0; i < n.x; ++i)
                {
                    const size_t idx = src.at(i, j, k);
                    if (scalarCells && s.solid[idx])
                    {
                        hat[idx] = 0.0f;
                        if (mac)
                            lo[idx] = hi[idx] = 0.0f;
                        continue;
                    }
                    const vec3 from = trace(vel, vec3(i, j, k) + offset, fdt, invVoxel);
                    hat[idx] = mac ? src.sample(from, &lo[idx], &hi[idx]) : src.sample(from);
                }
        });
        if (mac)
        {
            const View fwd{hat.data(), n, offset, zeroOutside};
            std::vector<float> out(field.size());
            forSlices(n.z, [&](int k) {
                for (int j = 0; j < n.y; ++j)
                    for (int i = 0; i < n.x; ++i)
                    {
                        const size_t idx = src.at(i, j, k);
                        const vec3 ahead = trace(vel, vec3(i, j, k) + offset, -fdt, invVoxel);
                        const vec3 from = trace(vel, vec3(i, j, k) + offset, fdt, invVoxel);
                        // Past an open face there is nothing to correct against, and correcting anyway feeds energy in.
                        out[idx] = insideBy(from, d, 1.0f) && insideBy(ahead, d, 1.0f)
                                       ? std::clamp(hat[idx] + 0.5f * (field[idx] - fwd.sample(ahead)), lo[idx], hi[idx])
                                       : hat[idx];
                    }
            });
            hat.swap(out);
        }
        if (clampZero)
            for (float& x : hat)
                x = std::max(x, 0.0f);
        field.swap(hat);
    };
    auto component = [&](std::vector<float>& field, const ivec3& n, const vec3& offset) {
        std::vector<float> copy = field;
        // Correcting velocity too would keep feeding energy into the flow: it never settles.
        carry(copy, n, offset, false, false, false, false);
        return copy;
    };
    // Gas leaves through open faces but is never made by moving: MacCormack's corrections don't sum to zero.
    auto sum = [](const std::vector<float>& field) {
        return tbb::parallel_deterministic_reduce(
            tbb::blocked_range<size_t>(0, field.size(), 4096), 0.0,
            [&](const tbb::blocked_range<size_t>& r, double t) {
                for (size_t c = r.begin(); c != r.end(); ++c)
                    t += field[c];
                return t;
            },
            std::plus<double>());
    };
    auto scalar = [&](std::vector<float>& field) {
        const double before = sum(field);
        carry(field, d, vec3(0.5f), true, true, true, mac);
        const double after = sum(field);
        if (after > before && after > 0.0)
            for (float& x : field)
                x *= float(before / after);
    };
    std::vector<float> nu = component(s.u, d + ivec3(1, 0, 0), vec3(0.0f, 0.5f, 0.5f));
    std::vector<float> nv = component(s.v, d + ivec3(0, 1, 0), vec3(0.5f, 0.0f, 0.5f));
    std::vector<float> nw = component(s.w, d + ivec3(0, 0, 1), vec3(0.5f, 0.5f, 0.0f));
    scalar(s.density);
    scalar(s.temperature);
    scalar(s.fuel);
    scalar(s.flame);
    for (size_t c = 0; c < s.custom.size() && c < carried.size(); ++c)
        if (carried[c] && s.custom[c].size() == s.density.size())
            scalar(s.custom[c]);
    s.u.swap(nu);
    s.v.swap(nv);
    s.w.swap(nw);
}

void burn(const Params& p, State& s, double dt, std::vector<float>& expansion)
{
    expansion.assign(s.density.size(), 0.0f);
    const float keep = float(std::exp(-p.burnRate * dt)), invDt = float(1.0 / std::max(dt, 1e-9));
    forSlices(s.dims.z, [&](int k) {
        for (int j = 0; j < s.dims.y; ++j)
            for (int i = 0; i < s.dims.x; ++i)
            {
                const size_t c = s.cell(i, j, k);
                if (s.fuel[c] <= 0.0f || s.temperature[c] < float(p.ignition) || s.solid[c])
                    continue;
                const float b = s.fuel[c] * (1.0f - keep);
                s.fuel[c] -= b;
                s.temperature[c] += b * float(p.burnHeat);
                s.density[c] += b * float(p.burnSmoke);
                s.flame[c] = std::min(1.0f, s.flame[c] + b * float(p.flameGain));
                expansion[c] = b * invDt * float(p.expansion);
                // Expanding gas thins: without this, advection would copy the smoke and fuel into the room it makes.
                const float thin = std::exp(-b * float(p.expansion));
                s.density[c] *= thin;
                s.fuel[c] *= thin;
            }
    });
}

void forces(const Params& p, const Inputs& in, State& s, double dt)
{
    const ivec3 d = s.dims;
    const size_t n = s.density.size();
    std::vector<vec3> accel(n, vec3(0.0f));
    const vec3 up = vec3(glm::normalize(p.up));
    const float time = float(s.seconds);

    // Vorticity confinement needs the curl of the cell velocity and the gradient of its length.
    std::vector<vec3> curl;
    std::vector<float> curlLen;
    if (p.vorticity > 0.0)
    {
        const std::vector<vec3> cv = s.cellVelocity();
        curl.assign(n, vec3(0.0f));
        curlLen.assign(n, 0.0f);
        const float inv2h = float(0.5 / p.voxel);
        auto at = [&](int i, int j, int k) { return cv[s.cell(std::clamp(i, 0, d.x - 1), std::clamp(j, 0, d.y - 1), std::clamp(k, 0, d.z - 1))]; };
        forSlices(d.z, [&](int k) {
            for (int j = 0; j < d.y; ++j)
                for (int i = 0; i < d.x; ++i)
                {
                    const vec3 dx = (at(i + 1, j, k) - at(i - 1, j, k)) * inv2h;
                    const vec3 dy = (at(i, j + 1, k) - at(i, j - 1, k)) * inv2h;
                    const vec3 dz = (at(i, j, k + 1) - at(i, j, k - 1)) * inv2h;
                    const vec3 w(dy.z - dz.y, dz.x - dx.z, dx.y - dy.x);
                    curl[s.cell(i, j, k)] = w;
                    curlLen[s.cell(i, j, k)] = glm::length(w);
                }
        });
    }
    auto lenAt = [&](int i, int j, int k) { return curlLen[s.cell(std::clamp(i, 0, d.x - 1), std::clamp(j, 0, d.y - 1), std::clamp(k, 0, d.z - 1))]; };

    forSlices(d.z, [&](int k) {
        for (int j = 0; j < d.y; ++j)
            for (int i = 0; i < d.x; ++i)
            {
                const size_t c = s.cell(i, j, k);
                if (s.solid[c])
                    continue;
                const float presence = std::min(1.0f, s.density[c] + s.temperature[c] + s.fuel[c]);
                vec3 a = up * float(p.buoyancy * s.temperature[c] - p.smokeWeight * s.density[c]);
                if (p.vorticity > 0.0)
                {
                    const vec3 grad(lenAt(i + 1, j, k) - lenAt(i - 1, j, k), lenAt(i, j + 1, k) - lenAt(i, j - 1, k), lenAt(i, j, k + 1) - lenAt(i, j, k - 1));
                    const float gl = glm::length(grad);
                    if (gl > 1e-6f)
                    {
                        // Faded out over the outer cells: its one-sided gradient at an open face feeds energy in without end.
                        const int edge = std::min({i, j, k, d.x - 1 - i, d.y - 1 - j, d.z - 1 - k});
                        const float fade = std::clamp(float(edge - 1) / 4.0f, 0.0f, 1.0f);
                        a += fade * presence * float(p.vorticity * p.voxel * kVorticityGain) * glm::cross(grad / gl, curl[c]);
                    }
                }
                const dvec3 pos = cellCentre(p, i, j, k);
                if (p.turbulence > 0.0 && presence > 0.0f)
                    a += float(p.turbulence) * presence * curlNoise(p.seed, vec3(pos), float(p.turbulenceScale), time * float(p.turbulenceSpeed));
                for (const Force& f : in.forces)
                {
                    const double wgt = forceWeight(f, pos) * f.strength;
                    if (wgt == 0.0)
                        continue;
                    switch (f.kind)
                    {
                    case ForceKind::Directional: a += vec3(f.axis * wgt); break;
                    case ForceKind::Radial:
                    {
                        const dvec3 r = pos - f.centre;
                        const double len = glm::length(r);
                        if (len > 1e-6)
                            a += vec3(r / len * wgt);
                        break;
                    }
                    case ForceKind::Vortex:
                    {
                        const dvec3 r = pos - f.centre;
                        const dvec3 perp = r - f.axis * glm::dot(r, f.axis);
                        const double len = glm::length(perp);
                        if (len > 1e-6)
                            a += vec3(glm::cross(f.axis, perp / len) * wgt);
                        break;
                    }
                    case ForceKind::Turbulence:
                        a += float(wgt) * presence * curlNoise(f.seed, vec3(pos), float(f.scale), time);
                        break;
                    }
                }
                accel[c] = a;
            }
    });

    const float fdt = float(dt);
    const float windBlend = float(1.0 - std::exp(-p.windInfluence * dt));
    const vec3 wind = vec3(p.wind);
    auto cellA = [&](int i, int j, int k) { return accel[s.cell(std::clamp(i, 0, d.x - 1), std::clamp(j, 0, d.y - 1), std::clamp(k, 0, d.z - 1))]; };
    forSlices(d.z, [&](int k) {
        for (int j = 0; j < d.y; ++j)
            for (int i = 0; i <= d.x; ++i)
            {
                float& f = s.u[uIndex(d, i, j, k)];
                f += fdt * 0.5f * (cellA(i - 1, j, k).x + cellA(i, j, k).x);
                f += (wind.x - f) * windBlend;
            }
        for (int j = 0; j <= d.y; ++j)
            for (int i = 0; i < d.x; ++i)
            {
                float& f = s.v[vIndex(d, i, j, k)];
                f += fdt * 0.5f * (cellA(i, j - 1, k).y + cellA(i, j, k).y);
                f += (wind.y - f) * windBlend;
            }
    });
    forSlices(d.z + 1, [&](int k) {
        for (int j = 0; j < d.y; ++j)
            for (int i = 0; i < d.x; ++i)
            {
                float& f = s.w[wIndex(d, i, j, k)];
                f += fdt * 0.5f * (cellA(i, j, k - 1).z + cellA(i, j, k).z);
                f += (wind.z - f) * windBlend;
            }
    });
}

void accelerate(State& s, const std::vector<glm::vec3>& accel, double dt)
{
    const ivec3 d = s.dims;
    const float half = float(dt) * 0.5f;
    for (int axis = 0; axis < 3; ++axis)
    {
        std::vector<float>& f = axis == 0 ? s.u : axis == 1 ? s.v : s.w;
        ivec3 n = d;
        n[axis] += 1;
        forSlices(n.z, [&](int k) {
            for (int j = 0; j < n.y; ++j)
                for (int i = 0; i < n.x; ++i)
                {
                    ivec3 c(i, j, k), below = c;
                    below[axis] -= 1;
                    c = glm::clamp(c, ivec3(0), d - 1);
                    below = glm::clamp(below, ivec3(0), d - 1);
                    f[size_t(i) + size_t(n.x) * (size_t(j) + size_t(n.y) * k)] += half * (accel[s.cell(c.x, c.y, c.z)][axis] + accel[s.cell(below.x, below.y, below.z)][axis]);
                }
        });
    }
}

/** Faces against walls and solids take the wall's velocity: zero, or the collider's. */
void wallFaces(const Params& p, const Inputs& in, State& s)
{
    const ivec3 d = s.dims;
    auto solidAt = [&](int i, int j, int k) { return s.solid[s.cell(i, j, k)] != 0; };
    vec3 colliderVel(0.0f);
    if (!in.colliders.empty())
        colliderVel = vec3(in.colliders.front().velocity);
    forSlices(d.z, [&](int k) {
        for (int j = 0; j < d.y; ++j)
            for (int i = 0; i <= d.x; ++i)
            {
                const bool edge = i == 0 || i == d.x;
                const bool wall = edge ? p.closedSides : (solidAt(i - 1, j, k) || solidAt(i, j, k));
                if (wall)
                    s.u[uIndex(d, i, j, k)] = edge ? 0.0f : colliderVel.x;
            }
        for (int j = 0; j <= d.y; ++j)
            for (int i = 0; i < d.x; ++i)
            {
                const bool edge = j == 0 || j == d.y;
                const bool wall = edge ? (j == 0 && p.closedFloor) : (solidAt(i, j - 1, k) || solidAt(i, j, k));
                if (wall)
                    s.v[vIndex(d, i, j, k)] = edge ? 0.0f : colliderVel.y;
            }
    });
    forSlices(d.z + 1, [&](int k) {
        for (int j = 0; j < d.y; ++j)
            for (int i = 0; i < d.x; ++i)
            {
                const bool edge = k == 0 || k == d.z;
                const bool wall = edge ? p.closedSides : (solidAt(i, j, k - 1) || solidAt(i, j, k));
                if (wall)
                    s.w[wIndex(d, i, j, k)] = edge ? 0.0f : colliderVel.z;
            }
    });
}

double maxDivergence(const Params& p, const State& s, const std::vector<float>* expansion)
{
    const ivec3 d = s.dims;
    double worst = 0.0;
    for (int k = 0; k < d.z; ++k)
        for (int j = 0; j < d.y; ++j)
            for (int i = 0; i < d.x; ++i)
            {
                const size_t c = s.cell(i, j, k);
                if (s.solid[c])
                    continue;
                double div = (s.u[uIndex(d, i + 1, j, k)] - s.u[uIndex(d, i, j, k)] + s.v[vIndex(d, i, j + 1, k)] - s.v[vIndex(d, i, j, k)] +
                              s.w[wIndex(d, i, j, k + 1)] - s.w[wIndex(d, i, j, k)]) /
                             p.voxel;
                if (expansion)
                    div -= (*expansion)[c];
                worst = std::max(worst, std::abs(div));
            }
    return worst;
}

double project(const Params& p, const Inputs& in, State& s, const std::vector<float>& expansion)
{
    const ivec3 d = s.dims;
    wallFaces(p, in, s);
    std::vector<Level> levels = makeLevels(s, p.voxel);
    Level& top = levels.front();
    const float invH = float(1.0 / p.voxel);
    forSlices(d.z, [&](int k) {
        for (int j = 0; j < d.y; ++j)
            for (int i = 0; i < d.x; ++i)
            {
                const size_t c = s.cell(i, j, k);
                if (s.solid[c])
                    continue;
                const float div = (s.u[uIndex(d, i + 1, j, k)] - s.u[uIndex(d, i, j, k)] + s.v[vIndex(d, i, j + 1, k)] - s.v[vIndex(d, i, j, k)] +
                                   s.w[wIndex(d, i, j, k + 1)] - s.w[wIndex(d, i, j, k)]) *
                                  invH;
                top.f[c] = div - (expansion.empty() ? 0.0f : expansion[c]);
            }
    });
    if (s.pressure.size() == top.phi.size())
        top.phi = s.pressure;
    const Walls walls{p.closedFloor, p.closedSides};
    for (int cycle = 0; cycle < std::max(1, p.pressureCycles); ++cycle)
        vcycle(levels, 0, walls);
    const double res = residual(top, walls);
    s.pressure = top.phi;

    // u -= grad phi across every face between fluid and fluid or an open boundary.
    auto phiAt = [&](int i, int j, int k, bool& wall) -> float {
        if (i < 0 || j < 0 || k < 0 || i >= d.x || j >= d.y || k >= d.z)
        {
            wall = (j < 0 && p.closedFloor) || ((i < 0 || i >= d.x || k < 0 || k >= d.z) && p.closedSides);
            return 0.0f;
        }
        wall = s.solid[s.cell(i, j, k)] != 0;
        return top.phi[s.cell(i, j, k)];
    };
    forSlices(d.z, [&](int k) {
        bool wa, wb;
        for (int j = 0; j < d.y; ++j)
            for (int i = 0; i <= d.x; ++i)
            {
                const float a = phiAt(i - 1, j, k, wa), b = phiAt(i, j, k, wb);
                if (!wa && !wb)
                    s.u[uIndex(d, i, j, k)] -= (b - a) * invH;
            }
        for (int j = 0; j <= d.y; ++j)
            for (int i = 0; i < d.x; ++i)
            {
                const float a = phiAt(i, j - 1, k, wa), b = phiAt(i, j, k, wb);
                if (!wa && !wb)
                    s.v[vIndex(d, i, j, k)] -= (b - a) * invH;
            }
    });
    forSlices(d.z + 1, [&](int k) {
        bool wa, wb;
        for (int j = 0; j < d.y; ++j)
            for (int i = 0; i < d.x; ++i)
            {
                const float a = phiAt(i, j, k - 1, wa), b = phiAt(i, j, k, wb);
                if (!wa && !wb)
                    s.w[wIndex(d, i, j, k)] -= (b - a) * invH;
            }
    });
    return res;
}

void dissipate(const Params& p, State& s, double dt)
{
    const float ks = float(std::exp(-p.smokeDissipation * dt)), kt = float(std::exp(-p.cooling * dt)), kf = float(std::exp(-p.flameDecay * dt)),
                kfu = float(std::exp(-p.fuelDissipation * dt)), kv = float(std::exp(-p.velocityDamping * dt));
    tbb::parallel_for(size_t(0), s.density.size(), [&](size_t c) {
        s.density[c] *= ks;
        s.temperature[c] *= kt;
        s.flame[c] *= kf;
        s.fuel[c] *= kfu;
    });
    const ivec3 d = s.dims;
    for (int axis = 0; axis < 3; ++axis)
    {
        std::vector<float>& f = axis == 0 ? s.u : axis == 1 ? s.v : s.w;
        ivec3 n = d;
        n[axis] += 1;
        forSlices(n.z, [&](int k) {
            for (int j = 0; j < n.y; ++j)
                for (int i = 0; i < n.x; ++i)
                    f[size_t(i) + size_t(n.x) * (size_t(j) + size_t(n.y) * k)] *= kv * sponge(p, glm::min(ivec3(i, j, k), d - 1));
        });
    }
}
} // namespace stages

void step(const Params& p, const Inputs& in, State& s, double dt)
{
    if (s.dims != p.dims)
        s.reset(p.dims);
    std::vector<float> expansion;
    const auto graph = [&](Stage stage) {
        if (in.graph)
            in.graph(stage, s);
    };
    stages::markSolids(p, in, s);
    graph(Stage::Solids);
    stages::emit(p, in, s, dt);
    graph(Stage::Emit);
    stages::advect(p, s, dt, in.carried);
    graph(Stage::Advect);
    stages::burn(p, s, dt, expansion);
    graph(Stage::Burn);
    stages::forces(p, in, s, dt);
    graph(Stage::Forces);
    stages::project(p, in, s, expansion);
    stages::dissipate(p, s, dt);
    graph(Stage::Dissipate);
    s.seconds += dt;
    ++s.steps;
}
} // namespace plume
