#include <doctest/doctest.h>

#include "TestUtil.h"
#include "gn/Exec.h"
#include "gn/Field.h"
#include "gn/Gn.h"
#include "gn/GeometryIO.h"
#include "gn/Stateful.h"
#include "geo/Mesh.h"
#include "geo/Primitives.h"
#include "particles/ParticleCache.h"
#include "particles/ParticleExport.h"
#include "particles/ParticlePresets.h"
#include "particles/Particles.h"

#include <tbb/global_control.h>

#include <algorithm>
#include <cmath>
#include <chrono>
#include <filesystem>
#include <set>

using namespace lila;
using namespace gntest;
namespace pa = lila::particles;

namespace particletest
{
using N = gn::GNode;
using L = gn::GLink;
using T = gn::SocketType;

struct Step
{
    std::string name, type;
    json values = json::object();
};

/**
 * Steps a group by hand the way a Simulation zone does: its output geometry is the next step's input. Group inputs
 * "emitter" and "collider" are geometry the test sets per step.
 */
struct Sim
{
    explicit Sim(const std::vector<Step>& chain, std::vector<L> extra = {}, double stepSeconds = 1.0 / 24.0) : dt(stepSeconds)
    {
        gn::Group g = gn::Group::makeDefault("P");
        g.links.clear();
        g.inputs.push_back({.name = "emitter", .type = T::Geometry});
        g.inputs.push_back({.name = "collider", .type = T::Geometry});
        std::string from = "GroupInput";
        for (const Step& s : chain)
        {
            g.nodes.push_back(N{s.name, s.type, {}, s.values});
            g.links.push_back(L{from, "geometry", s.name, "geometry"});
            from = s.name;
        }
        g.links.push_back(L{from, "geometry", "GroupOutput", "geometry"});
        for (const L& l : extra)
            g.links.push_back(l);
        plan = gn::compile(g);
        REQUIRE_MESSAGE(plan->error.empty(), plan->error);
        state = gn::makeGeometry({});
    }

    void step(int n = 1)
    {
        for (int k = 0; k < n; ++k)
        {
            ++index;
            gn::ExecEnv env;
            env.time = double(index) * dt;
            env.stepSeconds = dt;
            env.input = state;
            env.params["emitter"] = gn::Value{.geometry = emitter ? emitter : gn::makeGeometry({})};
            env.params["collider"] = gn::Value{.geometry = collider ? collider : gn::makeGeometry({})};
            if (beforeStep)
                beforeStep(env.time);
            env.params["emitter"] = gn::Value{.geometry = emitter ? emitter : gn::makeGeometry({})};
            env.params["collider"] = gn::Value{.geometry = collider ? collider : gn::makeGeometry({})};
            state = gn::execute(*plan, env);
        }
    }

    size_t count() const { return state->points ? size_t(state->points->numPoints()) : 0; }
    std::vector<glm::dvec3> positions() const
    {
        if (!state->points)
            return {};
        return {state->points->positions().begin(), state->points->positions().end()};
    }
    std::vector<int32_t> ids() const
    {
        if (!state->points)
            return {};
        std::span<const int32_t> s = state->points->pointAttrs().get<int32_t>(pa::attr::kId);
        return {s.begin(), s.end()};
    }

    gn::PlanPtr plan;
    gn::GeometryPtr state, emitter, collider;
    std::function<void(double)> beforeStep;
    double dt;
    int64_t index = 0;
};

gn::GeometryPtr onePoint(const glm::dvec3& p = glm::dvec3(0.0))
{
    geo::Mesh m;
    m.addPoint(p);
    return gn::pointGeometry(std::move(m));
}

/** A square of two triangles in the XZ plane at height y, facing up. */
gn::GeometryPtr floorAt(double y, double half = 1000.0)
{
    geo::Mesh m;
    geo::Index a = m.addPoint({-half, y, -half}), b = m.addPoint({half, y, -half}), c = m.addPoint({half, y, half}), d = m.addPoint({-half, y, half});
    m.addFace({a, d, c, b});
    return gn::meshGeometry(std::move(m));
}

gn::GeometryPtr sphereAt(const glm::dvec3& center, double radius)
{
    geo::Mesh m = geo::makeSphere({radius, 48, 24, false, 1.0});
    for (geo::Index p = 0; p < m.pointCapacity(); ++p)
        if (m.pointValid(p))
            m.setPosition(p, m.position(p) + center);
    return gn::meshGeometry(std::move(m));
}

void sceneAt24()
{
    run("newScene");
    run("playbackOptions", {{"minTime", 0.0}, {"maxTime", 200.0}, {"fps", 24.0}});
}

L emitterLink(const char* node = "E") { return L{"GroupInput", "emitter", node, "emitter"}; }
L colliderLink(const char* node) { return L{"GroupInput", "collider", node, "collider"}; }
} // namespace particletest

