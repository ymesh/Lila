#pragma once

#include <algorithm>

namespace lila::curve
{
/** The part of a path that is built, as fractions of its length. Everything else is laid out as if all of it were. */
struct PathRange
{
    double start = 0.0;
    double end = 1.0;

    bool whole() const { return start <= 0.0 && end >= 1.0; }
    bool empty() const { return std::min(end, 1.0) - std::max(start, 0.0) < 1e-6; }
    /** Whether something placed at fraction t is built. */
    bool contains(double t) const { return whole() || (!empty() && t >= start - 1e-9 && t <= end + 1e-9); }
};
} // namespace lila::curve
