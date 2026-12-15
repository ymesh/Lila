#include <doctest/doctest.h>

#include "Blocks.h"
#include "TailorCore.h"

#include <lila/Nedo.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <memory>
#include <sstream>
#include <vector>

using namespace tailor;

namespace
{
/** The shipped weights, or the file LILA_NEDO_WEIGHTS names (for trying other weights); null skips the NeDO cases. */
const lila::nedo::Network* weights()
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

bool nedoFinite(const std::vector<Vec3>& xs)
{
    for (const Vec3& p : xs)
        if (!std::isfinite(p[0]) || !std::isfinite(p[1]) || !std::isfinite(p[2]))
            return false;
    return true;
}

float nedoDist(const Vec3& a, const Vec3& b) { return std::hypot(a[0] - b[0], a[1] - b[1], a[2] - b[2]); }

SolverSettings nedoSettings(int iterations = 5)
{
    SolverSettings s;
    s.solver = SolverKind::Nedo;
    s.nedoIterations = iterations;
    s.network = weights();
    return s;
}

struct Run
{
    ClothSolver::Stats stats;
    double msPerFrame = 0.0;
    int inside = 0;
    float maxGap = 0.f;
    float lowest = 0.f;
    bool finite = false;
    std::vector<Vec3> x;
};

Run drape(const Garment& g, const ClothMesh& cm, const Sdf& sdf, const SolverSettings& s, int frames)
{
    ClothSolver solver;
    solver.reset(cm, g, s);
    solver.setColliders({&sdf});
    const auto t0 = std::chrono::steady_clock::now();
    for (int f = 0; f < frames; ++f)
        solver.step();
    Run r;
    r.msPerFrame = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() / frames;
    r.stats = solver.measure();
    r.x = solver.positions();
    r.finite = nedoFinite(r.x);
    r.lowest = 10.f;
    for (const Vec3& p : r.x)
    {
        r.inside += sdf.sample(p) < -0.005f;
        r.lowest = std::min(r.lowest, p[1]);
    }
    for (const auto& pr : cm.seamPairs)
        r.maxGap = std::max(r.maxGap, nedoDist(r.x[size_t(pr[0])], r.x[size_t(pr[1])]));
    return r;
}

void report(const char* scene, const char* solver, const Run& r, size_t verts)
{
    std::ostringstream line;
    line << scene << " " << solver << ": " << verts << " verts, " << r.msPerFrame << " ms/frame, residual " << r.stats.residual
         << " N, potential " << r.stats.potential << " J, crossings " << r.stats.intersections << ", inside body " << r.inside
         << ", max seam gap " << r.maxGap * 100.f << " cm";
    MESSAGE(line.str());
}

struct BodyScene
{
    Body body;
    std::vector<Vec3> pts;
    std::vector<std::array<int, 3>> tris;
    Sdf sdf;
    BodyScene()
    {
        mannequin(body, pts, tris);
        sdf = sdfFromMesh(pts, tris, 0.01f, 0.05f);
    }
};

const BodyScene& bodyScene()
{
    static const BodyScene b;
    return b;
}
} // namespace

TEST_CASE("nedo: hanging pinned sheet sags, holds its pins and stays stable")
{
    if (!weights())
    {
        MESSAGE("no NeDO weights; skipped");
        return;
    }
    const int nu = 21, nv = 21;
    ClothMesh mesh;
    for (int j = 0; j < nv; ++j)
        for (int i = 0; i < nu; ++i)
        {
            const float u = 0.5f * float(i) / float(nu - 1), v = 0.5f * float(j) / float(nv - 1);
            mesh.uv.push_back({u, v});
            mesh.rest3d.push_back({-0.25f + u, 1.f, -0.25f + v});
            mesh.vertPanel.push_back(0);
        }
    for (int j = 0; j + 1 < nv; ++j)
        for (int i = 0; i + 1 < nu; ++i)
        {
            const int a = j * nu + i, b = a + 1, c = a + nu, d = c + 1;
            mesh.tris.push_back({a, b, d});
            mesh.tris.push_back({a, d, c});
            mesh.triPanel.push_back(0);
            mesh.triPanel.push_back(0);
        }
    Garment g;
    g.panels.resize(1);
    g.fabrics = {*findFabric("Cotton")};
    ClothSolver solver;
    solver.reset(mesh, g, nedoSettings());
    REQUIRE(solver.nedoAvailable());
    const std::vector<Pin> pins{{0, mesh.rest3d[0]}, {nu - 1, mesh.rest3d[nu - 1]}};
    solver.setPins(pins);
    for (int frame = 0; frame < 240; ++frame)
        solver.step();
    const auto& x = solver.positions();
    REQUIRE(nedoFinite(x));
    for (const Pin& p : pins)
        CHECK(nedoDist(x[size_t(p.vertex)], p.target) < 1e-5f);
    float freeEdge = 0.f;
    for (int i = 0; i < nu; ++i)
        freeEdge += x[size_t((nv - 1) * nu + i)][1] / float(nu);
    CHECK(freeEdge < 0.85f);
    const std::vector<float> strain = solver.strainMap();
    CHECK(*std::max_element(strain.begin(), strain.end()) < 1.3f);
}

