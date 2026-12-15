#include "render/TextureStreaming.h"

#include "core/PrefStore.h"
#include "core/Log.h"
#include "core/Profile.h"
#include "render/Compute.h"
#include "render/Renderer.h"
#include "render/FrameState.h"

#include <glm/gtc/matrix_access.hpp>

#include <algorithm>
#include <mutex>
#include <cmath>
#include <unordered_set>

namespace lila::render::streaming
{
size_t residentBytes(const TextureImage& t, int level)
{
    if (!t.stream)
        return 0;
    size_t bytes = 0;
    int w = t.width, h = t.height;
    for (int l = 0; l < t.stream->mipLevels; ++l, w = std::max(1, w / 2), h = std::max(1, h / 2))
        if (l >= level)
            bytes += dds::levelBytes(t.stream->format, w, h);
    return bytes;
}

int tailLevel(const TextureImage& t, int size)
{
    if (!t.stream)
        return 0;
    int level = 0;
    for (int w = t.width, h = t.height; std::max(w, h) > size && level + 1 < t.stream->mipLevels; w = std::max(1, w / 2), h = std::max(1, h / 2))
        ++level;
    return level;
}

Loaded read(const TextureImage& t, int level)
{
    LILA_ZONE_N("streaming::read");
    Loaded out;
    out.key = t.key;
    out.level = level;
    if (t.stream)
        out.ok = dds::readLevels(t.stream->file, out.file, level) && out.file.format == t.stream->format && out.file.width == t.width &&
                 out.file.height == t.height;
    return out;
}

int levelFor(double texelsPerPixel)
{
    if (!(texelsPerPixel > 1.0))
        return 0;
    return int(std::floor(std::log2(texelsPerPixel)));
}

float uvDensity(const RenderMesh& mesh)
{
    const auto& v = mesh.vertices;
    const auto& idx = mesh.indices;
    if (v.empty() || idx.size() < 3)
        return 0.0f;
    // A sample of triangles is plenty for an average, and keeps dense meshes cheap.
    const size_t tris = idx.size() / 3, step = std::max<size_t>(1, tris / 4096);
    double uvArea = 0.0, area = 0.0;
    for (size_t t = 0; t < tris; t += step)
    {
        const uint32_t a = idx[t * 3], b = idx[t * 3 + 1], c = idx[t * 3 + 2];
        if (a >= v.size() || b >= v.size() || c >= v.size())
            continue;
        area += 0.5 * double(glm::length(glm::cross(v[b].pos - v[a].pos, v[c].pos - v[a].pos)));
        const glm::vec2 e1 = v[b].uv - v[a].uv, e2 = v[c].uv - v[a].uv;
        uvArea += 0.5 * std::abs(double(e1.x * e2.y - e1.y * e2.x));
    }
    if (area <= 0.0 || uvArea <= 0.0)
        return 0.0f;
    return float(std::sqrt(uvArea / area));
}

namespace
{
/** The six planes of a view-projection's frustum (reversed-Z, infinite far: the far plane never culls). */
struct Frustum
{
    std::array<glm::dvec4, 5> planes;

    explicit Frustum(const glm::dmat4& m)
    {
        const glm::dvec4 r0 = glm::row(m, 0), r1 = glm::row(m, 1), r2 = glm::row(m, 2), r3 = glm::row(m, 3);
        planes = {r3 + r0, r3 - r0, r3 + r1, r3 - r1, r3 - r2};
        for (glm::dvec4& p : planes)
        {
            const double len = glm::length(glm::dvec3(p));
            if (len > 0.0)
                p /= len;
        }
    }

