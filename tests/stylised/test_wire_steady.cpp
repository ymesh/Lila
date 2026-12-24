#include <doctest/doctest.h>

#include "TestUtil.h"
#include "render/Renderer.h"
#include "ui/Camera.h"

#include <glm/gtc/constants.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/packing.hpp>

#include <algorithm>
#include <cmath>
#include <string>
#include <utility>

using namespace lila;
using namespace lila::render;
using namespace stylisedtest;

namespace
{
constexpr int kWireSize = 256;

/** A sphere of quads with their edges, all in one section. */
std::shared_ptr<RenderMesh> wiredSphere(float radius, int rings, int segments)
{
    auto m = std::make_shared<RenderMesh>();
    auto point = [&](int r, int s) {
        const float theta = glm::pi<float>() * float(r) / float(rings), phi = glm::two_pi<float>() * float(s) / float(segments);
        return glm::vec3(std::sin(theta) * std::cos(phi), std::cos(theta), std::sin(theta) * std::sin(phi));
    };
    for (int r = 0; r <= rings; ++r)
        for (int s = 0; s <= segments; ++s)
        {
            MeshVertex v{};
            v.normal = point(r, s);
            v.pos = v.normal * radius;
            v.tangent = glm::vec4(1.0f, 0.0f, 0.0f, 1.0f);
            m->vertices.push_back(v);
        }
    for (int r = 0; r < rings; ++r)
        for (int s = 0; s < segments; ++s)
        {
            const uint32_t a = uint32_t(r * (segments + 1) + s), b = a + 1, c = a + uint32_t(segments) + 1, d = c + 1;
            m->indices.insert(m->indices.end(), {a, b, d, a, d, c});
            m->edgePoints.insert(m->edgePoints.end(), {m->vertices[a].pos, m->vertices[b].pos, m->vertices[a].pos, m->vertices[c].pos});
        }
    m->boundsMin = glm::vec3(-radius);
    m->boundsMax = glm::vec3(radius);
    return m;
}

/** A black sphere over black with a red wire, so whatever is red is its wire. */
FrameState wiredFrame(int msaa)
{
    FrameState s;
    s.grid = false;
    s.envBackground = false;
    s.ambientOcclusion = false;
    s.groundShadow = 0.0f;
    s.msaaSamples = msaa;
    s.lighting = FrameState::Lighting::Flat;
    s.background = glm::vec3(0.0f);
    s.taa = true;
    ui::Camera cam;
    cam.frame(glm::dvec3(0.0), 60.0, 1.0);
    s.view = cam.view();
    s.proj = cam.proj(1.0);
    s.eye = cam.eye();
    MeshDraw d;
    d.mesh = wiredSphere(40.0f, 24, 32);
    d.flags = DrawShaded | DrawWire;
    d.wireColor = glm::vec4(1.0f, 0.0f, 0.0f, 1.0f);
    Material black;
    black.baseColor = glm::vec3(0.0f);
    d.materials = {black};
    s.meshes.push_back(d);
    return s;
}
/** Wire pixels, and how many of them change over the first eight samples of the jitter sequence. */
std::pair<int, int> wirePixels(const FrameState& s)
{
    std::vector<std::vector<uint8_t>> shots;
    std::string err;
    // The last of n frames has sample n of the sequence in its depth; the first has none.
    for (int n = 1; n <= 8; ++n)
    {
        std::vector<uint8_t> bgra;
        REQUIRE_MESSAGE(Renderer::get().renderOffscreen(s, kWireSize, kWireSize, bgra, &err, nullptr, 1, n), err);
        shots.push_back(std::move(bgra));
    }
    int lit = 0, unsteady = 0;
    for (size_t i = 0; i < shots[0].size(); i += 4)
    {
        int lo = 255, hi = 0;
        for (const auto& shot : shots)
        {
            const int red = std::max(int(shot[i + 2]) - int(shot[i + 1]), 0);
            lo = std::min(lo, red);
            hi = std::max(hi, red);
        }
        lit += hi > 128;
        unsteady += hi - lo > 24;
    }
    return {lit, unsteady};
}
} // namespace

TEST_CASE("Wires: temporal AA's jitter leaves a wire alone, along the silhouette too")
{
    if (!gpu("steady wire"))
        return;
    for (int msaa : {1, 4})
    {
        CAPTURE(msaa);
        const auto [lit, unsteady] = wirePixels(wiredFrame(msaa));
        MESSAGE(msaa << "x MSAA: " << lit << " wire pixels, " << unsteady << " change with the jitter");
        CHECK(lit > 2000);
        CHECK(unsteady == 0);
    }
}

