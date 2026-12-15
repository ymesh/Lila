#include <doctest/doctest.h>

#include "Blocks.h"
#include "ClothGpu.h"
#include "TailorCore.h"

#include "render/Renderer.h"

#include <lila/Nedo.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using namespace tailor;

namespace
{
bool nedoGpuReady()
{
    auto& r = lila::render::Renderer::get();
    if (!(r.running() || r.start()))
    {
        MESSAGE("no GPU for Tailor GPU tests");
        return false;
    }
    return true;
}

/** The shipped weights, or the file LILA_NEDO_WEIGHTS names; null skips. */
const lila::nedo::Network* nedoWeights()
{
    static std::unique_ptr<lila::nedo::Network> own;
    static const lila::nedo::Network* chosen = [] {
        if (const char* path = std::getenv("LILA_NEDO_WEIGHTS"))
        {
            own = lila::nedo::Network::load(path);
            return static_cast<const lila::nedo::Network*>(own.get());
        }
        return lila::nedo::shipped();
    }();
    return chosen;
}

float nedoGap(const Vec3& a, const Vec3& b) { return std::hypot(a[0] - b[0], a[1] - b[1], a[2] - b[2]); }

struct NedoBody
{
    std::vector<Vec3> pts;
    std::vector<std::array<int, 3>> tris;
    Sdf sdf;
    NedoBody()
    {
        mannequin(Body{}, pts, tris);
        sdf = sdfFromMesh(pts, tris, 0.01f, 0.05f);
    }
};
} // namespace

TEST_CASE("gpu nedo: tunic drape matches the CPU mirror and repeats exactly")
{
    if (!nedoGpuReady() || !nedoWeights())
        return;
    const NedoBody body;
    Garment g;
    REQUIRE(buildBlock("tunic", g));
    for (Panel& p : g.panels)
        p.particleDistance = 0.03f;
    const ClothMesh cm = buildClothMesh(g);
    SolverSettings s;
    s.solver = SolverKind::Nedo;
    s.network = nedoWeights();

    // A short solve must match the mirror to float rounding. Rounding differs in exp, tanh and fused multiply-adds, and
    // the optimizer amplifies it over many iterations, so the long run is only checked for repeating exactly.
    for (const int frames : {1, 30})
    {
        s.nedoSubsteps = frames == 1 ? 1 : 5;
        s.nedoIterations = frames == 1 ? 2 : 5;
        ClothSolver cpu;
        cpu.reset(cm, g, s);
        cpu.setColliders({&body.sdf});
        std::vector<std::vector<Vec3>> runs;
        double ms = 0.0;
        for (int run = 0; run < 2; ++run)
        {
            ClothGpu gpu;
            std::string err;
            REQUIRE_MESSAGE(gpu.reset(cm, g, s, &err), err);
            CHECK(gpu.nedoActive());
            gpu.setColliders({&body.sdf});
            const auto t0 = std::chrono::steady_clock::now();
            for (int f = 0; f < frames; ++f)
                REQUIRE_MESSAGE(gpu.step(&err), err);
            ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() / frames;
            runs.push_back(gpu.positions());
        }
        for (int f = 0; f < frames; ++f)
            cpu.step();
        REQUIRE(runs[0].size() == cpu.positions().size());
        float same = 0.f, mirror = 0.f;
        for (size_t i = 0; i < runs[0].size(); ++i)
        {
            same = std::max(same, nedoGap(runs[0][i], runs[1][i]));
            mirror = std::max(mirror, nedoGap(runs[0][i], cpu.positions()[i]));
        }
        MESSAGE("tunic " << cm.rest3d.size() << " verts, " << frames << " frames: GPU NeDO " << ms
                         << " ms/frame, max GPU-CPU gap " << mirror * 1000.f << " mm, run-to-run " << same);
        CHECK(same == 0.f);
        if (frames == 1)
            CHECK(mirror < 1e-5f);
    }
}

