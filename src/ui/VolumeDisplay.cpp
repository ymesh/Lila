#include "ui/VolumeDisplay.h"
#include "scene/MeshPaging.h"
#include "ui/MaterialDraw.h"

#include <tuple>

#include "core/Log.h"
#include "core/Profile.h"
#include "geo/Mesh.h"
#include "gn/Volume.h"
#include "render/FrameState.h"
#include "scene/Graph.h"
#include "scene/Materials.h"
#include "scene/MeshNodes.h"
#include "scene/SceneIndex.h"
#include "scene/Transform.h"

#include <glm/gtc/matrix_transform.hpp>

#include <tbb/parallel_for.h>

#include <algorithm>
#include <map>
#include <mutex>
#include <unordered_map>

namespace lila::ui::volumeDisplay
{
namespace
{
using namespace scene::material;

/** Voxels across the longest side of a grid the renderer takes; denser grids are averaged down. */
constexpr int kMaxCells = 160;

const scene::Node* volumeMaterial(const geo::Mesh& mesh)
{
    scene::Graph& g = scene::Graph::current();
    for (const std::string& slot : mesh.materialNames())
        if (const scene::Node* m = scene::materials::find(g, slot); m && m->as<int64_t>(kShadingModel) == int64_t(ShadingModel::Volume))
            return m;
    return nullptr;
}

/** A grid as the renderer takes it: density values no more than kMaxCells across, averaged down by whole voxels. */
struct Grid
{
    glm::dmat4 indexToWorld{1.0};
    glm::ivec3 dims{0};
    std::shared_ptr<const std::vector<float>> values;
    float peak = 0.0f;
};

Grid reduce(const gn::Volume& v)
{
    Grid out;
    out.indexToWorld = v.indexToWorld;
    auto values = std::make_shared<std::vector<float>>();
    out.dims = reduceGrid(v.dims, v.values.data(), nullptr, out.indexToWorld, *values, nullptr, out.peak);
    out.values = std::move(values);
    return out;
}

/** A volume as a renderer grid, kept while the volume lives. */
Grid gridOf(const std::shared_ptr<const gn::Volume>& v)
{
    static std::mutex mutex;
    static std::map<const gn::Volume*, std::pair<std::weak_ptr<const gn::Volume>, Grid>> cache;
    std::lock_guard lock(mutex);
    std::erase_if(cache, [](const auto& e) { return e.second.first.expired(); });
    if (auto it = cache.find(v.get()); it != cache.end())
        return it->second.second;
    LILA_ZONE_N("Volume grid");
    Grid g = reduce(*v);
    cache[v.get()] = {v, g};
    return g;
}
} // namespace

glm::ivec3 reduceGrid(const glm::ivec3& dims, const float* values, const float* heat, glm::dmat4& indexToWorld,
                      std::vector<float>& outValues, std::vector<float>* outHeat, float& peak)
{
    peak = 0.0f;
    const int longest = std::max({dims.x, dims.y, dims.z});
    const int step = std::max(1, (longest + kMaxCells - 1) / kMaxCells);
    const glm::ivec3 rd = (dims + step - 1) / step;
    const size_t count = size_t(rd.x) * rd.y * rd.z;
    outValues.assign(count, 0.0f);
    if (outHeat)
        outHeat->assign(heat ? count : 0, 0.0f);
    std::vector<float> peaks(size_t(rd.z), 0.0f);
    tbb::parallel_for(0, rd.z, [&](int k) {
        for (int j = 0; j < rd.y; ++j)
            for (int i = 0; i < rd.x; ++i)
            {
                double sum = 0.0, heatSum = 0.0;
                int n = 0;
                for (int c = 0; c < step; ++c)
                    for (int b = 0; b < step; ++b)
                        for (int a = 0; a < step; ++a)
                        {
                            const int x = i * step + a, y = j * step + b, z = k * step + c;
                            if (x >= dims.x || y >= dims.y || z >= dims.z)
                                continue;
                            const size_t src = size_t(x) + size_t(dims.x) * (size_t(y) + size_t(dims.y) * z);
                            sum += std::max(values[src], 0.0f);
                            if (heat)
                                heatSum += std::max(heat[src], 0.0f);
                            ++n;
                        }
                const size_t dst = size_t(i) + size_t(rd.x) * (size_t(j) + size_t(rd.y) * k);
                const float d = n ? float(sum / n) : 0.0f;
                outValues[dst] = d;
                if (outHeat && heat)
                    (*outHeat)[dst] = n ? float(heatSum / n) : 0.0f;
                peaks[size_t(k)] = std::max(peaks[size_t(k)], d);
            }
    });
    for (float p : peaks)
        peak = std::max(peak, p);
    // Averaged voxel (i, j, k) is centred between the first and last source voxels it covers.
    const double offset = 0.5 * double(step - 1);
    indexToWorld = indexToWorld * glm::translate(glm::dmat4(1.0), glm::dvec3(offset)) * glm::scale(glm::dmat4(1.0), glm::dvec3(step));
    return rd;
}

Registry<Provider>& providers()
{
    static Registry<Provider> r;
    return r;
}

bool isVolumeMesh(const geo::Mesh& mesh)
{
    return volumeMaterial(mesh) != nullptr;
}

void apply(render::FrameState& s)
{
    LILA_ZONE();
    s.volumes.clear();
    scene::Graph& g = scene::Graph::current();
    const scene::sceneIndex::Hierarchy& hierarchy = scene::sceneIndex::hierarchy(g, true);
    // Material slot name to its volume material (or none), looked up once a frame: many meshes share few materials.
    std::unordered_map<std::string, const scene::Node*> volumeBySlot;
    auto volumeOf = [&](const geo::Mesh& mesh) -> const scene::Node* {
        for (const std::string& slot : mesh.materialNames())
        {
            auto it = volumeBySlot.find(slot);
            if (it == volumeBySlot.end())
            {
                const scene::Node* m = scene::materials::find(g, slot);
                it = volumeBySlot.emplace(slot, m && m->as<int64_t>(kShadingModel) == int64_t(ShadingModel::Volume) ? m : nullptr).first;
            }
            if (it->second)
                return it->second;
        }
        return nullptr;
    };
    // The meshes with a volume material, found again only when the scene is edited, a mesh is read in or a
    // material changes: scanning every mesh each frame costs a busy scene milliseconds.
    static std::vector<scene::NodeId> candidates;
    static std::tuple<const scene::Graph*, uint64_t, uint64_t, uint64_t> scannedAt{};
    if (const auto key = std::tuple{&g, g.editVersion(), scene::paging::version(), materialsEpoch()}; key != scannedAt)
    {
        scannedAt = key;
        candidates.clear();
        for (const scene::Node* n : scene::sceneIndex::ofType(g, "mesh"))
        {
            // A mesh still on disk shows its volume once the viewport has read it in.
            if (scene::paging::pagedOut(*n, scene::MeshNode::kOutMesh))
                continue;
            if (const scene::MeshPtr& mesh = n->as<scene::MeshPtr>(scene::MeshNode::kOutMesh); mesh && volumeOf(*mesh))
                candidates.push_back(n->id());
        }
    }
    for (scene::NodeId id : candidates)
    {
        const scene::Node* n = g.node(id);
        if (!n || !hierarchy.visible(id) || scene::paging::pagedOut(*n, scene::MeshNode::kOutMesh))
            continue;
        const scene::MeshPtr mesh = n->as<scene::MeshPtr>(scene::MeshNode::kOutMesh);
        const scene::Node* material = mesh ? volumeOf(*mesh) : nullptr;
        if (!material)
            continue;
        if (s.volumes.size() >= render::kMaxVolumes)
        {
            log::warn("volume: only the first {} volumes draw", render::kMaxVolumes);
            break;
        }
        const std::shared_ptr<const gn::Volume> volume = gn::meshVolume(g, n->id());
        if (!volume)
            continue;
        const Grid gr = gridOf(volume);
        if (!gr.values || gr.peak <= 0.0f)
            continue;
        render::VolumeDraw d;
        d.indexToWorld = n->as<glm::dmat4>(scene::Transform::kWorldMatrix) * gr.indexToWorld;
        d.dims = gr.dims;
        d.values = gr.values;
        d.peak = gr.peak;
        d.density = float(material->as<double>(kVolumeDensity)) * 0.01f;
        d.scatter = glm::vec3(material->as<glm::dvec3>(kVolumeScatterColor));
        d.absorption = glm::vec3(material->as<glm::dvec3>(kVolumeAbsorptionColor));
        d.anisotropy = float(std::clamp(material->as<double>(kVolumeAnisotropy), -0.95, 0.95));
        d.emission = glm::vec3(material->as<glm::dvec3>(kVolumeEmissionColor)) * float(material->as<double>(kVolumeEmissionStrength));
        d.node = uint64_t(n->id());
        s.volumes.push_back(std::move(d));
    }
    for (Provider* p : providers().allInOrder())
    {
        if (!p->collect)
            continue;
        try
        {
            p->collect(s.volumes);
        }
        catch (const std::exception& e)
        {
            log::error("volume: {}", e.what());
        }
    }
    if (s.volumes.size() > render::kMaxVolumes)
    {
        log::warn("volume: only the first {} volumes draw", render::kMaxVolumes);
        s.volumes.resize(render::kMaxVolumes);
    }
}
} // namespace lila::ui::volumeDisplay