    bool sees(const glm::dvec3& c, double r) const
    {
        for (const glm::dvec4& p : planes)
            if (glm::dot(glm::dvec3(p), c) + p.w < -r)
                return false;
        return true;
    }
};

double maxScale(const glm::dmat4& m)
{
    return std::sqrt(std::max({glm::dot(glm::dvec3(m[0]), glm::dvec3(m[0])), glm::dot(glm::dvec3(m[1]), glm::dvec3(m[1])),
                               glm::dot(glm::dvec3(m[2]), glm::dvec3(m[2]))}));
}

void eachStreamed(const TexturePtr& t, const std::function<void(const TexturePtr&)>& fn)
{
    if (!t)
        return;
    if (t->isUdimSet())
    {
        for (const UdimTile& tile : t->tiles)
            if (tile.image && tile.image->stream)
                fn(tile.image);
        return;
    }
    if (t->stream)
        fn(t);
}
} // namespace

void neededDensity(const FrameState& s, int viewportHeight, std::unordered_map<uint64_t, float>& uvDensityCache,
                   const std::function<void(const TexturePtr&, double uvPerPixel)>& visit)
{
    LILA_ZONE_N("streaming::neededDensity");
    const glm::dmat4 viewProj = s.proj * s.view;
    const Frustum frustum(viewProj);
    const glm::dvec3 eye = glm::dvec3(glm::inverse(s.view)[3]);
    const bool ortho = s.proj[3][3] == 1.0;
    // Vulkan's projection flips Y, so [1][1] is negative.
    const double focal = std::max(std::abs(s.proj[1][1]), 1e-9) * 0.5 * double(std::max(viewportHeight, 1));
    std::unordered_set<uint64_t> live;
    for (const MeshDraw& d : s.meshes)
    {
        if (!(d.flags & DrawShaded) || d.materials.empty() || !d.mesh)
            continue;
        bool any = false;
        for (const Material& mat : d.materials)
            for (const TexturePtr* t : {&mat.baseColorMap, &mat.normalMap, &mat.ormMap, &mat.emissiveMap})
                if (*t && ((*t)->stream || (*t)->isUdimSet()))
                    any = true;
        if (!any)
            continue;
        const RenderMesh& mesh = *d.mesh;
        auto [it, added] = uvDensityCache.try_emplace(mesh.key, 0.0f);
        if (added)
            it->second = uvDensity(mesh);
        live.insert(mesh.key);
        const glm::dvec3 lo(mesh.boundsMin), hi(mesh.boundsMax);
        const glm::dvec3 centre = (lo + hi) * 0.5;
        const double radius = glm::length(hi - lo) * 0.5;
        // Without UVs or area, assume the UV square spans the mesh once.
        const double density = it->second > 0.0f ? double(it->second) : 1.0 / std::max(radius * 2.0, 1e-6);
        double nearest = -1.0;
        auto place = [&](const glm::dmat4& m) {
            const double sc = maxScale(m);
            // The view is rebased on the eye (camera-relative rendering) while draws keep world positions.
            const glm::dvec3 c = glm::dvec3(m * glm::dvec4(centre, 1.0)) - s.renderOrigin;
            const double r = radius * sc;
            if (!frustum.sees(c, r))
                return;
            const double dist = ortho ? 1.0 : std::max(glm::length(c - eye) - r, 1e-3);
            // Density per pixel: UV units over a pixel's world size at that distance.
            const double uvPerPixel = density / std::max(sc, 1e-9) * (ortho ? 1.0 / focal : dist / focal);
            if (nearest < 0.0 || uvPerPixel < nearest)
                nearest = uvPerPixel;
        };
        if (d.instances && !d.instances->empty())
        {
            const auto& inst = *d.instances;
            const size_t step = std::max<size_t>(1, inst.size() / 4096);
            for (size_t i = 0; i < inst.size(); i += step)
                place(d.world * glm::dmat4(inst[i]));
        }
        else
            place(d.world);
        if (nearest < 0.0)
            continue;
        for (const Material& mat : d.materials)
            for (const TexturePtr* t : {&mat.baseColorMap, &mat.normalMap, &mat.ormMap, &mat.emissiveMap})
                eachStreamed(*t, [&](const TexturePtr& tex) { visit(tex, nearest); });
    }
    // Terrains: paint layers repeat every `tiling` cm, the material spans the grid once.
    static std::unordered_map<const void*, std::pair<float, float>> heightRanges;
    std::unordered_set<const void*> liveHeights;
    for (const HeightfieldDraw& d : s.heightfields)
    {
        if (!(d.flags & DrawShaded) || !d.heights || d.nx < 2 || d.nz < 2)
            continue;
        auto [range, added] = heightRanges.try_emplace(d.heights.get(), 0.0f, 0.0f);
        if (added && !d.heights->empty())
        {
            const auto [lo, hi] = std::minmax_element(d.heights->begin(), d.heights->end());
            range->second = {*lo, *hi};
        }
        liveHeights.insert(d.heights.get());
        const double w = double(d.nx - 1) * d.cell, depth = double(d.nz - 1) * d.cell;
        const glm::dvec3 lo(d.origin.x, range->second.first, d.origin.y), hi(d.origin.x + w, range->second.second, d.origin.y + depth);
        const double sc = maxScale(d.world);
        const glm::dvec3 c = glm::dvec3(d.world * glm::dvec4((lo + hi) * 0.5, 1.0)) - s.renderOrigin;
        if (!frustum.sees(c, glm::length(hi - lo) * 0.5 * sc))
            continue;
        // The nearest point of the terrain's box to the eye.
        const glm::dvec3 eyeLocal = glm::dvec3(glm::inverse(d.world) * glm::dvec4(eye + s.renderOrigin, 1.0));
        const glm::dvec3 closest = glm::clamp(eyeLocal, lo, hi);
        const double dist = ortho ? 1.0 : std::max(glm::length(eyeLocal - closest) * sc, 1e-3);
        const double worldPerPixel = ortho ? 1.0 / focal : dist / focal;
        for (const HeightfieldLayer& l : d.layers)
            for (const TexturePtr* t : {&l.baseColorMap, &l.normalMap})
                eachStreamed(*t, [&](const TexturePtr& tex) { visit(tex, worldPerPixel / std::max(double(l.tiling) * sc, 1e-6)); });
        for (const Material& mat : d.materials)
            for (const TexturePtr* t : {&mat.baseColorMap, &mat.normalMap, &mat.ormMap, &mat.emissiveMap})
                eachStreamed(*t, [&](const TexturePtr& tex) { visit(tex, worldPerPixel / std::max(std::max(w, depth) * sc, 1e-6)); });
    }
    // Image planes: the image's UV span over the pixels its edges cover on screen.
    const double heightPx = double(std::max(viewportHeight, 1));
    const double widthPx = heightPx * std::abs(s.proj[1][1] / std::max(std::abs(s.proj[0][0]), 1e-9));
    for (const ImagePlaneDraw& p : s.imagePlanes)
    {
        if (!p.image || !p.image->stream)
            continue;
        glm::dvec2 px[4];
        bool behind = false;
        for (int k = 0; k < 4; ++k)
        {
            glm::dvec2 ndc(p.corners[k]);
            if (!p.screen)
            {
                const glm::dvec4 clip = viewProj * glm::dvec4(p.corners[k] - s.renderOrigin, 1.0);
                if (clip.w <= 1e-9)
                {
                    behind = true;
                    break;
                }
                ndc = glm::dvec2(clip) / clip.w;
            }
            px[k] = (ndc * 0.5 + 0.5) * glm::dvec2(widthPx, heightPx);
        }
        const double across = behind ? 1e9 : std::max(glm::length(px[1] - px[0]), glm::length(px[2] - px[3]));
        const double down = behind ? 1e9 : std::max(glm::length(px[3] - px[0]), glm::length(px[2] - px[1]));
        const double uvPerPixel = std::max(std::abs(double(p.uv.z - p.uv.x)) / std::max(across, 1e-3), std::abs(double(p.uv.w - p.uv.y)) / std::max(down, 1e-3));
        visit(p.image, uvPerPixel);
    }
    if (heightRanges.size() > liveHeights.size() + 64)
        std::erase_if(heightRanges, [&](const auto& e) { return !liveHeights.contains(e.first); });

    // Meshes no longer drawn take their entries with them.
    if (uvDensityCache.size() > live.size() * 2 + 1024)
        std::erase_if(uvDensityCache, [&](const auto& e) { return !live.contains(e.first); });
}

namespace
{
/** Push constants of bc_encode.slang. */
struct EncodePush
{
    VkDeviceAddress src, dst;
    uint32_t width, height, blocksX, blocksY, format, perceptual;
};

/** Encodes one level with bc_encode.slang on the render thread; false when the renderer isn't running or the GPU fails. */
bool gpuEncode(dds::Format f, int width, int height, const uint8_t* rgba, bool srgb, std::vector<uint8_t>& out)
{
    if (!PrefStore::get().value<bool>("general", "/texture/gpuCompress", true))
        return false;
    Renderer& r = Renderer::get();
    if (!r.running())
        return false;
    const uint32_t format = f == dds::Format::BC1 ? 0 : f == dds::Format::BC4 ? 1 : f == dds::Format::BC5 ? 2 : 3;
    const uint32_t bx = uint32_t((width + 3) / 4), by = uint32_t((height + 3) / 4);
    const size_t bytes = size_t(bx) * by * size_t(dds::blockBytes(f));
    bool ok = false;
    try
    {
        r.runTask([&](VulkanContext& vk) {
             LILA_ZONE_N("streaming::gpuEncode");
             static std::vector<uint32_t> code;
             static uint64_t hash = 0;
             static VkPipelineLayout layout = VK_NULL_HANDLE;
             constexpr VkShaderStageFlags kStage = VK_SHADER_STAGE_COMPUTE_BIT;
             if (code.empty())
             {
                 code = compute::loadSpirv("bc_encode.spv");
                 if (code.empty())
                     return true;
                 hash = compute::spirvHash(code);
             }
             if (!layout)
                 layout = compute::pipelineLayout(vk, sizeof(EncodePush), kStage);
             VkPipeline pipeline = compute::sharedPipelines().get(vk, layout, compute::layoutKey(sizeof(EncodePush), kStage), code, hash, "bcEncodeCS");
             compute::Buffer src = compute::hostBuffer(vk, rgba, size_t(width) * size_t(height) * 4);
             compute::Buffer dst = compute::makeBuffer(vk, bytes, 0, compute::Host::Read);
             static compute::Submitter submitter;
             if (!submitter.cmd)
                 submitter.init(vk);
             submitter.run(vk, [&](VkCommandBuffer cmd) {
                 vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
                 EncodePush push{src.address, dst.address, uint32_t(width), uint32_t(height), bx, by, format, srgb ? 1u : 0u};
                 vkCmdPushConstants(cmd, layout, kStage, 0, sizeof(push), &push);
                 vkCmdDispatch(cmd, (bx * by + 63) / 64, 1, 1);
             });
             compute::invalidate(vk, dst);
             out.assign(static_cast<const uint8_t*>(dst.mapped), static_cast<const uint8_t*>(dst.mapped) + bytes);
             compute::destroy(vk, src);
             compute::destroy(vk, dst);
             ok = true;
             return true;
         }).get();
    }
    catch (const std::exception& e)
    {
        static std::once_flag warned;
        std::call_once(warned, [&] { log::warn("textures: GPU compression failed ({}), so textures compress on the CPU", e.what()); });
        return false;
    }
    return ok;
}
} // namespace

void installGpuEncoder()
{
    static std::once_flag once;
    std::call_once(once, [] { dds::setBlockEncoder(gpuEncode); });
}

Loader::Loader()
{
    for (int i = 0; i < 2; ++i)
        mThreads.emplace_back([this] { run(); });
}

Loader::~Loader()
{
    {
        std::scoped_lock lock(mMutex);
        mStop = true;
    }
    mWake.notify_all();
    for (std::thread& t : mThreads)
        t.join();
}

void Loader::request(const TexturePtr& t, int level)
{
    {
        std::scoped_lock lock(mMutex);
        for (auto& q : mQueue)
            if (q.first->key == t->key)
            {
                q.second = level;
                return;
            }
        mQueue.emplace_back(t, level);
    }
    mWake.notify_one();
}

std::vector<Loaded> Loader::take()
{
    std::scoped_lock lock(mMutex);
    return std::exchange(mDone, {});
}

size_t Loader::pending() const
{
    std::scoped_lock lock(mMutex);
    return mQueue.size() + mRunning + mDone.size();
}

void Loader::run()
{
    for (;;)
    {
        std::pair<TexturePtr, int> job;
        {
            std::unique_lock lock(mMutex);
            mWake.wait(lock, [&] { return mStop || !mQueue.empty(); });
            if (mStop)
                return;
            job = std::move(mQueue.front());
            mQueue.pop_front();
            ++mRunning;
        }
        Loaded l = read(*job.first, job.second);
        std::scoped_lock lock(mMutex);
        --mRunning;
        mDone.push_back(std::move(l));
    }
}
} // namespace lila::render::streaming