using namespace particletest;

TEST_CASE("particles: rate emission carries fractions across steps and bursts land on their frame")
{
    sceneAt24();
    Sim a({{"E", "ParticleEmit", {{"source", "points"}, {"rate", 48.0}, {"speed", 0.0}}}}, {emitterLink()});
    a.emitter = onePoint();
    a.step(24);
    CHECK(a.count() == 48);

    Sim b({{"E", "ParticleEmit", {{"source", "points"}, {"rate", 12.0}, {"speed", 0.0}}}}, {emitterLink()});
    b.emitter = onePoint();
    b.step(1);
    CHECK(b.count() == 0);
    b.step(1);
    CHECK(b.count() == 1);
    b.step(22);
    CHECK(b.count() == 12);

    Sim c({{"E", "ParticleEmit", {{"source", "points"}, {"rate", 0.0}, {"burst", 100}, {"burstFrame", 3}, {"speed", 0.0}}}}, {emitterLink()});
    c.emitter = onePoint();
    c.step(2);
    CHECK(c.count() == 0);
    c.step(1);
    CHECK(c.count() == 100);
    c.step(5);
    CHECK(c.count() == 100);
}

TEST_CASE("particles: ids are unique and stable while particles live and die")
{
    sceneAt24();
    Sim s({{"E", "ParticleEmit", {{"source", "points"}, {"rate", 240.0}, {"lifetime", 0.3}, {"lifetimeRandom", 0.5}, {"speed", 10.0}}},
           {"K", "ParticleAgeKill", json::object()}},
          {emitterLink()});
    s.emitter = onePoint();
    std::set<int32_t> seen;
    std::map<int32_t, glm::dvec3> lastPos;
    for (int k = 0; k < 48; ++k)
    {
        s.step();
        std::vector<int32_t> ids = s.ids();
        std::set<int32_t> now(ids.begin(), ids.end());
        CHECK(now.size() == ids.size());
        for (int32_t id : now)
            seen.insert(id);
    }
    // 240 per second over 2 s, ids never reused: as many ids seen as were emitted.
    CHECK(seen.size() == 480);
    CHECK(*seen.rbegin() == 479);
    // Lifetimes up to 0.3 s: nothing older remains.
    CHECK(s.count() < size_t(0.31 * 240) + 2);
}

TEST_CASE("particles: gravity fall matches the analytic distance")
{
    sceneAt24();
    const double dt = 1.0 / 240.0;
    Sim s({{"E", "ParticleEmit", {{"source", "points"}, {"rate", 0.0}, {"burst", 1}, {"burstFrame", 0}, {"speed", 0.0}}},
           {"G", "ParticleGravity", json::object()},
           {"S", "ParticleSolver", json::object()}},
          {emitterLink()}, dt);
    s.emitter = onePoint(glm::dvec3(0, 1000, 0));
    s.index = -1; // the first step covers t = 0, where the burst is
    s.step(1);
    REQUIRE(s.count() == 1);
    const double y0 = s.positions()[0].y;
    s.step(240);
    const double fell = y0 - s.positions()[0].y;
    // Semi-implicit Euler over n steps falls g dt^2 n (n + 1) / 2; the analytic 0.5 g t^2 differs by g dt t / 2.
    const double n = 240.0, g = 980.0;
    // The first step already moved it once, so the next n add steps 2 to n + 1.
    CHECK(fell == doctest::Approx(g * dt * dt * ((n + 1.0) * (n + 2.0) / 2.0 - 1.0)).epsilon(1e-6));
    CHECK(fell == doctest::Approx(0.5 * g * 1.0).epsilon(0.02));
}

