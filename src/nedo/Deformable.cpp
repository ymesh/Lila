#include "nedo/Deformable.h"

#include "core/Profile.h"
#include "geo/Bvh.h"

#include <Eigen/Dense>
#include <glm/gtc/matrix_access.hpp>
#include <tbb/blocked_range.h>
#include <tbb/parallel_for.h>

#include <algorithm>
#include <cmath>
#include <map>
#include <numeric>
#include <unordered_map>

namespace lila::nedo
{
namespace
{
using glm::mat3;
using glm::vec3;

constexpr float kBodyStiffness = 2e3f;
constexpr float kSelfStiffness = 1e3f;
constexpr float kFrictionVelocity = 0.01f;
constexpr float kBoundFraction = 0.4f;
constexpr float kAirDrag = 0.2f;
constexpr int kRedetectEvery = 3;
constexpr float kPlasticMinStretch = 0.2f; // elements squashed past this along any axis stop flowing
constexpr float kPlasticVolume = 4.f;      // plastic flow keeps each rest volume within this factor of its first

mat3 outer(const vec3& a, const vec3& b) { return glm::outerProduct(a, b); }

float wrapAngle(float a)
{
    constexpr float kPi = 3.14159265358979f;
    while (a > kPi)
        a -= 2.f * kPi;
    while (a < -kPi)
        a += 2.f * kPi;
    return a;
}

/** The angle across edge ab between abc and abd, and its gradient per vertex (as Tailor's ClothSolver). */
bool dihedral(const vec3& a, const vec3& b, const vec3& c, const vec3& d, float& theta, vec3* grad)
{
    const vec3 e = b - a;
    const float el2 = glm::dot(e, e);
    if (el2 < 1e-16f)
        return false;
    const float el = std::sqrt(el2);
    const vec3 n1 = glm::cross(e, c - a), n2 = glm::cross(d - a, e);
    const float l1 = glm::length(n1), l2 = glm::length(n2);
    if (l1 < 1e-12f || l2 < 1e-12f)
        return false;
    const vec3 u1 = n1 / l1, u2 = n2 / l2;
    theta = std::atan2(glm::dot(glm::cross(u1, u2), e) / el, glm::dot(u1, u2));
    if (!grad)
        return true;
    const vec3 gc = -u1 * (el / l1), gd = -u2 * (el / l2);
    const float tc = glm::dot(c - a, e) / el2, td = glm::dot(d - a, e) / el2;
    grad[0] = -(1.f - tc) * gc - (1.f - td) * gd;
    grad[1] = -tc * gc - td * gd;
    grad[2] = gc;
    grad[3] = gd;
    return true;
}

vec3 closestOnTriangle(const vec3& p, const vec3& a, const vec3& b, const vec3& c, vec3& bary)
{
    const vec3 ab = b - a, ac = c - a, ap = p - a;
    const float d1 = glm::dot(ab, ap), d2 = glm::dot(ac, ap);
    if (d1 <= 0.f && d2 <= 0.f)
        return bary = {1, 0, 0}, a;
    const vec3 bp = p - b;
    const float d3 = glm::dot(ab, bp), d4 = glm::dot(ac, bp);
    if (d3 >= 0.f && d4 <= d3)
        return bary = {0, 1, 0}, b;
    const float vc = d1 * d4 - d3 * d2;
    if (vc <= 0.f && d1 >= 0.f && d3 <= 0.f)
    {
        const float t = d1 / (d1 - d3);
        bary = {1.f - t, t, 0.f};
        return a + t * ab;
    }
    const vec3 cp = p - c;
    const float d5 = glm::dot(ab, cp), d6 = glm::dot(ac, cp);
    if (d6 >= 0.f && d5 <= d6)
        return bary = {0, 0, 1}, c;
    const float vb = d5 * d2 - d1 * d6;
    if (vb <= 0.f && d2 >= 0.f && d6 <= 0.f)
    {
        const float t = d2 / (d2 - d6);
        bary = {1.f - t, 0.f, t};
        return a + t * ac;
    }
    const float va = d3 * d6 - d5 * d4;
    if (va <= 0.f && d4 - d3 >= 0.f && d5 - d6 >= 0.f)
    {
        const float t = (d4 - d3) / ((d4 - d3) + (d5 - d6));
        bary = {0.f, 1.f - t, t};
        return b + t * (c - b);
    }
    const float sum = va + vb + vc;
    const float v = vb / sum, w = vc / sum;
    bary = {1.f - v - w, v, w};
    return a + ab * v + ac * w;
}

uint64_t edgeKey(int a, int b) { return (uint64_t(uint32_t(std::min(a, b))) << 32) | uint32_t(std::max(a, b)); }

uint64_t cellKey(int x, int y, int z)
{
    constexpr int64_t kBias = 1 << 20;
    constexpr uint64_t kMask = (1u << 21) - 1u;
    return ((uint64_t(int64_t(x) + kBias) & kMask) << 42) | ((uint64_t(int64_t(y) + kBias) & kMask) << 21) |
           (uint64_t(int64_t(z) + kBias) & kMask);
}

/** Sorted face key of a tet's face opposite corner k. */
std::array<int, 3> tetFace(const std::array<int, 4>& t, int k)
{
    std::array<int, 3> f{};
    for (int j = 0, o = 0; j < 4; ++j)
        if (j != k)
            f[size_t(o++)] = t[size_t(j)];
    std::sort(f.begin(), f.end());
    return f;
}

struct FaceHash
{
    size_t operator()(const std::array<int, 3>& f) const
    {
        return std::hash<uint64_t>()((uint64_t(uint32_t(f[0])) * 2654435761u) ^ (uint64_t(uint32_t(f[1])) << 21) ^ uint64_t(uint32_t(f[2])) << 42);
    }
};

int findRoot(std::vector<int>& parent, int i)
{
    while (parent[size_t(i)] != i)
    {
        parent[size_t(i)] = parent[size_t(parent[size_t(i)])];
        i = parent[size_t(i)];
    }
    return i;
}
} // namespace

// ------------------------------------------------------------------------------------------------ distance grid

DistanceGrid DistanceGrid::fromTriangles(const std::vector<vec3>& points, const std::vector<std::array<int, 3>>& tris,
                                         float cell, float padding)
{
    DistanceGrid g;
    if (points.empty() || tris.empty() || !(cell > 0.f))
        return g;
    vec3 lo(1e30f), hi(-1e30f);
    for (const vec3& p : points)
    {
        lo = glm::min(lo, p);
        hi = glm::max(hi, p);
    }
    lo -= vec3(padding);
    hi += vec3(padding);
    g.origin = lo;
    g.cell = cell;
    g.dims = glm::ivec3(glm::ceil((hi - lo) / cell)) + 1;
    g.values.assign(size_t(g.dims.x) * size_t(g.dims.y) * size_t(g.dims.z), 0.f);
    std::vector<glm::vec3> corners;
    corners.reserve(tris.size() * 3);
    for (const auto& t : tris)
        for (int k : t)
            corners.push_back(points[size_t(k)]);
    geo::MeshBvh bvh;
    bvh.buildSoup(corners);
    const int nx = g.dims.x, ny = g.dims.y;
    tbb::parallel_for(tbb::blocked_range<int>(0, g.dims.z), [&](const tbb::blocked_range<int>& r) {
        for (int k = r.begin(); k != r.end(); ++k)
            for (int j = 0; j < ny; ++j)
                for (int i = 0; i < nx; ++i)
                {
                    const glm::dvec3 p = glm::dvec3(lo + vec3(float(i), float(j), float(k)) * cell);
                    geo::BvhClosest c;
                    if (!bvh.closestPoint(p, c))
                        continue;
                    // Inside when an odd number of surfaces lie along +x (three directions vote, for robustness).
                    int insideVotes = 0;
                    for (const glm::dvec3 dir : {glm::dvec3(1, 0.0013, 0.0007), glm::dvec3(-0.0011, 1, 0.0009), glm::dvec3(0.0008, -0.0012, 1)})
                    {
                        int crossings = 0;
                        glm::dvec3 from = p;
                        for (int guard = 0; guard < 64; ++guard)
                        {
                            geo::BvhHit hit;
                            if (!bvh.raycast(from, dir, hit))
                                break;
                            ++crossings;
                            from = hit.point + dir * 1e-6;
                        }
                        insideVotes += crossings & 1;
                    }
                    g.values[(size_t(k) * size_t(ny) + size_t(j)) * size_t(nx) + size_t(i)] =
                        float(insideVotes >= 2 ? -c.distance : c.distance);
                }
    });
    return g;
}

static bool finite(const vec3& v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); }

