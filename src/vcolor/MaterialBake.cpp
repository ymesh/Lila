#include "vcolor/MaterialBake.h"

#include "bake/BakeInputs.h"
#include "bake/MapMath.h"
#include "bake/Maps.h"
#include "bake/MapsInternal.h"
#include "core/Profile.h"
#include "geo/Attribute.h"
#include "scene/Graph.h"
#include "scene/Materials.h"

#include <tbb/parallel_for.h>

#include <algorithm>
#include <cmath>
#include <map>

namespace lila::vcolor
{
namespace
{
struct Slot
{
    bake::MaterialInput material;
    std::shared_ptr<const bake::TextureSampler> map;
    int channel = 0;
    bool srgb = false;
};

const char* transferName(MaterialMap m)
{
    switch (m)
    {
    case MaterialMap::BaseColor: return "baseColor";
    case MaterialMap::Roughness: return "roughness";
    case MaterialMap::Metallic: return "metallic";
    case MaterialMap::Emissive: return "emissive";
    case MaterialMap::Opacity: return "materialOpacity";
    }
    return "";
}

Slot prepareSlot(scene::Graph& g, const std::string& name, MaterialMap map, bool hasUvs, bake::TextureCache& cache, std::vector<std::string>& warnings)
{
    Slot s;
    s.material = bake::materialInput(g, name);
    if (!s.material.found && name != scene::materials::kDefaultSlot)
        warnings.push_back("no material named " + name + ": used the default material");
    const bake::TransferSource ts = bake::transferSource(s.material, transferName(map));
    if (ts.texture.empty() && ts.fallback.empty())
        return s;
    if (!hasUvs)
    {
        warnings.push_back(name + ": the mesh has no UVs to read its textures with, used the material's constants");
        return s;
    }
    s.map = cache.get(ts.texture);
    s.channel = ts.channel;
    s.srgb = ts.srgb;
    if (!s.map && !ts.fallback.empty())
    {
        s.map = cache.get(ts.fallback);
        s.channel = ts.fallbackChannel;
        s.srgb = ts.fallbackSrgb;
    }
    return s;
}

glm::vec4 sampleSlot(const Slot& s, MaterialMap map, const glm::vec2& uv)
{
    const bake::MaterialInput& m = s.material;
    const glm::vec4 t = s.map ? s.map->sample(uv) : glm::vec4(1.0f);
    const glm::vec3 linear = s.srgb ? bake::mapmath::srgbToLinear(glm::vec3(t)) : glm::vec3(t);
    switch (map)
    {
    case MaterialMap::BaseColor: return glm::vec4(s.map ? linear : m.baseColor, 1.0f);
    case MaterialMap::Roughness: return glm::vec4(s.map ? linear[s.channel] : m.roughness);
    case MaterialMap::Metallic: return glm::vec4(s.map ? linear[s.channel] : m.metallic);
    case MaterialMap::Emissive: return glm::vec4((s.map ? linear : m.emissive) * m.emissiveIntensity, 1.0f);
    case MaterialMap::Opacity: return glm::vec4(m.blendMode == 0 ? 1.0f : std::clamp(m.opacity * (s.map ? t.a : 1.0f), 0.0f, 1.0f));
    }
    return glm::vec4(1.0f);
}

template <class V> V quadPoint(const V& p, const V& a, const V& c, const V& b, float s, float t)
{
    return p * ((1.0f - s) * (1.0f - t)) + a * (s * (1.0f - t)) + c * (s * t) + b * ((1.0f - s) * t);
}

double quadArea(const glm::dvec3& p, const glm::dvec3& a, const glm::dvec3& c, const glm::dvec3& b)
{
    return 0.5 * (glm::length(glm::cross(a - p, c - p)) + glm::length(glm::cross(c - p, b - p)));
}
} // namespace

std::optional<MaterialMap> materialMapFromName(std::string_view n)
{
    if (n == "baseColor")
        return MaterialMap::BaseColor;
    if (n == "roughness")
        return MaterialMap::Roughness;
    if (n == "metallic")
        return MaterialMap::Metallic;
    if (n == "emissive")
        return MaterialMap::Emissive;
    if (n == "opacity")
        return MaterialMap::Opacity;
    return std::nullopt;
}

std::optional<MaterialSplit> materialSplitFromName(std::string_view n)
{
    if (n == "material")
        return MaterialSplit::Material;
    if (n == "none")
        return MaterialSplit::None;
    if (n == "faces")
        return MaterialSplit::Faces;
    return std::nullopt;
}

std::vector<glm::vec4> materialCorners(scene::Graph& g, const geo::Mesh& mesh, const MaterialBakeOptions& o, std::vector<std::string>& warnings)
{
    LILA_ZONE();

    const std::string uvName = geo::attr::uvName(o.uvSet);
    const bool hasUvs = mesh.cornerAttrs().has(uvName);
    const std::span<const glm::vec2> uvs = hasUvs ? mesh.cornerAttrs().get<glm::vec2>(uvName) : std::span<const glm::vec2>();
    const std::span<const int32_t> faceIds =
        mesh.faceAttrs().has(geo::attr::kMaterial) ? mesh.faceAttrs().get<int32_t>(geo::attr::kMaterial) : std::span<const int32_t>();

    // Slots by id, -1 (no attribute) being the mesh's first slot.
    std::map<int32_t, Slot> slots;
    bake::TextureCache cache;
    for (geo::Index f = 0; f < mesh.faceCapacity(); ++f)
        if (mesh.faceValid(f))
        {
            const int32_t id = f < faceIds.size() ? faceIds[f] : -1;
            if (!slots.contains(id))
            {
                const std::string name = id >= 0 ? scene::materials::slotName(mesh, id)
                                         : mesh.materialNames().empty() ? scene::materials::kDefaultSlot
                                                                        : mesh.materialNames()[0];
                slots.emplace(id, prepareSlot(g, name, o.map, hasUvs, cache, warnings));
            }
        }
    warnings.insert(warnings.end(), cache.warnings.begin(), cache.warnings.end());

    const size_t corners = mesh.cornerCapacity();
    std::vector<glm::vec4> region(corners, glm::vec4(1.0f));
    std::vector<double> weight(corners, 0.0);
    std::vector<int32_t> cornerSlot(corners, -1);
    const int maxSamples = std::clamp(o.maxSamples, 1, 64);

    std::vector<geo::Index> faces;
    for (geo::Index f = 0; f < mesh.faceCapacity(); ++f)
        if (mesh.faceValid(f))
            faces.push_back(f);
    tbb::parallel_for(size_t(0), faces.size(), [&](size_t fi) {
        const geo::Index f = faces[fi];
        const int32_t id = f < faceIds.size() ? faceIds[f] : -1;
        const Slot& slot = slots.at(id);
        const std::vector<geo::Index> fc = mesh.faceCorners(f);
        const size_t n = fc.size();
        glm::dvec3 centre(0.0);
        glm::vec2 uvCentre(0.0f);
        for (geo::Index c : fc)
        {
            centre += mesh.position(mesh.cornerPoint(c));
            if (hasUvs)
                uvCentre += uvs[c];
        }
        centre /= double(n);
        uvCentre /= float(n);
        for (size_t i = 0; i < n; ++i)
        {
            const geo::Index c = fc[i], next = fc[(i + 1) % n], prev = fc[(i + n - 1) % n];
            cornerSlot[c] = id;
            const glm::dvec3 p = mesh.position(mesh.cornerPoint(c));
            weight[c] = quadArea(p, (p + mesh.position(mesh.cornerPoint(next))) * 0.5, centre, (p + mesh.position(mesh.cornerPoint(prev))) * 0.5);
            if (!slot.map)
            {
                region[c] = sampleSlot(slot, o.map, glm::vec2(0.0f));
                continue;
            }
            // The corner's quarter of the face in UV space: the corner, its edges' midpoints and the face's centre.
            const glm::vec2 up = uvs[c], ua = (up + uvs[next]) * 0.5f, ub = (up + uvs[prev]) * 0.5f;
            const glm::vec2 d1 = uvCentre - up, d2 = ub - ua;
            const float texels = 0.5f * std::abs(d1.x * d2.y - d1.y * d2.x) * float(slot.map->width) * float(slot.map->height);
            const int steps = std::clamp(int(std::ceil(std::sqrt(texels))), 1, maxSamples);
            glm::vec4 sum(0.0f);
            for (int y = 0; y < steps; ++y)
                for (int x = 0; x < steps; ++x)
                    sum += sampleSlot(slot, o.map, quadPoint(up, ua, uvCentre, ub, (float(x) + 0.5f) / float(steps), (float(y) + 0.5f) / float(steps)));
            region[c] = sum / float(steps * steps);
        }
    });

    if (o.split == MaterialSplit::Faces)
        return region;

    std::vector<glm::vec4> out = region;
    tbb::parallel_for(geo::Index(0), mesh.pointCapacity(), [&](geo::Index p) {
        if (!mesh.pointValid(p))
            return;
        // Corners grouped by the slot they share a colour within; one group when nothing splits.
        std::vector<std::pair<int32_t, std::pair<glm::dvec4, double>>> groups;
        mesh.forEachPointCorner(p, [&](geo::Index c) {
            const int32_t key = o.split == MaterialSplit::Material ? cornerSlot[c] : 0;
            auto it = std::ranges::find_if(groups, [&](const auto& gp) { return gp.first == key; });
            if (it == groups.end())
                it = groups.insert(groups.end(), {key, {glm::dvec4(0.0), 0.0}});
            const double w = std::max(weight[c], 1e-12);
            it->second.first += glm::dvec4(region[c]) * w;
            it->second.second += w;
        });
        mesh.forEachPointCorner(p, [&](geo::Index c) {
            const int32_t key = o.split == MaterialSplit::Material ? cornerSlot[c] : 0;
            const auto it = std::ranges::find_if(groups, [&](const auto& gp) { return gp.first == key; });
            out[c] = glm::vec4(it->second.first / it->second.second);
        });
    });
    return out;
}
} // namespace lila::vcolor