TEST_CASE("particles: age and kill removes particles past their lifetime and records their deaths")
{
    sceneAt24();
    Sim s({{"E", "ParticleEmit", {{"source", "points"}, {"rate", 0.0}, {"burst", 50}, {"burstFrame", 1}, {"lifetime", 0.5}, {"speed", 0.0}}},
           {"K", "ParticleAgeKill", json::object()}},
          {emitterLink()});
    s.emitter = onePoint();
    s.step(1);
    CHECK(s.count() == 50);
    s.step(10);
    CHECK(s.count() == 50);
    s.step(3);
    CHECK(s.count() == 0);
    // The step that removed them left them as death events.
    Sim d({{"E", "ParticleEmit", {{"source", "points"}, {"rate", 0.0}, {"burst", 10}, {"burstFrame", 1}, {"lifetime", 0.1}, {"speed", 0.0}}},
           {"K", "ParticleAgeKill", json::object()},
           {"X", "ParticleSpawnOnEvent", {{"event", "death"}, {"count", 3}, {"lifetime", 10.0}}}},
          {emitterLink()});
    d.emitter = onePoint();
    d.step(4);
    CHECK(d.count() == 30);

    // Children that die spawn nothing more by default, so splashes of splashes can't multiply.
    Sim e({{"E", "ParticleEmit", {{"source", "points"}, {"rate", 0.0}, {"burst", 10}, {"burstFrame", 1}, {"lifetime", 0.1}, {"speed", 0.0}}},
           {"K", "ParticleAgeKill", json::object()},
           {"X", "ParticleSpawnOnEvent", {{"event", "death"}, {"count", 6}, {"lifetime", 0.1}, {"lifetimeRandom", 0.0}}}},
          {emitterLink()});
    e.emitter = onePoint();
    size_t most = 0;
    for (int k = 0; k < 24; ++k)
    {
        e.step();
        most = std::max(most, e.count());
    }
    CHECK(most == 60);
    CHECK(e.count() == 0);
}

TEST_CASE("particles: a fast emitter leaves an even stream through the step")
{
    sceneAt24();
    Sim s({{"E", "ParticleEmit", {{"source", "points"}, {"rate", 240.0}, {"speed", 0.0}}}}, {emitterLink()});
    // The emitter moves 1000 units per second along X.
    s.beforeStep = [&](double t) { s.emitter = onePoint(glm::dvec3(1000.0 * t, 0, 0)); };
    s.step(12);
    std::vector<double> xs;
    for (const glm::dvec3& p : s.positions())
        xs.push_back(p.x);
    std::sort(xs.begin(), xs.end());
    REQUIRE(xs.size() == 120);
    const double expected = 1000.0 / 240.0;
    double worst = 0.0;
    // The first step has no previous emitter position to spread from; check from the second.
    for (size_t k = 11; k + 1 < xs.size(); ++k)
        worst = std::max(worst, xs[k + 1] - xs[k]);
    CHECK(worst < expected * 2.0);
}

TEST_CASE("particles: collisions on a plane and a sphere never tunnel at high speed")
{
    sceneAt24();
    Sim s({{"E", "ParticleEmit", {{"source", "points"}, {"rate", 0.0}, {"burst", 200}, {"burstFrame", 1}, {"speed", 20000.0},
                                  {"direction", "direction"}, {"directionVector", json::array({0, -1, 0})}, {"spread", 20.0}}},
           {"S", "ParticleSolver", json::object()},
           {"C", "ParticleCollide", {{"bounce", 0.5}, {"thickness", 0.01}}}},
          {emitterLink(), colliderLink("C")});
    s.emitter = onePoint(glm::dvec3(0, 100, 0));
    s.collider = floorAt(0.0, 100000.0);
    s.step(12);
    REQUIRE(s.count() == 200);
    for (const glm::dvec3& p : s.positions())
        CHECK(p.y >= -1e-6);

    Sim b({{"E", "ParticleEmit", {{"source", "points"}, {"rate", 0.0}, {"burst", 200}, {"burstFrame", 1}, {"speed", 20000.0},
                                  {"direction", "direction"}, {"directionVector", json::array({1, 0, 0})}, {"spread", 5.0}}},
           {"S", "ParticleSolver", json::object()},
           {"C", "ParticleCollide", {{"bounce", 0.2}, {"thickness", 0.01}}}},
          {emitterLink(), colliderLink("C")});
    b.emitter = onePoint(glm::dvec3(-500, 0, 0));
    b.collider = sphereAt(glm::dvec3(0.0), 100.0);
    b.step(6);
    REQUIRE(b.count() == 200);
    // Coming from the left at 20000 units per second, none may end up inside or beyond the sphere.
    for (const glm::dvec3& p : b.positions())
    {
        CHECK(glm::length(p) >= 97.0);
        CHECK(p.x < 1.0);
    }
}

