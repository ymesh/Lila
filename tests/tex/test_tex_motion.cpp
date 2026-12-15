#include "TexTest.h"

#include "core/Paths.h"
#include "scene/Anim.h"
#include "tex/OpticalFlow.h"

#include <chrono>
#include <filesystem>
#include <format>
#include <functional>

using namespace textest;

namespace
{
namespace fs = std::filesystem;

constexpr int kMotionSize = 128;

/** A smooth, busy, non-repeating pattern in [0, 1] over pixel coordinates, with detail at several scales. */
float motionPattern(double x, double y)
{
    double v = 0.5 + 0.18 * std::sin(x * 0.11 + y * 0.05) + 0.14 * std::sin(x * 0.037 - y * 0.13 + 1.3) + 0.1 * std::cos((x + 2.0 * y) * 0.21);
    for (const auto& [cx, cy, r, s] : {std::tuple{40.0, 50.0, 9.0, 0.35}, {90.0, 30.0, 6.0, -0.3}, {70.0, 95.0, 12.0, 0.25}, {20.0, 110.0, 7.0, -0.25}})
        v += s * std::exp(-((x - cx) * (x - cx) + (y - cy) * (y - cy)) / (2.0 * r * r));
    return float(std::clamp(v, 0.0, 1.0));
}

/** The occluder's own pattern: the ground's, inverted and offset, so it can't be mistaken for the ground or for itself a period along. */
float occluder(double x, double y) { return 1.0f - motionPattern(x * 1.3 + 70.0, y * 1.3 + 15.0); }

/** A frame at sequence time t: the texel at pixel (x, y), y down. */
using Scene = std::function<float(double x, double y, double t)>;

image::Image motionFrame(const Scene& scene, double t)
{
    image::Image img{kMotionSize, kMotionSize, std::vector<float>(size_t(kMotionSize) * kMotionSize * 4)};
    for (int y = 0; y < kMotionSize; ++y)
        for (int x = 0; x < kMotionSize; ++x)
        {
            const float v = scene(x + 0.5, y + 0.5, t);
            float* c = &img.rgba[(size_t(y) * kMotionSize + size_t(x)) * 4];
            c[0] = c[1] = c[2] = v;
            c[3] = 1.0f;
        }
    return img;
}

const double kC = kMotionSize * 0.5;

Scene translating() { return [](double x, double y, double t) { return motionPattern(x - 6.0 * t, y + 3.0 * t); }; }

Scene rotating()
{
    return [](double x, double y, double t) {
        const double a = -t * 6.0 * 3.14159265358979 / 180.0;
        const double dx = x - kC, dy = y - kC;
        return motionPattern(kC + dx * std::cos(a) - dy * std::sin(a), kC + dx * std::sin(a) + dy * std::cos(a));
    };
}

Scene scaling()
{
    return [](double x, double y, double t) {
        const double s = std::pow(1.07, t);
        return motionPattern(kC + (x - kC) / s, kC + (y - kC) / s);
    };
}

/** A patterned square sliding right across a still ground, hiding and showing it. */
Scene occluding()
{
    return [](double x, double y, double t) {
        const double left = 24.0 + 8.0 * t, top = 44.0;
        if (x >= left && x < left + 40.0 && y >= top && y < top + 40.0)
            return occluder(x - left, y - top);
        return motionPattern(x, y);
    };
}

fs::path writeSequence(const std::string& name, const Scene& scene, int frames = 4)
{
    const fs::path dir = tempDir("motion_" + name);
    std::error_code ec;
    fs::remove_all(flow::cacheFolder(paths::toUtf8(dir / "f_0000.exr")), ec);
    for (int i = 0; i < frames; ++i)
        image::write(dir / std::format("f_{:04}.exr", i), motionFrame(scene, double(i)), 32);
    return dir;
}

/** Mean absolute difference over the image less a border, where texels come in from outside the frame. */
double interiorError(const image::Image& a, const image::Image& b, int border = 12)
{
    double sum = 0.0;
    int n = 0;
    for (int y = border; y < a.height - border; ++y)
        for (int x = border; x < a.width - border; ++x)
        {
            sum += std::abs(double(texel(a, x, y)[0]) - double(texel(b, x, y)[0]));
            ++n;
        }
    return sum / std::max(1, n);
}

void buildMotionSet(const fs::path& dir)
{
    run("newScene");
    run("texCreateSet", {{"args", {"Fx"}}, {"resolution", kMotionSize}});
    run("texAddNode", {{"args", {"Fx", "imageSequence"}}, {"name", "Seq"}});
    run("texSetValue", {{"args", {"Fx", "Seq.file", paths::toUtf8(dir / "f_0000.exr")}}});
    run("texSetValue", {{"args", {"Fx", "Seq.speed", 0.25}}});
    run("texSetValue", {{"args", {"Fx", "Seq.loop", "hold"}}});
    run("texSetValue", {{"args", {"Fx", "Seq.wrap", "extend"}}});
    run("texConnect", {{"args", {"Fx", "Seq.out", "Output.baseColor"}}});
}

/** The set's base colour at a scene frame. Speed 0.25 from frame 1 puts sequence position (frame - 1) / 4 on it. */
image::Image shownAt(const fs::path& dir, double sceneFrame)
{
    run("currentTime", {{"args", {scene::anim::secondsOf(sceneFrame)}}});
    run("texEvaluate", {{"args", {"Fx"}}, {"folder", paths::toUtf8(dir / "out")}, {"channels", {"baseColor"}}, {"format", "exr"}, {"backend", "cpu"}});
    return image::read(dir / "out" / "Fx_baseColor.exr");
}

struct Errors
{
    double hold, blend, motion;
};

/** Each interpolation's error against the true in-between frame, at sequence positions 1.25, 1.5 and 1.75. */
Errors measure(const std::string& name, const Scene& scene)
{
    const fs::path dir = writeSequence(name, scene);
    buildMotionSet(dir);
    Errors e{};
    for (const char* mode : {"hold", "blend", "motion"})
    {
        run("texSetValue", {{"args", {"Fx", "Seq.interpolation", mode}}});
        double sum = 0.0;
        for (const double position : {1.25, 1.5, 1.75})
            sum += interiorError(shownAt(dir, 1.0 + position * 4.0), motionFrame(scene, position));
        (std::string(mode) == "hold" ? e.hold : std::string(mode) == "blend" ? e.blend : e.motion) = sum / 3.0;
    }
    MESSAGE(name << ": mean abs error hold " << e.hold << ", blend " << e.blend << ", motion " << e.motion);
    return e;
}
} // namespace

