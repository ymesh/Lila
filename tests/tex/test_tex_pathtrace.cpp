#include <doctest/doctest.h>

#include "core/CrashHandler.h"
#include "render/DriverGuard.h"
#include "render/Environment.h"
#include "render/FrameState.h"
#include "render/PathTracer.h"
#include "render/Renderer.h"

#include <glm/gtc/constants.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/packing.hpp>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
static int _getpid() { return int(getpid()); }
#endif

#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <thread>

using namespace lila::render;

namespace pathtest
{
bool tracing()
{
    Renderer& r = Renderer::get();
    if (!r.running() && !r.start())
    {
        MESSAGE("no GPU for path tracing tests");
        return false;
    }
    if (!r.gpuInfo().rayTracing)
    {
        MESSAGE("the GPU can't trace rays");
        return false;
    }
    return true;
}

/** A uniform environment of the given radiance as a Radiance .hdr. */
std::string uniformHdr(float value)
{
    const auto path = std::filesystem::temp_directory_path() / ("lila_pt_uniform_" + std::to_string(int(value * 1000)) + ".hdr");
    std::ofstream f(path, std::ios::binary);
    const int w = 16, h = 8;
    f << "#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y " << h << " +X " << w << "\n";
    int e = 0;
    const float m = std::frexp(value, &e);
    const unsigned char rgbe[4] = {(unsigned char)(m * 256.0f), (unsigned char)(m * 256.0f), (unsigned char)(m * 256.0f), (unsigned char)(e + 128)};
    for (int i = 0; i < w * h; ++i)
        f.write(reinterpret_cast<const char*>(rgbe), 4);
    return path.string();
}

std::shared_ptr<RenderMesh> sphere(float radius, int rings, int segments)
{
    auto m = std::make_shared<RenderMesh>();
    for (int r = 0; r <= rings; ++r)
        for (int s = 0; s <= segments; ++s)
        {
            const float th = glm::pi<float>() * float(r) / float(rings), ph = 2.0f * glm::pi<float>() * float(s) / float(segments);
            MeshVertex v{};
            v.normal = {std::sin(th) * std::cos(ph), std::cos(th), std::sin(th) * std::sin(ph)};
            v.pos = v.normal * radius;
            v.uv = {float(s) / float(segments), 1.0f - float(r) / float(rings)};
            v.tangent = {-std::sin(ph), 0.0f, std::cos(ph), 1.0f};
            m->vertices.push_back(v);
        }
    for (int r = 0; r < rings; ++r)
        for (int s = 0; s < segments; ++s)
        {
            const uint32_t a = uint32_t(r * (segments + 1) + s), b = a + 1, c = a + uint32_t(segments + 1), d = c + 1;
            m->indices.insert(m->indices.end(), {a, c, b, b, c, d});
        }
    m->boundsMin = glm::vec3(-radius);
    m->boundsMax = glm::vec3(radius);
    return m;
}

/** A reversed-Z, infinite far perspective looking at the origin from +Z. */
FrameState sphereFrame(const std::string& env, uint32_t seed, int samplesPerFrame)
{
    FrameState s;
    s.view = glm::lookAt(glm::dvec3(0, 0, 300), glm::dvec3(0), glm::dvec3(0, 1, 0));
    const double f = 1.0 / std::tan(glm::radians(20.0)), nearZ = 1.0;
    glm::dmat4 p(0.0);
    p[0][0] = f;
    p[1][1] = f;
    p[2][3] = -1.0;
    p[3][2] = nearZ;
    s.proj = p;
    s.eye = glm::dvec3(0, 0, 300);
    s.grid = false;
    s.envPath = env;
    s.envBackground = true;
    s.envBackgroundExposure = 1.0f;
    s.envLightSaturation = 1.0f;
    s.groundShadow = 0.0f;
    s.ambientOcclusion = false;
    s.msaaSamples = 1;
    s.taa = false;
    s.post.tonemapper = PostSettings::Linear;
    s.pathTrace.on = true;
    s.pathTrace.bounces = 4;
    s.pathTrace.samplesPerFrame = samplesPerFrame;
    s.pathTrace.maxSamples = 4096;
    s.pathTrace.denoise = false;
    s.pathTrace.seed = seed;
    MeshDraw d;
    d.mesh = sphere(60.0f, 32, 64);
    Material m;
    m.baseColor = glm::vec3(1.0f);
    m.metallic = 0.0f;
    m.specular = 0.0f;
    m.roughness = 1.0f;
    m.flags = MatTwoSided;
    d.materials = {m};
    s.meshes.push_back(d);
    return s;
}

std::vector<float> trace(const FrameState& s, int frames, int size = 64)
{
    Renderer::OffscreenResult out;
    std::string err;
    REQUIRE_MESSAGE(Renderer::get().renderOffscreenFrames({s}, size, size, frames, true, out, &err), err);
    REQUIRE(out.hdr.size() == size_t(size) * size * 4);
    return out.hdr;
}
} // namespace pathtest

