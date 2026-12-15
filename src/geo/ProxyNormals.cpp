#include "geo/ProxyNormals.h"

#include "core/Profile.h"
#include "geo/Bvh.h"
#include "geo/ColorSets.h"
#include "geo/Normals.h"

#include <tbb/blocked_range.h>
#include <tbb/parallel_for.h>

#include <algorithm>
#include <cmath>
#include <unordered_map>

namespace lila::geo
{
namespace
{
constexpr Index kProxyGrain = 1024;

struct Blob
{
    glm::dvec3 centre{0.0};
    double weight = 0.0;
};

uint64_t blobCellKey(const glm::ivec3& c)
{
    return (uint64_t(uint32_t(c.x) & 0x1fffff) << 42) | (uint64_t(uint32_t(c.y) & 0x1fffff) << 21) | uint64_t(uint32_t(c.z) & 0x1fffff);
}

glm::ivec3 cellOf(const glm::dvec3& p, double size) { return glm::ivec3(glm::floor(p / size)); }

/** The surface as area-weighted blobs, merged into cells a fraction of the blur across so the sum stays cheap. */
std::vector<Blob> surfaceBlobs(const Mesh& m, double cell)
{
    std::unordered_map<uint64_t, Blob> merged;
    for (Index f = 0; f < m.faceCapacity(); ++f)
    {
        if (!m.faceValid(f))
            continue;
        const double a = m.faceArea(f);
        if (!(a > 0.0))
            continue;
        const glm::dvec3 c = m.faceCentroid(f);
        Blob& b = merged[blobCellKey(cellOf(c, cell))];
        b.centre += c * a;
        b.weight += a;
    }
    std::vector<Blob> out;
    out.reserve(merged.size());
    for (auto& [k, b] : merged)
    {
        b.centre /= b.weight;
        out.push_back(b);
    }
    return out;
}

/** Outward normals of the blurred surface: the negated gradient of a Gaussian splat of the surface's area. */
std::vector<glm::vec3> hullNormals(const Mesh& m, double sigma, const std::vector<glm::vec3>& fallback)
{
    const std::vector<Blob> blobs = surfaceBlobs(m, sigma * 0.5);
    const double reach = sigma * 3.0;
    std::unordered_map<uint64_t, std::vector<uint32_t>> grid;
    for (uint32_t i = 0; i < blobs.size(); ++i)
        grid[blobCellKey(cellOf(blobs[i].centre, reach))].push_back(i);
    std::vector<glm::vec3> out(m.pointCapacity(), glm::vec3(0.0f));
    const double inv = 1.0 / (2.0 * sigma * sigma);
    tbb::parallel_for(tbb::blocked_range<Index>(0, m.pointCapacity(), kProxyGrain), [&](const tbb::blocked_range<Index>& r) {
        for (Index p = r.begin(); p < r.end(); ++p)
        {
            if (!m.pointValid(p))
                continue;
            const glm::dvec3 x = m.position(p);
            const glm::ivec3 c = cellOf(x, reach);
            glm::dvec3 sum(0.0);
            for (int dz = -1; dz <= 1; ++dz)
                for (int dy = -1; dy <= 1; ++dy)
                    for (int dx = -1; dx <= 1; ++dx)
                    {
                        auto it = grid.find(blobCellKey(c + glm::ivec3(dx, dy, dz)));
                        if (it == grid.end())
                            continue;
                        for (uint32_t i : it->second)
                        {
                            const glm::dvec3 d = x - blobs[i].centre;
                            const double d2 = glm::dot(d, d);
                            if (d2 < reach * reach)
                                sum += d * (blobs[i].weight * std::exp(-d2 * inv));
                        }
                    }
            const double len = glm::length(sum);
            // Deep inside an even mass the gradient vanishes; the mesh's own normal is the better guess there.
            out[p] = len > 1e-12 ? glm::vec3(sum / len) : fallback[p];
        }
    });
    return out;
}

glm::dvec3 centroid(const Mesh& m)
{
    glm::dvec3 sum(0.0);
    double n = 0.0;
    for (Index p = 0; p < m.pointCapacity(); ++p)
        if (m.pointValid(p))
        {
            sum += m.position(p);
            n += 1.0;
        }
    return n > 0.0 ? sum / n : sum;
}

/** The axis the points spread furthest along (power iteration on their covariance). */
glm::dvec3 longAxis(const Mesh& m, const glm::dvec3& c)
{
    glm::dmat3 cov(0.0);
    for (Index p = 0; p < m.pointCapacity(); ++p)
        if (m.pointValid(p))
        {
            const glm::dvec3 d = m.position(p) - c;
            cov += glm::outerProduct(d, d);
        }
    glm::dvec3 v = glm::normalize(glm::dvec3(1.0, 0.7, 0.3));
    for (int i = 0; i < 32; ++i)
    {
        const glm::dvec3 w = cov * v;
        const double l = glm::length(w);
        if (l < 1e-18)
            return glm::dvec3(0.0, 1.0, 0.0);
        v = w / l;
    }
    return v;
}

glm::vec3 unitOr(const glm::dvec3& v, const glm::vec3& fallback)
{
    const double l = glm::length(v);
    return l > 1e-12 ? glm::vec3(v / l) : fallback;
}
} // namespace

const char* proxySourceName(ProxySource s)
{
    switch (s)
    {
    case ProxySource::Hull: return "hull";
    case ProxySource::Sphere: return "sphere";
    case ProxySource::Capsule: return "capsule";
    case ProxySource::Mesh: return "mesh";
    }
    return "hull";
}

std::vector<glm::vec3> proxyPointNormals(const Mesh& m, const ProxyNormalOptions& o)
{
    LILA_ZONE();

    const std::vector<glm::vec3> own = pointNormals(m);
    std::vector<glm::vec3> out(m.pointCapacity(), glm::vec3(0.0f));
    switch (o.source)
    {
    case ProxySource::Hull:
    {
        double sigma = o.smoothness;
        if (!(sigma > 0.0))
            sigma = std::max(1e-3, glm::length(m.bounds().size()) * 0.2);
        return hullNormals(m, sigma, own);
    }
    case ProxySource::Sphere:
    {
        const glm::dvec3 c = m.bounds().center();
        for (Index p = 0; p < m.pointCapacity(); ++p)
            if (m.pointValid(p))
                out[p] = unitOr(m.position(p) - c, own[p]);
        return out;
    }
    case ProxySource::Capsule:
    {
        const glm::dvec3 c = centroid(m);
        const glm::dvec3 axis = longAxis(m, c);
        // The segment covers the middle of the spread, so the ends round off like a capsule's caps.
        double lo = 1e300, hi = -1e300;
        for (Index p = 0; p < m.pointCapacity(); ++p)
            if (m.pointValid(p))
            {
                const double t = glm::dot(m.position(p) - c, axis);
                lo = std::min(lo, t);
                hi = std::max(hi, t);
            }
        const double inset = (hi - lo) * 0.25;
        for (Index p = 0; p < m.pointCapacity(); ++p)
            if (m.pointValid(p))
            {
                const double t = std::clamp(glm::dot(m.position(p) - c, axis), lo + inset, hi - inset);
                out[p] = unitOr(m.position(p) - (c + axis * t), own[p]);
            }
        return out;
    }
    case ProxySource::Mesh:
    {
        if (!o.mesh || o.mesh->empty())
            return own;
        Mesh src = *o.mesh;
        src.compact();
        for (Index p = 0; p < src.pointCapacity(); ++p)
            src.setPosition(p, glm::dvec3(o.meshToTarget * glm::dvec4(src.position(p), 1.0)));
        const std::vector<glm::vec3> srcCorners = cornerNormals(src);
        MeshBvh bvh(src);
        tbb::parallel_for(tbb::blocked_range<Index>(0, m.pointCapacity(), kProxyGrain), [&](const tbb::blocked_range<Index>& r) {
            for (Index p = r.begin(); p < r.end(); ++p)
            {
                if (!m.pointValid(p))
                    continue;
                BvhClosest hit;
                if (!bvh.closestPoint(m.position(p), hit))
                {
                    out[p] = own[p];
                    continue;
                }
                out[p] = unitOr(glm::dvec3(bvh.interpolate<glm::vec3>(srcCorners, hit.triangle, hit.bary)), own[p]);
            }
        });
        return out;
    }
    }
    return own;
}

void applyProxyNormals(Mesh& mesh, const ProxyNormalOptions& o)
{
    LILA_ZONE();

    std::vector<glm::vec3> own;
    if (auto stored = std::as_const(mesh).cornerAttrs().get<glm::vec3>(attr::kNormal); !stored.empty())
        own.assign(stored.begin(), stored.end());
    else
        own = cornerNormals(mesh);
    const std::vector<glm::vec3> proxy = proxyPointNormals(mesh, o);
    std::vector<float> weight;
    if (!o.weightSet.empty() && colors::has(mesh, o.weightSet))
    {
        auto values = std::as_const(mesh).cornerAttrs().get<glm::vec4>(colors::layerName(o.weightSet));
        weight.resize(values.size());
        for (size_t c = 0; c < values.size(); ++c)
            weight[c] = std::clamp(values[c].r, 0.0f, 1.0f);
    }
    auto normals = mesh.cornerAttrs().getOrAdd<glm::vec3>(attr::kNormal);
    const float mix = float(std::clamp(o.mix, 0.0, 1.0));
    for (Index c = 0; c < mesh.cornerCapacity(); ++c)
    {
        if (!mesh.cornerValid(c) || c >= own.size())
            continue;
        const float t = mix * (c < weight.size() ? weight[c] : 1.0f);
        const glm::vec3 n = glm::mix(own[c], proxy[mesh.cornerPoint(c)], t);
        normals[c] = glm::length(n) > 1e-6f ? glm::normalize(n) : own[c];
    }
}

void writeOutlineNormals(Mesh& mesh, std::string_view set)
{
    const std::vector<glm::vec3> smooth = pointNormals(mesh);
    std::vector<glm::vec4> perPoint(mesh.pointCapacity(), glm::vec4(0.5f, 0.5f, 1.0f, 1.0f));
    for (Index p = 0; p < mesh.pointCapacity(); ++p)
        if (mesh.pointValid(p))
            perPoint[p] = glm::vec4(smooth[p] * 0.5f + 0.5f, 1.0f);
    if (!colors::has(mesh, set))
        colors::add(mesh, set);
    colors::setFromPoints(mesh, set, perPoint);
    colors::setData(mesh, set, true);
}

Mesh outlineHull(const Mesh& in, double width, const std::string& weightSet)
{
    Mesh m = in;
    m.compact();
    writeOutlineNormals(m);
    const std::vector<glm::vec4> enc = colors::pointColors(m, kOutlineNormalSet);
    std::vector<glm::vec4> weight;
    if (!weightSet.empty() && colors::has(m, weightSet))
        weight = colors::pointColors(m, weightSet);
    for (Index p = 0; p < m.pointCapacity(); ++p)
        if (m.pointValid(p))
        {
            const glm::dvec3 n = glm::dvec3(glm::vec3(enc[p]) * 2.0f - 1.0f);
            const double w = p < weight.size() ? std::clamp(double(weight[p].r), 0.0, 1.0) : 1.0;
            m.setPosition(p, m.position(p) + n * (width * w));
        }
    for (Index f = 0; f < m.faceCapacity(); ++f)
        if (m.faceValid(f))
            m.flipFace(f);
    for (const std::string& set : colors::sets(m))
        if (set != kOutlineNormalSet)
            colors::remove(m, set);
    m.cornerAttrs().remove(attr::kNormal);
    return m;
}
} // namespace lila::geo