TEST_CASE("tex motion: the flow between two frames follows a known translation")
{
    const Scene scene = translating();
    for (const flow::Quality q : {flow::Quality::Fast, flow::Quality::Accurate})
    {
        const auto started = std::chrono::steady_clock::now();
        const image::Image f = flow::compute(motionFrame(scene, 0.0), motionFrame(scene, 1.0), q);
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
        REQUIRE(f.width == kMotionSize);
        double sx = 0, sy = 0, bx = 0, by = 0;
        int n = 0;
        for (int y = 16; y < kMotionSize - 16; ++y)
            for (int x = 16; x < kMotionSize - 16; ++x)
            {
                const float* m = texel(f, x, y);
                sx += m[0], sy += m[1], bx += m[2], by += m[3];
                ++n;
            }
        // 6 px right and 3 px up per frame, in uv (v up).
        const std::string label = q == flow::Quality::Fast ? "fast" : "accurate";
        MESSAGE(label << ": " << ms << " ms for both directions at " << kMotionSize << " px, forward " << sx / n * kMotionSize << ", " << sy / n * kMotionSize << " px");
        CHECK(sx / n * kMotionSize == doctest::Approx(6.0).epsilon(0.05));
        CHECK(sy / n * kMotionSize == doctest::Approx(3.0).epsilon(0.05));
        CHECK(bx / n * kMotionSize == doctest::Approx(-6.0).epsilon(0.05));
        CHECK(by / n * kMotionSize == doctest::Approx(-3.0).epsilon(0.05));
    }
}

TEST_CASE("tex motion: motion interpolation beats a crossfade on moving frames")
{
    const Errors t = measure("translate", translating());
    CHECK(t.motion < 0.5 * t.blend);
    const Errors r = measure("rotate", rotating());
    CHECK(r.motion < 0.6 * r.blend);
    const Errors s = measure("scale", scaling());
    CHECK(s.motion < 0.5 * s.blend);
    // Where the square uncovers the ground there is nothing to move into place, but the rest still lines up.
    const Errors o = measure("occlusion", occluding());
    CHECK(o.motion < o.blend);
}