float DistanceGrid::sample(const vec3& p, vec3* gradient) const
{
    if (gradient)
        *gradient = vec3(0, 1, 0);
    if (!valid() || !finite(p))
        return 1e30f;
    const vec3 u = (p - origin) / cell;
    const vec3 uc = glm::clamp(u, vec3(0.f), vec3(dims - 1));
    const float outside = glm::length((u - uc) * cell);
    const glm::ivec3 i0 = glm::min(glm::ivec3(uc), dims - 2);
    const vec3 f = uc - vec3(i0);
    auto at = [&](int x, int y, int z) {
        return values[(size_t(i0.z + z) * size_t(dims.y) + size_t(i0.y + y)) * size_t(dims.x) + size_t(i0.x + x)];
    };
    const float c000 = at(0, 0, 0), c100 = at(1, 0, 0), c010 = at(0, 1, 0), c110 = at(1, 1, 0);
    const float c001 = at(0, 0, 1), c101 = at(1, 0, 1), c011 = at(0, 1, 1), c111 = at(1, 1, 1);
    const float c00 = c000 + (c100 - c000) * f.x, c10 = c010 + (c110 - c010) * f.x;
    const float c01 = c001 + (c101 - c001) * f.x, c11 = c011 + (c111 - c011) * f.x;
    const float c0 = c00 + (c10 - c00) * f.y, c1 = c01 + (c11 - c01) * f.y;
    if (gradient)
    {
        const float gx = (c100 - c000) * (1 - f.y) * (1 - f.z) + (c110 - c010) * f.y * (1 - f.z) + (c101 - c001) * (1 - f.y) * f.z +
                         (c111 - c011) * f.y * f.z;
        const float gy = (c10 - c00) * (1 - f.z) + (c11 - c01) * f.z;
        *gradient = vec3(gx, gy, c1 - c0) / cell;
    }
    return c0 + (c1 - c0) * f.z + outside;
}

// ------------------------------------------------------------------------------------------------ setup

bool Deformable::reset(const std::vector<vec3>& rest, const std::vector<std::array<int, 3>>& shells,
                       const std::vector<std::array<int, 4>>& tets, const Material& material, const Settings& settings,
                       std::string* error)
{
    mNet = settings.network ? settings.network : shipped();
    if (!mNet)
    {
        if (error)
            *error = "no NeDO weights (resources/models/nedo.lilanet)";
        return false;
    }
    if (rest.empty() || (shells.empty() && tets.empty()))
    {
        if (error)
            *error = "nothing to simulate";
        return false;
    }
    mMat = material;
    mSet = settings;
    mSet.substeps = std::max(1, settings.substeps);
    mSet.iterations = std::max(1, settings.iterations);
    mH = std::max(settings.dt, 1e-6f) / float(mSet.substeps);
    mRest = rest;
    mX = rest;
    mV.assign(rest.size(), vec3(0.f));
    mVLast = mV;
    mOrigin.resize(rest.size());
    std::iota(mOrigin.begin(), mOrigin.end(), 0);
    mTets.clear();
    for (const auto& t : tets)
        if (std::min({t[0], t[1], t[2], t[3]}) >= 0 && std::max({t[0], t[1], t[2], t[3]}) < int(rest.size()))
            mTets.push_back(t);
    mShells.clear();
    for (const auto& t : shells)
        if (std::min({t[0], t[1], t[2]}) >= 0 && std::max({t[0], t[1], t[2]}) < int(rest.size()))
            mShells.push_back(t);
    const float E = material.youngs, nu = std::clamp(material.poisson, 0.f, 0.49f);
    mMu = E / (2.f * (1.f + nu));
    mLambda = E * nu / ((1.f + nu) * (1.f - 2.f * nu)) + mMu; // stable Neo-Hookean's shifted Lame parameter
    mTetData.assign(mTets.size(), {});
    for (size_t t = 0; t < mTets.size(); ++t)
    {
        const auto& v = mTets[t];
        const mat3 Dm(rest[size_t(v[1])] - rest[size_t(v[0])], rest[size_t(v[2])] - rest[size_t(v[0])],
                      rest[size_t(v[3])] - rest[size_t(v[0])]);
        const float det = glm::determinant(Dm);
        if (std::abs(det) > 1e-15f)
        {
            mTetData[t].dmInv = glm::inverse(Dm);
            mTetData[t].volume = std::abs(det) / 6.f;
            mTetData[t].restVolume = mTetData[t].volume;
        }
    }
    mShellData.assign(mShells.size(), {});
    for (size_t t = 0; t < mShells.size(); ++t)
    {
        const auto& v = mShells[t];
        const vec3 r0 = rest[size_t(v[0])], e1 = rest[size_t(v[1])] - r0, e2 = rest[size_t(v[2])] - r0;
        const float l1 = glm::length(e1);
        const vec3 nrm = glm::cross(e1, e2);
        if (l1 < 1e-12f || glm::length(nrm) < 1e-20f)
            continue;
        const vec3 ax = e1 / l1, ay = glm::normalize(glm::cross(nrm, ax));
        const glm::vec2 d1(l1, 0.f), d2(glm::dot(e2, ax), glm::dot(e2, ay));
        const float det = d1.x * d2.y - d2.x * d1.y;
        Shell& s = mShellData[t];
        s.b00 = d2.y / det;
        s.b01 = -d2.x / det;
        s.b10 = -d1.y / det;
        s.b11 = d1.x / det;
        s.area = 0.5f * std::abs(det);
    }
    mHinges.clear();
    build();
    return true;
}

void Deformable::setPositions(const std::vector<vec3>& x, bool zeroVelocity)
{
    if (x.size() != mX.size())
        return;
    mX = x;
    if (zeroVelocity)
    {
        std::fill(mV.begin(), mV.end(), vec3(0.f));
        mVLast = mV;
    }
}