using namespace pathtest;

TEST_CASE("the environment table is a distribution over the cube's cells")
{
    EnvironmentData env = buildStudioEnvironment();
    int res = 0;
    std::vector<float> t = environmentTable(env, res);
    REQUIRE(res > 0);
    const size_t cells = size_t(6) * res * res;
    REQUIRE(t.size() == cells * 2);
    CHECK(t[cells - 1] == 1.0f);
    double total = 0.0;
    for (size_t c = 0; c < cells; ++c)
    {
        CHECK(t[cells + c] > 0.0f);
        if (c > 0)
            CHECK(t[c] >= t[c - 1]);
        total += t[cells + c];
    }
    CHECK(total == doctest::Approx(1.0).epsilon(1e-4));
}

TEST_CASE("furnace: a white diffuse sphere under a uniform white environment converges to the environment")
{
    if (!tracing())
        return;
    const std::string env = uniformHdr(1.0f);
    std::vector<float> hdr = trace(sphereFrame(env, 7, 16), 16);
    const int size = 64;
    double sum = 0.0;
    int n = 0;
    for (int y = size / 2 - 8; y < size / 2 + 8; ++y)
        for (int x = size / 2 - 8; x < size / 2 + 8; ++x)
        {
            const float* p = &hdr[(size_t(y) * size + x) * 4];
            CHECK(p[3] == doctest::Approx(1.0f));
            for (int c = 0; c < 3; ++c)
                sum += p[c];
            n += 3;
        }
    const double mean = sum / n;
    CHECK(mean == doctest::Approx(1.0).epsilon(0.02));
    // The environment behind the sphere shows as it is.
    CHECK(hdr[0] == doctest::Approx(1.0f).epsilon(0.02));
}

TEST_CASE("the path tracer gives the same image for the same seed and samples")
{
    if (!tracing())
        return;
    const std::string env = uniformHdr(1.0f);
    FrameState s = sphereFrame(env, 3, 4);
    s.meshes.edit()[0].materials[0].baseColor = glm::vec3(0.8f, 0.4f, 0.2f);
    s.meshes.edit()[0].materials[0].specular = 0.5f;
    s.meshes.edit()[0].materials[0].roughness = 0.3f;
    const std::vector<float> a = trace(s, 4), b = trace(s, 4);
    CHECK(a == b);
    s.pathTrace.seed = 4;
    const std::vector<float> c = trace(s, 4);
    CHECK(a != c);
}

TEST_CASE("the path tracer converges: more samples bring the image closer to a long render")
{
    if (!tracing())
        return;
    const std::string env = uniformHdr(1.0f);
    FrameState s = sphereFrame(env, 11, 8);
    s.meshes.edit()[0].materials[0].baseColor = glm::vec3(0.5f);
    s.meshes.edit()[0].materials[0].specular = 0.5f;
    s.meshes.edit()[0].materials[0].roughness = 0.4f;
    const std::vector<float> reference = trace(s, 64);
    auto error = [&](const std::vector<float>& img) {
        double e = 0.0;
        for (size_t i = 0; i < img.size(); ++i)
            e += std::abs(img[i] - reference[i]);
        return e / double(img.size());
    };
    s.pathTrace.seed = 12;
    const double few = error(trace(s, 1)), many = error(trace(s, 16));
    CHECK(many < few);
}

