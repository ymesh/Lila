#include "geo/CapJoint.h"

#include "core/Profile.h"
#include "geo/Attribute.h"
#include "geo/Ops.h"
#include "geo/Pieces.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <unordered_map>

namespace lila::geo::pieces
{
namespace
{
constexpr double kTol = 2e-3;

struct SeamLoop
{
    std::vector<Index> points; // in the winding of the piece's cap
    int other = 0;
};

/** The closed loops of edges between the piece and the others. */
std::vector<SeamLoop> seamLoops(const Mesh& m, int piece)
{
    struct Next
    {
        Index point;
        int other;
    };
    std::unordered_map<Index, Next> next;
    for (Index f = 0; f < m.faceCapacity(); ++f)
    {
        if (!m.faceValid(f) || pieceOf(m, f) != piece)
            continue;
        bool pinched = false;
        m.forEachFaceCorner(f, [&](Index c) {
            const Index r = m.cornerRadial(c);
            if (r == c || !m.isManifoldEdge(m.cornerEdge(c)))
                return;
            if (const int other = pieceOf(m, m.cornerFace(r)); other != piece)
                pinched = !next.insert({m.cornerNextPoint(c), {m.cornerPoint(c), other}}).second || pinched;
        });
        if (pinched)
            return {};
    }
    std::vector<SeamLoop> out;
    while (!next.empty())
    {
        SeamLoop loop;
        loop.other = next.begin()->second.other;
        const Index start = next.begin()->first;
        Index p = start;
        bool closed = false;
        for (auto it = next.find(p); it != next.end(); it = next.find(p))
        {
            loop.points.push_back(p);
            p = it->second.point;
            next.erase(it);
            closed = p == start;
            if (closed)
                break;
        }
        if (closed && loop.points.size() >= 3)
            out.push_back(std::move(loop));
    }
    // In a steady order, whatever the hash order was.
    std::ranges::sort(out, {}, [](const SeamLoop& l) { return *std::ranges::min_element(l.points); });
    return out;
}

double level(const CapJoint& j, const glm::dvec3& p) { return glm::dot(p - j.origin, j.normal); }
double alongOf(const CapJoint& j, const glm::dvec3& p) { return glm::dot(p - j.origin, j.along); }
double acrossOf(const CapJoint& j, const glm::dvec3& p) { return glm::dot(p - j.origin, j.across); }

/** The joint for a seam loop, from its outline; one that was stepped before counts from its lower level. */
std::optional<CapJoint> jointFor(const Mesh& m, const SeamLoop& loop, const JointWish& wish)
{
    const size_t n = loop.points.size();
    CapJoint j;
    j.height = wish.height;
    j.origin = m.position(loop.points[0]);
    for (size_t i = 0; i < n; ++i)
        j.normal += glm::cross(m.position(loop.points[i]) - j.origin, m.position(loop.points[(i + 1) % n]) - j.origin);
    if (glm::length(j.normal) < 1e-9)
        return std::nullopt;
    j.normal = glm::normalize(j.normal);
    double base = 0.0;
    for (Index p : loop.points)
        base = wish.height > 0.0 ? std::min(base, level(j, m.position(p))) : std::max(base, level(j, m.position(p)));
    j.origin += j.normal * base;

    double longest = 0.0;
    for (size_t i = 0; i < n; ++i)
    {
        glm::dvec3 e = m.position(loop.points[(i + 1) % n]) - m.position(loop.points[i]);
        e -= j.normal * glm::dot(e, j.normal);
        if (const double len = glm::length(e); len > longest)
        {
            longest = len;
            j.along = e / len;
        }
    }
    if (longest < 1e-9)
        return std::nullopt;
    j.across = glm::cross(j.normal, j.along);
    auto extent = [&](const glm::dvec3& d) {
        double lo = std::numeric_limits<double>::max(), hi = -lo;
        for (Index p : loop.points)
        {
            const double v = glm::dot(m.position(p) - j.origin, d);
            lo = std::min(lo, v);
            hi = std::max(hi, v);
        }
        return std::pair{lo, hi};
    };
    auto a = extent(j.along), s = extent(j.across);
    if (a.second - a.first < s.second - s.first)
    {
        std::swap(a, s);
        std::swap(j.along, j.across);
    }
    j.from = a.first;
    j.to = a.second;
    j.lo = s.first + wish.inset;
    j.hi = s.second - wish.inset;
    if (j.hi - j.lo < 10.0 * kTol)
        return std::nullopt;
    return j;
}

/** A loop that follows a joint: along one side of the strip, over it at one end, along the other side and back over. */
struct Stepped
{
    struct Run
    {
        std::vector<Index> low;
        /** Points partway up the step, after the low run and before it. */
        std::vector<Index> after, before;
    } side[2];
    /** The points across the strip at each end: after side 0, and after side 1. */
    std::vector<Index> end[2];
};

std::optional<Stepped> follow(const Mesh& m, const std::vector<Index>& loop, const CapJoint& j)
{
    const size_t n = loop.size();
    auto tierOf = [&](Index p) {
        const double l = level(j, m.position(p));
        if (std::abs(l) <= kTol)
            return 0;
        if (std::abs(l - j.height) <= kTol)
            return 2;
        return l / j.height > 0.0 && l / j.height < 1.0 ? 1 : -1;
    };
    std::vector<int> tier(n);
    for (size_t i = 0; i < n; ++i)
        if (tier[i] = tierOf(loop[i]); tier[i] < 0)
            return std::nullopt;
    size_t first = n;
    for (size_t i = 0; i < n && first == n; ++i)
        if (tier[i] == 0 && tier[(i + n - 1) % n] != 0)
            first = i;
    if (first == n)
        return std::nullopt;

    Stepped out;
    size_t i = 0;
    auto take = [&](int t) {
        std::vector<Index> run;
        for (; i < n && tier[(first + i) % n] == t; ++i)
            run.push_back(loop[(first + i) % n]);
        return run;
    };
    for (int s = 0; s < 2; ++s)
    {
        out.side[s].low = take(0);
        out.side[s].after = take(1);
        out.end[s] = take(2);
        out.side[1 - s].before = take(1);
    }
    if (i != n)
        return std::nullopt;
    auto at = [&](Index p, double line) { return std::abs(acrossOf(j, m.position(p)) - line) <= 5.0 * kTol; };
    for (int s = 0; s < 2; ++s)
        if (out.side[s].low.size() < 2 || out.end[s].size() < 2)
            return std::nullopt;
    const bool lowFirst = at(out.side[0].low.front(), j.lo);
    for (int s = 0; s < 2; ++s)
    {
        const double line = (s == 0) == lowFirst ? j.lo : j.hi, across = (s == 0) == lowFirst ? j.hi : j.lo;
        if (!at(out.side[s].low.front(), line) || !at(out.side[s].low.back(), line) || !at(out.end[s].front(), line) || !at(out.end[s].back(), across))
            return std::nullopt;
    }
    return out;
}
} // namespace

JointCuts cutJoints(Mesh& mesh, std::span<const JointWish> wishes)
{
    JointCuts out;
    if (wishes.empty())
        return out;
    LILA_ZONE();

    for (const JointWish& wish : wishes)
    {
        const size_t loops = seamLoops(mesh, wish.piece).size();
        bool failed = loops == 0;
        for (size_t i = 0; i < loops; ++i)
        {
            const std::vector<SeamLoop> now = seamLoops(mesh, wish.piece);
            if (i >= now.size())
                break;
            // The piece across the seam may have stepped it already.
            if (std::ranges::any_of(out.joints, [&](const CapJoint& j) { return follow(mesh, now[i].points, j).has_value(); }))
                continue;
            const std::optional<CapJoint> joint = jointFor(mesh, now[i], wish);
            if (!joint)
            {
                failed = true;
                continue;
            }
            const CapJoint& j = *joint;
            const int other = now[i].other;
            const double margin = 0.5 * (j.hi - j.lo) + wish.inset;
            auto near = [&](const glm::dvec3& p) { return alongOf(j, p) > j.from - margin && alongOf(j, p) < j.to + margin; };
            Mesh cut = mesh;
            for (const double line : {j.lo, j.hi})
                cutAlongPlane(cut, j.origin + j.across * line, j.across, 1e-3, near);
            cutAlongPlane(cut, j.origin + j.normal * j.height, j.normal, 1e-3,
                          [&](const glm::dvec3& p) { return near(p) && acrossOf(j, p) > j.lo - margin && acrossOf(j, p) < j.hi + margin; });
            // A seam stepped by an earlier joint goes back level first.
            double stepped = 0.0;
            for (Index p : now[i].points)
                stepped = std::max(stepped, level(j, mesh.position(p)) / (j.height > 0.0 ? 1.0 : -1.0));
            std::span<int32_t> ids = cut.faceAttrs().getOrAdd<int32_t>(kLayer);
            const int mine = j.height > 0.0 ? wish.piece : other, theirs = j.height > 0.0 ? other : wish.piece;
            for (Index f = 0; f < cut.faceCapacity(); ++f)
            {
                if (!cut.faceValid(f))
                    continue;
                const glm::dvec3 c = cut.faceCentroid(f);
                const double up = level(j, c) * (j.height > 0.0 ? 1.0 : -1.0), s = acrossOf(j, c), a = alongOf(j, c);
                if (up <= 0.0 || a < j.from - kTol || a > j.to + kTol)
                    continue;
                if (up < std::abs(j.height) && s > j.lo && s < j.hi && ids[f] == theirs)
                    ids[f] = mine;
                else if (up < stepped && ids[f] == mine && !(up < std::abs(j.height) && s > j.lo && s < j.hi))
                    ids[f] = theirs;
            }
            const std::vector<SeamLoop> after = seamLoops(cut, wish.piece);
            if (std::ranges::none_of(after, [&](const SeamLoop& l) { return follow(cut, l.points, j).has_value(); }))
            {
                failed = true;
                continue;
            }
            mesh = std::move(cut);
            out.joints.push_back(j);
        }
        if (failed)
            out.failed.push_back(wish.piece);
    }
    return out;
}

std::vector<CapJoint> steppedJoints(const Mesh& mesh, std::span<const JointWish> wishes)
{
    std::vector<CapJoint> out;
    for (const JointWish& wish : wishes)
    {
        const std::vector<SeamLoop> loops = seamLoops(mesh, wish.piece);
        if (loops.empty())
            return {};
        for (const SeamLoop& loop : loops)
        {
            if (std::ranges::any_of(out, [&](const CapJoint& j) { return follow(mesh, loop.points, j).has_value(); }))
                continue;
            const std::optional<CapJoint> j = jointFor(mesh, loop, wish);
            if (!j || !follow(mesh, loop.points, *j))
                return {};
            out.push_back(*j);
        }
    }
    return out;
}

void holdJoints(Mesh& mesh, std::span<const CapJoint> joints, bool hold)
{
    if (joints.empty())
        return;
    std::span<float> crease = mesh.edgeAttrs().getOrAdd<float>(attr::kCrease);
    for (Index e = 0; e < mesh.edgeCapacity(); ++e)
    {
        if (!mesh.edgeValid(e))
            continue;
        const glm::dvec3 a = mesh.position(mesh.edgePoint(e, 0)), b = mesh.position(mesh.edgePoint(e, 1));
        for (const CapJoint& j : joints)
        {
            auto on = [&](const glm::dvec3& p, double l) {
                return std::abs(level(j, p) - l) <= kTol && alongOf(j, p) >= j.from - kTol && alongOf(j, p) <= j.to + kTol;
            };
            auto onSide = [&](const glm::dvec3& p, double line) {
                const double up = level(j, p) / j.height;
                return std::abs(acrossOf(j, p) - line) <= kTol && up >= -1e-3 && up <= 1.0 + 1e-3;
            };
            if ((onSide(a, j.lo) && onSide(b, j.lo)) || (onSide(a, j.hi) && onSide(b, j.hi)) || (on(a, 0.0) && on(b, 0.0)) || (on(a, j.height) && on(b, j.height)))
                crease[e] = hold ? kRimCrease : 0.0f;
        }
    }
}

std::optional<JointFaces> closeJoint(Mesh& m, const std::vector<Index>& loop, const CapJoint& j, Index like)
{
    const std::optional<Stepped> way = follow(m, loop, j);
    if (!way)
        return std::nullopt;
    JointFaces out;
    auto add = [&](std::vector<Index> pts, std::vector<Index>& to) {
        pts.erase(std::unique(pts.begin(), pts.end()), pts.end());
        while (pts.size() > 1 && pts.front() == pts.back())
            pts.pop_back();
        if (pts.size() >= 3)
            if (const Index f = m.addFace(pts, like, {}); f != kInvalid)
                to.push_back(f);
    };
    std::vector<Index> top;
    for (int s = 0; s < 2; ++s)
    {
        const Stepped::Run& run = way->side[s];
        const std::vector<Index>& low = run.low;
        const double a0 = alongOf(j, m.position(low.front())), a1 = alongOf(j, m.position(low.back())), dir = a1 > a0 ? 1.0 : -1.0;
        const glm::dvec3 line = j.origin + j.across * acrossOf(j, m.position(low.front()));
        // The outline's points go straight in to the strip's side, so its edge lines run on over the cap. Those beyond
        // the strip's ends (the outline's corners) share its end points.
        std::vector<std::vector<Index>> group{{low.front()}};
        std::vector<Index> in{low.front()}, up{way->end[1 - s].back()};
        double reached = a0;
        std::vector<Index> tail;
        for (size_t i = 1; i + 1 < low.size(); ++i)
        {
            const double a = alongOf(j, m.position(low[i]));
            if ((a1 - a) * dir <= kTol)
            {
                tail.assign(low.begin() + std::ptrdiff_t(i), low.end() - 1);
                break;
            }
            if ((a - reached) * dir > kTol)
            {
                in.push_back(m.addPoint(line + j.along * a));
                up.push_back(m.addPoint(line + j.along * a + j.normal * j.height));
                group.emplace_back();
                reached = a;
            }
            group.back().push_back(low[i]);
        }
        tail.push_back(low.back());
        group.push_back(std::move(tail));
        in.push_back(low.back());
        up.push_back(way->end[s].front());
        for (size_t k = 0; k + 1 < in.size(); ++k)
        {
            std::vector<Index> strip = k == 0 ? group[0] : std::vector<Index>{group[k].back()};
            strip.insert(strip.end(), group[k + 1].begin(), group[k + 1].end());
            strip.push_back(in[k + 1]);
            strip.push_back(in[k]);
            add(std::move(strip), out.sides);
            std::vector<Index> wall{in[k], in[k + 1]};
            if (k + 2 == in.size())
                wall.insert(wall.end(), run.after.begin(), run.after.end());
            wall.push_back(up[k + 1]);
            wall.push_back(up[k]);
            if (k == 0)
                wall.insert(wall.end(), run.before.begin(), run.before.end());
            add(std::move(wall), out.sides);
        }
        top.insert(top.end(), up.begin(), up.end());
        top.insert(top.end(), way->end[s].begin() + 1, way->end[s].end() - 1);
    }
    add(std::move(top), out.top);
    return out;
}
} // namespace lila::geo::pieces