TEST_CASE("gpu nedo: hanging pinned sheet holds its pins exactly")
{
    if (!nedoGpuReady() || !nedoWeights())
        return;
    ClothMesh m;
    const int nu = 21, nv = 21;
    for (int j = 0; j < nv; ++j)
        for (int i = 0; i < nu; ++i)
        {
            const float u = 0.5f * float(i) / float(nu - 1), v = 0.5f * float(j) / float(nv - 1);
            m.uv.push_back({u, v});
            m.rest3d.push_back({-0.25f + u, 1.f, -0.25f + v});
            m.vertPanel.push_back(0);
        }
    for (int j = 0; j + 1 < nv; ++j)
        for (int i = 0; i + 1 < nu; ++i)
        {
            const int a = j * nu + i;
            m.tris.push_back({a, a + 1, a + nu + 1});
            m.tris.push_back({a, a + nu + 1, a + nu});
            m.triPanel.push_back(0);
            m.triPanel.push_back(0);
        }
    Garment g;
    g.panels.resize(1);
    SolverSettings s;
    s.solver = SolverKind::Nedo;
    s.network = nedoWeights();
    ClothGpu gpu;
    std::string err;
    REQUIRE_MESSAGE(gpu.reset(m, g, s, &err), err);
    const std::vector<Pin> pins{{0, m.rest3d[0]}, {nu - 1, m.rest3d[nu - 1]}};
    gpu.setPins(pins);
    for (int f = 0; f < 120; ++f)
        REQUIRE_MESSAGE(gpu.step(&err), err);
    for (const Pin& p : pins)
        CHECK(nedoGap(gpu.positions()[size_t(p.vertex)], p.target) < 1e-6f);
    float freeEdge = 0.f;
    for (int i = 0; i < nu; ++i)
        freeEdge += gpu.positions()[size_t((nv - 1) * nu + i)][1] / float(nu);
    CHECK(freeEdge < 0.85f);
}

TEST_CASE("perf: gpu nedo vs avbd" * doctest::skip())
{
    // Run under the perf lock with an idle GPU: lila_tailor_gpu_tests --test-case="perf: gpu nedo*" --no-skip
    if (!nedoGpuReady() || !nedoWeights())
        return;
    const NedoBody body;
    for (const char* block : {"tunic", "onesie", "cloakTunicBelt"})
    {
        Garment g;
        REQUIRE(buildBlock(block, g));
        const ClothMesh cm = buildClothMesh(g);
        for (int solver = 0; solver < 3; ++solver)
        {
            SolverSettings s;
            s.floorY = 0.f;
            if (solver > 0)
            {
                s.solver = SolverKind::Nedo;
                s.network = nedoWeights();
                s.nedoIterations = solver == 1 ? 5 : 20;
            }
            ClothGpu gpu;
            std::string err;
            REQUIRE_MESSAGE(gpu.reset(cm, g, s, &err), err);
            gpu.setColliders({&body.sdf});
            for (int f = 0; f < 10; ++f)
                REQUIRE(gpu.step(&err));
            const int frames = 60;
            const auto t0 = std::chrono::steady_clock::now();
            for (int f = 0; f < frames; ++f)
                REQUIRE(gpu.step(&err));
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() / frames;
            // Run on to the CPU drape tests' frame counts, then measure what the positions alone show.
            const int total = std::string(block) == "tunic" ? 90 : std::string(block) == "onesie" ? 200 : 120;
            for (int f = 10 + frames; f < total; ++f)
                REQUIRE(gpu.step(&err));
            const auto& x = gpu.positions();
            int inside = 0;
            for (const Vec3& p : x)
                inside += body.sdf.sample(p) < -0.005f;
            float gap = 0.f;
            for (const auto& pr : cm.seamPairs)
                gap = std::max(gap, nedoGap(x[size_t(pr[0])], x[size_t(pr[1])]));
            const char* name = solver == 0 ? "AVBD 2x10" : solver == 1 ? "NeDO 5x5" : "NeDO 5x20";
            MESSAGE(std::string(block) << " " << cm.rest3d.size() << " verts, " << std::string(name) << ": " << ms << " ms/frame, inside body " << inside
                          << " after " << std::max(total, 10 + frames) << " frames, max seam gap " << gap * 100.f << " cm");
        }
    }
}