TEST_CASE("extended shading: coat and sheen change the path-traced and the shaded view, and conserve energy")
{
    if (!tracing())
        return;
    const std::string env = uniformHdr(1.0f);
    FrameState s = sphereFrame(env, 21, 16);
    const std::vector<float> plain = trace(s, 8);
    Material& m = s.meshes.edit()[0].materials[0];
    m.style.model = ShadingModel::Extended;
    m.ext.coat = 1.0f;
    m.ext.coatRoughness = 0.05f;
    m.ext.sheenColor = glm::vec3(0.5f);
    const std::vector<float> coated = trace(s, 8);
    double a = 0.0, b = 0.0;
    const int size = 64;
    for (int y = size / 2 - 8; y < size / 2 + 8; ++y)
        for (int x = size / 2 - 8; x < size / 2 + 8; ++x)
            for (int c = 0; c < 3; ++c)
            {
                a += plain[(size_t(y) * size + x) * 4 + c];
                b += coated[(size_t(y) * size + x) * 4 + c];
            }
    a /= 16.0 * 16.0 * 3.0;
    b /= 16.0 * 16.0 * 3.0;
    CHECK(plain != coated);
    // A white diffuse base under a coat reflects no more than the light that falls on it.
    CHECK(b < 1.05);

    // The rasterised view shades the Extended model too.
    s.pathTrace.on = false;
    s.post.tonemapper = PostSettings::Neutral;
    std::vector<uint8_t> shadedExt, shadedPlain;
    std::string err;
    REQUIRE_MESSAGE(Renderer::get().renderOffscreen(s, 64, 64, shadedExt, &err), err);
    s.meshes.edit()[0].materials[0].style.model = ShadingModel::DefaultLit;
    REQUIRE_MESSAGE(Renderer::get().renderOffscreen(s, 64, 64, shadedPlain, &err), err);
    CHECK(shadedExt != shadedPlain);
}

namespace pathtest
{
/** Three spheres left, middle and right as one instanced draw, coloured red, not at all and blue when colors is set. */
FrameState threeSpheres(const std::string& env, const std::shared_ptr<std::vector<glm::vec4>>& colors)
{
    FrameState s = sphereFrame(env, 5, 16);
    MeshDraw& d = s.meshes.edit()[0];
    d.mesh = sphere(30.0f, 24, 48);
    auto list = std::make_shared<std::vector<glm::mat4>>();
    for (float x : {-70.0f, 0.0f, 70.0f})
        list->push_back(glm::translate(glm::mat4(1.0f), glm::vec3(x, 0.0f, 0.0f)));
    d.instances = list;
    d.instanceColors = colors;
    return s;
}

/** Mean rgb of a 6 x 6 window around each sphere's centre, left to right. */
std::array<glm::dvec3, 3> sphereMeans(const std::vector<float>& hdr, int size = 64)
{
    std::array<glm::dvec3, 3> out{};
    const int cx[3] = {12, 32, 52};
    for (int k = 0; k < 3; ++k)
    {
        for (int y = size / 2 - 3; y < size / 2 + 3; ++y)
            for (int x = cx[k] - 3; x < cx[k] + 3; ++x)
            {
                const float* p = &hdr[(size_t(y) * size + x) * 4];
                out[k] += glm::dvec3(p[0], p[1], p[2]);
            }
        out[k] /= 36.0;
    }
    return out;
}

std::vector<float> raster(FrameState s, int size = 64)
{
    s.pathTrace.on = false;
    Renderer::OffscreenResult out;
    std::string err;
    REQUIRE_MESSAGE(Renderer::get().renderOffscreenFrames({s}, size, size, 1, true, out, &err), err);
    REQUIRE(out.hdr.size() == size_t(size) * size * 4);
    return out.hdr;
}
} // namespace pathtest