std::vector<std::array<int, 3>> Deformable::boundaryFaces() const
{
    std::unordered_map<std::array<int, 3>, std::pair<int, std::array<int, 3>>, FaceHash> faces;
    for (const auto& t : mTets)
        for (int k = 0; k < 4; ++k)
        {
            // Wound outward: the face opposite corner k, ordered so its normal points away from it.
            static const int kFaces[4][3] = {{1, 2, 3}, {0, 3, 2}, {0, 1, 3}, {0, 2, 1}};
            std::array<int, 3> f{t[size_t(kFaces[k][0])], t[size_t(kFaces[k][1])], t[size_t(kFaces[k][2])]};
            const vec3 n = glm::cross(mRest[size_t(f[1])] - mRest[size_t(f[0])], mRest[size_t(f[2])] - mRest[size_t(f[0])]);
            if (glm::dot(n, mRest[size_t(t[size_t(k)])] - mRest[size_t(f[0])]) > 0.f)
                std::swap(f[1], f[2]);
            auto [it, fresh] = faces.try_emplace(tetFace(t, k), 1, f);
            if (!fresh)
                ++it->second.first;
        }
    std::vector<std::array<int, 3>> out;
    for (const auto& [key, v] : faces)
        if (v.first == 1)
            out.push_back(v.second);
    std::sort(out.begin(), out.end());
    return out;
}

std::vector<std::array<int, 3>> Deformable::surface() const
{
    std::vector<std::array<int, 3>> out = mShells;
    const auto b = boundaryFaces();
    out.insert(out.end(), b.begin(), b.end());
    return out;
}

void Deformable::build()
{
    const int n = int(mX.size());
    mMass.assign(size_t(n), 0.f);
    mVTets.assign(size_t(n), {});
    mVShells.assign(size_t(n), {});
    for (size_t t = 0; t < mTets.size(); ++t)
        for (int k = 0; k < 4; ++k)
        {
            mVTets[size_t(mTets[t][size_t(k)])].push_back({int(t), k});
            mMass[size_t(mTets[t][size_t(k)])] += mMat.density * mTetData[t].volume / 4.f;
        }
    for (size_t t = 0; t < mShells.size(); ++t)
        for (int k = 0; k < 3; ++k)
        {
            mVShells[size_t(mShells[t][size_t(k)])].push_back({int(t), k});
            mMass[size_t(mShells[t][size_t(k)])] += mMat.areal * mShellData[t].area / 3.f;
        }

    // Hinges across shell edges two triangles share; a surviving hinge keeps its (possibly plastic) rest angle.
    std::map<std::pair<int, int>, Hinge> old;
    for (const Hinge& h : mHinges)
        old[{std::min(h.v[2], h.v[3]), std::max(h.v[2], h.v[3])}] = h;
    std::unordered_map<uint64_t, std::vector<std::pair<int, int>>> edgeTris;
    for (size_t t = 0; t < mShells.size(); ++t)
        for (int k = 0; k < 3; ++k)
            edgeTris[edgeKey(mShells[t][size_t(k)], mShells[t][size_t((k + 1) % 3)])].push_back({int(t), k});
    mHinges.clear();
    std::vector<uint64_t> keys;
    for (const auto& [key, list] : edgeTris)
        keys.push_back(key);
    std::sort(keys.begin(), keys.end());
    std::vector<std::array<int, 2>> graphEdges;
    for (uint64_t key : keys)
    {
        const auto& list = edgeTris[key];
        const int a = int(key >> 32), b = int(key & 0xffffffffu);
        graphEdges.push_back({a, b});
        if (list.size() != 2)
            continue;
        const auto& t1 = mShells[size_t(list[0].first)];
        const auto& t2 = mShells[size_t(list[1].first)];
        Hinge h;
        h.v[0] = t1[size_t(list[0].second)];
        h.v[1] = t1[size_t((list[0].second + 1) % 3)];
        h.v[2] = t1[size_t((list[0].second + 2) % 3)];
        int opposite = -1;
        for (int c : t2)
            if (c != a && c != b)
                opposite = c;
        h.v[3] = opposite;
        if (opposite < 0)
            continue;
        const float areas = mShellData[size_t(list[0].first)].area + mShellData[size_t(list[1].first)].area;
        const float len = glm::length(mRest[size_t(a)] - mRest[size_t(b)]);
        if (areas <= 1e-14f)
            continue;
        h.k = 6.f * mMat.bend * len * len / areas;
        if (const auto it = old.find({std::min(h.v[2], h.v[3]), std::max(h.v[2], h.v[3])}); it != old.end())
        {
            h.rest = it->second.rest;
            h.plastic = it->second.plastic;
        }
        else
            dihedral(mRest[size_t(h.v[0])], mRest[size_t(h.v[1])], mRest[size_t(h.v[2])], mRest[size_t(h.v[3])], h.rest, nullptr);
        mHinges.push_back(h);
    }
    mVHinges.assign(size_t(n), {});
    for (size_t k = 0; k < mHinges.size(); ++k)
        for (int r = 0; r < 4; ++r)
            mVHinges[size_t(mHinges[k].v[r])].push_back({int(k), r});
    for (const auto& t : mTets)
        for (int a = 0; a < 4; ++a)
            for (int b = a + 1; b < 4; ++b)
                graphEdges.push_back({t[size_t(a)], t[size_t(b)]});
    mGraph = Graph::fromEdges(n, graphEdges);
    const glm::vec3 keepScale = mHistory.logScale;
    const bool had = mHistory.matches(int(mHistory.lastGradient.size())) && !mHistory.lastGradient.empty();
    mHistory.reset(n, mNet->initialScale());
    if (had)
        mHistory.logScale = keepScale;

    mSurface = surface();
    double edgeSum = 0.0;
    int edges = 0;
    for (const auto& f : mSurface)
        for (int k = 0; k < 3; ++k)
        {
            edgeSum += glm::length(mRest[size_t(f[size_t(k)])] - mRest[size_t(f[size_t((k + 1) % 3)])]);
            ++edges;
        }
    const float avgEdge = edges ? float(edgeSum / edges) : 0.02f;
    mQuery = std::max(3.f * mSet.thickness, 0.5f * avgEdge);
    for (auto* v : {&mXStart, &mY, &mXDetect, &mGrad, &mStep})
        v->assign(size_t(n), vec3(0.f));
    if (mVLast.size() != size_t(n))
        mVLast.assign(size_t(n), vec3(0.f));
    mBound.assign(size_t(n), 1e30f);
    mHeld.assign(size_t(n), 0);
}

// ------------------------------------------------------------------------------------------------ energies

bool Deformable::colliderContact(const vec3& p, float& pen, vec3& n) const
{
    pen = 0.f;
    const float r = mSet.thickness;
    for (const Collider& c : mColliders)
    {
        if (!c.grid)
            continue;
        const vec3 local = vec3(c.worldToGrid * glm::vec4(p, 1.f));
        vec3 g;
        const float phi = c.grid->sample(local, &g);
        if (phi >= r || r - phi <= pen)
            continue;
        // The transform is rigid: its transpose takes the gradient back to the world.
        const vec3 world = glm::transpose(mat3(c.worldToGrid)) * g;
        const float gl = glm::length(world);
        if (gl < 1e-8f)
            continue;
        pen = r - phi;
        n = world / gl;
    }
    if (const float floorPen = r - (p.y - mSet.floorY); floorPen > pen)
    {
        pen = floorPen;
        n = vec3(0, 1, 0);
    }
    return pen > 0.f;
}