TEST_CASE("particles: the same graph and seed give the same simulation on any thread count")
{
    sceneAt24();
    auto runOnce = [](int threads) {
        tbb::global_control limit(tbb::global_control::max_allowed_parallelism, size_t(threads));
        Sim s({{"E", "ParticleEmit", {{"source", "faces"}, {"rate", 30000.0}, {"speed", 300.0}, {"spread", 40.0}, {"seed", 7}}},
               {"T", "ParticleTurbulence", json::object()},
               {"G", "ParticleGravity", json::object()},
               {"S", "ParticleSolver", json::object()},
               {"C", "ParticleCollide", {{"bounce", 0.4}, {"stick", 0.2}}},
               {"P", "ParticleSeparate", {{"merge", true}}},
               {"K", "ParticleAgeKill", json::object()}},
              {emitterLink(), colliderLink("C")});
        s.emitter = sphereAt(glm::dvec3(0, 200, 0), 30.0);
        s.collider = floorAt(0.0);
        s.step(10);
        return std::make_pair(s.positions(), s.ids());
    };
    auto one = runOnce(1), many = runOnce(16);
    REQUIRE(one.first.size() > 2000);
    CHECK(one.first == many.first);
    CHECK(one.second == many.second);
}

TEST_CASE("particles: stuck particles ride a deforming mesh and slide down it")
{
    sceneAt24();
    Sim s({{"E", "ParticleEmit", {{"source", "points"}, {"rate", 0.0}, {"burst", 64}, {"burstFrame", 1}, {"speed", 300.0},
                                  {"direction", "direction"}, {"directionVector", json::array({1, 0, 0})}, {"spread", 30.0}, {"lifetime", 100.0}}},
           {"S", "ParticleSolver", json::object()},
           {"C", "ParticleCollide", {{"stick", 1.0}, {"thickness", 0.05}}},
           {"K", "ParticleStickSlide", {{"slide", 0.2}, {"detachAngle", 170.0}, {"thickness", 0.05}}}},
          {emitterLink(), colliderLink("C"), colliderLink("K")});
    s.emitter = onePoint(glm::dvec3(-150, 0, 0));
    // A sphere that moves up and breathes in and out: a stand-in for a skinned, morphing face.
    auto colliderAt = [](double t) {
        geo::Mesh m = geo::makeSphere({100.0, 48, 24, false, 1.0});
        const double scale = 1.0 + 0.2 * std::sin(t * 6.0);
        for (geo::Index p = 0; p < m.pointCapacity(); ++p)
            if (m.pointValid(p))
                m.setPosition(p, m.position(p) * scale + glm::dvec3(0, 50.0 * t, 0));
        return gn::meshGeometry(std::move(m));
    };
    s.beforeStep = [&](double t) { s.collider = colliderAt(t); };
    s.step(48);
    const geo::Mesh& pts = *s.state->points;
    std::span<const int32_t> state = pts.pointAttrs().get<int32_t>(pa::attr::kState);
    const double t = double(s.index) * s.dt;
    const glm::dvec3 center(0, 50.0 * t, 0);
    const double radius = 100.0 * (1.0 + 0.2 * std::sin(t * 6.0));
    int stuck = 0;
    double startY = 0.0, endY = 0.0;
    for (geo::Index p = 0; p < pts.pointCapacity(); ++p)
    {
        if (state[p] != int32_t(pa::State::Stuck))
            continue;
        ++stuck;
        // On the surface within a tolerance of the faceted sphere (48 x 24) plus thickness.
        CHECK(std::abs(glm::length(pts.position(p) - center) - radius) < radius * 0.02);
        endY += pts.position(p).y - center.y;
    }
    REQUIRE(stuck > 32);
    (void)startY;
    // Sliding pulls them below the equator they hit near.
    CHECK(endY / stuck < 0.0);
}