TEST_CASE("the path tracer shows instance colours as the rasterised view does")
{
    if (!tracing())
        return;
    const std::string env = uniformHdr(1.0f);
    const glm::vec4 red(0.8f, 0.05f, 0.05f, 1.0f), blue(0.05f, 0.05f, 0.8f, 1.0f);
    auto colors = std::make_shared<std::vector<glm::vec4>>(std::vector<glm::vec4>{red, glm::vec4(0.0f), blue});
    const FrameState plain = threeSpheres(env, nullptr), colored = threeSpheres(env, colors);

    // Each channel's coloured over plain light is the colour for a replaced base, the same traced and rasterised.
    auto ratios = [](const std::array<glm::dvec3, 3>& c, const std::array<glm::dvec3, 3>& p) {
        std::array<glm::dvec3, 3> r{};
        for (int k = 0; k < 3; ++k)
            r[k] = c[k] / glm::max(p[k], glm::dvec3(1e-6));
        return r;
    };
    const auto traced = ratios(sphereMeans(trace(colored, 16)), sphereMeans(trace(plain, 16)));
    const auto rastered = ratios(sphereMeans(raster(colored)), sphereMeans(raster(plain)));
    const glm::dvec3 expected[3] = {glm::dvec3(red), glm::dvec3(1.0), glm::dvec3(blue)};
    for (int k = 0; k < 3; ++k)
        for (int c = 0; c < 3; ++c)
        {
            INFO("sphere " << k << " channel " << c);
            CHECK(traced[k][c] == doctest::Approx(expected[k][c]).epsilon(0.08).scale(1.0));
            CHECK(rastered[k][c] == doctest::Approx(expected[k][c]).epsilon(0.08).scale(1.0));
            CHECK(traced[k][c] == doctest::Approx(rastered[k][c]).epsilon(0.08).scale(1.0));
        }

    // Half an amount lands halfway.
    auto half = std::make_shared<std::vector<glm::vec4>>(*colors);
    (*half)[0].a = 0.5f;
    const auto halfTraced = ratios(sphereMeans(trace(threeSpheres(env, half), 16)), sphereMeans(trace(plain, 16)));
    CHECK(halfTraced[0].g == doctest::Approx(0.525).epsilon(0.08));

    // A base colour map takes the colour multiplied in: the map's 0.5 grey stays in, where a replaced base would double.
    auto img = std::make_shared<TextureImage>();
    img->width = img->height = 4;
    img->srgb = false;
    img->rgba.assign(4 * 4 * 4, 128);
    auto textured = [&](FrameState s) {
        Material& m = s.meshes.edit()[0].materials[0];
        m.baseColorMap = img;
        m.flags |= MatBaseColorMap;
        return s;
    };
    const auto texTraced = ratios(sphereMeans(trace(textured(colored), 16)), sphereMeans(trace(textured(plain), 16)));
    const auto texRastered = ratios(sphereMeans(raster(textured(colored))), sphereMeans(raster(textured(plain))));
    CHECK(texTraced[0].r == doctest::Approx(0.8).epsilon(0.08));
    CHECK(texTraced[2].b == doctest::Approx(0.8).epsilon(0.08));
    CHECK(texTraced[0].r == doctest::Approx(texRastered[0].r).epsilon(0.08));

    // A material that keeps its own colour traces exactly as without colours.
    auto kept = [](FrameState s) {
        s.meshes.edit()[0].materials[0].flags |= MatNoInstanceColor;
        return s;
    };
    CHECK(trace(kept(colored), 4) == trace(kept(plain), 4));
}

namespace
{
/** Stands in for the crash report a crash of this process writes after the work began; returns the folder. */
std::filesystem::path crashReportNow()
{
    const std::filesystem::path d = lila::crash::reportsDir() / ("guardtest_" + std::to_string(_getpid()));
    std::error_code ec;
    std::filesystem::remove_all(d, ec);
    std::filesystem::create_directories(d, ec);
    std::ofstream(d / "report.txt") << "guard test\n";
    return d;
}
} // namespace

TEST_CASE("driver guard drops the marker of work a closed or killed process left, which no crash report follows")
{
    const std::string saved = driverGuard::device();
    const std::string what = "driver guard kill test";
    driverGuard::setDevice("test gpu driver 1");
    driverGuard::clear(what);
    std::error_code ec;
    std::filesystem::remove_all(lila::crash::reportsDir() / ("guardtest_" + std::to_string(_getpid())), ec);
    driverGuard::begin(what);
    driverGuard::setDevice("test gpu driver 1");
    CHECK_FALSE(driverGuard::blocked(what));
    driverGuard::setDevice("test gpu driver 1");
    CHECK_FALSE(driverGuard::blocked(what));

    // A crash report from before the work began is another run's.
    const std::filesystem::path old = crashReportNow();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    driverGuard::begin(what);
    driverGuard::setDevice("test gpu driver 1");
    CHECK_FALSE(driverGuard::blocked(what));
    std::filesystem::remove_all(old, ec);
    driverGuard::setDevice(saved);
}