vec3 Deformable::gradientAt(int i) const
{
    const vec3 xi = mX[size_t(i)];
    vec3 g = (mMass[size_t(i)] / (mH * mH)) * (xi - mY[size_t(i)]);
    float stiffness = 0.f; // a diagonal stiffness estimate, for contact
    // Rayleigh damping on each element's strain rate since the substep began, so rigid motion goes undamped.
    const float kd = mMat.damping / mH;

    for (const Ref& r : mVTets[size_t(i)])
    {
        const Tet& td = mTetData[size_t(r.index)];
        if (td.volume <= 0.f)
            continue;
        const auto& t = mTets[size_t(r.index)];
        const vec3 x0 = mX[size_t(t[0])];
        const mat3 Ds(mX[size_t(t[1])] - x0, mX[size_t(t[2])] - x0, mX[size_t(t[3])] - x0);
        const mat3 F = Ds * td.dmInv;
        const vec3 f0 = F[0], f1 = F[1], f2 = F[2];
        const mat3 cof(glm::cross(f1, f2), glm::cross(f2, f0), glm::cross(f0, f1));
        const float J = glm::dot(f0, cof[0]);
        const vec3 s0 = mXStart[size_t(t[0])];
        const mat3 dF = (Ds - mat3(mXStart[size_t(t[1])] - s0, mXStart[size_t(t[2])] - s0, mXStart[size_t(t[3])] - s0)) * td.dmInv;
        const float trace = dF[0][0] + dF[1][1] + dF[2][2];
        const mat3 P = mMu * F + (mLambda * (J - 1.f - mMu / mLambda)) * cof + kd * (mMu * (dF + glm::transpose(dF)) + mLambda * trace * mat3(1.f));
        const mat3 H = td.volume * P * glm::transpose(td.dmInv);
        const vec3 c = r.role == 0 ? -(glm::row(td.dmInv, 0) + glm::row(td.dmInv, 1) + glm::row(td.dmInv, 2))
                                   : glm::row(td.dmInv, r.role - 1);
        g += r.role == 0 ? -(H[0] + H[1] + H[2]) : H[r.role - 1];
        stiffness += td.volume * (mMu + mLambda) * glm::dot(c, c);
    }
    for (const Ref& r : mVShells[size_t(i)])
    {
        const Shell& m = mShellData[size_t(r.index)];
        // A sliver rest triangle's gradient grows as one over its height and would swamp the network's normalisation.
        if (m.area <= 0.f || (m.b00 * m.b00 + m.b01 * m.b01 + m.b10 * m.b10 + m.b11 * m.b11) * m.area > 50.f)
            continue;
        const auto& t = mShells[size_t(r.index)];
        const vec3 x0 = mX[size_t(t[0])], e1 = mX[size_t(t[1])] - x0, e2 = mX[size_t(t[2])] - x0;
        const vec3 f0 = e1 * m.b00 + e2 * m.b10, f1 = e1 * m.b01 + e2 * m.b11;
        const float k = mMat.stretch;
        const float S00 = k * 0.5f * (glm::dot(f0, f0) - 1.f), S11 = k * 0.5f * (glm::dot(f1, f1) - 1.f),
                    S01 = k * 0.5f * glm::dot(f0, f1);
        float c0, c1;
        if (r.role == 1)
            c0 = m.b00, c1 = m.b01;
        else if (r.role == 2)
            c0 = m.b10, c1 = m.b11;
        else
            c0 = -(m.b00 + m.b10), c1 = -(m.b01 + m.b11);
        g += m.area * (f0 * (S00 * c0 + S01 * c1) + f1 * (S01 * c0 + S11 * c1));
        const vec3 s0 = mXStart[size_t(t[0])], d1 = e1 - (mXStart[size_t(t[1])] - s0), d2 = e2 - (mXStart[size_t(t[2])] - s0);
        const vec3 df0 = d1 * m.b00 + d2 * m.b10, df1 = d1 * m.b01 + d2 * m.b11;
        g += (m.area * k * kd) * (df0 * c0 + df1 * c1);
        stiffness += m.area * k * (c0 * c0 + c1 * c1);
    }
    for (const Ref& r : mVHinges[size_t(i)])
    {
        const Hinge& h = mHinges[size_t(r.index)];
        float theta = 0.f;
        vec3 dg[4];
        if (!dihedral(mX[size_t(h.v[0])], mX[size_t(h.v[1])], mX[size_t(h.v[2])], mX[size_t(h.v[3])], theta, dg))
            continue;
        g += h.k * wrapAngle(theta - h.rest) * dg[r.role];
    }

    float pen;
    vec3 n;
    if (colliderContact(xi, pen, n))
    {
        const float r = mSet.thickness;
        const float load = std::max(kBodyStiffness, 4.f * stiffness) * (pen / r) * pen;
        g -= load * n;
        const vec3 slip = xi - mXStart[size_t(i)];
        const vec3 u = slip - n * glm::dot(n, slip);
        const float dist = glm::length(u), eps = kFrictionVelocity * mH, mu = mMat.friction * load;
        if (dist > 0.f)
        {
            const float ratio = std::min(dist / eps, 1.f);
            g += (dist < eps ? mu * ratio * (2.f - ratio) : mu) * (u / dist);
        }
    }
    const float R = mSet.thickness;
    const float kSelf = std::max(kSelfStiffness, 4.f * stiffness);
    for (int ci : mAsVertex[size_t(i)])
    {
        const Contact& c = mContacts[size_t(ci)];
        const auto& t = mSurface[size_t(c.t)];
        vec3 bary;
        const vec3 q = closestOnTriangle(xi, mX[size_t(t[0])], mX[size_t(t[1])], mX[size_t(t[2])], bary);
        vec3 nt = glm::cross(mX[size_t(t[1])] - mX[size_t(t[0])], mX[size_t(t[2])] - mX[size_t(t[0])]);
        const float nl = glm::length(nt);
        if (nl < 1e-12f)
            continue;
        nt *= c.side / nl;
        const float d = glm::dot(xi - q, nt);
        if (d >= R)
            continue;
        g -= kSelf * ((R - d) / R) * (R - d) * nt;
    }
    for (int ci : mAsTriangle[size_t(i)])
    {
        const Contact& c = mContacts[size_t(ci)];
        const auto& t = mSurface[size_t(c.t)];
        vec3 bary;
        const vec3 xv = mX[size_t(c.v)];
        const vec3 q = closestOnTriangle(xv, mX[size_t(t[0])], mX[size_t(t[1])], mX[size_t(t[2])], bary);
        vec3 nt = glm::cross(mX[size_t(t[1])] - mX[size_t(t[0])], mX[size_t(t[2])] - mX[size_t(t[0])]);
        const float nl = glm::length(nt);
        if (nl < 1e-12f)
            continue;
        nt *= c.side / nl;
        const float d = glm::dot(xv - q, nt);
        if (d >= R)
            continue;
        const float w = t[0] == i ? bary.x : t[1] == i ? bary.y : bary.z;
        g += kSelf * ((R - d) / R) * (R - d) * w * nt;
    }
    return g;
}

