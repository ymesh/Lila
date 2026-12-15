#include <doctest/doctest.h>

#include "Solver.h"

#include <glm/gtc/matrix_transform.hpp>

#include <cmath>
#include <random>

using namespace plume;

namespace
{
Params smallDomain(glm::ivec3 dims = {16, 24, 16})
{
    Params p;
    p.dims = dims;
    p.voxel = 5.0;
    p.origin = glm::dvec3(-dims.x * 2.5, 0.0, -dims.z * 2.5);
    p.turbulence = 0.0;
    return p;
}

Emitter sphereAt(const glm::dvec3& centre, double radius)
{
    Emitter e;
    e.region.shape = Shape::Sphere;
    e.region.radius = radius;
    e.region.toShape = glm::translate(glm::dmat4(1.0), -centre);
    e.noise = 0.0;
    return e;
}

/** Density-weighted mean height. */
double centroidY(const Params& p, const State& s)
{
    double sum = 0.0, wy = 0.0;
    for (int k = 0; k < s.dims.z; ++k)
        for (int j = 0; j < s.dims.y; ++j)
            for (int i = 0; i < s.dims.x; ++i)
            {
                const double d = s.density[s.cell(i, j, k)];
                sum += d;
                wy += d * (p.origin.y + (j + 0.5) * p.voxel);
            }
    return sum > 0.0 ? wy / sum : 0.0;
}

double total(const std::vector<float>& v)
{
    double t = 0.0;
    for (float x : v)
        t += x;
    return t;
}
} // namespace

TEST_CASE("plume: shape coverage is 1 inside, 0 outside and soft at the edge")
{
    Region r;
    r.shape = Shape::Sphere;
    r.radius = 10.0;
    CHECK(coverage(r, {0, 0, 0}, 1.0) == doctest::Approx(1.0));
    CHECK(coverage(r, {20, 0, 0}, 1.0) == doctest::Approx(0.0));
    CHECK(coverage(r, {10, 0, 0}, 1.0) == doctest::Approx(0.5));
    r.shape = Shape::Box;
    r.size = {10, 20, 30};
    CHECK(coverage(r, {4, 9, 14}, 1.0) == doctest::Approx(1.0));
    CHECK(coverage(r, {6, 0, 0}, 1.0) == doctest::Approx(0.0));
    r.shape = Shape::Cylinder;
    r.radius = 5.0;
    r.height = 10.0;
    CHECK(coverage(r, {0, 4, 0}, 1.0) == doctest::Approx(1.0));
    CHECK(coverage(r, {0, 7, 0}, 1.0) == doctest::Approx(0.0));
    r.shape = Shape::Points;
    r.points = {{100, 0, 0}};
    CHECK(coverage(r, {100, 1, 0}, 1.0) == doctest::Approx(1.0));
    CHECK(coverage(r, {0, 0, 0}, 1.0) == doctest::Approx(0.0));
}

TEST_CASE("plume: gradient noise is deterministic, bounded and varies")
{
    float lo = 1.0f, hi = -1.0f;
    for (int i = 0; i < 1000; ++i)
    {
        const glm::vec3 p(i * 0.37f, i * 0.11f, i * 0.07f);
        const float n = gradientNoise(7, p);
        CHECK(n == gradientNoise(7, p));
        lo = std::min(lo, n);
        hi = std::max(hi, n);
    }
    CHECK(lo >= -1.0f);
    CHECK(hi <= 1.0f);
    CHECK(hi - lo > 0.8f);
    CHECK(gradientNoise(7, {0.5f, 0.5f, 0.5f}) != gradientNoise(8, {0.5f, 0.5f, 0.5f}));
}

TEST_CASE("plume: projection removes divergence")
{
    Params p = smallDomain({20, 20, 20});
    State s;
    s.reset(p.dims);
    std::mt19937 rng(3);
    std::uniform_real_distribution<float> u(-50.0f, 50.0f);
    for (auto* f : {&s.u, &s.v, &s.w})
        for (float& x : *f)
            x = u(rng);
    const double before = stages::maxDivergence(p, s);
    p.pressureCycles = 8;
    stages::project(p, {}, s, {});
    const double after = stages::maxDivergence(p, s);
    INFO("before " << before << " after " << after);
    CHECK(after < before * 0.05);
}

TEST_CASE("plume: a closed floor lets nothing through")
{
    Params p = smallDomain();
    State s;
    s.reset(p.dims);
    for (float& x : s.v)
        x = -100.0f;
    stages::project(p, {}, s, {});
    for (int k = 0; k < p.dims.z; ++k)
        for (int i = 0; i < p.dims.x; ++i)
            CHECK(s.v[size_t(i) + size_t(p.dims.x) * size_t(p.dims.y + 1) * k] == 0.0f);
}

