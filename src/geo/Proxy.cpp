#include "geo/Proxy.h"

#include "core/Profile.h"

#include <meshoptimizer.h>

#include <algorithm>
#include <map>
#include <unordered_map>

namespace lila::geo
{
namespace
{
struct ProxyVertexKey
{
    Index point;
    glm::vec2 uv;
    bool operator==(const ProxyVertexKey& o) const { return point == o.point && uv.x == o.uv.x && uv.y == o.uv.y; }
};

struct ProxyVertexHash
{
    size_t operator()(const ProxyVertexKey& k) const
    {
        size_t h = std::hash<Index>()(k.point);
        h ^= std::hash<float>()(k.uv.x) + 0x9e3779b9 + (h << 6) + (h >> 2);
        h ^= std::hash<float>()(k.uv.y) + 0x9e3779b9 + (h << 6) + (h >> 2);
        return h;
    }
};
} // namespace

Mesh makeProxy(const Mesh& mesh, double ratio, size_t minTriangles, size_t maxTriangles)
{
    LILA_ZONE();
    std::string uvName;
    for (size_t i = 0; i < mesh.cornerAttrs().layerCount(); ++i)
        if (const Attribute& a = mesh.cornerAttrs().layer(i); a.type() == AttrType::Float2 && a.name() != attr::kNormal)
        {
            uvName = a.name();
            break;
        }
    const std::span<const glm::vec2> uv = uvName.empty() ? std::span<const glm::vec2>() : mesh.cornerAttrs().get<glm::vec2>(uvName);
    const std::span<const int32_t> mats = mesh.faceAttrs().get<int32_t>(attr::kMaterial);

    // Vertices split where UVs differ, so seams stay where they are.
    std::unordered_map<ProxyVertexKey, uint32_t, ProxyVertexHash> vertexOf;
    std::vector<float> positions;
    std::vector<glm::vec2> uvs;
    std::map<int32_t, std::vector<uint32_t>> groups;
    size_t triangles = 0;
    auto vertex = [&](Index c) -> uint32_t {
        const ProxyVertexKey key{mesh.cornerPoint(c), uv.empty() ? glm::vec2(0.0f) : uv[c]};
        auto [it, added] = vertexOf.try_emplace(key, uint32_t(uvs.size()));
        if (added)
        {
            const glm::dvec3 p = mesh.position(key.point);
            positions.insert(positions.end(), {float(p.x), float(p.y), float(p.z)});
            uvs.push_back(key.uv);
        }
        return it->second;
    };
    for (Index f = 0; f < mesh.faceCapacity(); ++f)
    {
        if (!mesh.faceValid(f) || mesh.faceSize(f) < 3)
            continue;
        std::vector<uint32_t>& out = groups[mats.empty() ? 0 : mats[f]];
        const Index first = mesh.faceCorner(f);
        const uint32_t a = vertex(first);
        Index c = mesh.cornerNext(first);
        uint32_t prev = vertex(c);
        for (c = mesh.cornerNext(c); c != first; c = mesh.cornerNext(c))
        {
            const uint32_t v = vertex(c);
            out.insert(out.end(), {a, prev, v});
            prev = v;
            ++triangles;
        }
    }
    if (triangles == 0)
        return {};

    const size_t target = std::clamp(size_t(double(triangles) * ratio), std::min(minTriangles, triangles), maxTriangles);
    const double share = double(target) / double(triangles);
    std::vector<uint32_t> indices;
    std::vector<int32_t> faceMaterial;
    for (auto& [material, group] : groups)
    {
        std::vector<uint32_t> simplified(group.size());
        const size_t want = std::max<size_t>(3, size_t(double(group.size()) / 3.0 * share) * 3);
        float error = 0.0f;
        simplified.resize(meshopt_simplify(simplified.data(), group.data(), group.size(), positions.data(), uvs.size(), sizeof(float) * 3, want,
                                           0.05f, meshopt_SimplifyLockBorder, &error));
        for (size_t t = 0; t + 2 < simplified.size(); t += 3)
        {
            const uint32_t i0 = simplified[t], i1 = simplified[t + 1], i2 = simplified[t + 2];
            if (i0 == i1 || i1 == i2 || i0 == i2)
                continue;
            indices.insert(indices.end(), {i0, i1, i2});
            faceMaterial.push_back(material);
        }
    }

    // Only the vertices the triangles still use.
    std::vector<uint32_t> remap(uvs.size(), ~0u);
    std::vector<glm::dvec3> points;
    std::vector<glm::vec2> pointUv;
    for (uint32_t& i : indices)
    {
        if (remap[i] == ~0u)
        {
            remap[i] = uint32_t(points.size());
            points.emplace_back(positions[i * 3], positions[i * 3 + 1], positions[i * 3 + 2]);
            pointUv.push_back(uvs[i]);
        }
        i = remap[i];
    }
    const std::vector<Index> sizes(indices.size() / 3, 3);
    const std::vector<Index> faceIndices(indices.begin(), indices.end());
    Mesh out = Mesh::fromPolygons(points, sizes, faceIndices);
    out.materialNames() = mesh.materialNames();
    if (!mats.empty())
    {
        std::span<int32_t> m = out.faceAttrs().getOrAdd<int32_t>(attr::kMaterial);
        Index k = 0;
        for (Index f = 0; f < out.faceCapacity() && k < faceMaterial.size(); ++f)
            if (out.faceValid(f))
                m[f] = faceMaterial[k++];
    }
    if (!uvName.empty())
    {
        std::span<glm::vec2> u = out.cornerAttrs().getOrAdd<glm::vec2>(uvName);
        for (Index c = 0; c < out.cornerCapacity(); ++c)
            if (out.cornerValid(c))
                u[c] = pointUv[out.cornerPoint(c)];
    }
    return out;
}
} // namespace lila::geo