TEST_CASE("particles: a simulation zone steps particle nodes from frame to frame")
{
    sceneAt24();
    const std::string mesh = run("polyCube", {{"width", 10.0}, {"height", 10.0}, {"depth", 10.0}, {"name", "Src"}})[0];
    run("gnCreateGroup", args({"Flurry"}));
    const std::string in = add("Flurry", "SimulationInput");
    const std::string out = run("gnGroupInfo", args({"Flurry"}))["zones"][0]["output"].get<std::string>();
    const std::string emit = add("Flurry", "ParticleEmit"), solver = add("Flurry", "ParticleSolver"), grav = add("Flurry", "ParticleGravity");
    run("gnSetValue", args({"Flurry", emit + ".rate", 240.0}));
    run("gnDisconnect", args({"Flurry", "GroupOutput.geometry"}));
    run("gnDisconnect", args({"Flurry", out + ".geometry"}));
    link("Flurry", "GroupInput.geometry", emit + ".emitter");
    link("Flurry", in + ".geometry", emit + ".geometry");
    link("Flurry", emit + ".geometry", grav + ".geometry");
    link("Flurry", grav + ".geometry", solver + ".geometry");
    link("Flurry", solver + ".geometry", out + ".geometry");
    link("Flurry", out + ".geometry", "GroupOutput.geometry");
    const std::string mod = run("gnApply", args({mesh, "Flurry"})).get<std::string>();
    run("currentTime", args({25.0 / 24.0}));
    run("meshInfo", args({mesh}));
    gn::GeometryPtr g = gn::modifierGeometry(scene::Graph::current().find(mod)->id());
    REQUIRE(g);
    REQUIRE(g->points);
    CHECK(g->points->numPoints() == 240);
    run("currentTime", args({13.0 / 24.0}));
    run("meshInfo", args({mesh}));
    g = gn::modifierGeometry(scene::Graph::current().find(mod)->id());
    REQUIRE(g->points);
    CHECK(g->points->numPoints() == 120);
}

TEST_CASE("particles: the cache textures read back as the simulation, row by id and column by frame")
{
    sceneAt24();
    const std::string mesh = run("polyCube", {{"width", 10.0}, {"height", 10.0}, {"depth", 10.0}, {"name", "Src"}})[0];
    run("gnCreateGroup", args({"Flurry"}));
    const std::string in = add("Flurry", "SimulationInput");
    const std::string out = run("gnGroupInfo", args({"Flurry"}))["zones"][0]["output"].get<std::string>();
    const std::string emit = add("Flurry", "ParticleEmit"), solver = add("Flurry", "ParticleSolver"), grav = add("Flurry", "ParticleGravity");
    const std::string kill = add("Flurry", "ParticleAgeKill");
    run("gnSetValue", args({"Flurry", emit + ".rate", 120.0}));
    run("gnSetValue", args({"Flurry", emit + ".lifetime", 0.4}));
    run("gnDisconnect", args({"Flurry", "GroupOutput.geometry"}));
    run("gnDisconnect", args({"Flurry", out + ".geometry"}));
    link("Flurry", "GroupInput.geometry", emit + ".emitter");
    link("Flurry", in + ".geometry", emit + ".geometry");
    link("Flurry", emit + ".geometry", kill + ".geometry");
    link("Flurry", kill + ".geometry", grav + ".geometry");
    link("Flurry", grav + ".geometry", solver + ".geometry");
    link("Flurry", solver + ".geometry", out + ".geometry");
    link("Flurry", out + ".geometry", "GroupOutput.geometry");
    run("gnApply", args({mesh, "Flurry"}));
    scene::Graph& g = scene::Graph::current();
    const scene::NodeId id = g.find(mesh)->id();
    pa::Frames frames = pa::sampleFrames(g, id, 1, 30);
    REQUIRE(frames.clouds.size() == 30);
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / "lila_particle_bake_test";
    pa::TextureBake bake = pa::bakeTextures(frames, dir, "Tears", false);
    CHECK(bake.frames == 30);
    // Frame 1 is the start state: 29 steps of 5 particles.
    CHECK(bake.rows == 120 * 29 / 24);
    int checked = 0;
    for (int f = 0; f < 30; f += 7)
    {
        const geo::Mesh& m = *frames.clouds[size_t(f)];
        std::span<const int32_t> ids = m.pointAttrs().get<int32_t>(pa::attr::kId);
        for (geo::Index p = 0; p < m.pointCapacity(); p += 5)
        {
            glm::dvec3 back;
            // Ids start at 0 and are never skipped, so an id is its row.
            REQUIRE(pa::readBakedPosition(bake, ids[p], f, back));
            CHECK(glm::length(back - m.position(p)) < 1e-3);
            ++checked;
        }
    }
    CHECK(checked > 20);
    // A row is empty on frames its particle isn't alive.
    glm::dvec3 unused;
    CHECK_FALSE(pa::readBakedPosition(bake, bake.rows - 1, 0, unused));
    std::filesystem::remove_all(dir);
}