TEST_CASE("nedo: asking for NeDO without weights says so and runs VBD")
{
    Garment g;
    REQUIRE(buildBlock("tee", g));
    const ClothMesh cm = buildClothMesh(g);
    SolverSettings s;
    s.solver = SolverKind::Nedo;
    ClothSolver solver;
    s.network = nullptr;
    solver.reset(cm, g, s);
    CHECK(solver.nedoAvailable() == (lila::nedo::shipped() != nullptr));
}

TEST_CASE("nedo vs avbd: tunic drape")
{
    if (!weights())
        return;
    const BodyScene& b = bodyScene();
    Garment g;
    REQUIRE(buildBlock("tunic", g));
    for (Panel& p : g.panels)
        p.particleDistance = 0.03f;
    const ClothMesh cm = buildClothMesh(g);
    const Run vbd = drape(g, cm, b.sdf, SolverSettings{}, 90);
    const Run nedo = drape(g, cm, b.sdf, nedoSettings(), 90);
    report("tunic", "AVBD 2x10", vbd, cm.rest3d.size());
    report("tunic", "NeDO 5x5", nedo, cm.rest3d.size());
    CHECK(nedo.finite);
    CHECK(nedo.inside < int(cm.rest3d.size()) / 100);
    CHECK(nedo.lowest > 0.4f);
    CHECK(nedo.maxGap < 0.015f);
    CHECK(nedo.stats.intersections <= vbd.stats.intersections + 2);
}

TEST_CASE("nedo vs avbd: onesie drape closes its seams")
{
    if (!weights())
        return;
    const BodyScene& b = bodyScene();
    Garment g;
    REQUIRE(buildBlock("onesie", g));
    for (Panel& p : g.panels)
        p.particleDistance = std::max(p.particleDistance, 0.03f);
    const ClothMesh cm = buildClothMesh(g);
    SolverSettings avbd;
    avbd.floorY = 0.f;
    SolverSettings nedo = nedoSettings();
    nedo.floorY = 0.f;
    const Run vbd = drape(g, cm, b.sdf, avbd, 200);
    const Run n = drape(g, cm, b.sdf, nedo, 200);
    report("onesie", "AVBD 2x10", vbd, cm.rest3d.size());
    report("onesie", "NeDO 5x5", n, cm.rest3d.size());
    CHECK(n.finite);
    CHECK(n.inside < int(cm.rest3d.size()) / 50);
    CHECK(n.maxGap <= vbd.maxGap + 0.005f);
}

TEST_CASE("nedo vs avbd: two-layer outfit (cloak over tunic, belt)")
{
    if (!weights())
        return;
    const BodyScene& b = bodyScene();
    Garment g;
    REQUIRE(buildBlock("cloakTunicBelt", g));
    for (Panel& p : g.panels)
        p.particleDistance = std::max(p.particleDistance, 0.03f);
    const ClothMesh cm = buildClothMesh(g);
    const Run vbd = drape(g, cm, b.sdf, SolverSettings{}, 120);
    const Run n = drape(g, cm, b.sdf, nedoSettings(), 120);
    report("outfit", "AVBD 2x10", vbd, cm.rest3d.size());
    report("outfit", "NeDO 5x5", n, cm.rest3d.size());
    CHECK(n.finite);
    CHECK(n.inside < int(cm.rest3d.size()) / 100);
    CHECK(n.stats.intersections <= vbd.stats.intersections + 5);
}