TEST_CASE("driver guard blocks work that crashed on the same GPU and driver, until the driver changes")
{
    const std::string saved = driverGuard::device();
    const std::string what = "driver guard test";

    driverGuard::setDevice("test gpu driver 1");
    CHECK_FALSE(driverGuard::blocked(what));
    driverGuard::begin(what);
    driverGuard::end(what);
    driverGuard::setDevice("test gpu driver 1");
    CHECK_FALSE(driverGuard::blocked(what));

    // A marker left by a process that crashed blocks the work; setDevice stands in for the next launch.
    driverGuard::begin(what);
    const std::filesystem::path report = crashReportNow();
    driverGuard::setDevice("test gpu driver 1");
    CHECK(driverGuard::blocked(what));
    driverGuard::setDevice("test gpu driver 1");
    CHECK(driverGuard::blocked(what));

    driverGuard::setDevice("test gpu driver 2");
    CHECK_FALSE(driverGuard::blocked(what));
    driverGuard::setDevice("test gpu driver 1");
    CHECK_FALSE(driverGuard::blocked(what));

    driverGuard::setContent(what, "shader 1");
    driverGuard::begin(what);
    crashReportNow();
    driverGuard::setDevice("test gpu driver 1");
    CHECK(driverGuard::blocked(what));
    driverGuard::setContent(what, "shader 2");
    CHECK_FALSE(driverGuard::blocked(what));

    // clear() lifts a block; a finished scope leaves none behind.
    driverGuard::begin(what);
    crashReportNow();
    driverGuard::setDevice("test gpu driver 1");
    driverGuard::setContent(what, "shader 2");
    CHECK(driverGuard::blocked(what));
    driverGuard::clear(what);
    driverGuard::setContent(what, "shader 2");
    CHECK_FALSE(driverGuard::blocked(what));
    {
        driverGuard::Scope scope(what);
    }
    driverGuard::setContent(what, "shader 2");
    CHECK_FALSE(driverGuard::blocked(what));

    std::error_code ec;
    std::filesystem::remove_all(report, ec);
    driverGuard::setDevice(saved);
}

TEST_CASE("compute shaders that crashed the driver are listed by entry point until cleared")
{
    const std::string saved = driverGuard::device();
    driverGuard::setDevice("test gpu driver 1");
    driverGuard::clearCompute();
    const std::string dab = driverGuard::computeName("guardTestCS", 0x1234);

    // A build still running on another thread of this run is not a crash.
    driverGuard::begin(dab);
    CHECK(driverGuard::blockedCompute().empty());
    CHECK_FALSE(driverGuard::blocked(dab));

    // The next run finds the marker that one left behind, with the crash report that followed it.
    const std::filesystem::path report = crashReportNow();
    driverGuard::setDevice("test gpu driver 1");
    CHECK(driverGuard::blockedCompute() == std::vector<std::string>{"guardTestCS"});
    CHECK(driverGuard::blocked(dab));
    CHECK_FALSE(driverGuard::blocked(driverGuard::computeName("guardTestCS", 0x5678)));

    driverGuard::clearCompute();
    CHECK(driverGuard::blockedCompute().empty());
    CHECK_FALSE(driverGuard::blocked(dab));
    std::error_code ec;
    std::filesystem::remove_all(report, ec);
    driverGuard::setDevice(saved);
}

TEST_CASE("traced shadows follow the draws that cast none and the ones none fall on")
{
    if (!tracing())
        return;
    FrameState s = sphereFrame(uniformHdr(0.0f), 5, 8);
    s.meshes.edit()[0].materials[0].baseColor = glm::vec3(0.8f);
    // Beside the view, on the line from the receiver to the light.
    MeshDraw caster = s.meshes[0];
    caster.mesh = sphere(20.0f, 16, 32);
    caster.world = glm::translate(glm::dmat4(1.0), glm::dvec3(95.0, 0.0, 95.0));
    s.meshes.push_back(caster);
    LightDraw sun;
    sun.kind = LightDraw::Directional;
    sun.direction = glm::normalize(glm::vec3(-1.0f, 0.0f, -1.0f));
    sun.radiance = glm::vec3(2.0f);
    sun.castsShadows = true;
    s.lights = {sun};

    auto lit = [&](bool path, uint32_t receiver, uint32_t casts) {
        s.pathTrace.on = path;
        s.pathTrace.bounces = 1;
        s.rtShadows = true;
        s.meshes.edit()[0].flags = DrawShaded | receiver;
        s.meshes.edit()[1].flags = DrawShaded | casts;
        const std::vector<float> hdr = trace(s, 8);
        // Where the line from the caster meets the receiver.
        return hdr[(size_t(32) * 64 + 46) * 4 + 1];
    };
    for (bool path : {true, false})
    {
        CAPTURE(path);
        const float shadowed = lit(path, 0, 0);
        const float open = lit(path, 0, DrawNoCast);
        CHECK(open > 0.05f);
        CHECK(shadowed < open * 0.5f);
        CHECK(lit(path, DrawNoReceive, 0) == doctest::Approx(open).epsilon(0.02));
    }
}
