#include "particles/ParticleCache.h"
#include "particles/Particles.h"

#include "core/ImageIO.h"
#include "core/Paths.h"
#include "core/Profile.h"
#include "gn/Gn.h"
#include "gn/Stateful.h"
#include "math/Unreal.h"
#include "ops/Command.h"
#include "scene/Anim.h"
#include "scene/Graph.h"
#include "scene/Modifiers.h"
#include "scene/Simulation.h"
#include "scene/Transform.h"

#include <glm/gtc/quaternion.hpp>

#include <algorithm>
#include <cmath>
#include <fstream>
#include <format>
#include <map>

namespace lila::particles
{
using json = nlohmann::json;

namespace
{
/** The last geometry nodes modifier on a mesh's stack, or kNoNode. */
scene::NodeId lastGnModifier(scene::Graph& g, scene::NodeId mesh)
{
    scene::NodeId found = scene::kNoNode;
    for (scene::NodeId m : scene::modifiers::stack(g, mesh))
        if (scene::Node* n = g.node(m); n && gn::groupOfModifier(g, *n))
            found = m;
    return found;
}

glm::dvec3 axes(const glm::dvec3& p, bool unreal)
{
    if (!unreal)
        return p;
    const math::Vector u = math::toUnreal(math::Vector(p));
    return {u.x, u.y, u.z};
}

glm::dvec4 axes(const glm::vec4& q, bool unreal)
{
    if (!unreal)
        return glm::dvec4(q);
    const math::Quat u = math::toUnreal(math::Quat(q.x, q.y, q.z, q.w));
    return {u.x, u.y, u.z, u.w};
}
} // namespace

Frames sampleFrames(scene::Graph& g, scene::NodeId mesh, int64_t first, int64_t last)
{
    LILA_ZONE();

    scene::Node* n = g.node(mesh);
    if (!n)
        throw std::invalid_argument("no such mesh");
    const scene::NodeId mod = lastGnModifier(g, mesh);
    if (mod == scene::kNoNode)
        throw std::invalid_argument(n->name() + " runs no geometry nodes modifier");
    if (last < first)
        throw std::invalid_argument("the last frame comes before the first");
    Frames out;
    out.first = first;
    out.fps = scene::sim::framesPerSecond();
    out.name = n->name();
    const double before = g.time();
    try
    {
        for (int64_t f = first; f <= last; ++f)
        {
            const double t = scene::anim::secondsOf(double(f));
            g.setTime(t, false);
            // The simulation publishes the frame's state after an evaluation; the next one shows it.
            for (int pass = 0; pass < 4; ++pass)
            {
                g.touch(mod);
                g.evaluate();
                if (gn::simulationStateReady(mod, t))
                    break;
            }
            g.evaluate();
            if (f == first)
                out.world = n->as<glm::dmat4>(scene::Transform::kWorldMatrix);
            gn::GeometryPtr geom = gn::modifierGeometry(mod);
            out.clouds.push_back(geom && geom->points ? geom->points : std::make_shared<const geo::Mesh>());
        }
    }
    catch (...)
    {
        g.setTime(before, false);
        throw;
    }
    g.setTime(before, false);
    return out;
}

TextureBake bakeTextures(const Frames& frames, const fs::path& folder, const std::string& name, bool unrealAxes)
{
    LILA_ZONE();

    TextureBake b;
    b.frames = int(frames.clouds.size());
    // World space: the owner's transform is part of the cache, so Unreal plays it at the origin.
    const glm::dmat4 world = frames.world;
    const glm::dquat turn = glm::quat_cast(glm::dmat3(world));
    auto place = [&](const glm::dvec3& p) { return axes(glm::dvec3(world * glm::dvec4(p, 1.0)), unrealAxes); };
    auto spin = [&](const glm::vec4& q) {
        const glm::dquat w = turn * glm::dquat(q.w, q.x, q.y, q.z);
        return axes(glm::vec4(float(w.x), float(w.y), float(w.z), float(w.w)), unrealAxes);
    };
    // Rows in id order, which is birth order: each id's first and last frame alive.
    std::map<int32_t, std::pair<int, int>> life;
    glm::dvec3 lo(1e300), hi(-1e300);
    double maxRadius = 0.0;
    for (int f = 0; f < b.frames; ++f)
    {
        const geo::Mesh& m = *frames.clouds[size_t(f)];
        std::span<const int32_t> ids = m.pointAttrs().get<int32_t>(attr::kId);
        std::span<const float> scale = m.pointAttrs().get<float>(attr::kScale);
        for (geo::Index p = 0; p < m.pointCapacity(); ++p)
        {
            if (!m.pointValid(p))
                continue;
            const int32_t id = p < ids.size() ? ids[p] : int32_t(p);
            auto [it, added] = life.try_emplace(id, f, f);
            it->second.second = f;
            const glm::dvec3 q = place(m.position(p));
            lo = glm::min(lo, q);
            hi = glm::max(hi, q);
            if (p < scale.size())
                maxRadius = std::max(maxRadius, double(scale[p]));
        }
    }
    if (life.empty())
    {
        lo = hi = glm::dvec3(0.0);
    }
    b.rows = int(life.size());
    b.rowsPerBlock = std::min(std::max(b.rows, 1), kMaxTextureRows);
    b.blocks = (std::max(b.rows, 1) + b.rowsPerBlock - 1) / b.rowsPerBlock;
    b.width = b.blocks * std::max(b.frames, 1);
    b.height = b.rowsPerBlock;
    if (b.width > kMaxTextureWidth)
        throw std::invalid_argument(std::format("{} particles over {} frames needs a {} pixel wide texture, past {}: bake a shorter range", b.rows,
                                                b.frames, b.width, kMaxTextureWidth));
    b.boundsMin = lo;
    b.boundsMax = hi;
    const glm::dvec3 size = glm::max(hi - lo, glm::dvec3(1e-6));
    std::map<int32_t, int> rowOf;
    {
        int r = 0;
        for (const auto& [id, span] : life)
            rowOf[id] = r++;
    }
    const size_t pixels = size_t(b.width) * size_t(b.height);
    std::vector<float> pos(pixels * 4, 0.0f), rot(pixels * 4, 0.0f), col(pixels * 4, 0.0f);
    for (size_t k = 0; k < pixels; ++k)
        rot[k * 4 + 3] = 1.0f;
    for (int f = 0; f < b.frames; ++f)
    {
        const geo::Mesh& m = *frames.clouds[size_t(f)];
        const geo::AttributeSet& a = m.pointAttrs();
        std::span<const int32_t> ids = a.get<int32_t>(attr::kId);
        std::span<const float> scale = a.get<float>(attr::kScale), alpha = a.get<float>(attr::kAlpha);
        std::span<const glm::vec4> orient = a.get<glm::vec4>(attr::kOrient);
        std::span<const glm::vec3> cd = a.get<glm::vec3>(attr::kColor);
        for (geo::Index p = 0; p < m.pointCapacity(); ++p)
        {
            if (!m.pointValid(p))
                continue;
            const int row = rowOf[p < ids.size() ? ids[p] : int32_t(p)];
            const size_t x = size_t(row / b.rowsPerBlock) * size_t(b.frames) + size_t(f), y = size_t(row % b.rowsPerBlock);
            const size_t i = (y * size_t(b.width) + x) * 4;
            const glm::dvec3 q = (place(m.position(p)) - lo) / size;
            pos[i] = float(q.x);
            pos[i + 1] = float(q.y);
            pos[i + 2] = float(q.z);
            // A live particle never reads as radius 0, which marks the frames it isn't alive.
            pos[i + 3] = std::max(p < scale.size() ? scale[p] : 1.0f, 1e-6f);
            const glm::dvec4 o = spin(p < orient.size() ? orient[p] : glm::vec4(0, 0, 0, 1));
            rot[i] = float(o.x);
            rot[i + 1] = float(o.y);
            rot[i + 2] = float(o.z);
            rot[i + 3] = float(o.w);
            const glm::vec3 c = p < cd.size() ? cd[p] : glm::vec3(1.0f);
            col[i] = c.r;
            col[i + 1] = c.g;
            col[i + 2] = c.b;
            col[i + 3] = p < alpha.size() ? alpha[p] : 1.0f;
        }
    }
    std::error_code ec;
    fs::create_directories(folder, ec);
    b.position = folder / ("T_" + name + "_Pos.exr");
    b.orient = folder / ("T_" + name + "_Rot.exr");
    b.color = folder / ("T_" + name + "_Col.exr");
    b.layout = folder / (name + ".particles.json");
    image::writeExr(b.position, b.width, b.height, pos, 32);
    image::writeExr(b.orient, b.width, b.height, rot, 32);
    image::writeExr(b.color, b.width, b.height, col, 16);
    json rows = json::array(), spans = json::array();
    for (const auto& [id, span] : life)
    {
        rows.push_back(id);
        spans.push_back({span.first, span.second});
    }
    json layout = {{"version", 1},
                   {"name", name},
                   {"rows", b.rows},
                   {"frames", b.frames},
                   {"firstFrame", frames.first},
                   {"fps", frames.fps},
                   {"blocks", b.blocks},
                   {"rowsPerBlock", b.rowsPerBlock},
                   {"width", b.width},
                   {"height", b.height},
                   {"axes", unrealAxes ? "unreal" : "lila"},
                   {"boundsMin", {lo.x, lo.y, lo.z}},
                   {"boundsMax", {hi.x, hi.y, hi.z}},
                   {"maxRadius", maxRadius},
                   {"position", paths::toUtf8(b.position.filename())},
                   {"orient", paths::toUtf8(b.orient.filename())},
                   {"color", paths::toUtf8(b.color.filename())},
                   {"layout", {{"position", "rgb: position in bounds 0..1, a: radius (0 = not alive)"},
                               {"orient", "xyzw quaternion"},
                               {"color", "rgb: Cd (linear), a: Alpha"},
                               {"pixel", "x = (row / rowsPerBlock) * frames + frame, y = row % rowsPerBlock"}}},
                   {"ids", rows},
                   {"alive", spans}};
    std::ofstream(b.layout) << layout.dump(1);
    return b;
}

bool readBakedPosition(const TextureBake& bake, int row, int frame, glm::dvec3& out, double* radius)
{
    std::string err;
    static fs::path cachedPath;
    static image::Image cached;
    if (cachedPath != bake.position)
    {
        cached = image::readExr(bake.position, &err);
        cachedPath = bake.position;
    }
    if (cached.width != bake.width || row < 0 || row >= bake.rows || frame < 0 || frame >= bake.frames)
        return false;
    const size_t x = size_t(row / bake.rowsPerBlock) * size_t(bake.frames) + size_t(frame), y = size_t(row % bake.rowsPerBlock);
    const float* px = &cached.rgba[(y * size_t(cached.width) + x) * 4];
    if (radius)
        *radius = px[3];
    out = bake.boundsMin + glm::dvec3(px[0], px[1], px[2]) * glm::max(bake.boundsMax - bake.boundsMin, glm::dvec3(1e-6));
    return px[3] > 0.0f;
}
} // namespace lila::particles