TEST_CASE("plume: hot smoke rises")
{
    Params p = smallDomain();
    Inputs in;
    Emitter e = sphereAt({0, 20, 0}, 10);
    e.smoke = 1.0;
    e.temperature = 1.0;
    in.emitters.push_back(e);
    State s;
    s.reset(p.dims);
    step(p, in, s, 1.0 / 30.0);
    const double start = centroidY(p, s);
    in.emitters.clear();
    for (int i = 0; i < 30; ++i)
        step(p, in, s, 1.0 / 30.0);
    INFO("from " << start << " to " << centroidY(p, s));
    CHECK(centroidY(p, s) > start + 10.0);
    CHECK(total(s.density) > 0.0);
}

TEST_CASE("plume: cold heavy smoke sinks")
{
    Params p = smallDomain();
    p.smokeWeight = 200.0;
    p.closedFloor = false;
    Inputs in;
    Emitter e = sphereAt({0, 80, 0}, 10);
    e.smoke = 1.0;
    e.temperature = 0.0;
    in.emitters.push_back(e);
    State s;
    s.reset(p.dims);
    step(p, in, s, 1.0 / 30.0);
    const double start = centroidY(p, s);
    in.emitters.clear();
    for (int i = 0; i < 15; ++i)
        step(p, in, s, 1.0 / 30.0);
    INFO("from " << start << " to " << centroidY(p, s));
    CHECK(centroidY(p, s) < start - 5.0);
}

TEST_CASE("plume: fuel burns into heat, flame and smoke")
{
    Params p = smallDomain();
    Inputs in;
    Emitter e = sphereAt({0, 20, 0}, 10);
    e.smoke = 0.0;
    e.fuel = 1.0;
    e.temperature = 1.0;
    in.emitters.push_back(e);
    State s;
    s.reset(p.dims);
    for (int i = 0; i < 5; ++i)
        step(p, in, s, 1.0 / 30.0);
    CHECK(total(s.flame) > 0.0);
    CHECK(total(s.density) > 0.0);
    double hottest = 0.0;
    for (float t : s.temperature)
        hottest = std::max(hottest, double(t));
    CHECK(hottest > 1.0);
    // Cold fuel stays unburnt.
    State cold;
    cold.reset(p.dims);
    in.emitters[0].temperature = 0.0;
    for (int i = 0; i < 5; ++i)
        step(p, in, cold, 1.0 / 30.0);
    CHECK(total(cold.flame) == 0.0);
}

TEST_CASE("plume: expansion pushes outward")
{
    Params p = smallDomain({24, 24, 24});
    p.origin = glm::dvec3(-60, 0, -60);
    p.closedFloor = false;
    p.expansion = 20.0;
    p.buoyancy = 0.0;
    State s;
    s.reset(p.dims);
    Inputs in;
    Emitter e = sphereAt({0, 60, 0}, 8);
    e.fuel = 5.0;
    e.temperature = 2.0;
    e.smoke = 0.0;
    in.emitters.push_back(e);
    step(p, in, s, 1.0 / 30.0);
    // The face right of centre moves right, the one left of it moves left.
    const glm::ivec3 d = p.dims;
    auto u = [&](int i, int j, int k) { return s.u[size_t(i) + size_t(d.x + 1) * (size_t(j) + size_t(d.y) * k)]; };
    CHECK(u(15, 12, 12) > 0.0f);
    CHECK(u(9, 12, 12) < 0.0f);
}

TEST_CASE("plume: colliders stay empty")
{
    Params p = smallDomain();
    State s;
    s.reset(p.dims);
    Inputs in;
    Emitter e = sphereAt({0, 15, 0}, 10);
    e.temperature = 1.5;
    in.emitters.push_back(e);
    Collider c;
    c.region.shape = Shape::Box;
    c.region.size = {40, 10, 40};
    c.region.toShape = glm::translate(glm::dmat4(1.0), -glm::dvec3(0, 60, 0));
    in.colliders.push_back(c);
    for (int i = 0; i < 20; ++i)
        step(p, in, s, 1.0 / 30.0);
    size_t solids = 0;
    for (size_t i = 0; i < s.solid.size(); ++i)
        if (s.solid[i])
        {
            ++solids;
            CHECK(s.density[i] == 0.0f);
        }
    CHECK(solids > 0);
}

TEST_CASE("plume: the same inputs give the same result")
{
    Params p = smallDomain();
    p.turbulence = 200.0;
    Inputs in;
    Emitter e = sphereAt({0, 20, 0}, 10);
    e.noise = 0.5;
    e.fuel = 0.5;
    in.emitters.push_back(e);
    State a, b;
    a.reset(p.dims);
    b.reset(p.dims);
    for (int i = 0; i < 8; ++i)
    {
        step(p, in, a, 1.0 / 30.0);
        step(p, in, b, 1.0 / 30.0);
    }
    CHECK(a.density == b.density);
    CHECK(a.u == b.u);
}

