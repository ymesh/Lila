// Settlement: street furniture along roads from per-profile sets, at junctions by their control, and on squares.

#include "Streetscape.h"
#include "Parcels.h"

#include <lila/Graph.h>
#include <lila/Profile.h>
#include <lila/Slots.h>

#include <algorithm>
#include <map>
#include <cctype>
#include <cmath>
#include <stdexcept>
#include <unordered_map>

namespace settlement
{
namespace
{
inline Vec2 planXZ(const glm::dvec3& p) { return {p.x, p.z}; }
inline Vec2 kerbSide(Vec2 d) { return {-d.y, d.x}; }

uint64_t furnitureMix(uint64_t h, uint64_t v) { return hash64(h ^ (v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2))); }

uint64_t textKey(std::string_view s)
{
    uint64_t h = 0xCBF29CE484222325ull;
    for (char c : s)
        h = (h ^ uint8_t(c)) * 0x100000001B3ull;
    return h;
}

uint64_t pointKey(Vec2 p) { return furnitureMix(uint64_t(std::llround(p.x / 10.0)), uint64_t(std::llround(p.y / 10.0))); }

double headingOf(Vec2 facing) { return glm::degrees(std::atan2(facing.x, facing.y)); }

FurnitureRule rule(const char* kind, double spacing, const char* where, const char* sides, double minWidth = 0.0)
{
    return {kind, spacing, where, sides, minWidth};
}

} // namespace

std::vector<FurnitureSet> furnitureSets(bool medieval)
{
    if (medieval)
        return {
            {"highway", {}},
            {"avenue", {rule("lantern", 4000.0, "edge", "alternate")}},
            {"street", {rule("lantern", 4000.0, "edge", "alternate")}},
            {"parkedStreet", {rule("lantern", 4000.0, "edge", "alternate")}},
            {"lane", {rule("lantern", 5000.0, "edge", "right")}},
            {"alley", {rule("lantern", 6000.0, "edge", "right")}},
            {"serviceRoad", {}},
            {"track", {}},
            {"footpath", {}},
            {"stairs", {rule("lantern", 3000.0, "edge", "right")}},
            {"park", {rule("parkTree", 1200.0, "edge", "both")}},
            {"yard", {rule("yardTree", 3000.0, "back", "both")}},
        };
    return {
        {"highway", {rule("lamp", 4000.0, "median", "right", 100.0)}},
        {"avenue",
         {rule("lamp", 3000.0, "kerb", "alternate"), rule("tree", 1000.0, "kerb", "both", 250.0), rule("bench", 6000.0, "back", "both", 250.0),
          rule("bin", 5000.0, "back", "alternate", 200.0), rule("hydrant", 9000.0, "kerb", "right")}},
        {"street", {rule("lamp", 3500.0, "kerb", "alternate"), rule("tree", 1200.0, "kerb", "both", 250.0), rule("hydrant", 9000.0, "kerb", "right")}},
        {"parkedStreet",
         {rule("lamp", 3500.0, "kerb", "alternate"), rule("tree", 1200.0, "kerb", "both", 180.0), rule("hydrant", 9000.0, "kerb", "right")}},
        {"lane", {rule("lamp", 4000.0, "kerb", "right")}},
        {"kaidoStreet",
         {rule("utilityPole", 3200.0, "kerb", "right"), rule("lamp", 3500.0, "kerb", "left"), rule("tree", 1500.0, "kerb", "left", 250.0),
          rule("hydrant", 9000.0, "kerb", "left"), rule("vendingMachine", 7000.0, "back", "alternate"), rule("phoneBox", 10000.0, "back", "alternate"),
          rule("busStop", 30000.0, "kerb", "left"), rule("bin", 9000.0, "back", "alternate"), rule("manhole", 4000.0, "kerb", "left"),
          rule("coinLocker", 15000.0, "back", "left")}},
        {"machiStreet",
         {rule("utilityPole", 3200.0, "kerb", "right"), rule("hydrant", 9000.0, "kerb", "left"), rule("vendingMachine", 6000.0, "back", "alternate"),
          rule("bin", 9000.0, "back", "alternate"), rule("manhole", 4000.0, "kerb", "left"), rule("phoneBox", 12000.0, "back", "right"),
          rule("coinLocker", 12000.0, "back", "left")}},
        {"sharedLane",
         {rule("utilityPole", 3000.0, "edge", "right"), rule("vendingMachine", 9000.0, "edge", "left"), rule("garbageNet", 9000.0, "edge", "left"),
          rule("manhole", 5000.0, "edge", "left"), rule("phoneBox", 20000.0, "edge", "left")}},
        {"alley", {rule("lamp", 5000.0, "edge", "right")}},
        {"serviceRoad", {rule("lamp", 5000.0, "verge", "right")}},
        {"track", {}},
        {"footpath", {rule("lamp", 3000.0, "edge", "right"), rule("bench", 6000.0, "edge", "left")}},
        {"stairs", {rule("lamp", 3000.0, "edge", "right")}},
        {"park", {rule("parkTree", 1000.0, "edge", "both")}},
        {"yard", {rule("yardTree", 2500.0, "back", "both")}},
    };
}

json toJson(const FurnitureSet& s)
{
    json rules = json::array();
    for (const FurnitureRule& r : s.rules)
        rules.push_back({{"kind", r.kind}, {"spacing", r.spacing}, {"where", r.where}, {"sides", r.sides}, {"minWidth", r.minWidth}});
    return rules;
}