// ------------------------------------------------------------------------------------------------ contact detection

void Deformable::detect()
{
    const int n = int(mX.size());
    // The radius grows with the fastest vertex, so free fall is never held back by bounds sized for resting cloth.
    float fastest = 0.f;
    for (const vec3& v : mV)
        fastest = std::max(fastest, glm::length(v));
    const float query = std::clamp(2.5f * (fastest * mH + mH * mH * glm::length(mSet.gravity)), mQuery, 4.f * mQuery);
    mXDetect = mX;
    mContacts.clear();
    mAsVertex.assign(size_t(n), {});
    mAsTriangle.assign(size_t(n), {});
    std::vector<float> nearV(size_t(n), query);
    if (!mSet.selfCollision || mSurface.empty())
    {
        std::fill(mBound.begin(), mBound.end(), 10.f * query);
        return;
    }
    // Vertices of the surface, hashed by cell; each surface triangle gathers those within the query radius.
    std::vector<uint8_t> onSurface(size_t(n), 0);
    for (const auto& f : mSurface)
        for (int v : f)
            onSurface[size_t(v)] = 1;
    const float cell = std::max(query, 1e-4f), inv = 1.f / cell;
    std::unordered_map<uint64_t, std::vector<int>> cells;
    for (int i = 0; i < n; ++i)
        if (onSurface[size_t(i)])
        {
            const vec3& p = mX[size_t(i)];
            cells[cellKey(int(std::floor(p.x * inv)), int(std::floor(p.y * inv)), int(std::floor(p.z * inv)))].push_back(i);
        }
    // Pairs that are close in the rest shape are the same stretch of material, not a collision.
    const float restSkip = 2.f * mQuery;
    std::vector<std::vector<Contact>> perTri(mSurface.size());
    std::vector<float> nearT(mSurface.size(), query);
    tbb::parallel_for(tbb::blocked_range<size_t>(0, mSurface.size(), 32), [&](const tbb::blocked_range<size_t>& r) {
        for (size_t t = r.begin(); t != r.end(); ++t)
        {
            const auto& f = mSurface[t];
            const vec3 a = mX[size_t(f[0])], b = mX[size_t(f[1])], c = mX[size_t(f[2])];
            vec3 nrm = glm::cross(b - a, c - a);
            const float nl = glm::length(nrm);
            if (nl < 1e-12f)
                continue;
            nrm /= nl;
            const vec3 lo = glm::min(a, glm::min(b, c)) - vec3(query), hi = glm::max(a, glm::max(b, c)) + vec3(query);
            for (int cz = int(std::floor(lo.z * inv)); cz <= int(std::floor(hi.z * inv)); ++cz)
                for (int cy = int(std::floor(lo.y * inv)); cy <= int(std::floor(hi.y * inv)); ++cy)
                    for (int cx = int(std::floor(lo.x * inv)); cx <= int(std::floor(hi.x * inv)); ++cx)
                    {
                        const auto it = cells.find(cellKey(cx, cy, cz));
                        if (it == cells.end())
                            continue;
                        for (int v : it->second)
                        {
                            if (v == f[0] || v == f[1] || v == f[2])
                                continue;
                            vec3 rb;
                            const vec3 rq = closestOnTriangle(mRest[size_t(v)], mRest[size_t(f[0])], mRest[size_t(f[1])],
                                                              mRest[size_t(f[2])], rb);
                            if (mOrigin[size_t(v)] == v && glm::length(mRest[size_t(v)] - rq) < restSkip)
                                continue;
                            vec3 bary;
                            const vec3 q = closestOnTriangle(mX[size_t(v)], a, b, c, bary);
                            const float d = glm::length(mX[size_t(v)] - q);
                            if (d >= query)
                                continue;
                            perTri[t].push_back({v, int(t), glm::dot(mX[size_t(v)] - q, nrm) >= 0.f ? 1.f : -1.f});
                            nearT[t] = std::min(nearT[t], d);
                        }
                    }
        }
    });
    for (size_t t = 0; t < perTri.size(); ++t)
    {
        std::sort(perTri[t].begin(), perTri[t].end(), [](const Contact& l, const Contact& r) { return l.v < r.v; });
        for (const Contact& c : perTri[t])
        {
            const int idx = int(mContacts.size());
            mContacts.push_back(c);
            mAsVertex[size_t(c.v)].push_back(idx);
            for (int k : mSurface[t])
                mAsTriangle[size_t(k)].push_back(idx);
            nearV[size_t(c.v)] = std::min(nearV[size_t(c.v)], nearT[t]);
        }
    }
    std::vector<float> nearTri(size_t(n), query);
    for (size_t t = 0; t < mSurface.size(); ++t)
        for (int k : mSurface[t])
            nearTri[size_t(k)] = std::min(nearTri[size_t(k)], nearT[t]);
    for (int i = 0; i < n; ++i)
        mBound[size_t(i)] = onSurface[size_t(i)] ? std::max(kBoundFraction * std::min(nearV[size_t(i)], nearTri[size_t(i)]), 0.02f * query)
                                                 : 10.f * query;
}

// ------------------------------------------------------------------------------------------------ stepping

void Deformable::substep()
{
    const int n = int(mX.size());
    const float gLen = glm::length(mSet.gravity);
    const vec3 gDir = gLen > 0.f ? mSet.gravity / gLen : vec3(0.f);
    mXStart = mX;
    std::fill(mHeld.begin(), mHeld.end(), uint8_t(0));
    for (int i = 0; i < n; ++i)
    {
        mHeld[size_t(i)] = mMass[size_t(i)] <= 0.f;
        mY[size_t(i)] = mX[size_t(i)] + mH * mV[size_t(i)] + mH * mH * mSet.gravity;
    }
    for (const Pin& p : mPins)
        if (p.vertex >= 0 && p.vertex < n)
            mHeld[size_t(p.vertex)] = 1;
    detect();
    for (int i = 0; i < n; ++i)
    {
        if (mHeld[size_t(i)])
            continue;
        const float fell = std::clamp(glm::dot(mV[size_t(i)] - mVLast[size_t(i)], gDir) / mH, 0.f, gLen);
        const vec3 to = mX[size_t(i)] + mH * mV[size_t(i)] + mH * mH * fell * gDir;
        const vec3 d = to - mXDetect[size_t(i)];
        const float l = glm::length(d), b = mBound[size_t(i)];
        mX[size_t(i)] = l > b ? mXDetect[size_t(i)] + d * (b / l) : to;
    }
    for (const Pin& p : mPins)
        if (p.vertex >= 0 && p.vertex < n)
            mX[size_t(p.vertex)] = p.target;

    for (int it = 0; it < mSet.iterations; ++it)
    {
        tbb::parallel_for(tbb::blocked_range<int>(0, n, 256), [&](const tbb::blocked_range<int>& r) {
            for (int i = r.begin(); i != r.end(); ++i)
            {
                const vec3 g = mHeld[size_t(i)] ? vec3(0.f) : gradientAt(i);
                // A non-finite gradient sits the vertex out this iteration rather than poisoning the network's RMS.
                mGrad[size_t(i)] = finite(g) ? g : vec3(0.f);
            }
        });
        propose(*mNet, mGraph, mGrad, mHeld, mHistory, mStep, mScratch);
        bool clamped = false;
        for (int i = 0; i < n; ++i)
        {
            if (mHeld[size_t(i)] || !finite(mStep[size_t(i)]))
            {
                mStep[size_t(i)] = vec3(0.f);
                continue;
            }
            const vec3 to = mX[size_t(i)] + mStep[size_t(i)];
            const vec3 d = to - mXDetect[size_t(i)];
            const float l = glm::length(d), b = mBound[size_t(i)];
            const vec3 x = l > b ? mXDetect[size_t(i)] + d * (b / l) : to;
            clamped = clamped || l > b;
            mStep[size_t(i)] = x - mX[size_t(i)];
            mX[size_t(i)] = x;
        }
        mHistory.commit(mStep);
        if (mSet.selfCollision && clamped && it % kRedetectEvery == kRedetectEvery - 1 && it + 1 < mSet.iterations)
            detect();
    }
    const float drag = 1.f / (1.f + kAirDrag * mH);
    mVLast = mV;
    for (int i = 0; i < n; ++i)
        mV[size_t(i)] = mHeld[size_t(i)] && mMass[size_t(i)] <= 0.f ? vec3(0.f) : (mX[size_t(i)] - mXStart[size_t(i)]) * (drag / mH);
}