TEST_CASE("plume: advection carries smoke with the flow")
{
    Params p = smallDomain({16, 40, 16});
    for (Advection a : {Advection::SemiLagrangian, Advection::MacCormack})
    {
        p.advection = a;
        State s;
        s.reset(p.dims);
        Inputs in;
        in.emitters.push_back(sphereAt({0, 30, 0}, 10));
        stages::emit(p, in, s, 1.0 / 30.0);
        const double before = centroidY(p, s), mass = total(s.density);
        for (float& v : s.v)
            v = 100.0f;
        for (int i = 0; i < 10; ++i)
            stages::advect(p, s, 1.0 / 30.0);
        INFO("advection " << int(a));
        CHECK(centroidY(p, s) - before == doctest::Approx(100.0 / 3.0).epsilon(0.1));
        CHECK(total(s.density) == doctest::Approx(mass).epsilon(0.15));
    }
}

TEST_CASE("plume: the pressure solve converges on every grid shape")
{
    for (glm::ivec3 d : {glm::ivec3(20), glm::ivec3(32), glm::ivec3(40), glm::ivec3(32, 56, 32), glm::ivec3(37, 23, 41)})
        for (bool walls : {false, true})
            for (bool solid : {false, true})
            {
                Params p = smallDomain(d);
                p.closedSides = walls;
                Inputs in;
                if (solid)
                {
                    Collider c;
                    c.region.shape = Shape::Sphere;
                    c.region.radius = d.x;
                    c.region.toShape = glm::translate(glm::dmat4(1.0), -glm::dvec3(0, d.y * 2.5, 0));
                    in.colliders.push_back(c);
                }
                std::vector<double> left;
                for (int cycles : {1, 3, 12})
                {
                    State s;
                    s.reset(d);
                    std::mt19937 rng(3);
                    std::uniform_real_distribution<float> u(-50.0f, 50.0f);
                    for (auto* f : {&s.u, &s.v, &s.w})
                        for (float& x : *f)
                            x = u(rng);
                    stages::markSolids(p, in, s);
                    p.pressureCycles = cycles;
                    stages::project(p, in, s, {});
                    left.push_back(stages::maxDivergence(p, s));
                }
                INFO(d.x << "x" << d.y << "x" << d.z << " walls " << walls << " solid " << solid << ": " << left[0] << " " << left[1] << " " << left[2]);
                CHECK(left[1] < left[0]);
                CHECK(left[2] <= left[1] * 1.01);
                if (solverDims(d) == d)
                    CHECK(left[1] < 0.5);
            }
}

TEST_CASE("plume: an explosion stays finite and settles")
{
    Params p = smallDomain({40, 40, 40});
    p.voxel = 16;
    p.origin = glm::dvec3(-320, 0, -320);
    p.vorticity = 0.6;
    p.turbulence = 300;
    p.turbulenceScale = 40;
    p.expansion = 6;
    p.burnRate = 6;
    p.burnSmoke = 1.2;
    p.flameDecay = 3;
    p.cooling = 1;
    p.buoyancy = 120;
    Emitter e = sphereAt({0, 60, 0}, 40);
    e.add = true;
    e.fuel = 60;
    e.temperature = 30;
    e.smoke = 5;
    e.normalSpeed = 800;
    State s;
    s.reset(p.dims);
    std::string speeds;
    double peak = 0.0, last = 0.0, worstMass = 0.0, emitted = 0.0;
    for (int i = 0; i < 1350; ++i)
    {
        Inputs in;
        if (i < 9)
            in.emitters.push_back(e);
        step(p, in, s, 1.0 / 90.0);
        // Everything the gas can weigh as smoke: what there is, and what the fuel left would burn into.
        const double mass = total(s.density) + p.burnSmoke * total(s.fuel);
        if (i == 8)
            emitted = mass;
        worstMass = std::max(worstMass, mass);
        last = 0.0;
        for (auto* f : {&s.u, &s.v, &s.w})
            for (float x : *f)
            {
                REQUIRE(std::isfinite(x));
                last = std::max(last, double(std::abs(x)));
            }
        peak = std::max(peak, last);
        if (i % 90 == 89)
            speeds += std::to_string(int(last)) + " ";
    }
    MESSAGE("speed each second: " << speeds);
    INFO("peak " << peak << " last " << last);
    CHECK(peak < 20000.0);
    CHECK(last < peak * 0.5);
    INFO("emitted " << emitted << " most " << worstMass);
    CHECK(worstMass < emitted * 1.5);
}
