#include <doctest/doctest.h>

#include "GroomTestUtil.h"

#include "geo/Attribute.h"
#include "groom/HairUvs.h"
#include "groom/Locks.h"
#include "clay/Clay.h"
#include "groom/Shell.h"

using namespace lila;
using namespace lila::groom;
using namespace groomtest;

namespace
{
double lowest(const geo::Mesh& m)
{
    double y = 1e300;
    for (geo::Index p = 0; p < m.pointCapacity(); ++p)
        if (m.pointValid(p))
            y = std::min(y, m.position(p).y);
    return y;
}

Splines twoTubes()
{
    Splines in{guide(D3(0, 0, 0), D3(0, -1, 0), 10.0, 12, 1.0), guide(D3(2.8, 0, 0), D3(0, -1, 0), 10.0, 12, 2.0)};
    LockOptions lo;
    lo.width = 2.0;
    lo.profile = LockProfile::Tube;
    return resolveLocks(in, nullptr, lo);
}
} // namespace

TEST_CASE("shell: tipBlend keeps the tips apart while the roots stay joined")
{
    const Splines resolved = twoTubes();
    ShellOptions o;
    o.voxelSize = 0.15;
    o.blend = 1.5;
    const clay::Field even = shellField(resolved, o);
    o.tipBlend = 0.0;
    const clay::Field apart = shellField(resolved, o);
    // Midway between the locks: filled near the tips only with an even blend, filled near the roots either way.
    const D3 tip(1.4, -9.0, 0.0), root(1.4, -1.5, 0.0);
    CHECK(even.eval(tip).distance < 0.0);
    CHECK(apart.eval(tip).distance > 0.0);
    CHECK(apart.eval(root).distance < 0.0);
}

TEST_CASE("shell: sharp tips draw a tapered lock's rounded end out to a point")
{
    Splines in{guide(D3(0, 0, 0), D3(0, -1, 0), 10.0, 16, 1.0)};
    LockOptions lo;
    lo.width = 2.0;
    lo.widthRamp = [](double t) { return 1.0 - t; };
    const Splines resolved = resolveLocks(in, nullptr, lo);
    ShellOptions o;
    o.voxelSize = 0.15;
    o.sharpTips = false;
    const geo::Mesh round = shellMesh(resolved, o);
    o.sharpTips = true;
    const geo::Mesh sharp = shellMesh(resolved, o);
    CHECK(lowest(sharp) < lowest(round) - 0.1);
}

TEST_CASE("hair uvs: V runs from root to tip along the locks")
{
    const Splines resolved = twoTubes();
    ShellOptions o;
    o.voxelSize = 0.2;
    o.blend = 0.5;
    geo::Mesh m = shellMesh(resolved, o);
    REQUIRE(hairUvs(m, false));
    auto uv = m.cornerAttrs().get<glm::vec2>(geo::attr::uvName(0));
    double nearRoot = 0.0, nearTip = 0.0;
    int roots = 0, tips = 0;
    for (geo::Index c = 0; c < m.cornerCapacity(); ++c)
    {
        if (!m.cornerValid(c))
            continue;
        const double y = m.position(m.cornerPoint(c)).y;
        if (y > -2.0)
            nearRoot += uv[c].y, ++roots;
        else if (y < -8.0)
            nearTip += uv[c].y, ++tips;
    }
    REQUIRE(roots > 0);
    REQUIRE(tips > 0);
    CHECK(nearRoot / roots < 0.25);
    CHECK(nearTip / tips > 0.75);
    geo::Mesh plain;
    CHECK_FALSE(hairUvs(plain, false));
}
