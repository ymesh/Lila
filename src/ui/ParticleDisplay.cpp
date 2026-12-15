#include "ui/ParticleDisplay.h"

#include "core/Profile.h"
#include "gn/Gn.h"
#include "scene/Graph.h"
#include "scene/Modifiers.h"
#include "scene/Transform.h"

#include <tbb/parallel_for.h>

#include <algorithm>
#include <cmath>
#include <map>
#include <mutex>
#include <set>

namespace lila::ui::particleDisplay
{
namespace
{
/** Points per GPU chunk; a chunk spans the cloud's bounds, so its 16-bit positions resolve about 1 / 65535 of them. */
constexpr size_t kChunkPoints = size_t(1) << 20;

struct Packed
{
    std::weak_ptr<const geo::Mesh> source;
    std::vector<render::PointCloudDraw::Chunk> chunks;
    std::shared_ptr<const std::vector<render::LineVertex>> velocity;
    double velocityScale = 0.0;
};

std::map<scene::NodeId, Packed>& packs()
{
    static std::map<scene::NodeId, Packed> p;
    return p;
}

size_t gDrawn = 0, gPacks = 0;

uint32_t toByte(float linear)
{
    const float c = std::clamp(linear, 0.0f, 1.0f);
    const float s = c <= 0.0031308f ? c * 12.92f : 1.055f * std::pow(c, 1.0f / 2.4f) - 0.055f;
    return uint32_t(std::lround(s * 255.0f));
}

std::vector<render::PointCloudDraw::Chunk> pack(const geo::Mesh& m)
{
    LILA_ZONE();

    std::vector<render::PointCloudDraw::Chunk> out;
    const geo::Bounds b = m.bounds();
    if (!b.valid())
        return out;
    const double size = std::max({b.size().x, b.size().y, b.size().z, 1e-6});
    std::span<const glm::vec3> cd = m.pointAttrs().get<glm::vec3>("Cd");
    std::span<const glm::vec4> color = m.pointAttrs().get<glm::vec4>("color");
    std::span<const glm::dvec3> pos = m.positions();
    const size_t n = pos.size();
    for (size_t first = 0; first < n; first += kChunkPoints)
    {
        const size_t count = std::min(kChunkPoints, n - first);
        auto chunk = std::make_shared<render::PointChunk>();
        chunk->words.resize(count * 3);
        chunk->count = uint32_t(count);
        tbb::parallel_for(size_t(0), count, [&](size_t i) {
            const size_t k = first + i;
            const glm::dvec3 q = glm::clamp((pos[k] - b.min) / size, 0.0, 1.0) * 65535.0;
            glm::vec3 c(1.0f);
            if (k < cd.size())
                c = cd[k];
            else if (k < color.size())
                c = glm::vec3(color[k]);
            const uint32_t x = uint32_t(q.x + 0.5), y = uint32_t(q.y + 0.5), z = uint32_t(q.z + 0.5);
            chunk->words[i * 3] = x | (y << 16);
            chunk->words[i * 3 + 1] = z | (toByte(c.r) << 16) | (toByte(c.g) << 24);
            chunk->words[i * 3 + 2] = toByte(c.b) | (0xffffu << 16);
        });
        out.push_back({chunk, b.min, size});
    }
    ++gPacks;
    return out;
}

std::shared_ptr<const std::vector<render::LineVertex>> velocityLines(const geo::Mesh& m, double scale)
{
    auto lines = std::make_shared<std::vector<render::LineVertex>>();
    std::span<const glm::vec3> v = m.pointAttrs().get<glm::vec3>("v");
    std::span<const glm::vec3> cd = m.pointAttrs().get<glm::vec3>("Cd");
    std::span<const glm::dvec3> pos = m.positions();
    lines->resize(std::min(v.size(), pos.size()) * 2);
    tbb::parallel_for(size_t(0), lines->size() / 2, [&](size_t k) {
        const glm::vec4 c(k < cd.size() ? cd[k] : glm::vec3(1.0f), 1.0f);
        (*lines)[k * 2] = {pos[k], c};
        (*lines)[k * 2 + 1] = {pos[k] - glm::dvec3(v[k]) * scale, glm::vec4(glm::vec3(c), 0.0f)};
    });
    return lines;
}
} // namespace

void draw(render::FrameState& s, scene::Graph& g, const std::function<bool(scene::NodeId)>& shown, const std::function<glm::vec3(scene::NodeId)>& tint)
{
    LILA_ZONE();

    gDrawn = 0;
    std::map<scene::NodeId, Packed>& cache = packs();
    std::set<scene::NodeId> seen;
    for (const auto& [mod, geom] : gn::modifierGeometries())
    {
        if (!geom || !geom->points || geom->points->numPoints() == 0)
            continue;
        const std::vector<double>& mode = geom->detailValue("display.mode");
        if (!mode.empty() && mode[0] >= 1.5)
            continue; // hidden
        if (!mode.empty() && mode[0] >= 0.5)
            continue; // spheres: drawn as instances by the modifier
        const scene::NodeId mesh = scene::modifiers::meshOf(g, mod);
        scene::Node* n = mesh != scene::kNoNode ? g.node(mesh) : nullptr;
        if (!n || !shown(mesh))
            continue;
        // Only the last modifier of a stack shows.
        const std::vector<scene::NodeId> stack = scene::modifiers::stack(g, mesh);
        if (!stack.empty() && stack.back() != mod)
            continue;
        seen.insert(mod);
        Packed& p = cache[mod];
        if (p.source.expired() || p.source.lock() != geom->points)
        {
            p.source = geom->points;
            p.chunks = pack(*geom->points);
            p.velocity.reset();
        }
        const std::vector<double>& vel = geom->detailValue("display.velocity");
        const double velScale = vel.empty() ? 0.0 : vel[0];
        if (velScale > 0.0 && (!p.velocity || p.velocityScale != velScale))
        {
            p.velocity = velocityLines(*geom->points, velScale);
            p.velocityScale = velScale;
        }
        render::PointCloudDraw d;
        d.world = n->as<glm::dmat4>(scene::Transform::kWorldMatrix);
        const std::vector<double>& size = geom->detailValue("display.size");
        d.pointSize = float(size.empty() ? 3.0 : std::clamp(size[0], 0.5, 64.0));
        d.edl = 0.0f;
        d.colorMode = render::PointCloudDraw::Rgb;
        d.tint = tint(mesh);
        d.node = mesh;
        d.chunks = p.chunks;
        gDrawn += size_t(geom->points->numPoints());
        s.pointClouds.push_back(std::move(d));
        if (velScale > 0.0 && p.velocity)
        {
            const glm::dmat4 world = n->as<glm::dmat4>(scene::Transform::kWorldMatrix);
            s.lines.reserve(s.lines.size() + p.velocity->size());
            for (const render::LineVertex& lv : *p.velocity)
                s.lines.push_back({glm::dvec3(world * glm::dvec4(lv.pos, 1.0)), lv.color});
        }
    }
    std::erase_if(cache, [&](const auto& e) { return !seen.contains(e.first); });
}

std::pair<size_t, size_t> stats() { return {gDrawn, gPacks}; }
} // namespace lila::ui::particleDisplay