TEST_CASE("tex motion: flow is cached beside the frames, once per pair")
{
    const fs::path dir = writeSequence("cache", translating());
    const std::string a = paths::toUtf8(dir / "f_0000.exr"), b = paths::toUtf8(dir / "f_0001.exr");
    const std::string first = flow::cached(a, b, flow::Quality::Fast);
    REQUIRE_FALSE(first.empty());
    CHECK(fs::path(paths::fromUtf8(first)).parent_path() == flow::cacheFolder(a));
    const auto stamp = fs::last_write_time(paths::fromUtf8(first));
    CHECK(flow::cached(a, b, flow::Quality::Fast) == first);
    CHECK(fs::last_write_time(paths::fromUtf8(first)) == stamp);
    MESSAGE("cached flow: " << fs::file_size(paths::fromUtf8(first)) << " bytes for a " << kMotionSize << " px pair");
    // Another quality is another file.
    CHECK(flow::cached(a, b, flow::Quality::Accurate) != first);

    std::string err;
    CHECK(flow::cached(paths::toUtf8(dir / "missing_0000.exr"), b, flow::Quality::Fast, &err).empty());
    CHECK_FALSE(err.empty());
}

TEST_CASE("tex motion: Show Motion draws the flow, and blend reads no flow")
{
    const fs::path dir = writeSequence("show", translating());
    buildMotionSet(dir);
    run("texSetValue", {{"args", {"Fx", "Seq.interpolation", "motion"}}});
    run("texSetValue", {{"args", {"Fx", "Seq.showMotion", true}}});
    const image::Image shown = shownAt(dir, 7.0);
    const float* c = texel(shown, kMotionSize / 2, kMotionSize / 2);
    // Right and up: red and green above mid grey.
    CHECK(c[0] > 0.6f);
    CHECK(c[1] > 0.55f);
    run("texSetValue", {{"args", {"Fx", "Seq.interpolation", "blend"}}});
    CHECK(texel(shownAt(dir, 7.0), kMotionSize / 2, kMotionSize / 2)[0] == doctest::Approx(0.5f));
    run("texSetValue", {{"args", {"Fx", "Seq.showMotion", false}}});
    const image::Image blended = shownAt(dir, 7.0);
    // Blend reads both frames where they are: their plain average, with no flow left over from Motion.
    image::Image average = motionFrame(translating(), 1.0);
    const image::Image second = motionFrame(translating(), 2.0);
    for (size_t i = 0; i < average.rgba.size(); ++i)
        average.rgba[i] = 0.5f * (average.rgba[i] + second.rgba[i]);
    CHECK(interiorError(blended, average, 0) < 1e-3);
}

TEST_CASE("tex motion: timings and cache sizes at full working size" * doctest::skip())
{
    // Not a check: run with --no-skip to measure. Frames larger than the working size are scaled down first.
    const Scene scene = translating();
    auto big = [&](double t) {
        image::Image img{1024, 1024, std::vector<float>(size_t(1024) * 1024 * 4)};
        for (int y = 0; y < 1024; ++y)
            for (int x = 0; x < 1024; ++x)
            {
                float* c = &img.rgba[(size_t(y) * 1024 + size_t(x)) * 4];
                c[0] = c[1] = c[2] = scene(x / 8.0, y / 8.0, t);
                c[3] = 1.0f;
            }
        return img;
    };
    const image::Image a = big(0.0), b = big(1.0);
    const fs::path dir = tempDir("motion_sizes");
    for (const flow::Quality q : {flow::Quality::Fast, flow::Quality::Accurate})
    {
        const auto started = std::chrono::steady_clock::now();
        const image::Image f = flow::compute(a, b, q);
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
        const fs::path out = dir / std::format("flow_{}.exr", int(q));
        image::writeExr(out, f.width, f.height, f.rgba, 16);
        MESSAGE((q == flow::Quality::Fast ? std::string("fast") : std::string("accurate")) << ": " << f.width << " px flow from 1024 px frames in " << ms
                                                                                           << " ms, " << fs::file_size(out) << " bytes cached");
    }
}