void Deformable::plasticFlow()
{
    if (mMat.yield > 0.f)
    {
        tbb::parallel_for(tbb::blocked_range<size_t>(0, mTets.size(), 64), [&](const tbb::blocked_range<size_t>& r) {
            for (size_t t = r.begin(); t != r.end(); ++t)
            {
                Tet& td = mTetData[t];
                if (td.volume <= 0.f)
                    continue;
                const auto& v = mTets[t];
                const vec3 x0 = mX[size_t(v[0])];
                const mat3 Ds(mX[size_t(v[1])] - x0, mX[size_t(v[2])] - x0, mX[size_t(v[3])] - x0);
                const mat3 F = Ds * td.dmInv;
                Eigen::Matrix3f Fe;
                for (int c = 0; c < 3; ++c)
                    for (int rr = 0; rr < 3; ++rr)
                        Fe(rr, c) = F[c][rr];
                Eigen::JacobiSVD<Eigen::Matrix3f> svd(Fe, Eigen::ComputeFullU | Eigen::ComputeFullV);
                const float yield = mMat.yield + mMat.hardening * td.plastic;
                Eigen::Vector3f s = svd.singularValues(), sc = s;
                for (int k = 0; k < 3; ++k)
                    sc[k] = std::clamp(s[k], 1.f - yield, 1.f + yield);
                // Inverted or nearly flat elements don't flow: their SVD would bake the inversion into the rest shape.
                if ((s - sc).cwiseAbs().maxCoeff() < 1e-6f || s.minCoeff() < kPlasticMinStretch || Fe.determinant() <= 0.f)
                    continue;
                const Eigen::Matrix3f Felastic = svd.matrixU() * sc.asDiagonal() * svd.matrixV().transpose();
                // The rest shape takes the plastic part: F = Fe Fp, rest' = Fp rest, so F' = Fe.
                const Eigen::Matrix3f update = Fe.inverse() * Felastic;
                mat3 U;
                for (int c = 0; c < 3; ++c)
                    for (int rr = 0; rr < 3; ++rr)
                        U[c][rr] = update(rr, c);
                const mat3 dmInv = td.dmInv * U;
                const float det = glm::determinant(dmInv);
                if (det * glm::determinant(td.dmInv) <= 0.f)
                    continue;
                const float volume = 1.f / (6.f * std::abs(det));
                if (volume < td.restVolume / kPlasticVolume || volume > td.restVolume * kPlasticVolume)
                    continue;
                td.dmInv = dmInv;
                td.volume = volume;
                td.plastic += (s - sc).cwiseAbs().sum();
            }
        });
        tbb::parallel_for(tbb::blocked_range<size_t>(0, mShells.size(), 64), [&](const tbb::blocked_range<size_t>& r) {
            for (size_t t = r.begin(); t != r.end(); ++t)
            {
                Shell& m = mShellData[t];
                if (m.area <= 0.f)
                    continue;
                const auto& v = mShells[t];
                const vec3 x0 = mX[size_t(v[0])], e1 = mX[size_t(v[1])] - x0, e2 = mX[size_t(v[2])] - x0;
                const vec3 f0 = e1 * m.b00 + e2 * m.b10, f1 = e1 * m.b01 + e2 * m.b11;
                Eigen::Matrix2f C;
                C << glm::dot(f0, f0), glm::dot(f0, f1), glm::dot(f0, f1), glm::dot(f1, f1);
                Eigen::SelfAdjointEigenSolver<Eigen::Matrix2f> es(C);
                const Eigen::Vector2f s = es.eigenvalues().cwiseMax(1e-12f).cwiseSqrt();
                const float yield = mMat.yield + mMat.hardening * m.plastic;
                Eigen::Vector2f sc = s;
                for (int k = 0; k < 2; ++k)
                    sc[k] = std::clamp(s[k], 1.f - yield, 1.f + yield);
                if ((s - sc).cwiseAbs().maxCoeff() < 1e-6f)
                    continue;
                // S = sqrt(F^T F); rest' takes S^-1 Se so the in-plane stretch becomes Se.
                const Eigen::Matrix2f V = es.eigenvectors();
                const Eigen::Matrix2f fix = V * Eigen::Vector2f(sc[0] / s[0], sc[1] / s[1]).asDiagonal() * V.transpose();
                Eigen::Matrix2f B;
                B << m.b00, m.b01, m.b10, m.b11;
                const Eigen::Matrix2f Bn = B * fix;
                m.b00 = Bn(0, 0);
                m.b01 = Bn(0, 1);
                m.b10 = Bn(1, 0);
                m.b11 = Bn(1, 1);
                m.plastic += (s - sc).cwiseAbs().sum();
            }
        });
    }
    if (mMat.yieldAngle > 0.f)
        for (Hinge& h : mHinges)
        {
            float theta = 0.f;
            if (!dihedral(mX[size_t(h.v[0])], mX[size_t(h.v[1])], mX[size_t(h.v[2])], mX[size_t(h.v[3])], theta, nullptr))
                continue;
            const float d = wrapAngle(theta - h.rest);
            const float yield = mMat.yieldAngle + mMat.hardening * h.plastic;
            if (std::abs(d) <= yield)
                continue;
            const float flow = std::abs(d) - yield;
            h.rest = wrapAngle(h.rest + (d > 0.f ? flow : -flow));
            h.plastic += flow;
        }
}

