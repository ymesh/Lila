// Flipbook sheets: frames ray marched on the CPU, orthographic, into colour, emissive, normal and motion sheets.

#include "Plume.h"

#include <lila/Graph.h>
#include <lila/ImageIO.h>
#include <lila/Paths.h>
#include <lila/Tasks.h>
#include <lila/Transform.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <fstream>

using namespace lila;
using namespace lila::scene;

namespace plume
{
namespace
{
namespace fs = std::filesystem;
using glm::dvec3;
using glm::vec3;

/** volume_common.slang's volBlackbody. */
vec3 blackbody(float kelvin)
{
    const float t = std::clamp(kelvin, 800.0f, 12000.0f) / 100.0f;
    const auto sat = [](float x) { return std::clamp(x, 0.0f, 1.0f); };
    const float r = t <= 66.0f ? 1.0f : sat(1.292936f * std::pow(t - 60.0f, -0.1332047592f));
    const float g = t <= 66.0f ? sat(0.3900815788f * std::log(t) - 0.6318414438f) : sat(1.129890861f * std::pow(t - 60.0f, -0.0755148492f));
    const float b = t >= 66.0f ? 1.0f : (t <= 19.0f ? 0.0f : sat(0.5432067891f * std::log(t - 10.0f) - 1.19625408914f));
    const vec3 c = glm::pow(vec3(r, g, b), vec3(2.2f));
    return c / std::max(glm::dot(c, vec3(0.2126f, 0.7152f, 0.0722f)), 1e-4f);
}

template <class T> T sampleGrid(const Frame& f, const std::vector<T>& v, const vec3& idx)
{
    const glm::ivec3 b(glm::floor(idx));
    const vec3 t = idx - vec3(b);
    T sum(0.0f);
    for (int c = 0; c < 8; ++c)
    {
        const glm::ivec3 o = b + glm::ivec3(c & 1, (c >> 1) & 1, (c >> 2) & 1);
        if (glm::any(glm::lessThan(o, glm::ivec3(0))) || glm::any(glm::greaterThanEqual(o, f.size)))
            continue;
        const float w = ((c & 1) ? t.x : 1.0f - t.x) * ((c & 2) ? t.y : 1.0f - t.y) * ((c & 4) ? t.z : 1.0f - t.z);
        sum += v[f.at(o.x, o.y, o.z)] * w;
    }
    return sum;
}

bool boxRange(const vec3& o, const vec3& d, const glm::ivec3& size, float& t0, float& t1)
{
    t0 = -1e30f;
    t1 = 1e30f;
    for (int a = 0; a < 3; ++a)
    {
        const float inv = 1.0f / (std::abs(d[a]) > 1e-12f ? d[a] : 1e-12f);
        const float x = (-0.5f - o[a]) * inv, y = (float(size[a]) - 0.5f - o[a]) * inv;
        t0 = std::max(t0, std::min(x, y));
        t1 = std::min(t1, std::max(x, y));
    }
    return t1 > t0;
}

/** The view every frame is drawn in: world axes, centre and width in cm. */
struct Shot
{
    dvec3 right, up, forward, centre;
    double width = 1.0, depth = 1.0;
};

struct Cell
{
    std::vector<glm::vec4> color; // premultiplied
    std::vector<vec3> emissive, normal;
    std::vector<glm::vec2> motion; // cell widths per frame
    std::vector<float> weight;
    /** Six-way light, premultiplied: from the right, above and front (A, with coverage), the left, below and behind (B). */
    std::vector<glm::vec4> lightA;
    std::vector<vec3> lightB;
};

/** World directions towards the six-way lights: right, left, above, below, front (the camera's side), behind. */
using SixWay = std::array<vec3, 6>;

Cell render(const Frame& f, const glm::dmat4& world, const Shot& view, const Look& look, const vec3& toLight, const SixWay* six,
            double secondsPerFrame, int n)
{
    Cell out;
    const size_t count = size_t(n) * n;
    out.color.assign(count, glm::vec4(0.0f));
    out.emissive.assign(count, vec3(0.0f));
    out.normal.assign(count, vec3(0.0f));
    out.motion.assign(count, glm::vec2(0.0f));
    out.weight.assign(count, 0.0f);
    if (six)
    {
        out.lightA.assign(count, glm::vec4(0.0f));
        out.lightB.assign(count, vec3(0.0f));
    }
    if (f.voxels() == 0)
        return out;
    const std::vector<float> density = f.decode(f.density);
    std::vector<float> heat = f.decode(look.fireSource == FireSource::Flame ? f.flame : f.temperature);
    if (look.fireSource == FireSource::Temperature)
        for (float& h : heat)
            h /= look.temperatureRange;
    const std::vector<vec3> velocity = f.decodeVelocity();
    const glm::dmat4 indexToWorld = world * f.cropToDomain(), worldToIndex = glm::inverse(indexToWorld);
    const glm::dmat3 toIndex(worldToIndex), velToWorld(world);
    const float voxel = float(std::cbrt(std::abs(glm::determinant(glm::dmat3(indexToWorld)))));

    // Transmittance from each voxel towards a light.
    const auto shadowed = [&](const vec3& towards) {
        std::vector<float> lit(density.size(), 1.0f);
        const vec3 lightStep = vec3(toIndex * dvec3(towards)) * (voxel * 2.0f);
        tbb::parallel_for(0, f.size.z, [&](int k) {
            for (int j = 0; j < f.size.y; ++j)
                for (int i = 0; i < f.size.x; ++i)
                {
                    float depth = 0.0f;
                    vec3 p = vec3(i, j, k) + lightStep * 0.5f;
                    while (depth < 8.0f && glm::all(glm::greaterThan(p, vec3(-1.0f))) && glm::all(glm::lessThan(p, vec3(f.size))))
                    {
                        depth += sampleGrid(f, density, p) * look.smokeDensity * voxel * 2.0f;
                        p += lightStep;
                    }
                    lit[f.at(i, j, k)] = std::exp(-depth);
                }
        });
        return lit;
    };
    const std::vector<float> lit = shadowed(toLight);
    std::array<std::vector<float>, 6> sixLit;
    if (six)
        for (size_t d = 0; d < 6; ++d)
            sixLit[d] = shadowed((*six)[d]);
    const vec3 albedo = look.smokeColor * (1.0f - look.absorption);
    tbb::parallel_for(0, n, [&](int y) {
        for (int x = 0; x < n; ++x)
        {
            const dvec3 origin = view.centre + view.right * (((x + 0.5) / n - 0.5) * view.width) + view.up * ((0.5 - (y + 0.5) / n) * view.width) -
                                 view.forward * view.depth;
            const vec3 o(worldToIndex * glm::dvec4(origin, 1.0)), d(toIndex * view.forward);
            float t0, t1;
            if (!boxRange(o, d, f.size, t0, t1))
                continue;
            const size_t px = size_t(y) * n + x;
            float T = 1.0f, weight = 0.0f;
            vec3 color(0.0f), glow(0.0f), normal(0.0f), vel(0.0f);
            std::array<float, 6> sixSum{};
            const float dt = voxel * 0.75f;
            for (float t = t0 + dt * 0.5f; t < t1 && T > 0.003f; t += dt)
            {
                const vec3 idx = o + d * t;
                const float rho = std::max(sampleGrid(f, density, idx), 0.0f);
                const float h = std::clamp(sampleGrid(f, heat, idx), 0.0f, 1.0f);
                if (rho <= 1e-5f && h <= 1e-4f)
                    continue;
                const float seg = std::exp(-rho * look.smokeDensity * dt), opacity = T * (1.0f - seg);
                color += albedo * opacity * (0.25f + 0.9f * sampleGrid(f, lit, idx));
                if (six)
                    for (size_t l = 0; l < 6; ++l)
                        sixSum[l] += opacity * sampleGrid(f, sixLit[l], idx);
                if (h > 1e-4f)
                    glow += T * look.fireTint * blackbody(h * look.fireTemperature) * (look.fireIntensity * kFireRadiance * h * h * h * h * dt);
                const float w = opacity + T * h * dt * 0.02f;
                vec3 grad;
                for (int a = 0; a < 3; ++a)
                {
                    vec3 e(0.0f);
                    e[a] = 1.0f;
                    grad[a] = sampleGrid(f, density, idx - e) - sampleGrid(f, density, idx + e) + sampleGrid(f, heat, idx - e) - sampleGrid(f, heat, idx + e);
                }
                normal += vec3(glm::transpose(toIndex) * dvec3(grad)) * w;
                if (!velocity.empty())
                    vel += sampleGrid(f, velocity, idx) * w;
                weight += w;
                T *= seg;
            }
            out.color[px] = glm::vec4(color, 1.0f - T);
            if (six)
            {
                out.lightA[px] = glm::vec4(sixSum[0], sixSum[2], sixSum[4], 1.0f - T);
                out.lightB[px] = vec3(sixSum[1], sixSum[3], sixSum[5]);
            }
            out.emissive[px] = glow;
            if (weight > 0.0f)
            {
                if (const float len = glm::length(normal); len > 1e-9f)
                {
                    const dvec3 nn = dvec3(normal / len);
                    out.normal[px] = vec3(glm::dot(nn, view.right), glm::dot(nn, view.up), -glm::dot(nn, view.forward));
                }
                const dvec3 v = velToWorld * dvec3(vel / weight) * (secondsPerFrame / view.width);
                out.motion[px] = glm::vec2(glm::dot(v, view.right), -glm::dot(v, view.up));
                out.weight[px] = weight;
            }
        }
    });
    return out;
}

float encodeSrgb(float x)
{
    x = std::clamp(x, 0.0f, 1.0f);
    return x <= 0.0031308f ? x * 12.92f : 1.055f * std::pow(x, 1.0f / 2.4f) - 0.055f;
}
} // namespace

json renderFlipbook(Graph& g, NodeId id, const fs::path& base, const FlipbookOptions& o)
{
    g.evaluate();
    const Node& n = *g.node(id);
    const int64_t total = o.end - o.start + 1;
    if (total < 1)
        throw std::invalid_argument("the end frame is before the start frame");
    if (o.loopFrames < 0 || o.loopFrames * 2 > total)
        throw std::invalid_argument("loop can take up to half the frames");
    const int frames = int(total) - o.loopFrames;
    int columns = o.columns, rows = o.rows;
    if (columns <= 0)
        columns = rows > 0 ? (frames + rows - 1) / rows : int(std::ceil(std::sqrt(double(frames))));
    if (rows <= 0)
        rows = (frames + columns - 1) / columns;
    if (columns * rows < frames)
        throw std::invalid_argument(std::to_string(columns) + " x " + std::to_string(rows) + " holds fewer than the " + std::to_string(frames) + " frames");
    if (std::max(columns, rows) * o.cell > 16384)
        throw std::invalid_argument("the sheet would be over 16384 pixels: lower the cell size or the frame count");

    const glm::dmat4 world = n.as<glm::dmat4>(Transform::kWorldMatrix);
    Shot view;
    dvec3 forward = o.axis, up = std::abs(o.axis.y) > 0.9 ? dvec3(0, 0, -1) : dvec3(0, 1, 0);
    if (!o.camera.empty())
    {
        const Node* cam = g.find(o.camera);
        if (!cam || !cam->type().isA("camera"))
            throw std::invalid_argument("no camera named '" + o.camera + "'");
        const glm::dmat4 c = cam->as<glm::dmat4>(Transform::kWorldMatrix);
        forward = -dvec3(c[2]);
        up = dvec3(c[1]);
    }
    view.forward = glm::normalize(forward);
    view.right = glm::normalize(glm::cross(view.forward, up));
    view.up = glm::cross(view.right, view.forward);

    progress::Scope scope("Flipbook", double(total) * 2.0);
    std::vector<std::shared_ptr<const Frame>> source;
    glm::dvec3 lo(1e30), hi(-1e30);
    for (int64_t f = o.start; f <= o.end; ++f)
    {
        progress::checkCancel();
        std::shared_ptr<const Frame> frame = frameAt(g, id, f);
        if (!frame)
            throw std::runtime_error("frame " + std::to_string(f) + " has nothing: check the start frame and the cache files");
        if (frame->voxels() > 0)
            for (int c = 0; c < 8; ++c)
            {
                const dvec3 idx((c & 1) ? frame->size.x : 0, (c & 2) ? frame->size.y : 0, (c & 4) ? frame->size.z : 0);
                const dvec3 w(world * frame->cropToDomain() * glm::dvec4(idx - 0.5, 1.0));
                const dvec3 v(glm::dot(w, view.right), glm::dot(w, view.up), glm::dot(w, view.forward));
                lo = glm::min(lo, v);
                hi = glm::max(hi, v);
            }
        source.push_back(std::move(frame));
        scope.step();
    }
    if (lo.x > hi.x)
        throw std::runtime_error("every frame is empty");
    const dvec3 mid = (lo + hi) * 0.5;
    view.centre = view.right * mid.x + view.up * mid.y + view.forward * mid.z;
    // A margin keeps neighbouring cells from bleeding into each other in the mips.
    view.width = std::max(hi.x - lo.x, hi.y - lo.y) * 1.06;
    view.depth = (hi.z - lo.z) * 0.5 + 1.0;

    const Look look = lookOf(n);
    const double az = glm::radians(o.lightAzimuth), el = glm::radians(o.lightElevation);
    const dvec3 toLight = view.right * (std::sin(az) * std::cos(el)) + view.up * std::sin(el) - view.forward * (std::cos(az) * std::cos(el));
    const double secondsPerFrame = num(n, "timeScale") / fps();
    const SixWay six = {vec3(view.right), vec3(-view.right), vec3(view.up), vec3(-view.up), vec3(-view.forward), vec3(view.forward)};
    std::vector<Cell> cells;
    for (const auto& f : source)
    {
        progress::checkCancel();
        cells.push_back(render(*f, world, view, look, vec3(toLight), o.sixWay ? &six : nullptr, secondsPerFrame, o.cell));
        scope.step();
    }
    // The frames past the loop's end fade into its first ones, so the last frame runs on into the first.
    for (int i = 0; i < o.loopFrames; ++i)
    {
        Cell& a = cells[size_t(i)];
        const Cell& b = cells[size_t(frames + i)];
        const float w = float(i + 1) / float(o.loopFrames + 1);
        for (size_t p = 0; p < a.color.size(); ++p)
        {
            a.color[p] = glm::mix(b.color[p], a.color[p], w);
            a.emissive[p] = glm::mix(b.emissive[p], a.emissive[p], w);
            a.normal[p] = glm::mix(b.normal[p], a.normal[p], w);
            if (o.sixWay)
            {
                a.lightA[p] = glm::mix(b.lightA[p], a.lightA[p], w);
                a.lightB[p] = glm::mix(b.lightB[p], a.lightB[p], w);
            }
            const float wa = a.weight[p] * w, wb = b.weight[p] * (1.0f - w);
            if (wa + wb > 0.0f)
                a.motion[p] = (a.motion[p] * wa + b.motion[p] * wb) / (wa + wb);
        }
    }
    float motionPeak = 1e-4f, glowPeak = 1.0f;
    for (int f = 0; f < frames; ++f)
        for (size_t p = 0; p < cells[size_t(f)].color.size(); ++p)
        {
            const glm::vec2 m = glm::abs(cells[size_t(f)].motion[p]);
            motionPeak = std::max({motionPeak, m.x, m.y});
            const vec3& e = cells[size_t(f)].emissive[p];
            glowPeak = std::max({glowPeak, e.x, e.y, e.z});
        }
    const float motionScale = o.motionScale > 0.0 ? float(o.motionScale) : motionPeak;
    const bool exr = o.format == "exr";
    const float glowScale = exr ? 1.0f : glowPeak;

    const int W = columns * o.cell, H = rows * o.cell;
    if (base.has_parent_path())
        fs::create_directories(base.parent_path());
    json textures = json::object();
    auto sheet = [&](const char* key, const char* suffix, const glm::vec4& empty, const std::function<glm::vec4(const Cell&, size_t)>& texel) {
        std::vector<float> img(size_t(W) * H * 4);
        for (size_t p = 0; p < size_t(W) * H; ++p)
            for (int c = 0; c < 4; ++c)
                img[p * 4 + c] = empty[c];
        for (int f = 0; f < frames; ++f)
            for (int y = 0; y < o.cell; ++y)
                for (int x = 0; x < o.cell; ++x)
                {
                    const glm::vec4 v = texel(cells[size_t(f)], size_t(y) * o.cell + x);
                    const size_t at = (size_t(f / columns * o.cell + y) * W + size_t(f % columns * o.cell + x)) * 4;
                    for (int c = 0; c < 4; ++c)
                        img[at + c] = v[c];
                }
        fs::path file = base;
        file += std::string(suffix) + "." + o.format;
        if (exr)
            image::writeExr(file, W, H, img);
        else if (o.format == "tga")
            image::writeTga(file, W, H, img);
        else
            image::writePng(file, W, H, img, 8);
        textures[key] = paths::toUtf8(file);
    };
    auto colour = [&](const vec3& c) { return exr ? c : vec3(encodeSrgb(c.x), encodeSrgb(c.y), encodeSrgb(c.z)); };
    if (o.color)
        sheet("color", "_Color", glm::vec4(0.0f), [&](const Cell& c, size_t p) {
            const glm::vec4 v = c.color[p];
            return glm::vec4(colour(v.w > 1e-4f ? vec3(v) / v.w : vec3(0.0f)), v.w);
        });
    if (o.emissive)
        sheet("emissive", "_Emissive", {0, 0, 0, 1}, [&](const Cell& c, size_t p) { return glm::vec4(colour(c.emissive[p] / glowScale), 1.0f); });
    if (o.normal)
        sheet("normal", "_Normal", {0.5f, 0.5f, 1.0f, 1.0f}, [&](const Cell& c, size_t p) {
            const vec3 v = glm::length(c.normal[p]) > 1e-4f ? glm::normalize(c.normal[p]) : vec3(0, 0, 1);
            return glm::vec4(v * 0.5f + 0.5f, 1.0f);
        });
    if (o.motion)
        sheet("motion", "_Motion", {0.5f, 0.5f, 0.0f, 1.0f}, [&](const Cell& c, size_t p) {
            const glm::vec2 m = glm::clamp(c.motion[p] / motionScale, -1.0f, 1.0f) * 0.5f + 0.5f;
            return glm::vec4(m, 0.0f, 1.0f);
        });
    if (o.sixWay)
    {
        sheet("lightA", "_LightA", glm::vec4(0.0f), [&](const Cell& c, size_t p) { return glm::vec4(colour(vec3(c.lightA[p])), c.lightA[p].w); });
        sheet("lightB", "_LightB", {0, 0, 0, 1}, [&](const Cell& c, size_t p) { return glm::vec4(colour(c.lightB[p]), 1.0f); });
    }
    const vec3 albedo = look.smokeColor * (1.0f - look.absorption);
    json out = {{"textures", textures}, {"columns", columns}, {"rows", rows}, {"frames", frames}, {"frameRate", fps()},
                {"cellSize", o.cell}, {"worldWidth", view.width}, {"motionScale", motionScale}, {"emissiveScale", glowScale},
                {"smokeColor", {albedo.x, albedo.y, albedo.z}}};
    fs::path meta = base;
    meta += ".json";
    std::ofstream(meta) << out.dump(2);
    out["json"] = paths::toUtf8(meta);
    return out;
}
} // namespace plume