std::vector<FurnitureSet> applyFurnitureJson(std::vector<FurnitureSet> base, const json& j)
{
    if (j.is_null())
        return base;
    if (!j.is_object())
        throw std::runtime_error("furniture sets are {profile: [rule, ...]}");
    for (const auto& [profile, rules] : j.items())
    {
        if (!rules.is_array())
            throw std::runtime_error("furniture set " + profile + ": a list of rules");
        FurnitureSet set{profile, {}};
        for (const json& r : rules)
        {
            if (!r.is_object() || !r.contains("kind"))
                throw std::runtime_error("furniture set " + profile + ": each rule is an object with a kind");
            FurnitureRule x;
            x.kind = r["kind"].get<std::string>();
            x.spacing = std::max(100.0, r.value("spacing", x.spacing));
            x.where = r.value("where", x.where);
            x.sides = r.value("sides", x.sides);
            x.minWidth = std::max(0.0, r.value("minWidth", 0.0));
            if (x.where != "kerb" && x.where != "back" && x.where != "verge" && x.where != "median" && x.where != "edge")
                throw std::runtime_error("furniture set " + profile + ": where is kerb, back, verge, median or edge");
            if (x.sides != "both" && x.sides != "alternate" && x.sides != "right" && x.sides != "left")
                throw std::runtime_error("furniture set " + profile + ": sides is both, alternate, right or left");
            set.rules.push_back(std::move(x));
        }
        auto it = std::find_if(base.begin(), base.end(), [&](const FurnitureSet& s) { return s.profile == profile; });
        if (it != base.end())
            *it = std::move(set);
        else
            base.push_back(std::move(set));
    }
    return base;
}

std::vector<FurnitureSet> furnitureSetsFor(const Layout& l, const json& edits)
{
    const json furniture = edits.is_object() ? edits.value("furniture", json::object()) : json::object();
    return applyFurnitureJson(furnitureSets(medievalStyle(l)), furniture.is_object() ? furniture.value("sets", json()) : json());
}

std::string furnitureAsset(const json& edits, const std::string& kind)
{
    if (edits.is_object())
        if (const json f = edits.value("furniture", json::object()); f.is_object())
            if (const json assets = f.value("assets", json::object()); assets.is_object() && assets.contains(kind) && assets[kind].is_string())
                return assets[kind].get<std::string>();
    std::string name = kind;
    if (!name.empty())
        name[0] = char(std::toupper(static_cast<unsigned char>(name[0])));
    return "/Game/Settlement/Furniture/SM_" + name;
}

void addFurniturePlacements(Layout& l, const Ground& ground, const json& edits)
{
    LILA_ZONE();

    const std::vector<FurnitureSet> sets = furnitureSetsFor(l, edits);
    l.placements.clear();
    for (const FurniturePlacement& f : placeFurniture(l, roadNetwork(l, ground), ground, sets))
    {
        const double half = glm::radians(f.heading) * 0.5;
        Placement p;
        p.id = std::to_string(f.id);
        p.asset = furnitureAsset(edits, f.kind);
        p.position = f.p;
        p.rotation = {0.0, std::sin(half), 0.0, std::cos(half)};
        p.tags = {"settlement", "furniture", f.kind, f.profile};
        l.placements.push_back(std::move(p));
    }
}

/** How far an item of a kind reaches from where it stands, cm: two items closer than their reaches' sum overlap. */
double furnitureReach(const std::string& kind)
{
    static const std::map<std::string, double> r = {{"vendingMachine", 70.0}, {"garbageNet", 95.0}, {"phoneBox", 70.0}, {"manhole", 45.0},
                                                     {"busStop", 160.0}, {"coinLocker", 90.0}, {"bin", 50.0}, {"bench", 110.0},
                                                     {"utilityPole", 30.0}, {"lamp", 25.0}, {"hydrant", 30.0}, {"tree", 60.0}};
    const auto it = r.find(kind);
    return it == r.end() ? 60.0 : it->second;
}

/**
 * Slides street furniture off the way into each lot: the strip in front of the middle of a building's street side, where its
 * gate, drive or path meets the street. A pole or machine standing there blocks the entrance.
 */
template <class GroundAt>
void keepGatewaysClear(const Layout& l, std::vector<FurniturePlacement>& out, GroundAt groundAt)
{
    constexpr double kHalfWidth = 330.0, kReach = 2500.0;
    struct Gateway
    {
        Vec2 at, out, along;
    };
    std::vector<Gateway> ways;
    for (const Envelope& env : l.envelopes)
    {
        const std::vector<Vec2>& pts = env.footprint.pts;
        if (pts.size() < 3)
            continue;
        Vec2 c(0.0);
        for (const Vec2& q : pts)
            c += q / double(pts.size());
        double best = -1e300;
        Gateway w{};
        for (size_t e = 0; e < pts.size(); ++e)
        {
            const Vec2 a = pts[e], b = pts[(e + 1) % pts.size()];
            const double len = glm::length(b - a);
            if (len < 100.0)
                continue;
            const Vec2 along = (b - a) / len, mid = 0.5 * (a + b);
            Vec2 n(along.y, -along.x);
            if (glm::dot(n, mid - c) < 0.0)
                n = -n;
            const bool street = e < env.footprint.tag.size() && env.footprint.tag[e] == 0;
            // Every street side can carry the gate (it goes on the side facing the front, a street side first).
            if (street)
                ways.push_back({mid, n, along});
            const double score = glm::dot(n, env.front) + (street ? 1.0 : 0.0);
            if (score > best)
                best = score, w = {mid, n, along};
        }
        if (best > -0.5)
            ways.push_back(w);
    }
    // The gates buildings have published: exact where the footprint guess above is not.
    for (const lila::slots::Slot& g : lila::slots::collect(lila::scene::Graph::current(), [](const lila::slots::Slot& s) { return s.type == "gate"; }))
    {
        const glm::dvec3 x = g.transform[0], z = g.transform[2], o = g.transform[3];
        const Vec2 along(x.x, x.z), facing(z.x, z.z);
        if (glm::length(along) > 1e-9 && glm::length(facing) > 1e-9)
            ways.push_back({Vec2(o.x, o.z) - glm::normalize(facing) * 100.0, glm::normalize(facing), glm::normalize(along)});
    }
    for (size_t i = 0; i < out.size(); ++i)
    {
        FurniturePlacement& x = out[i];
        Vec2 q(x.p.x, x.p.z), push(0.0);
        bool moved = false;
        for (const Gateway& w : ways)
        {
            const Vec2 rel = q - w.at;
            const double ahead = glm::dot(rel, w.out), side = glm::dot(rel, w.along);
            if (ahead < -100.0 || ahead > kReach || std::abs(side) >= kHalfWidth)
                continue;
            push = w.along * (side >= 0.0 ? 1.0 : -1.0);
            q += w.along * ((side >= 0.0 ? kHalfWidth : -kHalfWidth) - side);
            moved = true;
        }
        if (!moved)
            continue;
        // Slid out of a gateway it lands at the gateway's edge, where others may have landed: on past them, the same way.
        for (int step = 0; step < 12; ++step)
        {
            const bool hit = std::ranges::any_of(out, [&](const FurniturePlacement& o) {
                return &o != &x && glm::length(Vec2(o.p.x, o.p.z) - q) < furnitureReach(o.kind) + furnitureReach(x.kind);
            });
            if (!hit)
                break;
            q += push * 40.0;
        }
        x.p = groundAt(q, x.p.y - groundAt(Vec2(x.p.x, x.p.z), 0.0).y);
    }
}