bool Deformable::breakApart()
{
    const int n = int(mX.size());
    // Broken links between elements: shell edges stretched past tear, and tet faces whose tets on both sides are
    // stretched past fracture, so cracks run through overstretched regions instead of freeing every overstretched tet.
    std::unordered_map<uint64_t, bool> brokenEdge;
    // Edges inside one pre-fractured chunk (the same group on every triangle round them) never tear.
    std::unordered_map<uint64_t, int> edgeGroup;
    if (!mGroup.empty())
        for (size_t t = 0; t < mShells.size() && t < mGroup.size(); ++t)
            for (int k = 0; k < 3; ++k)
            {
                const uint64_t key = edgeKey(mShells[t][size_t(k)], mShells[t][size_t((k + 1) % 3)]);
                auto [it, fresh] = edgeGroup.try_emplace(key, mGroup[t]);
                if (!fresh && it->second != mGroup[t])
                    it->second = -1;
            }
    if (mMat.tear > 0.f)
        for (const auto& t : mShells)
            for (int k = 0; k < 3; ++k)
            {
                const int a = t[size_t(k)], b = t[size_t((k + 1) % 3)];
                if (auto it = edgeGroup.find(edgeKey(a, b)); it != edgeGroup.end() && it->second >= 0)
                    continue;
                const float rest = glm::length(mRest[size_t(a)] - mRest[size_t(b)]);
                if (rest > 0.f && glm::length(mX[size_t(a)] - mX[size_t(b)]) > mMat.tear * rest)
                    brokenEdge[edgeKey(a, b)] = true;
            }
    std::vector<uint8_t> brokenTet(mTets.size(), 0);
    if (mMat.fracture > 0.f)
        for (size_t t = 0; t < mTets.size(); ++t)
        {
            const Tet& td = mTetData[t];
            if (td.volume <= 0.f)
                continue;
            const auto& v = mTets[t];
            const vec3 x0 = mX[size_t(v[0])];
            const mat3 F = mat3(mX[size_t(v[1])] - x0, mX[size_t(v[2])] - x0, mX[size_t(v[3])] - x0) * td.dmInv;
            Eigen::Matrix3f Fe;
            for (int c = 0; c < 3; ++c)
                for (int r = 0; r < 3; ++r)
                    Fe(r, c) = F[c][r];
            const Eigen::Vector3f s = Eigen::JacobiSVD<Eigen::Matrix3f>(Fe).singularValues();
            brokenTet[t] = s.maxCoeff() > mMat.fracture;
        }
    const bool anyTet = std::find(brokenTet.begin(), brokenTet.end(), uint8_t(1)) != brokenTet.end();
    if (brokenEdge.empty() && !anyTet)
        return false;

    // Around each vertex, its elements fall into groups joined through unbroken shared edges (shells) or faces (tets).
    // Elements are numbered shells first, then tets.
    const int ns = int(mShells.size());
    std::vector<std::vector<int>> incident(static_cast<size_t>(n));
    for (int s = 0; s < ns; ++s)
        for (int v : mShells[size_t(s)])
            incident[size_t(v)].push_back(s);
    for (size_t t = 0; t < mTets.size(); ++t)
        for (int v : mTets[t])
            incident[size_t(v)].push_back(ns + int(t));
    auto corners = [&](int e) {
        std::vector<int> c;
        if (e < ns)
            c.assign(mShells[size_t(e)].begin(), mShells[size_t(e)].end());
        else
            c.assign(mTets[size_t(e - ns)].begin(), mTets[size_t(e - ns)].end());
        std::sort(c.begin(), c.end());
        return c;
    };
    auto joined = [&](int e1, int e2) {
        const std::vector<int> c1 = corners(e1), c2 = corners(e2);
        std::vector<int> common;
        std::set_intersection(c1.begin(), c1.end(), c2.begin(), c2.end(), std::back_inserter(common));
        if (e1 < ns && e2 < ns)
            return common.size() == 2 && !brokenEdge.count(edgeKey(common[0], common[1]));
        if (e1 >= ns && e2 >= ns)
        {
            const size_t t1 = size_t(e1 - ns), t2 = size_t(e2 - ns);
            const bool sameChunk = size_t(e1) < mGroup.size() && size_t(e2) < mGroup.size() && mGroup[size_t(e1)] == mGroup[size_t(e2)];
            return common.size() == 3 && (sameChunk || !(brokenTet[t1] && brokenTet[t2]));
        }
        return common.size() >= 2;
    };
    std::vector<vec3> rest = mRest, x = mX, v = mV, vl = mVLast;
    std::vector<int> origin = mOrigin;
    bool split = false;
    for (int vert = 0; vert < n; ++vert)
    {
        const auto& inc = incident[size_t(vert)];
        if (inc.size() < 2)
            continue;
        std::vector<int> parent(inc.size());
        std::iota(parent.begin(), parent.end(), 0);
        for (size_t a = 0; a < inc.size(); ++a)
            for (size_t b = a + 1; b < inc.size(); ++b)
                if (joined(inc[a], inc[b]))
                    parent[size_t(findRoot(parent, int(a)))] = findRoot(parent, int(b));
        std::map<int, int> groupVertex;
        for (size_t a = 0; a < inc.size(); ++a)
        {
            const int root = findRoot(parent, int(a));
            if (groupVertex.empty())
                groupVertex[root] = vert;
            auto it = groupVertex.find(root);
            if (it == groupVertex.end())
            {
                const int fresh = int(x.size());
                rest.push_back(mRest[size_t(vert)]);
                x.push_back(mX[size_t(vert)]);
                v.push_back(mV[size_t(vert)]);
                vl.push_back(mVLast[size_t(vert)]);
                origin.push_back(mOrigin[size_t(vert)]);
                it = groupVertex.emplace(root, fresh).first;
                split = true;
            }
            if (it->second == vert)
                continue;
            const int e = inc[a];
            auto replace = [&](auto& arr) {
                for (auto& c : arr)
                    if (c == vert)
                        c = it->second;
            };
            if (e < ns)
                replace(mShells[size_t(e)]);
            else
                replace(mTets[size_t(e - ns)]);
        }
    }
    if (!split)
        return false;
    for (Hinge& h : mHinges)
        h.v[0] = -1; // rebuilt from the new topology; plastic rest angles carry over by triangle pair
    mRest = std::move(rest);
    mX = std::move(x);
    mV = std::move(v);
    mVLast = std::move(vl);
    mOrigin = std::move(origin);
    std::vector<Hinge> keep;
    mHinges.swap(keep);
    build();
    return true;
}

void Deformable::step()
{
    LILA_ZONE();
    mTopologyChanged = false;
    if (mX.empty() || !mNet)
        return;
    for (int s = 0; s < mSet.substeps; ++s)
    {
        substep();
        plasticFlow();
    }
    if (mMat.tear > 0.f || mMat.fracture > 0.f)
        mTopologyChanged = breakApart();
}

std::vector<int> Deformable::pieces(int* count) const
{
    const int n = int(mX.size());
    std::vector<int> parent(static_cast<size_t>(n));
    std::iota(parent.begin(), parent.end(), 0);
    auto join = [&](int a, int b) { parent[size_t(findRoot(parent, a))] = findRoot(parent, b); };
    for (const auto& t : mShells)
    {
        join(t[0], t[1]);
        join(t[1], t[2]);
    }
    for (const auto& t : mTets)
    {
        join(t[0], t[1]);
        join(t[1], t[2]);
        join(t[2], t[3]);
    }
    std::vector<int> id(size_t(n), -1), label(static_cast<size_t>(n));
    int next = 0;
    for (int i = 0; i < n; ++i)
    {
        const int r = findRoot(parent, i);
        if (id[size_t(r)] < 0)
            id[size_t(r)] = next++;
        label[size_t(i)] = id[size_t(r)];
    }
    if (count)
        *count = next;
    return label;
}

