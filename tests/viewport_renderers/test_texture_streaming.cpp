#include <doctest/doctest.h>

#include "core/Dds.h"
#include "render/Renderer.h"
#include "render/TextureStreaming.h"
#include "ui/Camera.h"

#include <chrono>
#include <filesystem>
#include <tuple>
#include <utility>

#ifdef _WIN32
#include <windows.h>

using namespace lila;
using namespace lila::render;
namespace fs = std::filesystem;

namespace
{
HWND streamingWindow()
{
    static const wchar_t* cls = L"LilaStreamingTestWindow";
    static bool registered = false;
    if (!std::exchange(registered, true))
    {
        WNDCLASSW wc{};
        wc.lpfnWndProc = DefWindowProcW;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = cls;
        RegisterClassW(&wc);
    }
    HWND w = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, cls, L"streaming test", WS_POPUP, -20000, -20000, 320, 240, nullptr,
                             nullptr, GetModuleHandleW(nullptr), nullptr);
    ShowWindow(w, SW_SHOWNOACTIVATE);
    return w;
}

void pumpMessages()
{
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
    {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

/** A unit quad with its UV square across it. */
std::shared_ptr<RenderMesh> texturedQuad()
{
    auto m = std::make_shared<RenderMesh>();
    for (int c = 0; c < 4; ++c)
    {
        MeshVertex v{};
        v.pos = glm::vec3((c & 1) ? 1.0f : -1.0f, (c & 2) ? 1.0f : -1.0f, 0.0f);
        v.normal = glm::vec3(0.0f, 0.0f, 1.0f);
        v.uv = glm::vec2((c & 1) ? 1.0f : 0.0f, (c & 2) ? 1.0f : 0.0f);
        v.tangent = glm::vec4(1.0f, 0.0f, 0.0f, 1.0f);
        m->vertices.push_back(v);
    }
    m->indices = {0, 1, 3, 0, 3, 2};
    m->boundsMin = glm::vec3(-1.0f, -1.0f, 0.0f);
    m->boundsMax = glm::vec3(1.0f, 1.0f, 0.0f);
    return m;
}

/** A 1024 BC7 chain on disk, as a streamed texture. */
TexturePtr streamedTexture(const fs::path& file)
{
    std::vector<uint8_t> rgba(1024 * 1024 * 4);
    for (size_t i = 0; i < rgba.size(); ++i)
        rgba[i] = uint8_t((i * 7) ^ (i >> 12));
    const dds::File chain = dds::compress(dds::Format::BC7, 1024, 1024, std::move(rgba), true, false);
    REQUIRE(dds::write(file, chain));
    auto t = std::make_shared<TextureImage>();
    t->width = t->height = 1024;
    t->srgb = true;
    auto s = std::make_shared<StreamedTexels>();
    s->file = file;
    s->format = dds::Format::BC7;
    s->mipLevels = int(chain.levels.size());
    t->stream = s;
    return t;
}

FrameState quadFrame(const std::shared_ptr<RenderMesh>& mesh, const TexturePtr& map, double distance)
{
    FrameState s;
    s.grid = false;
    s.envBackground = false;
    s.ambientOcclusion = false;
    s.groundShadow = 0.0f;
    s.msaaSamples = 1;
    s.lighting = FrameState::Lighting::Studio;
    ui::Camera cam;
    cam.frame(glm::dvec3(0.0), distance, 320.0 / 240.0);
    s.view = cam.view();
    s.proj = cam.proj(320.0 / 240.0);
    s.eye = cam.eye();
    MeshDraw d;
    d.mesh = mesh;
    d.flags = DrawShaded;
    Material m;
    m.baseColorMap = map;
    m.flags |= MatBaseColorMap;
    d.materials = std::vector<Material>{m};
    s.meshes.push_back(d);
    return s;
}

/** Draws until no reads are pending and the streamed bytes settle (no change over 30 frames), or a timeout; the bytes then. */
uint64_t settle(Renderer& r, ViewportId vp, const FrameState& s)
{
    uint64_t last = ~0ull;
    int still = 0;
    const auto t0 = std::chrono::steady_clock::now();
    const auto limit = std::chrono::seconds(90);
    while (still < 30 && std::chrono::steady_clock::now() - t0 < limit)
    {
        const uint64_t frames = r.stats(vp).frames;
        r.submit(vp, s);
        while (r.stats(vp).frames == frames && std::chrono::steady_clock::now() - t0 < limit)
        {
            pumpMessages();
            Sleep(1);
        }
        const Renderer::FrameStats stats = r.stats(vp);
        const uint64_t bytes = stats.streamedBytes;
        // Under load a read can take longer than 30 frames, so bytes alone can look settled while levels are still coming.
        still = bytes == last && stats.streamReads == 0 ? still + 1 : 0;
        last = bytes;
    }
    return last;
}
} // namespace

TEST_CASE("streaming: a level is asked for by how large the texture shows")
{
    CHECK(streaming::levelFor(0.5) == 0);
    CHECK(streaming::levelFor(1.0) == 0);
    CHECK(streaming::levelFor(2.0) == 1);
    CHECK(streaming::levelFor(5.0) == 2);
    CHECK(streaming::uvDensity(*texturedQuad()) == doctest::Approx(0.5f)); // UV area 1 over world area 4
}

TEST_CASE("streaming: a far texture keeps coarse levels and finer ones load as it comes close")
{
    Renderer& r = Renderer::get();
    if (!r.running() && !r.start())
    {
        MESSAGE("no GPU");
        return;
    }
    const fs::path file = fs::temp_directory_path() / "lila_test_streamed.dds";
    const TexturePtr map = streamedTexture(file);
    HWND hwnd = streamingWindow();
    REQUIRE(hwnd);
    const ViewportId vp = r.addViewport(uintptr_t(hwnd), 320, 240);
    const std::shared_ptr<RenderMesh> mesh = texturedQuad();

    const uint64_t farBytes = settle(r, vp, quadFrame(mesh, map, 400.0));
    const uint64_t nearBytes = settle(r, vp, quadFrame(mesh, map, 0.2));
    CHECK(r.stats(vp).streamedTextures >= 1);
    CHECK(farBytes > 0);
    // The full 1024 chain is about 1.4 MB of BC7; far away only its small levels stay resident.
    CHECK(farBytes < 64 * 1024);
    CHECK(nearBytes > 256 * 1024);

    r.removeViewport(vp);
    DestroyWindow(hwnd);
    std::error_code ec; // the loader may still hold the file open
    fs::remove(file, ec);
}
#endif

#ifdef _WIN32
TEST_CASE("streaming: the GPU encoder's blocks decode close to their source")
{
    Renderer& r = Renderer::get();
    if (!r.running() && !r.start())
    {
        MESSAGE("no GPU");
        return;
    }
    streaming::installGpuEncoder();
    const int w = 256, h = 128;
    std::vector<uint8_t> src(size_t(w) * h * 4);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
        {
            uint8_t* p = &src[(size_t(y) * w + x) * 4];
            p[0] = uint8_t(x);
            p[1] = uint8_t(y * 2);
            p[2] = uint8_t(255 - x);
            p[3] = uint8_t(128 + (x + y) % 64);
        }
    for (auto [format, channels, limit] : {std::tuple{dds::Format::BC7, 4, 10}, {dds::Format::BC1, 3, 16}, {dds::Format::BC4, 1, 10}, {dds::Format::BC5, 2, 10}})
    {
        CAPTURE(int(format));
        const auto t0 = std::chrono::steady_clock::now();
        const std::vector<uint8_t> blocks = dds::encode(format, w, h, src.data(), true);
        MESSAGE("ms " << std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
        REQUIRE(blocks.size() == dds::levelBytes(format, w, h));
        const std::vector<uint8_t> back = dds::decodeRgba8(format, w, h, blocks.data());
        int worst = 0;
        for (size_t i = 0; i < src.size(); ++i)
            if (int(i % 4) < channels)
                worst = std::max(worst, std::abs(int(src[i]) - int(back[i])));
        CHECK(worst <= limit);
    }
    // A large level, GPU then CPU: the GPU's blocks differ (it ran) and it is faster.
    std::vector<uint8_t> big(size_t(2048) * 2048 * 4);
    for (size_t i = 0; i < big.size(); ++i)
        big[i] = uint8_t((i * 2654435761u) >> 13);
    auto t0 = std::chrono::steady_clock::now();
    const std::vector<uint8_t> gpu = dds::encode(dds::Format::BC7, 2048, 2048, big.data(), true);
    const double gpuMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    dds::setBlockEncoder(nullptr);
    t0 = std::chrono::steady_clock::now();
    const std::vector<uint8_t> cpu = dds::encode(dds::Format::BC7, 2048, 2048, big.data(), true);
    const double cpuMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    MESSAGE("2048 BC7 gpu ms " << gpuMs << " cpu ms " << cpuMs);
    CHECK(gpu != cpu);
}
#endif