TEST_CASE("Wires: what stands in front hides a wire steadily, one mesh or thousands")
{
    if (!gpu("steady wire"))
        return;
    // Unwired spheres between the camera and the wired one, enough of them for the sections to record on worker threads.
    for (int count : {1, 2500})
    {
        CAPTURE(count);
        FrameState s = wiredFrame(4);
        const glm::vec3 toEye(glm::normalize(s.eye));
        const int side = int(std::ceil(std::sqrt(double(count))));
        for (int i = 0; i < count; ++i)
        {
            MeshDraw d;
            d.mesh = wiredSphere(count == 1 ? 15.0f : 0.5f, 8, 12);
            const glm::vec3 across = glm::normalize(glm::cross(toEye, glm::vec3(0, 1, 0))), up = glm::cross(across, toEye);
            const glm::vec2 at = count == 1 ? glm::vec2(0.0f) : glm::vec2(float(i % side), float(i / side)) - 0.5f * float(side);
            d.world = glm::translate(glm::mat4(1.0f), toEye * 60.0f + across * at.x + up * at.y);
            d.materials = s.meshes[0].materials;
            s.meshes.push_back(d);
        }
        const auto [open, openUnsteady] = wirePixels(wiredFrame(4));
        const auto [lit, unsteady] = wirePixels(s);
        MESSAGE(count << " in front: " << lit << " of " << open << " wire pixels left, " << unsteady << " change with the jitter");
        CHECK(lit < open * 9 / 10);
        CHECK(lit > 500);
        CHECK(unsteady == 0);
    }
}

TEST_CASE("Wires: heightfields, strands, point clouds and splats in front hide a wire steadily")
{
    if (!gpu("steady wire"))
        return;
    const int open = wirePixels(wiredFrame(4)).first;
    for (const char* kind : {"heightfield", "strands", "cloud", "splat"})
    {
        CAPTURE(kind);
        const std::string k = kind;
        FrameState s = wiredFrame(4);
        const glm::vec3 toEye(glm::normalize(s.eye));
        const glm::vec3 across = glm::normalize(glm::cross(toEye, glm::vec3(0, 1, 0))), up = glm::cross(across, toEye), centre = toEye * 50.0f;
        if (k == "heightfield")
        {
            // Level through the sphere's middle, so it hides the lower half.
            HeightfieldDraw d;
            d.nx = d.nz = 65;
            d.cell = 4.0f;
            d.origin = glm::vec2(-128.0f);
            d.heights = std::make_shared<std::vector<float>>(65 * 65, 0.0f);
            d.color = glm::vec3(0.0f);
            s.heightfields.push_back(d);
        }
        else if (k == "strands")
        {
            auto layout = std::make_shared<StrandLayout>();
            layout->segments = {{0, 0}}; // first point, strand
            layout->points = 2;
            layout->strands = {glm::uvec4(0, 2, 0, 0)};
            auto cloud = std::make_shared<StrandCloud>();
            cloud->points = {glm::vec4(centre - across * 30.0f, 12.0f), glm::vec4(centre + across * 30.0f, 12.0f)};
            cloud->layout = layout;
            StrandDraw d;
            d.cloud = cloud;
            s.strands.push_back(d);
        }
        else if (k == "cloud")
        {
            auto points = std::make_shared<PointChunk>();
            constexpr float kCube = 100.0f;
            for (int y = 0; y < 60; ++y)
                for (int x = 0; x < 60; ++x)
                {
                    const glm::vec3 at = (centre + across * float(x - 30) * 0.5f + up * float(y - 30) * 0.5f + 0.5f * kCube) / kCube * 65535.0f;
                    const glm::uvec3 q(glm::clamp(at, 0.0f, 65535.0f));
                    points->words.insert(points->words.end(), {q.x | q.y << 16, q.z, 0u});
                }
            points->count = 3600;
            PointCloudDraw d;
            d.chunks.push_back({points, glm::dvec3(-0.5 * kCube), kCube});
            d.pointSize = 6.0f;
            d.edl = 0.0f; // its depth is one value a pixel, not one a sample
            s.pointClouds.push_back(d);
        }
        else
        {
            auto splats = std::make_shared<SplatBuffer>();
            const uint32_t var = glm::packHalf2x16(glm::vec2(100.0f, 0.0f));
            splats->words = {glm::floatBitsToUint(centre.x), glm::floatBitsToUint(centre.y), glm::floatBitsToUint(centre.z), 0xff000000u, var,
                             glm::packHalf2x16(glm::vec2(0.0f, 100.0f)), glm::packHalf2x16(glm::vec2(0.0f, 100.0f)), 0u};
            splats->count = 1;
            auto order = std::make_shared<SplatOrder>();
            order->index = {0};
            SplatDraw d;
            d.splats = splats;
            d.order = order;
            s.splats.push_back(d);
        }
        const auto [lit, unsteady] = wirePixels(s);
        MESSAGE(k << " in front: " << lit << " of " << open << " wire pixels left, " << unsteady << " change with the jitter");
        CHECK(lit < open * 97 / 100);
        CHECK(lit > 500);
        CHECK(unsteady == 0);
    }
}