Deformable::Stats Deformable::measure() const
{
    Stats st;
    double sum = 0.0;
    int count = 0;
    for (int i = 0; i < int(mX.size()); ++i)
    {
        if (!mHeld.empty() && mHeld[size_t(i)])
            continue;
        const vec3 g = gradientAt(i);
        sum += double(glm::dot(g, g));
        ++count;
        float pen;
        vec3 n;
        if (colliderContact(mX[size_t(i)], pen, n) && pen > mSet.thickness)
            ++st.penetrations;
    }
    st.residual = count ? std::sqrt(sum / (3.0 * count)) : 0.0;
    for (const Tet& t : mTetData)
        st.plasticStrain += t.plastic;
    for (const Shell& s : mShellData)
        st.plasticStrain += s.plastic;
    for (const Hinge& h : mHinges)
        st.plasticStrain += h.plastic;
    st.iterations = mSet.iterations;
    return st;
}

// ------------------------------------------------------------------------------------------------ tet lattice

TetLattice TetLattice::fill(const std::vector<vec3>& points, const std::vector<std::array<int, 3>>& tris, float cell)
{
    TetLattice out;
    if (points.empty() || tris.empty() || !(cell > 0.f))
        return out;
    const DistanceGrid sdf = DistanceGrid::fromTriangles(points, tris, cell * 0.5f, cell * 2.f);
    vec3 lo(1e30f), hi(-1e30f);
    for (const vec3& p : points)
    {
        lo = glm::min(lo, p);
        hi = glm::max(hi, p);
    }
    lo -= vec3(cell * 0.5f);
    const glm::ivec3 dims = glm::ivec3(glm::ceil((hi - lo) / cell)) + 1;
    auto cubeOf = [&](const glm::ivec3& c) { return (size_t(c.z) * size_t(dims.y) + size_t(c.y)) * size_t(dims.x) + size_t(c.x); };
    std::vector<uint8_t> keep(size_t(dims.x) * size_t(dims.y) * size_t(dims.z), 0);
    for (int z = 0; z < dims.z; ++z)
        for (int y = 0; y < dims.y; ++y)
            for (int x = 0; x < dims.x; ++x)
            {
                const vec3 centre = lo + (vec3(x, y, z) + 0.5f) * cell;
                keep[cubeOf({x, y, z})] = sdf.sample(centre) < 0.87f * cell;
            }
    std::unordered_map<uint64_t, int> nodeIndex;
    auto node = [&](int x, int y, int z) {
        const uint64_t key = cellKey(x, y, z);
        auto [it, fresh] = nodeIndex.try_emplace(key, int(out.points.size()));
        if (fresh)
            out.points.push_back(lo + vec3(x, y, z) * cell);
        return it->second;
    };
    // Six tets per cube along its main diagonal (Kuhn), conforming across neighbouring cubes.
    static const int kPaths[6][3] = {{0, 1, 2}, {0, 2, 1}, {1, 0, 2}, {1, 2, 0}, {2, 0, 1}, {2, 1, 0}};
    std::vector<int> cubeFirstTet(keep.size(), -1);
    for (int z = 0; z < dims.z; ++z)
        for (int y = 0; y < dims.y; ++y)
            for (int x = 0; x < dims.x; ++x)
            {
                if (!keep[cubeOf({x, y, z})])
                    continue;
                cubeFirstTet[cubeOf({x, y, z})] = int(out.tets.size());
                for (const auto& path : kPaths)
                {
                    glm::ivec3 c(x, y, z);
                    std::array<int, 4> t{};
                    t[0] = node(c.x, c.y, c.z);
                    for (int s = 0; s < 3; ++s)
                    {
                        c[path[s]] += 1;
                        t[size_t(s + 1)] = node(c.x, c.y, c.z);
                    }
                    const vec3 p0 = out.points[size_t(t[0])];
                    if (glm::determinant(mat3(out.points[size_t(t[1])] - p0, out.points[size_t(t[2])] - p0, out.points[size_t(t[3])] - p0)) < 0.f)
                        std::swap(t[2], t[3]);
                    out.tets.push_back(t);
                }
            }
    // Embed: each point in the tet of its cube it is most inside; points outside every kept cube take the nearest.
    out.pointTet.assign(points.size(), -1);
    out.pointWeights.assign(points.size(), glm::vec4(0.f));
    auto weightsIn = [&](int t, const vec3& p) {
        const auto& v = out.tets[size_t(t)];
        const vec3 p0 = out.points[size_t(v[0])];
        const mat3 D(out.points[size_t(v[1])] - p0, out.points[size_t(v[2])] - p0, out.points[size_t(v[3])] - p0);
        const vec3 b = glm::inverse(D) * (p - p0);
        return glm::vec4(1.f - b.x - b.y - b.z, b.x, b.y, b.z);
    };
    for (size_t i = 0; i < points.size(); ++i)
    {
        const glm::ivec3 home = glm::clamp(glm::ivec3(glm::floor((points[i] - lo) / cell)), glm::ivec3(0), dims - 1);
        float best = -1e30f;
        for (int radius = 0; radius < 4 && out.pointTet[i] < 0; ++radius)
            for (int dz = -radius; dz <= radius; ++dz)
                for (int dy = -radius; dy <= radius; ++dy)
                    for (int dx = -radius; dx <= radius; ++dx)
                    {
                        const glm::ivec3 c = home + glm::ivec3(dx, dy, dz);
                        if (glm::any(glm::lessThan(c, glm::ivec3(0))) || glm::any(glm::greaterThanEqual(c, dims)))
                            continue;
                        const int first = cubeFirstTet[cubeOf(c)];
                        if (first < 0)
                            continue;
                        for (int t = first; t < first + 6; ++t)
                        {
                            const glm::vec4 w = weightsIn(t, points[i]);
                            const float worst = std::min(std::min(w.x, w.y), std::min(w.z, w.w));
                            if (worst > best)
                            {
                                best = worst;
                                out.pointTet[i] = t;
                                out.pointWeights[i] = w;
                            }
                        }
                    }
    }
    return out;
}

std::vector<vec3> TetLattice::embed(const std::vector<vec3>& latticePositions) const
{
    std::vector<vec3> out(pointTet.size(), vec3(0.f));
    for (size_t i = 0; i < pointTet.size(); ++i)
    {
        if (pointTet[i] < 0)
            continue;
        const auto& t = tets[size_t(pointTet[i])];
        const glm::vec4& w = pointWeights[i];
        out[i] = latticePositions[size_t(t[0])] * w.x + latticePositions[size_t(t[1])] * w.y +
                 latticePositions[size_t(t[2])] * w.z + latticePositions[size_t(t[3])] * w.w;
    }
    return out;
}
} // namespace lila::nedo