TEST_CASE("particles: USD and Alembic round trip counts, ids and positions per frame")
{
    sceneAt24();
    Sim s({{"E", "ParticleEmit", {{"source", "points"}, {"rate", 96.0}, {"lifetime", 0.3}, {"speed", 50.0}, {"spread", 60.0}}},
           {"K", "ParticleAgeKill", json::object()},
           {"G", "ParticleGravity", json::object()},
           {"S", "ParticleSolver", json::object()}},
          {emitterLink()});
    s.emitter = onePoint();
    pa::Frames frames;
    frames.first = 1;
    frames.fps = 24.0;
    frames.name = "Tears";
    for (int k = 0; k < 20; ++k)
    {
        s.step();
        frames.clouds.push_back(s.state->points ? s.state->points : std::make_shared<const geo::Mesh>());
    }
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / "lila_particle_export_test";
    auto check = [&](const std::vector<pa::ReadFrame>& back) {
        REQUIRE(back.size() == frames.clouds.size());
        for (size_t f = 0; f < back.size(); ++f)
        {
            const geo::Mesh& m = *frames.clouds[f];
            REQUIRE(back[f].positions.size() == size_t(m.numPoints()));
            REQUIRE(back[f].ids.size() == size_t(m.numPoints()));
            std::span<const int32_t> ids = m.pointAttrs().get<int32_t>(pa::attr::kId);
            for (geo::Index p = 0; p < m.pointCapacity(); ++p)
            {
                CHECK(back[f].ids[p] == ids[p]);
                CHECK(glm::length(back[f].positions[p] - m.position(p)) < 1e-3);
            }
        }
    };
    pa::writeUsd(frames, dir / "tears.usda");
    check(pa::readUsd(dir / "tears.usda"));
    pa::writeUsd(frames, dir / "tears_instanced.usda", true);
    check(pa::readUsd(dir / "tears_instanced.usda"));
    pa::writeAlembic(frames, dir / "tears.abc");
    std::vector<pa::ReadFrame> abc = pa::readAlembic(dir / "tears.abc");
    check(abc);
    CHECK(abc.front().time == doctest::Approx(1.0 / 24.0));
    std::filesystem::remove_all(dir);
}

TEST_CASE("particles: every preset builds and makes particles")
{
    for (const pa::Preset& p : pa::presets())
    {
        CAPTURE(p.id);
        sceneAt24();
        json made = pa::createPreset(p.id, "", "");
        const std::string emitter = made["emitter"].get<std::string>();
        run("currentTime", args({12.0 / 24.0}));
        run("meshInfo", args({emitter}));
        gn::GeometryPtr g = gn::modifierGeometry(scene::Graph::current().find(made["modifier"].get<std::string>())->id());
        REQUIRE(g);
        REQUIRE(g->points);
        CHECK(g->points->numPoints() > 0);
    }
}