namespace
{
/** Mean angle between neighbouring triangles' normals, degrees: how crumpled a drape is. */
float roughness(const std::vector<Vec3>& x, const std::vector<std::array<int, 3>>& tris)
{
    auto normal = [&](const std::array<int, 3>& t) {
        const Vec3 &a = x[size_t(t[0])], &b = x[size_t(t[1])], &c = x[size_t(t[2])];
        const float u[3] = {b[0] - a[0], b[1] - a[1], b[2] - a[2]}, v[3] = {c[0] - a[0], c[1] - a[1], c[2] - a[2]};
        float n[3] = {u[1] * v[2] - u[2] * v[1], u[2] * v[0] - u[0] * v[2], u[0] * v[1] - u[1] * v[0]};
        const float l = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
        return std::array<float, 3>{n[0] / std::max(l, 1e-12f), n[1] / std::max(l, 1e-12f), n[2] / std::max(l, 1e-12f)};
    };
    std::map<std::pair<int, int>, int> firstFace;
    double sum = 0.0;
    int count = 0;
    for (size_t f = 0; f < tris.size(); ++f)
        for (int k = 0; k < 3; ++k)
        {
            const int a = tris[f][size_t(k)], b = tris[f][size_t((k + 1) % 3)];
            const auto key = std::minmax(a, b);
            auto [it, fresh] = firstFace.try_emplace({key.first, key.second}, int(f));
            if (fresh)
                continue;
            const auto n1 = normal(tris[size_t(it->second)]), n2 = normal(tris[f]);
            const float d = std::clamp(n1[0] * n2[0] + n1[1] * n2[1] + n1[2] * n2[2], -1.f, 1.f);
            sum += std::acos(d) * 180.0 / 3.14159265358979;
            ++count;
        }
    return count ? float(sum / count) : 0.f;
}
} // namespace

TEST_CASE("gate: live-resolution drapes on the GPU, pulled and let go" * doctest::skip())
{
    // Weight selection gate, not a pass/fail test: compare its messages between weights.
    // LILA_NEDO_WEIGHTS=<file> lila_tailor_gpu_tests --test-case="gate:*" --no-skip
    if (!nedoGpuReady() || !nedoWeights())
        return;
    const NedoBody body;
    for (const char* block : {"tunic", "onesie", "cloakTunicBelt"})
    {
        Garment g;
        REQUIRE(buildBlock(block, g));
        const ClothMesh cm = buildClothMesh(g);
        SolverSettings s;
        s.solver = SolverKind::Nedo;
        s.network = nedoWeights();
        s.floorY = 0.f;
        ClothGpu gpu;
        std::string err;
        REQUIRE_MESSAGE(gpu.reset(cm, g, s, &err), err);
        gpu.setColliders({&body.sdf});
        for (int f = 0; f < 240; ++f)
            REQUIRE(gpu.step(&err));
        const std::vector<Vec3> draped = gpu.positions();
        int inside = 0;
        for (const Vec3& p : draped)
            inside += body.sdf.sample(p) < -0.005f;
        float gap = 0.f;
        for (const auto& pr : cm.seamPairs)
            gap = std::max(gap, nedoGap(draped[size_t(pr[0])], draped[size_t(pr[1])]));
        // Pull the front-most point of the lower half 30 cm up and 40 cm forward over half a second, then let go.
        int grabbed = 0;
        for (size_t i = 0; i < draped.size(); ++i)
            if (draped[i][1] < 1.0f && draped[i][2] > draped[size_t(grabbed)][2])
                grabbed = int(i);
        const Vec3 from = draped[size_t(grabbed)];
        for (int f = 0; f < 30; ++f)
        {
            const float t = float(f + 1) / 30.f;
            gpu.setPins({{grabbed, {from[0], from[1] + 0.3f * t, from[2] + 0.4f * t}}});
            REQUIRE(gpu.step(&err));
        }
        gpu.setPins({});
        for (int f = 0; f < 170; ++f)
            REQUIRE(gpu.step(&err));
        const std::vector<Vec3> before = gpu.positions();
        for (int f = 0; f < 10; ++f)
            REQUIRE(gpu.step(&err));
        float back = 0.f, moving = 0.f;
        for (size_t i = 0; i < draped.size(); ++i)
        {
            back = std::max(back, nedoGap(gpu.positions()[i], draped[i]));
            moving = std::max(moving, nedoGap(gpu.positions()[i], before[i]));
        }
        MESSAGE("GATE " << std::string(block) << " verts " << cm.rest3d.size() << " inside " << inside << " seam_cm "
                        << gap * 100.f << " rough_deg " << roughness(draped, cm.tris) << " pull_back_cm " << back * 100.f
                        << " pull_moving_cm " << moving * 100.f << " pull_rough_deg " << roughness(gpu.positions(), cm.tris));
    }
}

