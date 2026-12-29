// Curves drawn as strands: which ones, and the polylines they are drawn from.

#include "curve/Strands.h"

#include <doctest/doctest.h>

using namespace lila::curve;

namespace
{
Spline yarn()
{
    Spline s;
    s.kind = Kind::Nurbs;
    s.degree = 3;
    for (int i = 0; i < 7; ++i)
        s.points.push_back({double(i), i % 2 ? 1.0 : 0.0, 0.0});
    for (int k = 0; k < 11; ++k)
        s.knots.push_back(double(k));
    s.pointAttrs[strands::kWidth] = {1, 1, 1, 2, 3, 3, 3};
    return s;
}
} // namespace

TEST_CASE("strands: lines follow the curve, not its control points, with widths along them")
{
    const Spline s = yarn();
    const Splines l = strands::lines({s, Spline{}});
    REQUIRE(l.size() == 2);
    CHECK(l[1].points.empty());
    REQUIRE(l[0].size() == 4 * 4 + 1);
    CHECK(glm::distance(l[0].points.front(), pointAt(s, 0.0)) < 1e-9);
    CHECK(glm::distance(l[0].points.back(), pointAt(s, 4.0)) < 1e-9);
    const std::vector<double>* w = strands::widths(l[0], false);
    REQUIRE(w);
    CHECK(w->front() == doctest::Approx(1.0));
    CHECK((*w)[8] == doctest::Approx(2.0));
    CHECK(w->back() == doctest::Approx(3.0));
}

TEST_CASE("strands: a closed curve's line comes back to its start")
{
    Spline s;
    s.closed = true;
    s.points = {{0, 0, 0}, {1, 0, 0}, {1, 1, 0}};
    s.pointAttrs[strands::kWidth] = {1, 2, 3};
    const Splines l = strands::lines({s});
    REQUIRE(l[0].size() == 4);
    CHECK(!l[0].closed);
    CHECK(glm::distance(l[0].points.back(), s.points.front()) < 1e-9);
    CHECK(*strands::widths(l[0], false) == std::vector<double>{1, 2, 3, 1});
}

TEST_CASE("strands: a groom's unset widths of 1 are none; an import's are 1 cm")
{
    Spline s;
    s.points = {{0, 0, 0}, {1, 0, 0}};
    CHECK(!strands::widths(s, false));
    s.pointAttrs[strands::kWidth] = {1, 1};
    CHECK(strands::widths(s, false));
    CHECK(!strands::widths(s, true));
}

TEST_CASE("strands: colours per point win over the curve's own")
{
    Spline s;
    s.points = {{0, 0, 0}, {1, 0, 0}};
    CHECK(!strands::color(s, 0));
    for (int k = 0; k < 3; ++k)
        s.attrs[strands::kColor[k]] = 0.25 * k;
    CHECK(*strands::color(s, 1) == glm::dvec3(0.0, 0.25, 0.5));
    for (int k = 0; k < 3; ++k)
        s.pointAttrs[strands::kColor[k]] = {0.0, 1.0};
    CHECK(*strands::color(s, 1) == glm::dvec3(1.0));
}