std::vector<FurniturePlacement> placeFurniture(const Layout& l, const RoadNetwork& net, const Ground& ground, const std::vector<FurnitureSet>& sets)
{
    LILA_ZONE();

    std::vector<FurniturePlacement> out;
    const bool medieval = medievalStyle(l);
    auto groundAt = [&](Vec2 q, double up) { return glm::dvec3(q.x, ground.surfaceHeight(q) + up, q.y); };

    // Every street's centre segments and half width, binned, so guardrails and park trees can tell they would stand on a street.
    struct Seg
    {
        Vec2 a, b;
        double half;
        size_t line;
    };
    std::vector<Seg> segs;
    std::unordered_map<int64_t, std::vector<uint32_t>> segBins;
    constexpr double kSegCell = 2000.0;
    auto segKey = [](int64_t x, int64_t z) { return (x << 32) ^ (z & 0xFFFFFFFFll); };
    for (size_t k = 0; k < net.lines.size(); ++k)
        {
            const StreetLine& line = net.lines[k];
            const double half = roadSection(l, line).half();
            for (size_t i = 0; i + 1 < line.pts.size(); ++i)
            {
                const Seg sg{planXZ(line.pts[i]), planXZ(line.pts[i + 1]), half, k};
                const Vec2 lo = glm::min(sg.a, sg.b) - Vec2(half), hi = glm::max(sg.a, sg.b) + Vec2(half);
                for (int64_t x = int64_t(std::floor(lo.x / kSegCell)); x <= int64_t(std::floor(hi.x / kSegCell)); ++x)
                    for (int64_t z = int64_t(std::floor(lo.y / kSegCell)); z <= int64_t(std::floor(hi.y / kSegCell)); ++z)
                        segBins[segKey(x, z)].push_back(uint32_t(segs.size()));
                segs.push_back(sg);
            }
        }
    // On a street: another's carriageway and a little round it, or well inside its own (a straight rail on the inside of
    // a bend cuts the corner).
    auto onStreet = [&](Vec2 q, size_t own) {
        if (const auto it = segBins.find(segKey(int64_t(std::floor(q.x / kSegCell)), int64_t(std::floor(q.y / kSegCell)))); it != segBins.end())
            for (uint32_t i : it->second)
            {
                const Seg& sg = segs[i];
                const Vec2 d = sg.b - sg.a;
                const double t = std::clamp(glm::dot(q - sg.a, d) / std::max(glm::dot(d, d), 1e-9), 0.0, 1.0);
                if (glm::length(sg.a + d * t - q) < (sg.line == own ? sg.half - 30.0 : sg.half + 50.0))
                    return true;
            }
        return false;
    };
    // Within margin of a street's paving, any street.
    auto nearStreet = [&](Vec2 q, double margin) {
        if (const auto it = segBins.find(segKey(int64_t(std::floor(q.x / kSegCell)), int64_t(std::floor(q.y / kSegCell)))); it != segBins.end())
            for (uint32_t i : it->second)
            {
                const Seg& sg = segs[i];
                const Vec2 d = sg.b - sg.a;
                const double t = std::clamp(glm::dot(q - sg.a, d) / std::max(glm::dot(d, d), 1e-9), 0.0, 1.0);
                if (glm::length(sg.a + d * t - q) < sg.half + margin)
                    return true;
            }
        return false;
    };

    // Along roads: each rule's slots spread evenly over the road, counted from its lower-coordinate end so the slots
    // keep their ids whichever way the road was walked.
    // What the street rules have put down so far, on every line: items of two kinds never share a spot, at a junction either.
    std::vector<std::pair<Vec2, std::string>> here;
    for (size_t k = 0; k < net.lines.size(); ++k)
    {
        const StreetLine& line = net.lines[k];
        if (line.surface || line.pts.size() < 2)
            continue;
        const RoadProfile& prof = l.roads[size_t(line.profile)];
        auto set = std::find_if(sets.begin(), sets.end(), [&](const FurnitureSet& s) { return s.profile == prof.name; });
        if (set == sets.end() || set->rules.empty())
            continue;
        const RoadSection sec = roadSection(l, line);
        std::vector<glm::dvec3> pts = line.pts;
        const Vec2 f = planXZ(pts.front()), b = planXZ(pts.back());
        if (std::pair(std::llround(b.x), std::llround(b.y)) < std::pair(std::llround(f.x), std::llround(f.y)))
            std::reverse(pts.begin(), pts.end());
        std::vector<double> at = {0.0};
        for (size_t i = 0; i + 1 < pts.size(); ++i)
            at.push_back(at.back() + glm::length(planXZ(pts[i + 1]) - planXZ(pts[i])));
        const double length = at.back();
        auto sample = [&](double s, Vec2* p, Vec2* d) {
            size_t i = 0;
            while (i + 2 < at.size() && at[i + 1] < s)
                ++i;
            const double seg = std::max(at[i + 1] - at[i], 1e-9);
            *d = (planXZ(pts[i + 1]) - planXZ(pts[i])) / seg;
            *p = planXZ(pts[i]) + *d * (s - at[i]);
        };
        const uint64_t lineKey = furnitureMix(line.street, pointKey(planXZ(pts.front())));
        for (size_t r = 0; r < set->rules.size(); ++r)
        {
            const FurnitureRule& rule = set->rules[r];
            // Guardrails: a segment of the rule's spacing at the road's edge, on each side where the ground falls away
            // past it; +Z faces the road.
            if (rule.kind == "guardrail")
            {
                constexpr double kDrop = 150.0, kLook = 350.0;
                const int n = std::max(1, int(length / std::max(rule.spacing, 100.0)));
                // Clear of the junctions at the street's ends, where its edge turns into the next street's.
                const double clearEnds = 2.0 * sec.half() + 300.0;
                const uint64_t ruleKey = furnitureMix(lineKey, textKey(rule.kind) + r);
                for (int slot = 0; slot < n; ++slot)
                {
                    Vec2 p, d;
                    const double along = (slot + 0.5) * length / n;
                    if (along < clearEnds || along > length - clearEnds)
                        continue;
                    sample(along, &p, &d);
                    for (int side : {1, -1})
                    {
                        const Vec2 away = kerbSide(d) * double(side), inner = p + away * std::max(0.0, sec.half() - 10.0);
                        const double top = ground.surfaceHeight(inner);
                        if (top - ground.surfaceHeight(inner + away * kLook) < kDrop)
                            continue;
                        const double reach = 0.5 * std::max(rule.spacing, 100.0);
                        if (onStreet(inner + away * 40.0, k) || onStreet(inner + away * 40.0 + d * reach, k) ||
                            onStreet(inner + away * 40.0 - d * reach, k))
                            continue;
                        FurniturePlacement x;
                        x.id = furnitureMix(furnitureMix(ruleKey, uint64_t(slot)), uint64_t(side + 2)) & kStreetscapeIdMask;
                        x.kind = rule.kind;
                        const Vec2 q = inner + away * 40.0;
                        x.p = glm::dvec3(q.x, top + kRoadTop, q.y);
                        x.heading = headingOf(-away);
                        x.street = line.street;
                        x.profile = prof.name;
                        out.push_back(std::move(x));
                    }
                }
                continue;
            }
            double offset = 0.0, up = kRoadTop;
            bool fits = true;
            if (rule.where == "median")
            {
                fits = sec.median > 0.0 && sec.median >= rule.minWidth;
                up = kSidewalkTop;
            }
            else if (rule.where == "verge")
            {
                fits = sec.verge >= rule.minWidth;
                offset = sec.verge > 0.0 ? sec.carriage + sec.sidewalk + 0.5 * sec.verge : sec.half() - 40.0;
                up = sec.sidewalk > 0.0 ? kSidewalkTop : kRoadTop;
            }
            else if ((rule.where == "kerb" || rule.where == "back") && sec.sidewalk > 0.0 && sec.carriage > 0.0)
            {
                fits = sec.sidewalk >= rule.minWidth;
                offset = rule.where == "kerb" ? sec.carriage + std::min(50.0, 0.5 * sec.sidewalk) : sec.carriage + std::max(0.5 * sec.sidewalk, sec.sidewalk - 50.0);
                up = kSidewalkTop;
            }
            else
            {
                // At the road's edge: kerbless streets, footpaths, and kerb rules on roads without a sidewalk. A street tree
                // stands in a grate in paving, so without a sidewalk there is none.
                fits = (rule.minWidth <= 0.0 || rule.where == "edge") && rule.kind != "tree";
                offset = std::max(0.0, sec.half() - 40.0);
                // A park's trees stand in its grass beside the path, their trunks clear of the paving.
                if (rule.kind == "parkTree")
                    offset = sec.half() + 150.0;
            }
            if (!fits || length < 0.5 * rule.spacing)
                continue;
            const int n = std::max(1, int(length / rule.spacing));
            const uint64_t ruleKey = furnitureMix(lineKey, textKey(rule.kind) + r);
            for (int slot = 0; slot < n; ++slot)
            {
                Vec2 p, d;
                const double along = (slot + 0.5) * length / n;
                // Street furniture with a footprint stays off the street's ends, where its sidewalk turns into the junction
                // and would run under it.
                const bool small = rule.kind == "utilityPole" || rule.kind == "lamp" || rule.kind == "lantern" || rule.kind == "manhole" ||
                                   rule.kind == "tree" || rule.kind == "hydrant";
                const double clearEnds = sec.half() + 150.0;
                if (!small && (along < clearEnds || along > length - clearEnds))
                    continue;
                sample(along, &p, &d);
                std::vector<int> sides;
                if (rule.where == "median" || offset <= 0.0)
                    sides = {0};
                else if (rule.sides == "both")
                    sides = {1, -1};
                else if (rule.sides == "alternate")
                    sides = {slot % 2 == 0 ? 1 : -1};
                else
                    sides = {rule.sides == "right" ? 1 : -1};
                for (int side : sides)
                {
                    // Stepped along the line, up to 3 m either way, when it would stand on anything already put down.
                    Vec2 q = p + kerbSide(d) * (offset * side), dq = d;
                    bool clear = false;
                    for (const double shift : {0.0, 180.0, -180.0, 300.0, -300.0})
                    {
                        Vec2 ps = p;
                        if (shift != 0.0)
                            sample(std::clamp(along + shift, 0.0, length), &ps, &dq);
                        const Vec2 qs = ps + kerbSide(dq) * (offset * side);
                        if (std::ranges::none_of(here, [&](const auto& h) { return glm::length(h.first - qs) < furnitureReach(h.second) + furnitureReach(rule.kind); }))
                        {
                            q = qs;
                            clear = true;
                            break;
                        }
                    }
                    if (!clear)
                        continue;
                    here.push_back({q, rule.kind});
                    FurniturePlacement x;
                    x.id = furnitureMix(furnitureMix(ruleKey, uint64_t(slot)), uint64_t(side + 2)) & kStreetscapeIdMask;
                    x.kind = rule.kind;
                    x.p = groundAt(q, up);
                    x.heading = headingOf(side == 0 ? dq : kerbSide(dq) * double(-side));
                    x.street = line.street;
                    x.profile = prof.name;
                    out.push_back(std::move(x));
                }
            }
        }
    }

    keepGatewaysClear(l, out, groundAt);

    // A koban (police box) on a corner of the busiest junction of a Japanese town, where its through roads meet.
    {
        int best = -1, bestScore = 0;
        for (size_t ji = 0; ji < net.junctions.size(); ++ji)
        {
            int score = 0;
            for (const RoadEnd& end : net.junctions[ji].ends)
            {
                const std::string& name = l.roads[size_t(net.lines[size_t(end.line)].profile)].name;
                score += name == "kaidoStreet" ? 3 : name == "machiStreet" ? 2 : name == "sharedLane" ? 1 : 0;
            }
            if (score > bestScore && net.junctions[ji].ends.size() >= 3)
                best = int(ji), bestScore = score;
        }
        if (best >= 0)
        {
            const Junction& j = net.junctions[size_t(best)];
            Vec2 a = planXZ(j.ends[0].out), b = planXZ(j.ends[1].out);
            a = glm::length(a) > 1e-9 ? a / glm::length(a) : Vec2(1.0, 0.0);
            b = glm::length(b) > 1e-9 ? b / glm::length(b) : Vec2(0.0, 1.0);
            const Vec2 corner = glm::length(a + b) > 1e-6 ? glm::normalize(a + b) : kerbSide(a);
            double reach = 0.0;
            for (const RoadEnd& end : j.ends)
                reach = std::max(reach, roadSection(l, net.lines[size_t(end.line)]).half());
            const Vec2 q = planXZ(j.p) + corner * (reach * 1.414 + 450.0);
            FurniturePlacement x;
            x.id = furnitureMix(pointKey(planXZ(j.p)), textKey("koban")) & kStreetscapeIdMask;
            x.kind = "koban";
            // It stands on the highest ground under its walls, so it never floats over a slope; its plinth reaches the low side.
            x.p = groundAt(q, kRoadTop);
            for (const Vec2 off : {Vec2(-200.0, -200.0), Vec2(200.0, -200.0), Vec2(-200.0, 200.0), Vec2(200.0, 200.0)})
                x.p.y = std::max(x.p.y, groundAt(q + off, kRoadTop).y);
            x.heading = headingOf(-corner);
            x.junction = best;
            x.profile = "junction";
            out.push_back(std::move(x));
        }
    }

    // A junction set with a curveMirror rule puts a curve mirror across an unsignalled T-junction from each street that
    // ends at it, facing that street's drivers, on the far side's edge.
    auto junctionRule = [&](const char* kind) {
        return std::ranges::any_of(sets, [&](const FurnitureSet& s) {
            return s.profile == "junction" && std::ranges::any_of(s.rules, [&](const FurnitureRule& r) { return r.kind == kind; });
        });
    };
    const bool curveMirrors = junctionRule("curveMirror");
    // A stopMarking rule paints the stop word on the carriageway of each stop-controlled approach, before its stop line.
    const bool stopMarkings = junctionRule("stopMarking");
    // The street between two close junctions would take one marking for each beside the other: the first stands for both.
    std::vector<Vec2> stopMarked;
    // Junctions: signals and signs on each vehicle approach by the control, a name sign on one corner.
    for (size_t ji = 0; ji < net.junctions.size(); ++ji)
    {
        const Junction& j = net.junctions[ji];
        const uint64_t jKey = pointKey(planXZ(j.p));
        StreetClass top = StreetClass::Path;
        int named = -1;
        for (size_t e = 0; e < j.ends.size(); ++e)
            if (j.ends[e].vehicle && net.lines[size_t(j.ends[e].line)].cls < top)
            {
                top = net.lines[size_t(j.ends[e].line)].cls;
                named = int(e);
            }
        std::vector<Vec2> mirrorsHere;
        for (size_t e = 0; e < j.ends.size(); ++e)
        {
            const RoadEnd& end = j.ends[e];
            const StreetLine& line = net.lines[size_t(end.line)];
            const RoadSection sec = roadSection(l, line);
            Vec2 d = planXZ(end.out);
            d = glm::length(d) > 1e-9 ? d / glm::length(d) : Vec2(1.0, 0.0);
            // The incoming traffic's right-hand kerb, just back from the stop line: on the sidewalk past the kerb, or on a street
            // with no sidewalk at its edge, never out on the lot beside it.
            const double off = sec.carriage > 0.0 && sec.sidewalk > 0.0 && !sec.kerbless ? sec.carriage + 60.0 : std::max(0.0, sec.half() - 40.0);
            const Vec2 right = planXZ(end.p) - kerbSide(d) * off;
            auto add = [&](const char* kind, Vec2 q, Vec2 facing) {
                FurniturePlacement x;
                // A street running on through the junction comes in from both sides: its approach's own point tells them apart.
                x.id = furnitureMix(furnitureMix(furnitureMix(jKey, textKey(kind)), line.street), pointKey(planXZ(end.p))) & kStreetscapeIdMask;
                x.kind = kind;
                x.p = groundAt(q, sec.sidewalk > 0.0 && !sec.kerbless ? kSidewalkTop : kRoadTop);
                x.heading = headingOf(facing);
                x.junction = int(ji);
                x.profile = "junction";
                out.push_back(std::move(x));
            };
            if (int(e) == named)
                add(medieval ? "namePlaque" : "streetSign", planXZ(end.p) + kerbSide(d) * off, -kerbSide(d));
            if (!end.vehicle || medieval)
                continue;
            if (j.control == Control::Signal)
                add("signal", right, d);
            else if (j.control == Control::Stop)
            {
                add("stopSign", right + d * 100.0, d);
                const Vec2 mark = planXZ(end.p) + d * 350.0;
                if (stopMarkings && std::ranges::none_of(stopMarked, [&](Vec2 o) { return glm::length(o - mark) < 400.0; }))
                {
                    stopMarked.push_back(mark);
                    // Lying on the road a few cm up, clear of its drape, reading towards the junction: +Z (the word's top)
                    // faces it.
                    FurniturePlacement x;
                    x.id = furnitureMix(furnitureMix(furnitureMix(jKey, textKey("stopMarking")), line.street), pointKey(planXZ(end.p))) & kStreetscapeIdMask;
                    x.kind = "stopMarking";
                    x.p = groundAt(mark, kRoadTop + 4.0);
                    x.heading = headingOf(-d);
                    x.junction = int(ji);
                    x.profile = "junction";
                    out.push_back(std::move(x));
                }
            }
            else if (j.control == Control::Yield && line.cls > top)
                add("yieldSign", right + d * 100.0, d);
            // Footpaths and stairs joining the junction don't count: a T of streets is three vehicle ends.
            int vehicleEnds = 0;
            bool through = false;
            double across = 0.0;
            for (const RoadEnd& o : j.ends)
                if (o.vehicle)
                {
                    ++vehicleEnds;
                    const Vec2 od = glm::length(planXZ(o.out)) > 1e-9 ? glm::normalize(planXZ(o.out)) : Vec2(0.0);
                    through = through || (&o != &end && glm::dot(od, d) < -0.9);
                    across = std::max(across, roadSection(l, net.lines[size_t(o.line)]).half());
                }
            if (curveMirrors && j.control != Control::Signal && vehicleEnds == 3 && !through)
            {
                // Across the road this street meets: the widest of the junction's roads, plus a metre. A Y-junction's
                // streets would put theirs side by side: one stands for both.
                const Vec2 q = planXZ(j.p) - d * (across + 100.0) + kerbSide(d) * 150.0;
                if (std::ranges::none_of(mirrorsHere, [&](Vec2 o) { return glm::length(o - q) < 300.0; }))
                {
                    add("curveMirror", q, d);
                    mirrorsHere.push_back(q);
                }
            }
        }
    }

    // Squares: a well and market stalls round a medieval square with a few carts; benches, trees and bollards on a
    // modern one.
    for (const Block& b : l.blocks)
    {
        if (b.use != Use::Plaza || b.outline.size() < 3)
            continue;
        const Vec2 c = centroid(b.outline);
        const uint64_t bKey = pointKey(c);
        int counter = 0;
        auto add = [&](const char* kind, Vec2 q, Vec2 facing, double up = 0.0) {
            FurniturePlacement x;
            x.id = furnitureMix(furnitureMix(bKey, textKey(kind)), uint64_t(counter++)) & kStreetscapeIdMask;
            x.kind = kind;
            x.p = groundAt(q, up);
            x.heading = headingOf(facing);
            x.block = b.id;
            x.profile = "plaza";
            out.push_back(std::move(x));
        };
        // The square's own frame: along its longest side.
        Vec2 u(1.0, 0.0);
        double longest = 0.0;
        for (size_t k = 0; k < b.outline.size(); ++k)
        {
            const Vec2 e = b.outline.pts[(k + 1) % b.outline.size()] - b.outline.pts[k];
            if (glm::length(e) > longest)
            {
                longest = glm::length(e);
                u = e / longest;
            }
        }
        const Vec2 v = kerbSide(u);
        double lo[2] = {1e300, 1e300}, hi[2] = {-1e300, -1e300};
        for (const Vec2& q : b.outline.pts)
            for (int a = 0; a < 2; ++a)
            {
                const double t = glm::dot(q - c, a == 0 ? u : v);
                lo[a] = std::min(lo[a], t);
                hi[a] = std::max(hi[a], t);
            }
        const bool wellFits = contains(b.outline.pts, c) && boundaryDistance(b.outline.pts, c) > 400.0;
        if (medieval)
        {
            if (wellFits)
                add("well", c, u);
            int slot = 0;
            for (double y = lo[1] + 400.0; y <= hi[1] - 400.0; y += 500.0)
                for (double x = lo[0] + 400.0; x <= hi[0] - 400.0; x += 600.0)
                {
                    const Vec2 q = c + u * x + v * y;
                    const double edge = boundaryDistance(b.outline.pts, q);
                    if (!contains(b.outline.pts, q) || edge < 400.0 || edge > 1400.0 || glm::length(q - c) < 600.0 || slot >= 48)
                        continue;
                    // Stalls face into the square; one slot in seven holds a cart instead.
                    add(slot % 7 == 3 ? "cart" : "marketStall", q, glm::length(c - q) > 1e-6 ? (c - q) / glm::length(c - q) : u);
                    ++slot;
                }
            continue;
        }
        for (double y = lo[1] + 600.0; y <= hi[1] - 600.0; y += 1200.0)
            for (double x = lo[0] + 600.0; x <= hi[0] - 600.0; x += 1200.0)
            {
                const Vec2 q = c + u * x + v * y;
                // A street through the park keeps its trees off its paving.
                if (contains(b.outline.pts, q) && boundaryDistance(b.outline.pts, q) >= 500.0 && glm::length(q - c) > 300.0 && !nearStreet(q, 150.0))
                    add("tree", q, u);
            }
        const size_t n = b.outline.size();
        for (size_t k = 0; k < n; ++k)
        {
            const Vec2 a = b.outline.pts[k], e = b.outline.pts[(k + 1) % n];
            const double len = glm::length(e - a);
            if (len < 1.0)
                continue;
            const Vec2 d = (e - a) / len, inward = kerbSide(d); // counter-clockwise outline: the inside is a quarter turn on
            for (double s = 400.0; s + 400.0 <= len; s += 800.0)
                add("bench", a + d * s + inward * 300.0, -inward);
            if (b.outline.tag[k] >= 0 && b.outline.tag[k] <= int(StreetClass::Collector))
                for (double s = 125.0; s + 125.0 <= len; s += 250.0)
                    add("bollard", a + d * s + inward * 50.0, -inward);
        }
    }

    // Parks: the park set's trees on a loose grid of their spacing. Yards: a tree behind a house, more often the wider its
    // frontage is against the yard set's spacing, where the yard is deep enough to hold one.
    auto setRules = [&](const char* name) -> const std::vector<FurnitureRule>* {
        auto it = std::find_if(sets.begin(), sets.end(), [&](const FurnitureSet& s) { return s.profile == name; });
        return it == sets.end() || it->rules.empty() ? nullptr : &it->rules;
    };
    auto addAt = [&](const std::string& kind, uint64_t key, Vec2 q, double heading, int block, const char* profile) {
        FurniturePlacement x;
        x.id = key & kStreetscapeIdMask;
        x.kind = kind;
        x.p = groundAt(q, 0.0);
        x.heading = heading;
        x.block = block;
        x.profile = profile;
        out.push_back(std::move(x));
    };
    if (const std::vector<FurnitureRule>* park = setRules("park"))
        for (const Lot& lot : l.lots)
        {
            if (lot.use != Use::Park || lot.outline.size() < 3)
                continue;
            Vec2 lo(1e300), hi(-1e300);
            for (const Vec2& q : lot.outline.pts)
                lo = glm::min(lo, q), hi = glm::max(hi, q);
            for (size_t r = 0; r < park->size(); ++r)
            {
                const FurnitureRule& rule = (*park)[r];
                const double step = std::max(rule.spacing, 200.0);
                const uint64_t base = furnitureMix(furnitureMix(lot.key, textKey(rule.kind)), r);
                for (int iy = 0; lo.y + (iy + 0.5) * step < hi.y; ++iy)
                    for (int ix = 0; lo.x + (ix + 0.5) * step < hi.x; ++ix)
                    {
                        const uint64_t key = furnitureMix(base, (uint64_t(iy) << 20) ^ uint64_t(ix));
                        const Vec2 q = lo + Vec2((ix + 0.2 + 0.6 * unitRandom(key)) * step, (iy + 0.2 + 0.6 * unitRandom(key ^ 0x9Eull)) * step);
                        if (contains(lot.outline.pts, q) && boundaryDistance(lot.outline.pts, q) >= 250.0 && !nearStreet(q, 150.0))
                            addAt(rule.kind, key, q, 360.0 * unitRandom(key ^ 0x7Full), lot.block, "park");
                    }
            }
        }
    // Vacant lots (no building envelope): the vacant set's rules are the uses one may be put to, such as gravel parking, a
    // vegetable plot or weeds. Each lot takes one by its key and fills a grid of that rule's spacing laid square to its
    // longest street side, items facing the street (parked cars nose out). Rules whose where is back need bare ground, so
    // only open lots (dirt) take them.
    if (const std::vector<FurnitureRule>* vacant = setRules("vacant"))
    {
        std::vector<char> built(l.lots.size(), 0);
        for (const Envelope& env : l.envelopes)
            if (env.lot >= 0 && size_t(env.lot) < built.size())
                built[size_t(env.lot)] = 1;
        for (size_t li = 0; li < l.lots.size(); ++li)
        {
            const Lot& lot = l.lots[li];
            const auto& pts = lot.outline.pts;
            if (built[li] || pts.size() < 3 || !lot.landmark.empty() || lot.area < 60.0 ||
                (lot.use != Use::Residential && lot.use != Use::Commercial && lot.use != Use::Open))
                continue;
            size_t front = pts.size();
            double frontLen = 0.0;
            for (size_t k = 0; k < pts.size(); ++k)
                if (k >= lot.outline.tag.size() || lot.outline.tag[k] >= 0 || lot.frontages == 0)
                    if (const double len = glm::length(pts[(k + 1) % pts.size()] - pts[k]); len > frontLen)
                        frontLen = len, front = k;
            if (front == pts.size())
                continue;
            std::vector<const FurnitureRule*> fits;
            for (const FurnitureRule& x : *vacant)
                if (x.where != "back" || lot.use == Use::Open)
                    fits.push_back(&x);
            if (fits.empty())
                continue;
            const uint64_t pick = furnitureMix(lot.key, textKey("vacant"));
            const FurnitureRule& rule = *fits[std::min(fits.size() - 1, size_t(unitRandom(pick) * double(fits.size())))];
            const Vec2 a = pts[front], d = (pts[(front + 1) % pts.size()] - a) / frontLen;
            const Vec2 inward = contains(pts, a + d * (0.5 * frontLen) + kerbSide(d) * 20.0) ? kerbSide(d) : -kerbSide(d);
            const double step = std::max(rule.spacing, 100.0), rows = std::max(rule.minWidth, step);
            const double heading = headingOf(-inward);
            // Rise over run across a metre each way: lots left open for being too steep stay bare.
            auto slopeAt = [&](Vec2 q) {
                const double dx = ground.surfaceHeight(q + Vec2(50.0, 0.0)) - ground.surfaceHeight(q - Vec2(50.0, 0.0));
                const double dz = ground.surfaceHeight(q + Vec2(0.0, 50.0)) - ground.surfaceHeight(q - Vec2(0.0, 50.0));
                return std::hypot(dx, dz) / 100.0;
            };
            for (int iv = 0; iv < 200; ++iv)
            {
                const double t = rows * (iv + 0.5);
                bool any = false;
                for (int iu = 0; step * (iu + 0.5) < frontLen; ++iu)
                {
                    const Vec2 q = a + d * (step * (iu + 0.5)) + inward * t;
                    if (!contains(pts, q))
                        continue;
                    any = true;
                    if (boundaryDistance(pts, q) < std::max(150.0, std::min(step, rows) * 0.5) || slopeAt(q) > 0.3)
                        continue;
                    const uint64_t key = furnitureMix(pick, (uint64_t(iv) << 20) ^ uint64_t(iu));
                    addAt(rule.kind, key, q, heading, lot.block, "vacant");
                }
                if (!any && t > frontLen * 4.0)
                    break;
            }
        }
    }
    // Retaining walls: a retaining set's rule walks every lot's street sides in pieces of its spacing; where the lot stands
    // at least its minWidth (cm, 80 when 0) above the street a metre either side of the edge, and is level enough behind
    // to be a terrace rather than more hillside, a wall stands on the edge from the street's ground to a little over the
    // lot's, facing the street.
    if (const std::vector<FurnitureRule>* retaining = setRules("retaining"))
        for (const FurnitureRule& rule : *retaining)
        {
            const double piece = std::max(rule.spacing, 100.0), least = rule.minWidth > 0.0 ? rule.minWidth : 80.0;
            for (const Lot& lot : l.lots)
            {
                const auto& pts = lot.outline.pts;
                for (size_t k = 0; k < pts.size() && k < lot.outline.tag.size(); ++k)
                {
                    if (lot.outline.tag[k] < 0)
                        continue;
                    const Vec2 a = pts[k], b = pts[(k + 1) % pts.size()];
                    const double len = glm::length(b - a);
                    if (len < 0.5 * piece)
                        continue;
                    const Vec2 d = (b - a) / len;
                    const Vec2 inward = contains(pts, 0.5 * (a + b) + kerbSide(d) * 20.0) ? kerbSide(d) : -kerbSide(d);
                    const int n = std::max(1, int(std::lround(len / piece)));
                    for (int i = 0; i < n; ++i)
                    {
                        const Vec2 q = a + d * (len * (i + 0.5) / n);
                        const double inner = ground.surfaceHeight(q + inward * 100.0), outer = ground.surfaceHeight(q - inward * 100.0);
                        // Over 3.5 m it is a cutting or a cliff, not a lot's terrace.
                        if (inner - outer < least || inner - outer > 350.0 || std::abs(ground.surfaceHeight(q + inward * 400.0) - inner) > 0.4 * (inner - outer))
                            continue;
                        FurniturePlacement x;
                        x.id = furnitureMix(furnitureMix(furnitureMix(lot.key, textKey(rule.kind)), uint64_t(k)), uint64_t(i)) & kStreetscapeIdMask;
                        x.kind = rule.kind;
                        x.p = glm::dvec3(q.x, outer - 10.0, q.y);
                        x.heading = headingOf(-inward);
                        x.block = lot.block;
                        x.profile = "retaining";
                        x.scale = glm::dvec3(len / n / 400.0, (inner - outer + 25.0) / 150.0, 1.0);
                        out.push_back(std::move(x));
                    }
                }
            }
        }
    if (const std::vector<FurnitureRule>* yard = setRules("yard"))
        for (const Envelope& env : l.envelopes)
        {
            if (env.lot < 0 || size_t(env.lot) >= l.lots.size() || env.footprint.size() < 3 || env.use == Use::Industrial || env.use == Use::Port)
                continue;
            const Lot& lot = l.lots[size_t(env.lot)];
            double width = 0.0, depth = 0.0;
            Vec2 centre(0.0);
            frontageFit(env, width, depth, centre);
            for (size_t r = 0; r < yard->size(); ++r)
            {
                const FurnitureRule& rule = (*yard)[r];
                const uint64_t key = furnitureMix(furnitureMix(lot.key, textKey(rule.kind)), r);
                if (unitRandom(key) >= std::min(1.0, width / std::max(rule.spacing, 100.0)))
                    continue;
                const Vec2 q = centre - env.front * (0.5 * depth + 300.0) + Vec2(-env.front.y, env.front.x) * ((unitRandom(key ^ 0x51ull) - 0.5) * 0.5 * width);
                if (contains(lot.outline.pts, q) && boundaryDistance(lot.outline.pts, q) >= 150.0)
                    addAt(rule.kind, key, q, 360.0 * unitRandom(key ^ 0x7Full), lot.block, "yard");
            }
        }
    return out;
}
} // namespace settlement