TEST_CASE("gate: a canvas sheet dropped over a table on the GPU" * doctest::skip())
{
    if (!nedoGpuReady() || !nedoWeights())
        return;
    // A 1.2 m sheet, 41 x 41 points, dropped from 20 cm above an 80 x 50 x 75 cm table, as drapeSheet does.
    const int n = 41;
    ClothMesh mesh;
    for (int j = 0; j < n; ++j)
        for (int i = 0; i < n; ++i)
        {
            const float u = 1.2f * float(i) / float(n - 1), v = 1.2f * float(j) / float(n - 1);
            mesh.uv.push_back({u, v});
            mesh.rest3d.push_back({-0.6f + u, 0.95f, -0.6f + v});
            mesh.vertPanel.push_back(0);
        }
    for (int j = 0; j + 1 < n; ++j)
        for (int i = 0; i + 1 < n; ++i)
        {
            const int a = j * n + i, b = a + 1, c = a + n, d = c + 1;
            mesh.tris.push_back({a, b, d});
            mesh.tris.push_back({a, d, c});
            mesh.triPanel.push_back(0);
            mesh.triPanel.push_back(0);
        }
    Garment g;
    g.panels.resize(1);
    g.fabrics = {*findFabric("Canvas")};
    std::vector<Vec3> table;
    for (int k = 0; k < 8; ++k)
        table.push_back({(k & 1) ? 0.4f : -0.4f, (k & 2) ? 0.75f : 0.f, (k & 4) ? 0.25f : -0.25f});
    const std::vector<std::array<int, 3>> tableTris = {{0, 2, 3}, {0, 3, 1}, {4, 5, 7}, {4, 7, 6}, {0, 1, 5}, {0, 5, 4},
                                                       {2, 6, 7}, {2, 7, 3}, {0, 4, 6}, {0, 6, 2}, {1, 3, 7}, {1, 7, 5}};
    const Sdf tableSdf = sdfFromMesh(table, tableTris, 0.01f, 0.05f);
    SolverSettings s;
    s.solver = SolverKind::Nedo;
    s.network = nedoWeights();
    s.floorY = 0.f;
    ClothGpu gpu;
    std::string err;
    REQUIRE_MESSAGE(gpu.reset(mesh, g, s, &err), err);
    gpu.setColliders({&tableSdf});
    for (int f = 0; f < 290; ++f)
        REQUIRE(gpu.step(&err));
    const std::vector<Vec3> before = gpu.positions();
    for (int f = 0; f < 10; ++f)
        REQUIRE(gpu.step(&err));
    const auto& x = gpu.positions();
    float top = -1.f, moving = 0.f;
    int below = 0, inside = 0;
    for (size_t i = 0; i < x.size(); ++i)
    {
        top = std::max(top, x[i][1]);
        below += x[i][1] < 0.7f;
        inside += tableSdf.sample(x[i]) < -0.005f;
        moving = std::max(moving, nedoGap(x[i], before[i]));
    }
    MESSAGE("GATE sheet top_cm " << top * 100.f << " hanging_share " << float(below) / float(x.size()) << " inside " << inside
                                 << " rough_deg " << roughness(x, mesh.tris) << " moving_cm " << moving * 100.f);
}
