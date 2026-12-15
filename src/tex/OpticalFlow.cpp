#include "tex/OpticalFlow.h"

#include "core/Log.h"
#include "core/Paths.h"
#include "core/Profile.h"

#include <tbb/parallel_for.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <format>
#include <fstream>
#include <mutex>

namespace fs = std::filesystem;

namespace lila::tex::flow
{
namespace
{
/** Bumped when the solver changes, so flow cached by an older one is worked out again. */
constexpr int kVersion = 1;

struct Plane
{
    int w = 0;
    int h = 0;
    std::vector<float> v;

    float at(int x, int y) const { return v[size_t(std::clamp(y, 0, h - 1)) * size_t(w) + size_t(std::clamp(x, 0, w - 1))]; }
    float& operator()(int x, int y) { return v[size_t(y) * size_t(w) + size_t(x)]; }
    float bilinear(float x, float y) const
    {
        const float fx = std::floor(x), fy = std::floor(y);
        const int ix = int(fx), iy = int(fy);
        const float tx = x - fx, ty = y - fy;
        const float a = at(ix, iy) + (at(ix + 1, iy) - at(ix, iy)) * tx;
        const float b = at(ix, iy + 1) + (at(ix + 1, iy + 1) - at(ix, iy + 1)) * tx;
        return a + (b - a) * ty;
    }
};

struct Settings
{
    int size;       // longest side of the finest level
    int warps;      // re-linearisations per level
    int iterations; // SOR sweeps per warp
    float smooth;   // smoothness weight against the data term
};

Settings settingsFor(Quality q) { return q == Quality::Accurate ? Settings{640, 5, 60, 0.012f} : Settings{256, 3, 30, 0.012f}; }

void parallelRows(int h, const auto& fn)
{
    tbb::parallel_for(0, h, [&](int y) { fn(y); });
}

/** Luminance weighted by alpha, so a fading-out texel counts as darker. */
Plane gray(const image::Image& img)
{
    Plane p{img.width, img.height, std::vector<float>(size_t(img.width) * size_t(img.height))};
    parallelRows(img.height, [&](int y) {
        for (int x = 0; x < img.width; ++x)
        {
            const float* c = &img.rgba[(size_t(y) * size_t(img.width) + size_t(x)) * 4];
            p(x, y) = (0.2126f * c[0] + 0.7152f * c[1] + 0.0722f * c[2]) * std::clamp(c[3], 0.0f, 1.0f);
        }
    });
    return p;
}

Plane half(const Plane& p)
{
    Plane out{std::max(1, p.w / 2), std::max(1, p.h / 2), {}};
    out.v.resize(size_t(out.w) * size_t(out.h));
    parallelRows(out.h, [&](int y) {
        for (int x = 0; x < out.w; ++x)
            out(x, y) = 0.25f * (p.at(2 * x, 2 * y) + p.at(2 * x + 1, 2 * y) + p.at(2 * x, 2 * y + 1) + p.at(2 * x + 1, 2 * y + 1));
    });
    return out;
}

/** A 5-tap binomial blur, which steadies the gradients the solver reads. */
Plane smoothed(const Plane& p)
{
    static constexpr std::array<float, 5> k{1.0f / 16, 4.0f / 16, 6.0f / 16, 4.0f / 16, 1.0f / 16};
    Plane tmp = p, out = p;
    parallelRows(p.h, [&](int y) {
        for (int x = 0; x < p.w; ++x)
        {
            float s = 0.0f;
            for (int i = 0; i < 5; ++i)
                s += k[size_t(i)] * p.at(x + i - 2, y);
            tmp(x, y) = s;
        }
    });
    parallelRows(p.h, [&](int y) {
        for (int x = 0; x < p.w; ++x)
        {
            float s = 0.0f;
            for (int i = 0; i < 5; ++i)
                s += k[size_t(i)] * tmp.at(x, y + i - 2);
            out(x, y) = s;
        }
    });
    return out;
}

Plane medianed(const Plane& p)
{
    Plane out = p;
    parallelRows(p.h, [&](int y) {
        for (int x = 0; x < p.w; ++x)
        {
            std::array<float, 9> n;
            for (int j = 0; j < 9; ++j)
                n[size_t(j)] = p.at(x + j % 3 - 1, y + j / 3 - 1);
            std::nth_element(n.begin(), n.begin() + 4, n.end());
            out(x, y) = n[4];
        }
    });
    return out;
}

Plane resized(const Plane& p, int w, int h, float scale)
{
    Plane out{w, h, std::vector<float>(size_t(w) * size_t(h))};
    const float sx = float(p.w) / float(w), sy = float(p.h) / float(h);
    parallelRows(h, [&](int y) {
        for (int x = 0; x < w; ++x)
            out(x, y) = scale * p.bilinear((float(x) + 0.5f) * sx - 0.5f, (float(y) + 0.5f) * sy - 0.5f);
    });
    return out;
}

/**
 * Refines u, v (pixels, a(x) ~ b(x + u)) on one level: each warp re-linearises b around the current flow, then red-black
 * SOR solves the quadratic smoothness and robust (Charbonnier) data terms for the update.
 */
void refine(const Plane& a, const Plane& b, Plane& u, Plane& v, const Settings& s)
{
    const int w = a.w, h = a.h;
    const size_t n = size_t(w) * size_t(h);
    std::vector<float> ix(n), iy(n), it(n), wd(n);
    for (int warp = 0; warp < s.warps; ++warp)
    {
        const Plane u0 = u, v0 = v;
        parallelRows(h, [&](int y) {
            for (int x = 0; x < w; ++x)
            {
                const size_t i = size_t(y) * size_t(w) + size_t(x);
                const float px = float(x) + u0.v[i], py = float(y) + v0.v[i];
                const float bw = b.bilinear(px, py);
                // Gradients averaged over both frames hold up better than either alone.
                const float gx = 0.5f * (0.5f * (b.bilinear(px + 1, py) - b.bilinear(px - 1, py)) + 0.5f * (a.at(x + 1, y) - a.at(x - 1, y)));
                const float gy = 0.5f * (0.5f * (b.bilinear(px, py + 1) - b.bilinear(px, py - 1)) + 0.5f * (a.at(x, y + 1) - a.at(x, y - 1)));
                ix[i] = gx;
                iy[i] = gy;
                it[i] = bw - a.v[i];
                wd[i] = 1.0f;
            }
        });
        constexpr float kOmega = 1.8f, kEps = 0.001f;
        for (int iter = 0; iter < s.iterations; ++iter)
        {
            if (iter % 10 == 0)
                parallelRows(h, [&](int y) {
                    for (int x = 0; x < w; ++x)
                    {
                        const size_t i = size_t(y) * size_t(w) + size_t(x);
                        const float r = ix[i] * (u.v[i] - u0.v[i]) + iy[i] * (v.v[i] - v0.v[i]) + it[i];
                        wd[i] = 1.0f / std::sqrt(r * r + kEps * kEps) * kEps;
                    }
                });
            for (int colour = 0; colour < 2; ++colour)
                parallelRows(h, [&](int y) {
                    for (int x = (y + colour) & 1; x < w; x += 2)
                    {
                        const size_t i = size_t(y) * size_t(w) + size_t(x);
                        float su = 0.0f, sv = 0.0f;
                        int count = 0;
                        auto take = [&](int nx, int ny) {
                            if (nx < 0 || ny < 0 || nx >= w || ny >= h)
                                return;
                            const size_t j = size_t(ny) * size_t(w) + size_t(nx);
                            su += u.v[j];
                            sv += v.v[j];
                            ++count;
                        };
                        take(x - 1, y);
                        take(x + 1, y);
                        take(x, y - 1);
                        take(x, y + 1);
                        const float d = wd[i], gx = ix[i], gy = iy[i];
                        const float al = s.smooth;
                        const float a11 = d * gx * gx + al * float(count), a12 = d * gx * gy, a22 = d * gy * gy + al * float(count);
                        const float b1 = al * su + d * (gx * gx * u0.v[i] + gx * gy * v0.v[i] - gx * it[i]);
                        const float b2 = al * sv + d * (gx * gy * u0.v[i] + gy * gy * v0.v[i] - gy * it[i]);
                        const float det = a11 * a22 - a12 * a12;
                        if (std::abs(det) < 1e-12f)
                            continue;
                        const float nu = (b1 * a22 - b2 * a12) / det, nv = (a11 * b2 - a12 * b1) / det;
                        u.v[i] += kOmega * (nu - u.v[i]);
                        v.v[i] += kOmega * (nv - v.v[i]);
                    }
                });
        }
        u = medianed(u);
        v = medianed(v);
    }
}

/** Flow from a to b in pixels of the finest level. */
std::pair<Plane, Plane> solve(const Plane& a, const Plane& b, const Settings& s)
{
    std::vector<Plane> pa{smoothed(a)}, pb{smoothed(b)};
    while (std::min(pa.back().w, pa.back().h) >= 32 && pa.size() < 8)
    {
        pa.push_back(smoothed(half(pa.back())));
        pb.push_back(smoothed(half(pb.back())));
    }
    Plane u{pa.back().w, pa.back().h, std::vector<float>(size_t(pa.back().w) * size_t(pa.back().h))}, v = u;
    for (size_t level = pa.size(); level-- > 0;)
    {
        const Plane& la = pa[level];
        if (u.w != la.w || u.h != la.h)
        {
            const float sx = float(la.w) / float(u.w), sy = float(la.h) / float(u.h);
            u = resized(u, la.w, la.h, sx);
            v = resized(v, la.w, la.h, sy);
        }
        refine(la, pb[level], u, v, s);
    }
    return {std::move(u), std::move(v)};
}

/** Both frames at the working size and on one brightness scale. */
std::pair<Plane, Plane> working(const image::Image& a, const image::Image& b, int size)
{
    auto fit = [&](const image::Image& img) {
        const int longest = std::max(img.width, img.height);
        if (longest <= size)
            return gray(img);
        const double k = double(size) / double(longest);
        return gray(image::downsampled(img, std::max(1, int(std::lround(img.width * k))), std::max(1, int(std::lround(img.height * k)))));
    };
    Plane pa = fit(a), pb = fit(b);
    if (pb.w != pa.w || pb.h != pa.h)
        pb = resized(pb, pa.w, pa.h, 1.0f);
    float top = 1e-6f;
    for (float x : pa.v)
        top = std::max(top, x);
    for (float x : pb.v)
        top = std::max(top, x);
    for (float& x : pa.v)
        x /= top;
    for (float& x : pb.v)
        x /= top;
    return {std::move(pa), std::move(pb)};
}

std::string stampOf(const fs::path& p)
{
    std::error_code ec;
    const auto size = fs::file_size(p, ec);
    const auto time = fs::last_write_time(p, ec);
    return std::format("{}|{}|{}", paths::toUtf8(p), ec ? 0 : size, ec ? 0 : time.time_since_epoch().count());
}

bool writable(const fs::path& dir)
{
    std::error_code ec;
    fs::create_directories(dir, ec);
    if (ec)
        return false;
    const fs::path probe = dir / ".write-test";
    {
        std::ofstream f(probe);
        if (!f)
            return false;
    }
    fs::remove(probe, ec);
    return true;
}
} // namespace

image::Image compute(const image::Image& a, const image::Image& b, Quality quality)
{
    LILA_ZONE();
    const Settings s = settingsFor(quality);
    auto [pa, pb] = working(a, b, s.size);
    auto [fu, fv] = solve(pa, pb, s);
    auto [bu, bv] = solve(pb, pa, s);
    image::Image out{pa.w, pa.h, std::vector<float>(size_t(pa.w) * size_t(pa.h) * 4)};
    for (size_t i = 0; i < fu.v.size(); ++i)
    {
        out.rgba[i * 4 + 0] = fu.v[i] / float(pa.w);
        out.rgba[i * 4 + 1] = -fv.v[i] / float(pa.h);
        out.rgba[i * 4 + 2] = bu.v[i] / float(pa.w);
        out.rgba[i * 4 + 3] = -bv.v[i] / float(pa.h);
    }
    return out;
}

fs::path cacheFolder(const std::string& a) { return paths::fromUtf8(a).parent_path() / ".lilaflow"; }

std::string cached(const std::string& a, const std::string& b, Quality quality, std::string* err)
{
    const fs::path pa = paths::fromUtf8(a), pb = paths::fromUtf8(b);
    const std::string key = std::format("{}#{}#{}#{}", stampOf(pa), stampOf(pb), int(quality), kVersion);
    const std::string name = std::format("{}-{:016x}.exr", paths::toUtf8(pa.stem()), std::hash<std::string>{}(key));
    fs::path dir = cacheFolder(a);
    std::error_code ec;
    if (fs::exists(dir / name, ec))
        return paths::toUtf8(dir / name);
    const fs::path fallback = paths::userConfigDir() / "cache" / "flow";
    if (fs::exists(fallback / name, ec))
        return paths::toUtf8(fallback / name);

    // One at a time: a pair asked for twice is worked out once, and two solves don't fight for the cores.
    static std::mutex mutex;
    std::scoped_lock lock(mutex);
    if (fs::exists(dir / name, ec))
        return paths::toUtf8(dir / name);
    const auto started = std::chrono::steady_clock::now();
    std::string readErr;
    const image::Image ia = image::read(pa, &readErr);
    const image::Image ib = ia.width > 0 ? image::read(pb, &readErr) : image::Image{};
    if (ia.width <= 0 || ib.width <= 0)
    {
        if (err)
            *err = readErr.empty() ? "couldn't read " + paths::toUtf8((ia.width <= 0 ? pa : pb).filename()) : readErr;
        return {};
    }
    const image::Image flow = compute(ia, ib, quality);
    if (!writable(dir))
        dir = fallback;
    fs::create_directories(dir, ec);
    image::writeExr(dir / name, flow.width, flow.height, flow.rgba, 16);
    log::info("Image Sequence: motion from {} to {} in {:.2f} s", paths::toUtf8(pa.filename()), paths::toUtf8(pb.filename()),
              std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count());
    return paths::toUtf8(dir / name);
}
} // namespace lila::tex::flow