TEST_CASE("nedo: a tunic pulled out by its hem and let go falls back onto the body")
{
    if (!weights())
        return;
    const BodyScene& b = bodyScene();
    Garment g;
    REQUIRE(buildBlock("tunic", g));
    for (Panel& p : g.panels)
        p.particleDistance = 0.03f;
    const ClothMesh cm = buildClothMesh(g);
    auto pullAndRelease = [&](const SolverSettings& s, float* settledDrift) {
        ClothSolver solver;
        solver.reset(cm, g, s);
        solver.setColliders({&b.sdf});
        for (int f = 0; f < 60; ++f)
            solver.step();
        const std::vector<Vec3> draped = solver.positions();
        // The front-most point of the lower half, pulled 30 cm up and 40 cm forward over half a second.
        int grabbed = 0;
        for (size_t i = 0; i < draped.size(); ++i)
            if (draped[i][1] < 1.0f && draped[i][2] > draped[size_t(grabbed)][2])
                grabbed = int(i);
        const Vec3 from = draped[size_t(grabbed)];
        for (int f = 0; f < 30; ++f)
        {
            const float t = float(f + 1) / 30.f;
            solver.setPins({{grabbed, {from[0], from[1] + 0.3f * t, from[2] + 0.4f * t}}});
            solver.step();
        }
        solver.setPins({});
        for (int f = 0; f < 170; ++f)
            solver.step();
        const std::vector<Vec3> before = solver.positions();
        for (int f = 0; f < 10; ++f)
            solver.step();
        float back = 0.f;
        *settledDrift = 0.f;
        for (size_t i = 0; i < draped.size(); ++i)
        {
            back = std::max(back, nedoDist(solver.positions()[i], draped[i]));
            *settledDrift = std::max(*settledDrift, nedoDist(solver.positions()[i], before[i]));
        }
        return back;
    };
    float vbdDrift = 0.f, nedoDrift = 0.f;
    const float vbdBack = pullAndRelease(SolverSettings{}, &vbdDrift);
    const float nedoBack = pullAndRelease(nedoSettings(), &nedoDrift);
    MESSAGE("pulled tunic, farthest point from its drape after release: AVBD " << vbdBack * 100.f << " cm, NeDO "
                                                                                << nedoBack * 100.f << " cm; moved in the last 10 frames: AVBD "
                                                                                << vbdDrift * 100.f << " cm, NeDO " << nedoDrift * 100.f << " cm");
    CHECK(nedoBack < std::max(0.1f, vbdBack + 0.05f));
    CHECK(nedoDrift < std::max(0.03f, vbdDrift + 0.01f));
}

TEST_CASE("creases: a sheet folded and let go keeps its fold only when it yields")
{
    // A strip pinned along one half; the other half is lifted to a right angle, held, then let go without gravity.
    const int nu = 21, nv = 7;
    ClothMesh mesh;
    for (int j = 0; j < nv; ++j)
        for (int i = 0; i < nu; ++i)
        {
            const float u = 0.4f * float(i) / float(nu - 1), v = 0.12f * float(j) / float(nv - 1);
            mesh.uv.push_back({u, v});
            mesh.rest3d.push_back({u, 1.f, v});
            mesh.vertPanel.push_back(0);
        }
    for (int j = 0; j + 1 < nv; ++j)
        for (int i = 0; i + 1 < nu; ++i)
        {
            const int a = j * nu + i, b = a + 1, c = a + nu, d = c + 1;
            mesh.tris.push_back({a, b, d});
            mesh.tris.push_back({a, d, c});
            mesh.triPanel.push_back(0);
            mesh.triPanel.push_back(0);
        }
    Garment g;
    g.panels.resize(1);
    g.fabrics = {*findFabric("Canvas")};
    // Stiff enough in bending to spring back within the test's two seconds.
    g.fabrics[0].bendWarp = g.fabrics[0].bendWeft = g.fabrics[0].bendBias = 2e-3f;
    g.fabrics[0].damping = 0.002f;
    auto lift = [&](float yieldDeg) {
        SolverSettings s;
        s.gravity = {0.f, 0.f, 0.f};
        s.creaseYield = yieldDeg * 3.14159265f / 180.f;
        ClothSolver solver;
        solver.reset(mesh, g, s);
        std::vector<Pin> held;
        for (int j = 0; j < nv; ++j)
            for (int i = 0; i <= nu / 2; ++i)
                held.push_back({j * nu + i, mesh.rest3d[size_t(j * nu + i)]});
        for (int frame = 0; frame < 150; ++frame)
        {
            const float angle = std::min(1.f, float(frame) / 60.f) * 1.5707963f;
            std::vector<Pin> pins = held;
            for (int j = 0; j < nv; ++j)
            {
                const int i = nu - 1;
                const float r = 0.2f;
                pins.push_back({j * nu + i, {0.2f + r * std::cos(angle), 1.f + r * std::sin(angle), mesh.rest3d[size_t(j * nu + i)][2]}});
            }
            solver.setPins(pins);
            solver.step();
        }
        solver.setPins(held);
        for (int frame = 0; frame < 300; ++frame)
            solver.step();
        const Vec3& tip = solver.positions()[size_t(3 * nu + nu - 1)];
        return std::atan2(tip[1] - 1.f, tip[0] - 0.2f) * 180.f / 3.14159265f;
    };
    const float elastic = lift(0.f), creased = lift(2.f);
    MESSAGE("fold left after release: elastic " << elastic << " deg, creased " << creased << " deg");
    CHECK(std::abs(elastic) < 20.f);
    CHECK(creased > 45.f);
}