TEST_CASE("particles: perf with a million particles" * doctest::skip())
{
    sceneAt24();
    Sim s({{"E", "ParticleEmit", {{"source", "faces"}, {"rate", 0.0}, {"burst", 1000000}, {"burstFrame", 1}, {"speed", 100.0}, {"spread", 60.0}, {"lifetime", 100.0}}},
           {"K", "ParticleAgeKill", json::object()},
           {"T", "ParticleTurbulence", json::object()},
           {"G", "ParticleGravity", json::object()},
           {"S", "ParticleSolver", json::object()},
           {"C", "ParticleCollide", json::object()}},
          {emitterLink(), colliderLink("C")});
    s.emitter = sphereAt(glm::dvec3(0, 300, 0), 100.0);
    s.collider = floorAt(0.0, 10000.0);
    auto ms = [](auto t0) { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count(); };
    auto t0 = std::chrono::steady_clock::now();
    s.step();
    MESSAGE("emit 1M + first step: " << ms(t0) << " ms");
    t0 = std::chrono::steady_clock::now();
    s.step(10);
    MESSAGE("10 steps of 1M (age, turbulence, gravity, solve, collide): " << ms(t0) / 10.0 << " ms per step");
    t0 = std::chrono::steady_clock::now();
    std::vector<uint8_t> bytes = gn::toBytes(gn::geometryToJson(*s.state));
    MESSAGE("zone state to bytes: " << ms(t0) << " ms, " << bytes.size() / 1e6 << " MB");
    t0 = std::chrono::steady_clock::now();
    gn::GeometryPtr back = gn::geometryFromJson(gn::fromBytes(bytes));
    MESSAGE("zone state from bytes: " << ms(t0) << " ms");
    CHECK(s.count() == 1000000);
}

TEST_CASE("particles: perf per node with a million particles" * doctest::skip())
{
    sceneAt24();
    auto ms = [](auto t0) { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count(); };
    const std::vector<std::vector<Step>> chains = {
        {{"E", "ParticleEmit", {{"source", "faces"}, {"rate", 0.0}, {"burst", 1000000}, {"burstFrame", 1}, {"lifetime", 100.0}}}},
        {{"E", "ParticleEmit", {{"source", "faces"}, {"rate", 0.0}, {"burst", 1000000}, {"burstFrame", 1}, {"lifetime", 100.0}}}, {"S", "ParticleSolver", json::object()}},
        {{"E", "ParticleEmit", {{"source", "faces"}, {"rate", 0.0}, {"burst", 1000000}, {"burstFrame", 1}, {"lifetime", 100.0}}}, {"K", "ParticleAgeKill", json::object()}},
        {{"E", "ParticleEmit", {{"source", "faces"}, {"rate", 0.0}, {"burst", 1000000}, {"burstFrame", 1}, {"lifetime", 100.0}}}, {"T", "ParticleTurbulence", json::object()}},
        {{"E", "ParticleEmit", {{"source", "faces"}, {"rate", 0.0}, {"burst", 1000000}, {"burstFrame", 1}, {"lifetime", 100.0}}}, {"G", "ParticleGravity", json::object()}},
        {{"E", "ParticleEmit", {{"source", "faces"}, {"rate", 0.0}, {"burst", 1000000}, {"burstFrame", 1}, {"lifetime", 100.0}}}, {"C", "ParticleCollide", json::object()}},
    };
    for (const auto& chain : chains)
    {
        std::vector<L> extra = {emitterLink()};
        if (chain.back().type == "ParticleCollide")
            extra.push_back(colliderLink("C"));
        Sim s(chain, extra);
        s.emitter = sphereAt(glm::dvec3(0, 300, 0), 100.0);
        s.collider = floorAt(0.0, 10000.0);
        s.step();
        auto t0 = std::chrono::steady_clock::now();
        s.step(3);
        MESSAGE(chain.back().type << ": " << ms(t0) / 3.0 << " ms per step");
    }
}

TEST_CASE("particles: caching a simulation to disk saves its particles and plays them back")
{
    sceneAt24();
    run("playbackOptions", {{"minTime", 1.0 / 24.0}, {"maxTime", 1.0}, {"fps", 24.0}});
    json made = pa::createPreset("sparks", "", "");
    const std::string emitter = made["emitter"].get<std::string>();
    const scene::NodeId mod = scene::Graph::current().find(made["modifier"].get<std::string>())->id();
    run("currentTime", args({12.0 / 24.0}));
    run("meshInfo", args({emitter}));
    const size_t live = gn::modifierGeometry(mod)->points->numPoints();
    REQUIRE(live > 0);
    const std::string dir = run("particleCache", args({emitter})).get<std::string>();
    CHECK(std::filesystem::exists(std::filesystem::path(dir) / "frame_000012.lnb"));
    run("currentTime", args({12.0 / 24.0}));
    run("meshInfo", args({emitter}));
    gn::GeometryPtr g = gn::modifierGeometry(mod);
    REQUIRE(g);
    REQUIRE(g->points);
    CHECK(size_t(g->points->numPoints()) == live);
    run("particleClearCache", args({emitter}));
}

