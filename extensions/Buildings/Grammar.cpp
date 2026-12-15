// The building grammar: footprint -> tiers -> floors -> facades -> bays -> modules, then roofs, roof clutter, extras,
// floor plates and proxies. One call per building, pure, any thread.

#include "Buildings.h"
#include "Interior.h"


#include <lila/Curves.h>
#include <lila/MeshOps.h>
#include <lila/Profile.h>

#include "curve/Roof.h"

#include <algorithm>
#include <set>
#include <map>
#include <tuple>
#include <cmath>
#include <numbers>

namespace buildings
{
namespace
{
constexpr double kPi = std::numbers::pi;
const Vec3 kUp{0.0, 1.0, 0.0};
/** cm: the widest footprint a pitched roof spans. */
constexpr double kWidestPitched = 4000.0;


struct TierPlan
{
    Ring ring;
    std::vector<int> sides;
    std::vector<std::string> edgeIds; // facade id per edge ("f3", "f3x" for a chamfer)
    std::vector<Ring> holes;
    double bottom = 0.0, top = 0.0; // walls, world Y
    struct Floor
    {
        double y0, y1;
        int index; // building floor number
    };
    std::vector<Floor> floors;
    bool roofed = true; // gets the building's roof (else a terrace or a tower cap)
    std::string cap;    // tower caps: dome, pyramid
    std::vector<double> clear; // per edge: cm to the nearest neighbour in front of it (huge when unknown)
    std::vector<double> neighbourTop; // per edge: wall top of the lowest neighbour against it (1e9 when none or unknown)
};

struct Ctx
{
    const Spec& spec;
    Style st;
    const Edits& ed;
    Result& r;
    uint64_t key = 0;
    double floor0 = 0.0, groundLo = 0.0, groundHi = 0.0, H0 = 0.0, H = 0.0;
    int floors = 1;
    bool business = false;
    bool slope = false;
    const std::vector<TierPlan>* tiers = nullptr; // the building's tiers while its roofs are made
    std::string program; // the interior program, for the rooms fake interiors show
    int glazing = 0;     // placeholder variant offset: 10 glazes enterable buildings clear
    glm::vec4 cRender{1.0f}, cTrim{1.0f}, cBase{1.0f}, cRoof{1.0f};
    int bayCounter = 0;
    bool stairsPlaced = false; // external stairs go on one facade per building
    bool gasPlaced = false;    // so does the gas meter
    bool atmPlaced = false;    // and the cash machine

    double rnd(uint64_t salt) const { return unitRandom(key, salt); }
    double rnd(std::string_view s) const { return unitRandom(key, fnv(s)); }

    int addModule(Module m)
    {
        r.modules.push_back(std::move(m));
        return int(r.modules.size()) - 1;
    }
};

// A facade's frame: s along the edge from a, t up (world Y), d into the wall.
struct Frame
{
    Vec3 a{0.0};
    Vec3 u{1, 0, 0};
    Vec3 n{0, 0, 1};
    double uOffset = 0.0;
    Vec3 at(double s, double t, double d = 0.0) const { return Vec3(a.x, 0.0, a.z) + u * s + kUp * t - n * d; }
};

Frame frameOf(Vec2 a, Vec2 b, double uOffset)
{
    Frame f;
    f.a = {a.x, 0.0, a.y};
    const Vec2 d = b - a;
    const double l = std::max(glm::length(d), 1e-9);
    f.u = {d.x / l, 0.0, d.y / l};
    const Vec2 n = outward(a, b);
    f.n = {n.x, 0.0, n.y};
    f.uOffset = uOffset;
    return f;
}

glm::vec2 uvOf(double u, double t, double base, int trim)
{
    if (trim < 0)
        return {float(u / 200.0), float(t / 200.0)};
    double v0, v1;
    trimRange(trim, v0, v1);
    const double h = trimStrip(trim).worldH;
    const double f = std::clamp((t - base) / h, 0.0, 1.0);
    return {float(u / kSheetWorld), float(v0 + f * (v1 - v0))};
}

/** A quad p0, p0+A, p0+A+B, p0+B (normal along A x B). */
void quad(Soup& s, Vec3 p0, Vec3 A, Vec3 B, const glm::vec2 uv[4], int m, int trim, int owner, int part, int bay, glm::vec4 c)
{
    const Vec3 p[4] = {p0, p0 + A, p0 + A + B, p0 + B};
    s.poly(p, uv, 4, m, trim, owner, part, bay, c);
}

/** A rectangle on the facade plane at depth d facing out, uv laid on the trim, cut into courses as tall as the strip. */
void wallRect(Soup& s, const Frame& f, double s0, double s1, double t0, double t1, double d, double base, int m, int trim, int owner, int part,
              int bay, glm::vec4 c)
{
    if (s1 - s0 < 0.5 || t1 - t0 < 0.5)
        return;
    const double h = trim >= 0 ? trimStrip(trim).worldH : 1e9;
    double c0 = t0;
    while (c0 < t1 - 0.5)
    {
        const double courseBase = trim >= 0 ? base + std::floor((c0 - base) / h + 1e-9) * h : base;
        const double c1 = std::min(t1, courseBase + h);
        const glm::vec2 uv[4] = {uvOf(f.uOffset + s0, c0, courseBase, trim), uvOf(f.uOffset + s0, c1, courseBase, trim),
                                 uvOf(f.uOffset + s1, c1, courseBase, trim), uvOf(f.uOffset + s1, c0, courseBase, trim)};
        quad(s, f.at(s0, c0, d), kUp * (c1 - c0), f.u * (s1 - s0), uv, m, trim, owner, part, bay, c);
        c0 = c1;
    }
}

/** A box sticking out of the facade: s0..s1 along, t0..t1 up, from depth 0 out to `out`. Five faces (no back). */
void facadeBox(Soup& s, const Frame& f, double s0, double s1, double t0, double t1, double out, int m, int trim, int owner, int part, glm::vec4 c,
               bool top = true, bool bottom = true)
{
    wallRect(s, f, s0, s1, t0, t1, -out, t0, m, trim, owner, part, -1, c);
    auto uvRect = [&](double a0, double a1, double b0, double b1) {
        const glm::vec2 uv[4] = {uvOf(a0, b0, b0, trim), uvOf(a0, b1, b0, trim), uvOf(a1, b1, b0, trim), uvOf(a1, b0, b0, trim)};
        return std::array<glm::vec2, 4>{uv[0], uv[1], uv[2], uv[3]};
    };
    // Sides: at s0 facing -u, at s1 facing +u. Depth runs from the front (d = -out) back to the wall (d = 0).
    {
        const auto uv = uvRect(0, out, t0, t1);
        quad(s, f.at(s0, t0, 0.0), kUp * (t1 - t0), f.n * out, uv.data(), m, trim, owner, part, -1, c);
        quad(s, f.at(s1, t0, -out), kUp * (t1 - t0), -f.n * out, uv.data(), m, trim, owner, part, -1, c);
    }
    if (top)
    {
        const auto uv = uvRect(f.uOffset + s0, f.uOffset + s1, t1, t1 + out);
        quad(s, f.at(s0, t1, -out), -f.n * out, f.u * (s1 - s0), uv.data(), m, trim, owner, part, -1, c);
    }
    if (bottom)
    {
        const auto uv = uvRect(f.uOffset + s0, f.uOffset + s1, t0, t0 + out);
        quad(s, f.at(s0, t0, 0.0), f.n * out, f.u * (s1 - s0), uv.data(), m, trim, owner, part, -1, c);
    }
}

/** Reveals of an opening: left, right, sill and head, from the facade plane in to depth. */
void reveals(Soup& s, const Frame& f, double os0, double os1, double ot0, double ot1, double d0, double depth, int m, int owner, int bay, glm::vec4 c,
             bool sill = true)
{
    const double w = os1 - os0, h = ot1 - ot0;
    auto uv = [&](double a, double b) {
        const glm::vec2 q[4] = {uvOf(0, 0, 0, TrimRender), uvOf(0, b, 0, TrimRender), uvOf(a, b, 0, TrimRender), uvOf(a, 0, 0, TrimRender)};
        return std::array<glm::vec2, 4>{q[0], q[1], q[2], q[3]};
    };
    const Vec3 in = -f.n * depth;
    {
        const auto q = uv(depth, h);
        quad(s, f.at(os0, ot0, d0), kUp * h, in, q.data(), m, TrimRender, owner, PartReveal, bay, c);
        quad(s, f.at(os1, ot0, d0 + depth), kUp * h, -in, q.data(), m, TrimRender, owner, PartReveal, bay, c);
    }
    {
        const auto q = uv(w, depth);
        if (sill)
            quad(s, f.at(os0, ot0, d0), in, f.u * w, q.data(), m, TrimRender, owner, PartReveal, bay, c);
        quad(s, f.at(os0, ot1, d0 + depth), -in, f.u * w, q.data(), m, TrimRender, owner, PartReveal, bay, c);
    }
}

Module wallModule(const Frame& f, double s, double t, double d, const std::string& type, const std::string& kind, const std::string& path, Vec3 size,
                  int variant = 0)
{
    Module m;
    m.type = type;
    m.kind = kind;
    m.path = path;
    m.origin = f.at(s, t, d);
    m.z = f.n;
    m.y = kUp;
    m.x = glm::cross(m.y, m.z);
    m.size = size;
    m.variant = variant;
    return m;
}

Module groundModule(Vec3 at, Vec2 facing, const std::string& type, const std::string& kind, const std::string& path, Vec3 size, int variant = 0);

/** A point on the lot's ground: p with its height from the sampled ground under it. */
Vec3 onGround(const Ctx& c, Vec3 p)
{
    p.y = c.spec.groundAt({p.x, p.z});
    return p;
}

/** What gathers round a house door: a lamp, a mailbox and nameplate on the wall, a potted plant and sometimes where a bicycle stands (a vehicle slot the game fills). */
void doorClutter(Ctx& c, const Frame& f, double oc, double ow, double t0, double t1, const std::string& bpath)
{
    const Style& st = c.st;
    const Vec2 out(f.n.x, f.n.z), along(f.u.x, f.u.z);
    if (c.rnd(bpath + "/canopy") < st.doorCanopies)
        c.addModule(wallModule(f, oc, t1 + 8.0, -1.0, "door.canopy", "canopy", bpath + "/canopy", {ow + 60.0, 25.0, 90.0}));
    if (c.rnd(bpath + "/lamp") < st.wallLamps)
        c.addModule(wallModule(f, oc + ow * 0.5 + 30.0, t1 - 25.0, -1.0, "lamp.wall", "wallLamp", bpath + "/lamp", {30.0, 40.0, 30.0}));
    if (c.rnd(bpath + "/post") < st.doorClutter)
    {
        c.addModule(wallModule(f, oc - ow * 0.5 - 35.0, t0 + 100.0, -1.0, "facade.mailbox", "mailbox", bpath + "/mailbox", {35.0, 40.0, 20.0}));
        Module plate = wallModule(f, oc - ow * 0.5 - 35.0, t0 + 155.0, -1.0, "facade.nameplate", "nameplate", bpath + "/nameplate", {25.0, 30.0, 4.0});
        if (!c.spec.household.empty())
            plate.data = {{"text", c.spec.household}};
        c.addModule(std::move(plate));
    }
    if (c.rnd(bpath + "/plant") < st.doorClutter)
        c.addModule(groundModule(onGround(c, f.at(oc + ow * 0.5 + 55.0, 0.0, -45.0)), out, "plant.potted", "planter", bpath + "/planter", {60.0, 80.0, 60.0}));
    if (c.rnd(bpath + "/bike") < st.doorClutter * 0.3)
        c.addModule(groundModule(onGround(c, f.at(oc - ow * 0.5 - 130.0, 0.0, -45.0)), along, "vehicle.bicycle", "bicycle", bpath + "/bicycle", {180.0, 100.0, 60.0}));
}

/** A shop door's noren, the payphone on the pier beside it and, once per building, a cash machine. */
void shopDoorDressing(Ctx& c, const Frame& f, double oc, double ow, double t0, double oh, const std::string& bpath)
{
    const Style& st = c.st;
    if (c.rnd(bpath + "/noren") < st.noren)
        c.addModule(wallModule(f, oc, t0 + std::min(oh, 250.0) - 85.0, -2.0, "noren", "noren", bpath + "/noren", {ow + 20.0, 85.0, 4.0}));
    if (c.rnd(bpath + "/phone") < st.shopPhones)
        c.addModule(wallModule(f, oc + ow * 0.5 + 30.0, t0 + 95.0, -1.0, "phone.shop", "payphone", bpath + "/phone", {35.0, 50.0, 30.0}));
    if (!c.atmPlaced && c.rnd(bpath + "/atm") < st.atms)
    {
        c.addModule(wallModule(f, oc - ow * 0.5 - 50.0, t0, -1.0, "atm", "atm", bpath + "/atm", {70.0, 170.0, 45.0}));
        c.atmPlaced = true;
    }
}

Module groundModule(Vec3 at, Vec2 facing, const std::string& type, const std::string& kind, const std::string& path, Vec3 size, int variant)
{
    Module m;
    m.type = type;
    m.kind = kind;
    m.path = path;
    m.origin = at;
    const double l = glm::length(facing);
    m.z = l > 1e-9 ? Vec3(facing.x / l, 0.0, facing.y / l) : Vec3(0, 0, 1);
    m.y = kUp;
    m.x = glm::cross(m.y, m.z);
    m.size = size;
    m.variant = variant;
    return m;
}

std::string P(const std::string& facade, int floor, int bay) { return facade + "/l" + std::to_string(floor) + "/b" + std::to_string(bay); }

std::string doorTypeFor(const Ctx& c, bool business)
{
    if (business)
        return "door.shop";
    return c.st.doorKind.empty() ? "door.house" : c.st.doorKind;
}

// Tiers ---------------------------------------------------------------------------------------------------------------------

/** Base ring with chamfered corners where two street sides meet (corner = chamfer), keeping each edge's original id. */
void baseRing(const Ctx& c, Ring& ring, std::vector<int>& sides, std::vector<std::string>& ids)
{
    const Ring& fp = c.spec.footprint;
    const size_t n = fp.size();
    const bool chamfer = c.spec.corner == "chamfer";
    for (size_t i = 0; i < n; ++i)
    {
        const int sPrev = c.spec.sides[(i + n - 1) % n], sHere = c.spec.sides[i];
        const Vec2 a = fp[(i + n - 1) % n], b = fp[i], d = fp[(i + 1) % n];
        const double turn = (b.x - a.x) * (d.y - b.y) - (b.y - a.y) * (d.x - b.x);
        const double cut = std::min({200.0, glm::length(b - a) * 0.3, glm::length(d - b) * 0.3});
        if (chamfer && sPrev == 0 && sHere == 0 && turn > 0.0 && cut > 60.0)
        {
            // The corner point is replaced by two: the chamfer edge between them faces the junction.
            ring.push_back(b + glm::normalize(a - b) * cut);
            sides.push_back(0);
            ids.push_back("f" + std::to_string((i + n - 1) % n) + "x");
            ring.push_back(b + glm::normalize(d - b) * cut);
        }
        else
            ring.push_back(b);
        sides.push_back(sHere);
        ids.push_back("f" + std::to_string(i));
    }
    // ids/sides were pushed one per point after it; edge k runs ring[k] -> ring[k+1], so rotate them back by one entry
    // for the corner points that were split.
    std::vector<int> s2(ring.size());
    std::vector<std::string> i2(ring.size());
    // Rebuild directly: walk the ring again pairing each edge with the original edge it lies on.
    for (size_t k = 0; k < ring.size(); ++k)
    {
        const Vec2 p = ring[k], q = ring[(k + 1) % ring.size()];
        const Vec2 mid = 0.5 * (p + q);
        int best = 0;
        double bestD = 1e300;
        for (size_t e = 0; e < n; ++e)
        {
            const Vec2 a = fp[e], b = fp[(e + 1) % n];
            const Vec2 ab = b - a;
            const double t = std::clamp(glm::dot(mid - a, ab) / std::max(glm::dot(ab, ab), 1e-9), 0.0, 1.0);
            const double dd = glm::length(a + ab * t - mid);
            if (dd < bestD)
            {
                bestD = dd;
                best = int(e);
            }
        }
        if (bestD < 1.0)
        {
            s2[k] = c.spec.sides[size_t(best)];
            i2[k] = "f" + std::to_string(best);
        }
        else
        {
            // The chamfer edge: named after the edge before its corner.
            s2[k] = 0;
            int prevEdge = 0;
            double pd = 1e300;
            for (size_t e = 0; e < n; ++e)
            {
                const double dd = glm::length(fp[(e + 1) % n] - mid);
                if (dd < pd)
                {
                    pd = dd;
                    prevEdge = int(e);
                }
            }
            i2[k] = "f" + std::to_string(prevEdge) + "x";
        }
    }
    sides = s2;
    ids = i2;
}

std::vector<TierPlan> planTiers(Ctx& c)
{
    std::vector<TierPlan> tiers;
    const Spec& sp = c.spec;
    Ring ring;
    std::vector<int> sides;
    std::vector<std::string> ids;
    baseRing(c, ring, sides, ids);

    auto floorsBetween = [&](int from, int to) {
        std::vector<TierPlan::Floor> out;
        for (int k = from; k < to; ++k)
        {
            const double y0 = k == 0 ? c.floor0 : c.floor0 + c.H0 + (k - 1) * c.H;
            out.push_back({y0, y0 + (k == 0 ? c.H0 : c.H), k});
        }
        return out;
    };
    const double wallTop = c.floor0 + c.H0 + (c.floors - 1) * c.H;
    c.r.wallTop = wallTop;

    if (sp.tiers.size() >= 2)
    {
        // Imported parts: each tier as given, floors laid at the storey height from its bottom.
        std::vector<Spec::Tier> ts = sp.tiers;
        std::sort(ts.begin(), ts.end(), [](const Spec::Tier& a, const Spec::Tier& b) { return a.bottom < b.bottom; });
        for (size_t k = 0; k < ts.size(); ++k)
        {
            TierPlan t;
            t.ring = cleanRing(ts[k].footprint);
            if (t.ring.size() < 3)
                continue;
            const bool base = k == 0;
            if (base && t.ring.size() == ring.size())
            {
                t.ring = ring;
                t.sides = sides;
                t.edgeIds = ids;
            }
            else
            {
                t.sides.assign(t.ring.size(), 2);
                for (size_t e = 0; e < t.ring.size(); ++e)
                    t.edgeIds.push_back("f" + std::to_string(e));
            }
            t.bottom = base ? c.groundLo - 20.0 : ts[k].bottom;
            // A part standing inside a lower volume rises from that volume's top, not from inside it.
            if (!base)
                for (const TierPlan& below : tiers)
                    if (below.top > t.bottom + 1.0 && inside(below.ring, centroid(t.ring)))
                    {
                        bool all = true;
                        for (const Vec2& q : t.ring)
                            all = all && (inside(below.ring, q) || glm::length(q - below.ring[0]) < 1.0);
                        if (all || overlapArea(t.ring, below.ring) > 0.9 * std::abs(signedArea(t.ring)))
                            t.bottom = std::max(t.bottom, below.top);
                    }
            t.top = std::max(ts[k].top, t.bottom + 250.0);

            if (base)
                t.holes = sp.holes;
            double y = base ? c.floor0 : t.bottom;
            int idx = base ? 0 : 100 * int(k);
            for (int f = 0; y < t.top - 150.0 && f < 200; ++f)
            {
                const double h = (base && f == 0) ? c.H0 : c.H;
                const double y1 = std::min(t.top, y + h);
                t.floors.push_back({y, y1, idx++});
                y = y1;
            }
            t.roofed = k + 1 == ts.size();
            tiers.push_back(std::move(t));
        }
        if (!tiers.empty())
        {
            c.r.wallTop = tiers.back().top;
            return tiers;
        }
    }

    const int podium = c.st.podium;
    if (podium > 0 && c.floors > podium + 2 && c.st.towerInset > 0.0 && !sp.holes.empty())
        c.r.warnings.push_back("a courtyard lot takes no tower over a podium, so it was built as one block round the courtyard");
    else if (podium > 0 && c.floors > podium + 2 && c.st.towerInset > 0.0)
    {
        TierPlan base;
        base.ring = ring;
        base.sides = sides;
        base.edgeIds = ids;
        base.holes = sp.holes;
        base.bottom = c.groundLo - 20.0;
        base.floors = floorsBetween(0, podium);
        base.top = base.floors.back().y1;
        base.roofed = false;
        Ring tower = cleanRing(offsetRing(ring, -c.st.towerInset));
        if (tower.size() >= 3 && std::abs(signedArea(tower)) > 0.25 * std::abs(signedArea(ring)) && signedArea(tower) > 0.0)
        {
            tiers.push_back(std::move(base));
            int from = podium;
            int tierIndex = 1;
            while (from < c.floors)
            {
                int to = c.floors;
                if (c.st.stepEvery > 0)
                    to = std::min(c.floors, from + c.st.stepEvery);
                TierPlan t;
                t.ring = tower;
                t.sides.assign(tower.size(), 2);
                for (size_t e = 0; e < tower.size(); ++e)
                    t.edgeIds.push_back("f" + std::to_string(e));
                t.floors = floorsBetween(from, to);
                t.bottom = t.floors.front().y0;
                t.top = t.floors.back().y1;
                t.roofed = to == c.floors;
                tiers.push_back(std::move(t));
                from = to;
                ++tierIndex;
                if (c.st.stepInset > 0.0 && from < c.floors)
                {
                    Ring next = cleanRing(offsetRing(tower, -c.st.stepInset));
                    if (next.size() >= 3 && signedArea(next) > 0.3 * signedArea(tower))
                        tower = next;
                }
            }
            return tiers;
        }
        c.r.warnings.push_back("the tower inset leaves too little floor, so it was built without a podium");
    }
    TierPlan t;
    t.ring = ring;
    t.sides = sides;
    t.edgeIds = ids;
    t.holes = sp.holes;
    t.bottom = c.groundLo - 20.0;
    t.floors = floorsBetween(0, c.floors);
    t.top = wallTop;
    tiers.push_back(std::move(t));
    return tiers;
}

/** Bell towers at the front corners and corner towers: small square tiers rising past the roof, capped. */
void addTowers(Ctx& c, std::vector<TierPlan>& tiers)
{
    if (tiers.empty())
        return;
    // Copies: each tower is pushed onto tiers, which can move the base tier.
    const Ring ring = tiers.front().ring;
    const std::vector<int> sides = tiers.front().sides;
    const size_t n = ring.size();
    const double top = c.r.wallTop;
    auto tower = [&](Vec2 corner, Vec2 inward, Vec2 along, double side, double rise, const std::string& cap) {
        const Vec2 a = corner, b = corner + along * side, d = corner + inward * side, e = b + inward * side;
        Ring sq = cleanRing({a, b, e, d});
        if (sq.size() < 4)
            return;
        TierPlan t;
        // A centimetre proud of the walls it rises from, so it never shares their plane (or the parapet's).
        t.ring = offsetRing(sq, 1.0);
        t.sides.assign(4, 2);
        const int id = int(tiers.size());
        for (int k = 0; k < 4; ++k)
            t.edgeIds.push_back("f" + std::to_string(k));
        t.bottom = top;
        t.top = top + rise;
        t.floors.push_back({top, top + rise, 1000 + id});
        t.roofed = false;
        t.cap = cap;
        tiers.push_back(std::move(t));
    };
    // Imported parts already give a building its towers.
    if (c.st.bellTowers > 0 && c.spec.tiers.size() < 2)
    {
        // The front facade: the street edge facing most along the front.
        int front = -1;
        double best = -2.0;
        for (size_t e = 0; e < n; ++e)
        {
            const double l = glm::length(ring[(e + 1) % n] - ring[e]);
            const double d = glm::dot(outward(ring[e], ring[(e + 1) % n]), c.spec.front);
            if (l > 600.0 && d > best)
            {
                best = d;
                front = int(e);
            }
        }
        if (front >= 0)
        {
            const Vec2 a = ring[size_t(front)], b = ring[(size_t(front) + 1) % n];
            const Vec2 along = glm::normalize(b - a), in = -outward(a, b);
            const double side = std::clamp(glm::length(b - a) * 0.22, 300.0, 700.0);
            const double rise = std::max(600.0, c.H * 2.5);
            // Held back from a party wall, so a neighbour's tower at the same corner never meets this one face to face.
            const double back0 = sides[(size_t(front) + n - 1) % n] == 1 ? 3.0 : 0.0, back1 = sides[(size_t(front) + 1) % n] == 1 ? 3.0 : 0.0;
            tower(a + along * back0, in, along, side, rise, "dome");
            if (c.st.bellTowers > 1)
                tower(b - along * (side + back1), in, along, side, rise, "dome");
        }
    }
    if (c.spec.corner == "tower")
    {
        // The convex corner between two street sides nearest the front.
        for (size_t i = 0; i < n; ++i)
        {
            const size_t ip = (i + n - 1) % n;
            if (sides[ip] != 0 || sides[i] != 0)
                continue;
            const Vec2 prev = ring[ip], p = ring[i], next = ring[(i + 1) % n];
            if ((p.x - prev.x) * (next.y - p.y) - (p.y - prev.y) * (next.x - p.x) <= 0.0)
                continue;
            const double side = std::min({350.0, glm::length(p - prev) * 0.4, glm::length(next - p) * 0.4});
            if (side < 150.0)
                continue;
            const Vec2 along = glm::normalize(next - p), in = glm::normalize(prev - p);
            // Square: from the corner along the next edge and back along the previous one.
            Ring sq = cleanRing({p, p + along * side, p + along * side + in * side, p + in * side});
            if (sq.size() < 4)
                continue;
            TierPlan t;
            t.ring = offsetRing(sq, 1.0);
            t.sides.assign(4, 2);
            for (int k = 0; k < 4; ++k)
                t.edgeIds.push_back("f" + std::to_string(k));
            t.bottom = top;
            t.top = top + c.H;
            t.floors.push_back({top, top + c.H, 2000});
            t.roofed = false;
            t.cap = "dome";
            tiers.push_back(std::move(t));
            break;
        }
    }
}

// Facades -------------------------------------------------------------------------------------------------------------------

struct OpeningRect
{
    double s0 = 0, s1 = 0, t0 = 0, t1 = 0;
    bool any() const { return s1 - s0 > 1.0 && t1 - t0 > 1.0; }
};

/**
 * The bay margin at one end of a ring edge: the corner width, widened where the edge meets the next real wall (edges
 * under 1.5 m skipped, they read as part of the corner) at an acute angle, so a module standing out of either wall stays
 * clear of the other's.
 */
double acuteMargin(const Ring& ring, size_t edge, bool atEnd, double cw, double reach)
{
    const size_t n = ring.size();
    const Vec2 a = ring[edge], b = ring[(edge + 1) % n];
    const Vec2 dir = glm::normalize(b - a);
    Vec2 other(0.0);
    for (size_t step = 1; step < n; ++step)
    {
        const size_t e = atEnd ? (edge + step) % n : (edge + n - step) % n;
        const Vec2 p = ring[e], q = ring[(e + 1) % n];
        if (glm::length(q - p) >= 150.0)
        {
            other = glm::normalize(q - p);
            break;
        }
    }
    if (glm::length(other) < 0.5)
        return cw;
    // The turn from the incoming wall to the outgoing one; a convex corner sharper than a right angle turns past 90 degrees.
    const Vec2 in = atEnd ? dir : other, out = atEnd ? other : dir;
    const double turn = std::atan2(in.x * out.y - in.y * out.x, glm::dot(in, out));
    const double interior = kPi - std::abs(turn);
    if (turn <= 0.0 || interior >= kPi * 0.5)
        return cw;
    return cw + reach * (1.0 / std::tan(interior * 0.5) - 1.0);
}

/** cm: an open side with another building closer than this is built as a party wall. */
constexpr double kTouching = 30.0;
/** cm: party walls stand this far inside their own footprint, and trims stop this far short of a party line, so two
 *  neighbours' faces never lie in one plane. */
constexpr double kPartyGap = 1.5;
/** cm: how far past an opening's module its reveals run to the dark back of a building without rooms. */
constexpr double kOpeningBack = 12.0;

/** Each edge's clearance from the spec (a tier edge lying on a footprint edge takes that edge's), and open sides with a
 *  neighbour against them made party walls. */
void measureTier(const Ctx& c, TierPlan& tier)
{
    const Ring& fp = c.spec.footprint;
    const size_t n = tier.ring.size();
    tier.clear.assign(n, 1e9);
    tier.neighbourTop.assign(n, 1e9);
    if (c.spec.clearance.size() != fp.size())
        return;
    for (size_t e = 0; e < n; ++e)
    {
        const Vec2 a = tier.ring[e], b = tier.ring[(e + 1) % n];
        for (size_t k = 0; k < fp.size(); ++k)
        {
            const Vec2 p = fp[k], q = fp[(k + 1) % fp.size()];
            const Vec2 d = q - p;
            const double L2 = glm::dot(d, d);
            if (L2 < 1.0)
                continue;
            auto off = [&](Vec2 x) {
                const double t = glm::dot(x - p, d) / L2;
                return t < -0.01 || t > 1.01 ? 1e9 : glm::length(p + d * t - x);
            };
            if (off(a) < 5.0 && off(b) < 5.0)
            {
                tier.clear[e] = c.spec.clearance[k];
                if (c.spec.neighbourTop.size() == fp.size())
                    tier.neighbourTop[e] = c.spec.neighbourTop[k];
                break;
            }
        }
        if (e < tier.sides.size() && tier.sides[e] == 2 && tier.clear[e] < kTouching)
            tier.sides[e] = 1;
    }
}

/** The point at a ring's corner `v` offset `d` out from both edges meeting there (in when d < 0), mitred. */
Vec2 mitrePoint(const Ring& ring, size_t v, double d)
{
    const size_t n = ring.size();
    const Vec2 p = ring[(v + n - 1) % n], b = ring[v], q = ring[(v + 1) % n];
    const Vec2 n0 = outward(p, b), n1 = outward(b, q);
    Vec2 m = n0 + n1;
    const double l = glm::length(m);
    if (l < 1e-9)
        return b + n0 * d;
    m /= l;
    return b + m * (d / std::max(0.25, glm::dot(m, n0)));
}

/** How a trim running along a ring edge ends at a corner: mitred into the next edge's, or capped `gap` short of it. */
struct BandEnd
{
    bool mitre = false;
    double gap = 0.0;
};

/**
 * A box running along ring edge `e` out of its wall, from depth `in` (negative: into the wall) out to `out`, t0..t1 up.
 * Ends that meet the next edge's band are mitred into it, so the two never overlap; other ends are capped.
 */
void ringBand(Soup& s, const Ring& ring, size_t e, BandEnd start, BandEnd end, double t0, double t1, double in, double out, int m, int trim,
              int owner, int part, glm::vec4 c, bool top = true, bool bottom = true, bool back = false)
{
    const size_t n = ring.size();
    const Vec2 a = ring[e], b = ring[(e + 1) % n];
    const double L = glm::length(b - a);
    if (L < 1.0 || t1 - t0 < 0.5)
        return;
    const Vec2 u = (b - a) / L, nn = outward(a, b);
    auto at = [&](bool atEnd, double d) {
        const BandEnd& x = atEnd ? end : start;
        if (x.mitre)
            return mitrePoint(ring, atEnd ? (e + 1) % n : e, d);
        return (atEnd ? b - u * x.gap : a + u * x.gap) + nn * d;
    };
    const Vec2 A0 = at(false, in), B0 = at(true, in), A1 = at(false, out), B1 = at(true, out);
    auto P = [](Vec2 p, double y) { return Vec3(p.x, y, p.y); };
    const double len = glm::length(B1 - A1), depth = out - in;
    {
        const glm::vec2 uv[4] = {uvOf(0, t0, t0, trim), uvOf(0, t1, t0, trim), uvOf(len, t1, t0, trim), uvOf(len, t0, t0, trim)};
        const Vec3 p[4] = {P(A1, t0), P(A1, t1), P(B1, t1), P(B1, t0)};
        s.poly(p, uv, 4, m, trim, owner, part, -1, c);
    }
    const glm::vec2 flat[4] = {uvOf(0, 0, 0, trim), uvOf(L, 0, 0, trim), uvOf(L, depth, 0, trim), uvOf(0, depth, 0, trim)};
    if (top)
    {
        const Vec3 p[4] = {P(A0, t1), P(B0, t1), P(B1, t1), P(A1, t1)};
        s.poly(p, flat, 4, m, trim, owner, part, -1, c);
    }
    if (bottom)
    {
        const Vec3 p[4] = {P(A0, t0), P(A1, t0), P(B1, t0), P(B0, t0)};
        s.poly(p, flat, 4, m, trim, owner, part, -1, c);
    }
    const glm::vec2 cap[4] = {uvOf(0, t0, t0, trim), uvOf(0, t1, t0, trim), uvOf(depth, t1, t0, trim), uvOf(depth, t0, t0, trim)};
    if (!start.mitre)
    {
        const Vec3 p[4] = {P(A0, t0), P(A0, t1), P(A1, t1), P(A1, t0)};
        s.poly(p, cap, 4, m, trim, owner, part, -1, c);
    }
    if (!end.mitre)
    {
        const Vec3 p[4] = {P(B0, t0), P(B1, t0), P(B1, t1), P(B0, t1)};
        s.poly(p, cap, 4, m, trim, owner, part, -1, c);
    }
    if (back)
    {
        const double lb = glm::length(B0 - A0);
        const glm::vec2 uv[4] = {uvOf(lb, t0, t0, trim), uvOf(lb, t1, t0, trim), uvOf(0, t1, t0, trim), uvOf(0, t0, t0, trim)};
        const Vec3 p[4] = {P(B0, t0), P(B0, t1), P(A0, t1), P(A0, t0)};
        s.poly(p, uv, 4, m, trim, owner, part, -1, c);
    }
}

/** Ends of a facade trim on edge e of a ring whose sides are given (empty: every edge open): mitred where the
 *  neighbouring edge carries the same trim, held short of a party wall. */
std::pair<BandEnd, BandEnd> bandEnds(const Ring& ring, const std::vector<int>& sides, size_t e)
{
    const size_t n = ring.size();
    auto carries = [&](size_t k) { return (sides.empty() || k >= sides.size() || sides[k] != 1) && glm::length(ring[(k + 1) % n] - ring[k]) >= 20.0; };
    auto end = [&](size_t k) { return carries(k) ? BandEnd{true, 0.0} : BandEnd{false, (k < sides.size() && sides[k] == 1) ? kPartyGap : 0.0}; };
    return {end((e + n - 1) % n), end((e + 1) % n)};
}

/**
 * Which bay columns of a facade are blank wall, the same on every floor. Street and courtyard facades follow the style's
 * rhythm, else lose a few columns by chance (never a door's, never more than a third); side walls open fewer columns, fewer
 * still near a neighbour, and none when one stands within the style's blankWithin.
 */
std::vector<char> blankColumns(const Ctx& c, const TierPlan& tier, size_t edge, const std::string& fpath, int nb, int side, bool courtyard, bool tower,
                               const std::vector<int>& doorBays)
{
    std::vector<char> blank(size_t(std::max(nb, 0)), 0);
    if (nb <= 0 || tower)
        return blank;
    const Style& st = c.st;
    const bool street = side == 0 && !courtyard;
    const double clear = courtyard || edge >= tier.clear.size() ? 1e9 : tier.clear[edge];
    if (!street && !courtyard && clear < st.blankWithin)
    {
        std::fill(blank.begin(), blank.end(), char(1));
        return blank;
    }
    const auto isDoor = [&](int k) { return std::find(doorBays.begin(), doorBays.end(), k) != doorBays.end(); };
    // Curtain walls glaze every bay they face the street or open ground with.
    const double blankChance = st.glassFacade ? 0.0 : st.blankBays;
    const double sideChance = (st.glassFacade ? 1.0 : st.sideOpenings) * (clear < st.sparseWithin ? 0.5 : 1.0);
    for (int k = 0; k < nb; ++k)
    {
        // Mirrored about the middle, so a facade's piers pair up.
        const int sym = std::min(k, nb - 1 - k);
        if (!st.rhythm.empty() && (street || courtyard))
            blank[size_t(k)] = st.rhythm[size_t(sym) % st.rhythm.size()] == 'b';
        else if (street || courtyard)
            blank[size_t(k)] = nb >= 3 && c.rnd(fpath + "/col" + std::to_string(sym)) < blankChance;
        else
            blank[size_t(k)] = c.rnd(fpath + "/col" + std::to_string(sym)) >= sideChance;
        if (isDoor(k))
            blank[size_t(k)] = 0;
    }
    if (street || courtyard)
    {
        // At most a third of the columns blank, giving back the middle ones first.
        int n = int(std::count(blank.begin(), blank.end(), char(1)));
        for (int d = 0; d <= nb / 2 && n > nb / 3; ++d)
            for (int k : {nb / 2 - d, (nb - 1) / 2 + d})
                if (k >= 0 && k < nb && blank[size_t(k)] && n > nb / 3)
                {
                    blank[size_t(k)] = 0;
                    --n;
                }
    }
    else if (std::all_of(blank.begin(), blank.end(), [](char b) { return b != 0; }) && st.sideOpenings > 0.0 && clear >= st.sparseWithin)
        blank[size_t(nb / 2)] = 0;
    return blank;
}

void emitFacade(Ctx& c, const TierPlan& tier, int tierIndex, size_t edge, bool courtyard, int holeIndex, const Ring& ring, int side,
                const std::string& edgeId)
{
    const Style& st = c.st;
    Result& r = c.r;
    const size_t n = ring.size();
    const Vec2 a = ring[edge], b = ring[(edge + 1) % n];
    const double L = glm::length(b - a);
    // Too short for openings or modules, but still walled: a gap here is a slot to see through.
    if (L < 20.0)
    {
        if (L > 0.1)
            wallRect(r.shell, frameOf(a, b, 0.0), 0.0, L, tier.bottom, tier.top, side == 1 ? kPartyGap : 0.0, tier.bottom, MatRender, TrimRender, -1,
                     PartWall, -1, c.cRender);
        return;
    }
    const std::string fpath = "t" + std::to_string(tierIndex) + "/" + (courtyard ? "h" + std::to_string(holeIndex) : std::string()) + edgeId;
    // U runs on round the ring, so the render's texture continues past each corner.
    double around = 0.0;
    for (size_t k = 0; k < edge; ++k)
        around += glm::length(ring[(k + 1) % n] - ring[k]);
    const Frame f = frameOf(a, b, around);
    Facade fac;
    fac.path = fpath;
    fac.tier = tierIndex;
    fac.edge = int(edge);
    fac.courtyard = courtyard;
    fac.side = side;
    fac.a = a;
    fac.b = b;
    fac.normal = outward(a, b);
    fac.bottom = tier.bottom;
    fac.top = tier.top;
    Soup& sh = r.shell;
    const bool party = side == 1;
    const bool street = side == 0 && !courtyard;
    const bool baseTier = tier.floors.empty() ? false : tier.floors.front().index == 0;
    const bool tower = !tier.cap.empty();

    // Party walls: blank, one shell module per facade.
    if (party)
    {
        const int owner = c.addModule(wallModule(f, L * 0.5, tier.bottom, 0.0, "wall.party", "wall", fpath + "/wall", {L, tier.top - tier.bottom, st.wallThickness}));
        r.modules[size_t(owner)].shell = true;
        wallRect(sh, f, 0.0, L, tier.bottom, tier.top, kPartyGap, tier.bottom, MatRender, TrimRender, owner, PartPartyWall, -1, c.cRender);
        r.facades.push_back(fac);
        return;
    }
    static const std::vector<int> kOpenRing;
    const std::vector<int>& ringSides = courtyard ? kOpenRing : tier.sides;
    const auto [bandStart, bandEnd] = bandEnds(ring, ringSides, edge);

    // Bays, kept back from the facade's ends by the corner width, and further at an acute corner.
    const double cw = std::min(st.cornerWidth, L * 0.15);
    // The deepest a module stands out of or into its wall: balconies and awnings, or windows at the back of an arcade.
    const double reach = 150.0 + (st.arcade > 0.0 ? std::min(st.arcadeDepth, 450.0) : 0.0);
    const double m0 = courtyard ? cw : acuteMargin(ring, edge, false, cw, reach), m1 = courtyard ? cw : acuteMargin(ring, edge, true, cw, reach);
    const double usable = std::max(0.0, L - m0 - m1);
    const double bayW = c.ed.bayWidth ? std::max(80.0, *c.ed.bayWidth) : st.bayWidth;
    int nb = 0;
    if (auto it = c.ed.facadeBays.find(fpath); it != c.ed.facadeBays.end())
        nb = std::clamp(it->second, 0, 200);
    else if (usable >= st.minBay * 0.8)
    {
        nb = std::max(1, int(std::lround(usable / bayW)));
        while (nb > 1 && usable / nb < st.minBay)
            --nb;
    }
    if (tower && usable > 50.0)
        nb = std::max(1, std::min(nb, 2));
    if (usable < 1.0)
        nb = 0;
    fac.bays = nb;
    const double bw = nb > 0 ? usable / nb : usable;

    // Arcade (portales): street facades of the base tier, decided per facade.
    const bool arcade = street && baseTier && c.floors >= 2 && nb >= 2 &&
                        (st.arcade >= 1.0 || (st.arcade > 0.0 && c.rnd(fpath + "/arcade") < st.arcade));
    const double arcadeD = arcade ? std::min(st.arcadeDepth, 450.0) : 0.0;

    // Entrances: the bays the envelope's entrances fall on (main first), else the middle bay of the front street facade.
    std::vector<int> doorBays;
    if (street && baseTier && nb > 0)
        for (const Vec2& e : c.spec.entrances)
        {
            const Vec2 ab = b - a;
            const double t = glm::dot(e - a, ab) / std::max(glm::dot(ab, ab), 1e-9);
            const Vec2 q = a + ab * std::clamp(t, 0.0, 1.0);
            if (glm::length(q - e) > 150.0 || t < -0.02 || t > 1.02)
                continue;
            const int k = std::clamp(int((t * L - m0) / bw), 0, nb - 1);
            if (std::find(doorBays.begin(), doorBays.end(), k) == doorBays.end())
                doorBays.push_back(k);
        }

    const std::vector<char> blank = blankColumns(c, tier, edge, fpath, nb, side, courtyard, tower, doorBays);

    const int plinthOwner = [&] {
        if (!baseTier || tower)
            return -1;
        Module m = wallModule(f, L * 0.5, tier.bottom, 0.0, "plinth", "plinth", fpath + "/plinth", {L, c.floor0 - tier.bottom, 6.0});
        m.shell = true;
        return c.addModule(std::move(m));
    }();

    // Upright trims end inside the cornice's top course, and quoin blocks skip the string courses, so their tops never
    // meet another face in a plane.
    const bool hasCornice = st.cornice != "none" && !courtyard && tier.roofed && !tower;
    const double stripTop = hasCornice && st.cornice != "vigas" ? tier.top - 2.0 : tier.top;
    // A tower's corner strips start just inside the cornice it stands on.
    const double stripBottom = tower ? tier.bottom - 1.0 : tier.bottom;
    auto onBand = [&](double y0, double y1) {
        if (!st.bands || tower)
            return false;
        for (const TierPlan::Floor& fl : tier.floors)
            if (fl.index > 0 && fl.y0 > tier.bottom + 1.0 && y0 < fl.y0 + 13.0 && y1 > fl.y0 - 13.0)
                return true;
        return false;
    };

    // Corner strips: quoins or pilasters at the facade's start corner when it is convex.
    if (st.corner != "none" && !courtyard)
    {
        const Vec2 prev = ring[(edge + n - 1) % n];
        const bool convex = (a.x - prev.x) * (b.y - a.y) - (a.y - prev.y) * (b.x - a.x) > 0.0;
        if (convex)
        {
            Module m = wallModule(f, cw * 0.5, tier.bottom, 0.0, "corner", "corner", fpath + "/corner", {cw, tier.top - tier.bottom, 6.0},
                                  st.corner == "quoin" ? 1 : 0);
            m.shell = true;
            const int owner = c.addModule(std::move(m));
            if (st.corner == "board")
            {
                // A corner board wrapping both faces: this facade's start, run on past the corner by its own depth, and the
                // previous facade's end.
                const double depth = 3.0, w = std::min(cw, 14.0);
                facadeBox(sh, f, -depth, w, stripBottom, stripTop, depth, MatTrim, TrimPilaster, owner, PartPilaster, c.cTrim);
                const double lp = glm::length(a - prev);
                if (lp > w * 2.0)
                {
                    const Frame fp = frameOf(prev, a, f.uOffset - lp);
                    facadeBox(sh, fp, lp - w, lp, stripBottom, stripTop, depth, MatTrim, TrimPilaster, owner, PartPilaster, c.cTrim);
                }
            }
            else if (st.corner == "quoin")
            {
                // Alternating blocks up the corner.
                for (double y = stripBottom; y < stripTop - 1.0; y += 60.0)
                {
                    const bool wide = int((y - stripBottom) / 60.0) % 2 == 0;
                    const double y1 = std::min(stripTop, y + 58.0);
                    if (!onBand(y + 2.0, y1) && y1 - y > 10.0)
                        facadeBox(sh, f, 0.0, wide ? cw * 1.4 : cw, y + 2.0, y1, 5.0, MatTrim, TrimPilaster, owner, PartPilaster, c.cTrim);
                }
            }
            else
                facadeBox(sh, f, 0.0, cw, stripBottom, stripTop, 7.0, MatTrim, TrimPilaster, owner, PartPilaster, c.cTrim);
        }
    }

    // Pilasters at bay boundaries, full tier height (over the portales, which have their own columns).
    double pilasterFrom = std::max(tier.bottom, c.floor0);
    if (arcade && !tier.floors.empty())
        pilasterFrom = tier.floors.front().y1;
    if (st.pilasters && nb > 1 && !tower)
        for (int k = 1; k < nb; ++k)
        {
            const double s = m0 + k * bw;
            Module m = wallModule(f, s, tier.bottom, 0.0, "pilaster", "pilaster", fpath + "/p" + std::to_string(k), {36.0, tier.top - tier.bottom, 8.0});
            m.shell = true;
            const int owner = c.addModule(std::move(m));
            facadeBox(sh, f, s - 18.0, s + 18.0, pilasterFrom, stripTop, 8.0, MatTrim, TrimPilaster, owner, PartPilaster, c.cTrim);
        }

    // Corner margins of the wall (between the facade ends and the first and last bay), per floor.
    const int marginOwner = [&] {
        Module m = wallModule(f, L * 0.5, tier.bottom, 0.0, "wall.bay", "wall", fpath + "/margin", {L, tier.top - tier.bottom, st.wallThickness});
        m.shell = true;
        return c.addModule(std::move(m));
    }();
    const double wallBottom = baseTier ? c.floor0 : tier.bottom;
    if (nb == 0)
        wallRect(sh, f, 0.0, L, wallBottom, tier.top, 0.0, wallBottom, MatRender, TrimRender, marginOwner, PartWall, -1, c.cRender);
    else
    {
        wallRect(sh, f, 0.0, m0, wallBottom, tier.top, 0.0, wallBottom, MatRender, TrimRender, marginOwner, PartWall, -1, c.cRender);
        wallRect(sh, f, L - m1, L, wallBottom, tier.top, 0.0, wallBottom, MatRender, TrimRender, marginOwner, PartWall, -1, c.cRender);
    }
    // Plinth band below the ground floor (base tier), stepping with the ground on slopes.
    if (plinthOwner >= 0)
    {
        if (nb == 0)
            wallRect(sh, f, 0.0, L, tier.bottom, c.floor0, 0.0, tier.bottom, MatBase, TrimPlinth, plinthOwner, PartPlinth, -1, c.cBase);
        else
        {
            wallRect(sh, f, 0.0, m0, tier.bottom, c.floor0, 0.0, tier.bottom, MatBase, TrimPlinth, plinthOwner, PartPlinth, -1, c.cBase);
            wallRect(sh, f, L - m1, L, tier.bottom, c.floor0, 0.0, tier.bottom, MatBase, TrimPlinth, plinthOwner, PartPlinth, -1, c.cBase);
        }
    }

    // Business: shopfronts on the street facades' ground floor; one sign per facade spanning them.
    const bool shops = c.business && st.shopfronts && street && baseTier;
    int signFirst = -1, signLast = -1;
    double signTop = 0.0, signBottom = 0.0;

    for (const TierPlan::Floor& fl : tier.floors)
    {
        const bool ground = fl.index == 0;
        const double H = fl.y1 - fl.y0;
        for (int k = 0; k < nb; ++k)
        {
            const double s0 = m0 + k * bw, s1 = s0 + bw, sc = 0.5 * (s0 + s1);
            const std::string bpath = P(fpath, fl.index, k);
            // Ground floor level of this bay: stepped with the ground on slopes.
            double y0 = fl.y0;
            if (ground && c.slope)
            {
                const Vec3 mid = f.at(sc, 0.0);
                y0 = c.spec.steppedLevel({mid.x, mid.z}, st.plinth, fl.y0);
            }
            const double y1 = fl.y1;
            const double bh = y1 - y0;

            // What the bay is.
            std::string kind = "window";
            if (ground && street)
            {
                if (arcade)
                    kind = "arcade";
                else if (std::find(doorBays.begin(), doorBays.end(), k) != doorBays.end())
                    kind = shops ? "shopdoor" : "door";
                else if (shops)
                    kind = "shopfront";
                else
                    kind = st.groundStreet;
            }
            else if (ground && courtyard && k == nb / 2)
                kind = "door";
            if (tower)
                kind = "window";
            if (blank[size_t(k)] && kind == "window")
                kind = "wall";
            if (auto it = c.ed.bays.find(bpath); it != c.ed.bays.end())
                kind = it->second;
            if (kind == "arcade" && !(ground && street))
                kind = "window";
            const bool doorInArcade =
                arcade && (std::find(doorBays.begin(), doorBays.end(), k) != doorBays.end() || (doorBays.empty() && k == nb / 2));

            auto toggle = [&](const char* what, bool def) {
                if (auto it = c.ed.toggles.find(bpath); it != c.ed.toggles.end())
                    if (auto jt = it->second.find(what); jt != it->second.end())
                        return jt->second;
                return def;
            };

            const double d0 = kind == "arcade" ? arcadeD : 0.0; // the wall plane of this bay
            const int bayIndex = int(r.bays.size());
            Bay bay;
            bay.path = bpath;
            bay.kind = kind;
            bay.tier = tierIndex;
            bay.floor = fl.index;
            bay.bay = k;
            bay.normal = f.n;
            bay.corners[0] = f.at(s0, y0, 0.0);
            bay.corners[1] = f.at(s1, y0, 0.0);
            bay.corners[2] = f.at(s1, y1, 0.0);
            bay.corners[3] = f.at(s0, y1, 0.0);

            const int wallOwner = [&] {
                Module m = wallModule(f, sc, y0, d0, "wall.bay", "wall", bpath + "/wall", {bw, bh, st.wallThickness});
                m.shell = true;
                return c.addModule(std::move(m));
            }();

            // Balconies on upper street (and resort open) facades: stacked per bay, or per bay and floor.
            const bool balconyFacade = (street || (st.balconyKind == "stack" && !courtyard)) && !ground && !tower;
            bool balcony = false;
            if (balconyFacade && kind == "window")
            {
                const double roll = st.balconyKind == "stack" ? c.rnd(fpath + "/b" + std::to_string(k) + "/balcony")
                                                               : c.rnd(bpath + "/balcony");
                balcony = roll < st.balconies;
            }
            balcony = toggle("balcony", balcony) && !ground && kind != "wall";
            bay.balcony = balcony;

            // The opening.
            OpeningRect o;
            std::string openType, openKind = "window";
            int openVariant = 0;
            if (kind == "window")
            {
                if (balcony)
                {
                    const double w = std::clamp(bw * 0.5, 90.0, 180.0);
                    o = {sc - w * 0.5, sc + w * 0.5, y0, y0 + std::min(bh - 30.0, 240.0)};
                    openType = "door.balcony";
                    openKind = "door";
                    openVariant = 1;
                }
                else if (st.glassFacade)
                {
                    o = {s0 + 10.0, s1 - 10.0, y0 + 25.0, y1 - 30.0};
                    openType = "window.glazing";
                    openVariant = 2;
                }
                else
                {
                    const double w = std::clamp(bw * st.windowW, 50.0, bw - 30.0);
                    const double h = std::clamp(H * st.windowH, 60.0, bh - 40.0);
                    const double sill = y0 + std::clamp(H * st.windowSill, 20.0, bh - h - 15.0);
                    o = {sc - w * 0.5, sc + w * 0.5, sill, sill + h};
                    openType = tower ? "window.bell" : st.windowKind;
                    openVariant = tower ? 3 : 0;
                }
            }
            else if (kind == "door" || kind == "shopdoor" || (kind == "arcade" && doorInArcade))
            {
                const double w = std::clamp(bw * st.doorW, 90.0, std::min(bw - 30.0, 200.0));
                const double h = std::clamp(H * st.doorH, 200.0, bh - 25.0);
                o = {sc - w * 0.5, sc + w * 0.5, y0, y0 + h};
                openType = doorTypeFor(c, kind == "shopdoor" || shops);
                openKind = "door";
                if (kind == "shopdoor")
                {
                    const double sw = std::clamp(bw * st.shopW, 120.0, bw - 30.0);
                    // Room for the sign over the shopfront.
                    const double shh = std::max(180.0, std::min(std::clamp(H * st.shopH, 200.0, bh - 25.0), bh - 85.0));
                    o = {sc - sw * 0.5, sc + sw * 0.5, y0, y0 + shh};
                }
            }
            else if (kind == "shopfront" || (kind == "arcade" && shops))
            {
                const double w = std::clamp(bw * st.shopW, 120.0, bw - 30.0);
                const double h = std::max(180.0, std::min(std::clamp(H * st.shopH, 200.0, bh - 25.0), bh - 85.0));
                o = {sc - w * 0.5, sc + w * 0.5, y0, y0 + h};
                openType = "shopfront";
                openKind = "shopfront";
            }
            else if (kind == "garage")
            {
                const double w = std::clamp(bw * 0.85, 200.0, bw - 30.0);
                const double h = std::clamp(H * 0.85, 220.0, std::min(bh - 25.0, 600.0));
                o = {sc - w * 0.5, sc + w * 0.5, y0, y0 + h};
                openType = "door.garage";
                openKind = "rollup";
            }
            else if (kind == "arcade")
            {
                const double w = std::clamp(bw * st.windowW, 50.0, bw - 30.0);
                const double h = std::clamp(H * st.windowH, 60.0, bh - 40.0);
                const double sill = y0 + std::clamp(H * st.windowSill, 20.0, bh - h - 15.0);
                o = {sc - w * 0.5, sc + w * 0.5, sill, sill + h};
                openType = st.windowKind;
            }
            // kind "wall": no opening.

            // Shell: the wall around the opening, the reveals, and the plinth under it.
            if (o.any())
            {
                wallRect(sh, f, s0, o.s0, y0, y1, d0, wallBottom, MatRender, TrimRender, wallOwner, PartWall, bayIndex, c.cRender);
                wallRect(sh, f, o.s1, s1, y0, y1, d0, wallBottom, MatRender, TrimRender, wallOwner, PartWall, bayIndex, c.cRender);
                wallRect(sh, f, o.s0, o.s1, y0, o.t0, d0, wallBottom, MatRender, TrimRender, wallOwner, PartWall, bayIndex, c.cRender);
                wallRect(sh, f, o.s0, o.s1, o.t1, y1, d0, wallBottom, MatRender, TrimRender, wallOwner, PartWall, bayIndex, c.cRender);
                // Without rooms behind, the reveals run on past the module to a dark back, so an opening never shows the hollow shell.
                const double depth = r.enterable ? st.reveal : st.reveal + kOpeningBack;
                reveals(sh, f, o.s0, o.s1, o.t0, o.t1, d0, depth, MatRender, wallOwner, bayIndex, c.cRender, o.t0 > y0 + 1.0);
                if (!r.enterable)
                    wallRect(sh, f, o.s0, o.s1, o.t0, o.t1, d0 + depth, o.t0, MatDark, TrimNone, wallOwner, PartReveal, bayIndex, glm::vec4(0.03f, 0.03f, 0.035f, 0.0f));
                bay.openS = o.s0 - s0;
                bay.openT = o.t0 - y0;
                bay.openW = o.s1 - o.s0;
                bay.openH = o.t1 - o.t0;
            }
            else
                wallRect(sh, f, s0, s1, y0, y1, d0, wallBottom, MatRender, TrimRender, wallOwner, PartWall, bayIndex, c.cRender);
            if (ground && plinthOwner >= 0)
                wallRect(sh, f, s0, s1, tier.bottom, y0, 0.0, tier.bottom, MatBase, TrimPlinth, plinthOwner, PartPlinth, bayIndex, c.cBase);

            // The arcade: column and arch at the facade line, the soffit over the walk, side returns at the ends.
            if (kind == "arcade")
            {
                // Under the lowest a soffit sits, so the beam's top and a soffit never share a plane.
                Module m = wallModule(f, s0, y0, -2.0, "arcade.bay", "arcade", bpath + "/arcade", {bw, y1 - y0 - 2.0, arcadeD}, 0);
                m.data = {{"span", bw}};
                c.addModule(std::move(m));
                const glm::vec2 uv[4] = {uvOf(0, 0, 0, -1), uvOf(0, arcadeD, 0, -1), uvOf(bw, arcadeD, 0, -1), uvOf(bw, 0, 0, -1)};
                // The soffit faces down: along first, then into the wall. Neighbouring facades' soffits overlap at a corner
                // both arcades turn, so each edge's sits half a centimetre from the next one's.
                const double soffitY = y1 - 0.5 * double(edge + 1 == n && n % 2 == 1 ? 2 : edge % 2);
                quad(sh, f.at(s0, soffitY, 0.0), f.u * bw, -f.n * arcadeD, uv, MatRender, TrimNone, wallOwner, PartSoffit, bayIndex, c.cTrim);
                if (k == nb - 1)
                    m = wallModule(f, s1, y0, -2.0, "arcade.bay", "column", bpath + "/arcadeEnd", {40.0, y1 - y0 - 7.0, 40.0});
                if (k == nb - 1)
                    c.addModule(std::move(m));
                if (k == 0)
                {
                    const glm::vec2 q[4] = {uvOf(0, y0, y0, TrimRender), uvOf(0, y1, y0, TrimRender), uvOf(arcadeD, y1, y0, TrimRender),
                                            uvOf(arcadeD, y0, y0, TrimRender)};
                    quad(sh, f.at(s0, y0, 0.0), kUp * (y1 - y0), -f.n * arcadeD, q, MatRender, TrimRender, wallOwner, PartWall, bayIndex, c.cRender);
                }
                if (k == nb - 1)
                {
                    const glm::vec2 q[4] = {uvOf(0, y0, y0, TrimRender), uvOf(0, y1, y0, TrimRender), uvOf(arcadeD, y1, y0, TrimRender),
                                            uvOf(arcadeD, y0, y0, TrimRender)};
                    quad(sh, f.at(s1, y0, arcadeD), kUp * (y1 - y0), f.n * arcadeD, q, MatRender, TrimRender, wallOwner, PartWall, bayIndex, c.cRender);
                }
            }

            // Modules in the opening.
            const double inset = d0 + st.reveal;
            // A stoop when a ground-floor door's sill stands well above the ground in front of it.
            auto stoop = [&](double oc, double ow) {
                if (!ground)
                    return;
                // The ground over the stoop's footprint: its treads clear the highest of it, its base runs into the lowest.
                const double w = ow + 40.0;
                double lo = 1e30, hi = -1e30;
                for (const double out : {-5.0, -40.0, -80.0, -120.0})
                    for (const double across : {-0.5, 0.0, 0.5})
                    {
                        const Vec3 q = f.at(oc + across * w, 0.0, out);
                        const double h = c.spec.groundAt({q.x, q.z});
                        lo = std::min(lo, h), hi = std::max(hi, h);
                    }
                const double rise = o.t0 - hi;
                if (o.t0 - lo <= 8.0)
                    return;
                const int n = rise > 12.0 ? std::max(1, int(std::lround(rise / 18.0))) : 0;
                const double riser = n > 0 ? rise / n : 0.0, tread = 28.0, depth = std::max(n, 1) * tread;
                Module s = wallModule(f, oc, lo, -1.0, "steps", "steps", bpath + "/steps", {w, o.t0 - lo, depth});
                s.shell = true;
                s.data = {{"rise", rise}, {"risers", n}};
                const int owner = c.addModule(std::move(s));
                // Step j's block runs from the tread below it (the bottom one from under the lowest ground) up to its own tread,
                // reaching out over the treads still to come, so no two faces lie in one plane.
                for (int j = 1; j <= std::max(n, 1); ++j)
                {
                    const double b = j == 1 ? lo - 30.0 : hi + riser * (j - 1), top = n > 0 ? hi + riser * j : o.t0;
                    facadeBox(c.r.shell, f, oc - w * 0.5, oc + w * 0.5, b, top, (std::max(n, 1) - j + 1) * tread, MatConcrete, TrimNone, owner, PartPlinth,
                              c.cBase, true, false);
                }
            };
            if (o.any())
            {
                const double ow = o.s1 - o.s0, oh = o.t1 - o.t0, oc = 0.5 * (o.s0 + o.s1);
                // Modules sit a centimetre inside their reveals, never in the reveals' planes.
                const double mw = ow - 2.0, mb = o.t0 + (o.t0 > y0 + 1.0 ? 1.0 : 0.0), mh = o.t1 - 1.0 - mb;
                Opening op;
                op.bay = bpath;
                op.normal = f.n;
                op.width = ow;
                op.height = oh;
                op.origin = f.at(oc, o.t0, d0);
                if (openKind == "shopfront" || kind == "shopdoor")
                {
                    Module m = wallModule(f, oc, mb, inset, "shopfront", "shopfront", bpath + "/shopfront", {mw, mh, 15.0}, c.glazing);
                    if (!r.enterable)
                        m.data = {{"interior", "card"}, {"room", fakeRoomKind(c.program, 0)}};
                    c.addModule(std::move(m));
                    if (kind == "shopdoor" || (kind == "arcade" && doorInArcade))
                    {
                        const double dw = std::min(120.0, ow * 0.4);
                        // In front of the shopfront's frame and clear of its end bar, so no face of one lies in a face of the other.
                        Module d = wallModule(f, o.s1 - dw * 0.5 - 20.0, o.t0, inset - 9.5, "door.shop", "door", bpath + "/door",
                                              {dw, std::min(oh - 10.0, 250.0), 8.0}, 2 + c.glazing);
                        if (r.enterable && !courtyard)
                            d.data = {{"entry", true}, {"interior", c.spec.id}};
                        c.addModule(std::move(d));
                        // A payphone on the pier beside the shopfront, and a cash machine in some fronts.
                        if (c.rnd(bpath + "/phone") < st.shopPhones)
                            c.addModule(wallModule(f, o.s1 + 25.0, o.t0 + 95.0, -1.0, "phone.shop", "payphone", bpath + "/phone", {35.0, 50.0, 30.0}));
                        if (!c.atmPlaced && c.rnd(bpath + "/atm") < st.atms)
                        {
                            c.addModule(wallModule(f, o.s0 + 45.0, o.t0, -1.0, "atm", "atm", bpath + "/atm", {70.0, 170.0, 45.0}));
                            c.atmPlaced = true;
                        }
                        if (c.rnd(bpath + "/noren") < st.noren)
                            c.addModule(wallModule(f, o.s1 - dw * 0.5 - 20.0, o.t0 + std::min(oh - 10.0, 250.0) - 85.0, -2.0, "noren", "noren",
                                                   bpath + "/noren", {dw + 20.0, 85.0, 4.0}));
                        // In front of the door, which stands at one end of the shopfront.
                        stoop(o.s1 - dw * 0.5 - 20.0, dw);
                    }
                    op.kind = kind == "shopdoor" ? "shopdoor" : "shopfront";
                    op.slot = "shopfront";
                    if (signFirst < 0)
                        signFirst = k;
                    signLast = k;
                    signBottom = std::max(signBottom, o.t1 + 8.0);
                    signTop = y1 - 15.0;
                    // Awnings and roll-up shutters over shopfronts; the sign goes above the awnings.
                    if (toggle("awning", c.rnd(bpath + "/awning") < st.awnings) && !arcade && y1 - o.t1 >= 125.0)
                    {
                        c.addModule(wallModule(f, oc, o.t1 + 5.0, -2.0, "awning", "awning", bpath + "/awning", {ow + 30.0, 50.0, 110.0}));
                        signBottom = std::max(signBottom, o.t1 + 60.0);
                    }
                    if (toggle("shutter", c.rnd(bpath + "/shutter") < st.shutters))
                    {
                        c.addModule(wallModule(f, oc, o.t0, d0 - 3.0, "shutter.rollup", "shutter", bpath + "/shutter", {ow + 10.0, oh + 25.0, 22.0},
                                               int(c.rnd(bpath + "/shutterDown") * 3.0)));
                        signBottom = std::max(signBottom, o.t1 + 30.0);
                    }
                }
                else if (openKind == "door" || openKind == "rollup")
                {
                    Module m = wallModule(f, oc, mb, inset - 4.0, openType, openKind == "rollup" ? "rollup" : "door", bpath + "/door", {mw, mh, 8.0},
                                          openVariant + (openKind == "rollup" ? 0 : c.glazing));
                    if (r.enterable && ground && !courtyard)
                        m.data = {{"entry", true}, {"interior", c.spec.id}};
                    c.addModule(std::move(m));
                    op.kind = openKind == "rollup" ? "garage" : "door";
                    op.slot = openType;
                    stoop(oc, ow);
                    if (ground && openKind == "door" && openType == "door.shop")
                        shopDoorDressing(c, f, oc, ow, o.t0, oh, bpath);
                    else if (ground && openKind == "door")
                        doorClutter(c, f, oc, ow, o.t0, o.t1, bpath);
                }
                else
                {
                    Module m = wallModule(f, oc, mb, inset, openType, "window", bpath + "/window", {mw, mh, 12.0}, openVariant + c.glazing);
                    // Windows of buildings without rooms show a fake one (Weathering's interior card in Unreal).
                    if (!r.enterable && !tower)
                        m.data = {{"interior", "card"}, {"room", fakeRoomKind(c.program, fl.index)}};
                    c.addModule(std::move(m));
                    op.kind = "window";
                    op.slot = openType;
                    // Run-down buildings have some windows boarded over, more the worse they are kept.
                    if (st.boardedWindows > 0.0 && !tower &&
                        c.rnd(bpath + "/boards") < st.boardedWindows * std::clamp((conditionOf(c.spec, c.ed, c.st) - 0.55) * 1.4, 0.0, 0.6))
                        c.addModule(wallModule(f, oc, o.t0 - 6.0, d0 - 5.0, "window.boards", "boards", bpath + "/boards", {ow + 16.0, oh + 12.0, 5.0}));
                    if (toggle("grille", ground ? c.rnd(bpath + "/grille") < st.grilles : c.rnd(bpath + "/grille") < st.grilles * 0.35))
                        c.addModule(wallModule(f, oc, o.t0 - 5.0, d0 - 4.0, "grille.window", "grille", bpath + "/grille", {ow + 12.0, oh + 10.0, 6.0},
                                               ground ? 0 : 1));
                    if (toggle("ac", !ground && c.rnd(bpath + "/ac") < st.acUnits))
                    {
                        // Under the sill, else beside the window; never above it, where the next floor's balcony may be.
                        std::optional<Vec2> at;
                        if (o.t0 - 70.0 > fl.y0 + 10.0)
                            at = Vec2(oc + std::min(ow * 0.25, 30.0), o.t0 - 70.0);
                        else if (s1 - o.s1 > 105.0)
                            at = Vec2(o.s1 + 55.0, o.t0 + std::max(0.0, (oh - 55.0) * 0.5));
                        // Clear of the pilasters at the bay's edges.
                        if (at && st.pilasters && nb > 1)
                        {
                            const double lo = s0 + (k > 0 ? 22.0 : 0.0) + 40.0, hi = s1 - (k < nb - 1 ? 22.0 : 0.0) - 40.0;
                            if (lo > hi)
                                at.reset();
                            else
                                at->x = std::clamp(at->x, lo, hi);
                        }
                        if (at)
                            c.addModule(wallModule(f, at->x, at->y, -1.0, "ac.unit", "ac", bpath + "/ac", {80.0, 55.0, 30.0}));
                    }
                    if (toggle("shutter", false))
                        c.addModule(wallModule(f, oc, o.t0, d0 - 3.0, "shutter.rollup", "shutter", bpath + "/shutter", {ow + 10.0, oh + 25.0, 22.0}));
                }
                if (balcony)
                {
                    const std::string bk = st.balconyKind == "stack" ? "concrete" : st.balconyKind;
                    const int v = bk == "iron" ? 0 : bk == "concrete" ? 1 : 2;
                    Module m = wallModule(f, oc, y0, -1.0, "balcony." + bk, "balcony", bpath + "/balcony",
                                          {std::min(bw - 10.0, ow + 80.0), 105.0, bk == "iron" ? 70.0 : 120.0}, v);
                    c.addModule(std::move(m));
                    // Washing on a pole across the balcony, inside its railing.
                    if (c.rnd(bpath + "/laundry") < st.laundry)
                        c.addModule(wallModule(f, oc, y0 + 15.0, -(bk == "iron" ? 35.0 : 60.0), "balcony.laundry", "laundry", bpath + "/laundry",
                                               {std::min(bw - 30.0, ow + 40.0), 170.0, 30.0}));
                    // On the balcony's floor at one end, facing out.
                    if (c.rnd(bpath + "/dish") < st.dishes)
                        c.addModule(wallModule(f, oc + std::min(bw - 10.0, ow + 80.0) * 0.5 - 45.0, y0 + 15.0, -(bk == "iron" ? 40.0 : 70.0), "roof.clutter.dish",
                                               "dish", bpath + "/dish", {60.0, 70.0, 40.0}));
                }
                r.openings.push_back(std::move(op));
            }
            r.bays.push_back(std::move(bay));
        }

        // String course between floors.
        if (st.bands && fl.index > 0 && !tower && fl.y0 > tier.bottom + 1.0)
        {
            Module m = wallModule(f, L * 0.5, fl.y0 - 12.0, 0.0, "band", "band", fpath + "/l" + std::to_string(fl.index) + "/band", {L, 24.0, 6.0});
            m.shell = true;
            const int owner = c.addModule(std::move(m));
            ringBand(sh, ring, edge, bandStart, bandEnd, fl.y0 - 12.0, fl.y0 + 12.0, 0.0, 6.0, MatTrim, TrimBand, owner, PartBand, c.cTrim);
        }
    }

    // Sign over the shopfronts.
    if (signFirst >= 0 && signTop - signBottom > 25.0)
    {
        const double s0 = m0 + signFirst * bw + 15.0, s1 = m0 + (signLast + 1) * bw - 15.0;
        const double h = std::min(signTop - signBottom, 110.0);
        // Under portales the sign goes on the shop wall behind the columns.
        Module m = wallModule(f, 0.5 * (s0 + s1), signBottom, arcade ? arcadeD - 1.0 : -1.0, st.signKind, "sign", fpath + "/l0/sign", {s1 - s0, h, 8.0});
        // The business named on the sign: the one on this facade, else the first; never a real name (W1 names are fictional).
        std::string text = c.spec.name;
        std::string program = c.spec.program;
        const Vec2 mid = 0.5 * (a + b);
        double best = 1e300;
        for (const Business& bz : c.spec.businesses)
        {
            const double d = bz.hasAt ? glm::length(bz.at - mid) : 1e200;
            if (d < best || text.empty())
            {
                best = d;
                text = bz.name;
                program = bz.program;
            }
        }
        m.data = {{"text", text}, {"program", program}, {"face", "front"}};
        c.addModule(std::move(m));
    }

    // A blade sign at the facade's near end, from the first upper floor up, for the same business as the sign board.
    if (st.bladeSigns > 0.0 && street && baseTier && signFirst >= 0 && tier.floors.size() >= 2 && c.rnd(fpath + "/blade") < st.bladeSigns)
    {
        const double yb = tier.floors[1].y0 + 20.0, yt = tier.top - 40.0;
        if (yt - yb > 150.0)
        {
            Module m = wallModule(f, std::max(cw, 40.0), yb, -1.0, "sign.blade", "bladeSign", fpath + "/blade", {14.0, std::min(yt - yb, 900.0), 70.0});
            m.data = {{"text", c.spec.businesses.empty() ? c.spec.name : c.spec.businesses.front().name}, {"face", "sides"}};
            c.addModule(std::move(m));
        }
    }

    // Cornice at the wall top (not under a pitched roof's eaves).
    if (hasCornice)
    {
        const bool heavy = st.cornice == "heavy";
        const double ch = heavy ? 45.0 : 22.0, out = heavy ? 30.0 : 12.0;
        Module m = wallModule(f, L * 0.5, tier.top - ch, 0.0, "cornice", "cornice", fpath + "/cornice", {L, ch, out});
        m.shell = true;
        const int owner = c.addModule(std::move(m));
        if (st.cornice == "vigas")
        {
            for (double s = 40.0; s < L - 20.0; s += 70.0)
                facadeBox(sh, f, s - 9.0, s + 9.0, tier.top - 40.0, tier.top - 22.0, 45.0, MatWood, TrimNone, owner, PartCornice, c.cTrim);
        }
        else
        {
            ringBand(sh, ring, edge, bandStart, bandEnd, tier.top - ch, tier.top - ch * 0.45, 0.0, out * 0.5, MatTrim, TrimCornice, owner, PartCornice, c.cTrim,
                     false);
            ringBand(sh, ring, edge, bandStart, bandEnd, tier.top - ch * 0.45, tier.top, 0.0, out, MatTrim, TrimCornice, owner, PartCornice, c.cTrim);
        }
    }

    // A drainpipe at one end of street facades.
    if (st.drainpipes && street && baseTier && L > 400.0 && !arcade)
        c.addModule(wallModule(f, L - (st.corner == "board" ? std::min(cw, 14.0) + 10.0 : std::max(cw * 0.5, 8.0)), c.groundLo, -7.5, "drainpipe", "drainpipe", fpath + "/drainpipe", {12.0, stripTop - 3.0 - c.groundLo, 12.0}));

    // A gas meter and cylinders at the near end of one side or back facade.
    if (st.gasMeters > 0.0 && !c.gasPlaced && !street && !courtyard && baseTier && L >= 250.0 && c.rnd(std::string_view("gas")) < st.gasMeters)
    {
        c.addModule(wallModule(f, cw + 60.0, onGround(c, f.at(cw + 60.0, 0.0, -20.0)).y, -1.0, "utility.gas", "gasMeter", fpath + "/gas", {60.0, 130.0, 40.0}));
        c.gasPlaced = true;
    }

    // Steel stairs up one side or back facade to the top floor, at its far end.
    if (st.externalStairs > 0.0 && !c.stairsPlaced && !street && !courtyard && baseTier && tier.floors.size() >= 2 && L >= 450.0 &&
        c.rnd(std::string_view("stairs")) < st.externalStairs)
    {
        const double s0 = L - 210.0 - cw;
        // Never round a door or its stoop, and on the ground under the stairs: a slope across them would bury or lift them.
        bool clear = true;
        for (const Module& m : c.r.modules)
            if ((m.type.starts_with("door") || m.type == "steps" || m.type == "shopfront") && m.path.rfind(fpath + "/", 0) == 0 &&
                std::abs(glm::dot(m.origin - f.a, f.u) - s0) < 210.0 + 0.5 * m.size.x + 20.0)
                clear = false;
        double lo = 1e30, hi = -1e30;
        for (const double ds : {-200.0, 0.0, 200.0})
            for (const double out : {-10.0, -110.0})
            {
                const Vec3 q = f.at(s0 + ds, 0.0, out);
                const double g = c.spec.groundAt({q.x, q.z});
                lo = std::min(lo, g), hi = std::max(hi, g);
            }
        const double h = tier.floors.back().y0 - hi;
        if (clear && hi - lo < 60.0 && h > 150.0)
        {
            c.addModule(wallModule(f, s0, hi, -1.0, "stairs.external", "stairs", fpath + "/stairs", {420.0, h, 120.0}, int(tier.floors.size()) - 1));
            c.stairsPlaced = true;
        }
    }

    r.facades.push_back(fac);
}

// Roofs ---------------------------------------------------------------------------------------------------------------------

void flatCap(Ctx& c, const Ring& outer, const std::vector<Ring>& holes, double y, int mat, int part, int owner, glm::vec4 col)
{
    std::vector<Vec2> pts;
    std::vector<uint32_t> tris;
    triangulateWithHoles(outer, holes, pts, tris);
    for (size_t t = 0; t + 2 < tris.size(); t += 3)
    {
        // Counter-clockwise in (x, z) faces down in Y-up space, so flip to face up.
        const Vec2 q[3] = {pts[tris[t]], pts[tris[t + 2]], pts[tris[t + 1]]};
        const Vec3 p[3] = {{q[0].x, y, q[0].y}, {q[1].x, y, q[1].y}, {q[2].x, y, q[2].y}};
        const glm::vec2 uv[3] = {{float(q[0].x / 200.0), float(q[0].y / 200.0)}, {float(q[1].x / 200.0), float(q[1].y / 200.0)},
                                 {float(q[2].x / 200.0), float(q[2].y / 200.0)}};
        c.r.shell.poly(p, uv, 3, mat, TrimNone, owner, part, -1, col);
    }
}

/** cm: a party wall whose neighbour's walls stop this far or more below the roof gets the parapet along its top. */
constexpr double kRisesAbove = 60.0;

/**
 * A parapet round a roof, mitred at its corners. None along party walls, where it stops short with an end cap, unless the
 * neighbour there is lower than the roof (neighbourTop per edge), so the wall stands clear above it.
 */
Ring edgesMovedIn(const Ring& ring, const std::vector<double>& in);

/** How far a parapet's coping stands proud of the wall on each face, cm. */
constexpr double kCopingOverhang = 6.0;

void parapet(Ctx& c, const Ring& wallRing, std::vector<int> sides, double y, double h, int owner, const std::vector<double>& neighbourTop = {})
{
    const double t = 25.0;
    // Held back from the party line by the coping's overhang and the party gap, so it never meets a neighbour's own.
    std::vector<double> in(wallRing.size(), 0.0);
    bool held = false;
    for (size_t e = 0; e < sides.size() && e < neighbourTop.size() && e < in.size(); ++e)
        if (sides[e] == 1 && neighbourTop[e] < y - kRisesAbove)
        {
            sides[e] = 2;
            in[e] = kCopingOverhang + kPartyGap + 1.0;
            held = true;
        }
    const Ring ring = held ? edgesMovedIn(wallRing, in) : wallRing;
    for (size_t e = 0; e < ring.size(); ++e)
    {
        if (e < sides.size() && sides[e] == 1)
            continue;
        const auto [start, end] = bandEnds(ring, sides, e);
        // The wall carried up, then a coping wider than it on both faces, deep enough to read as a capping stone.
        ringBand(c.r.shell, ring, e, start, end, y, y + h - 10.0, -t, 0.0, MatRender, TrimRender, owner, PartParapet, c.cRender, false, false, true);
        ringBand(c.r.shell, ring, e, start, end, y + h - 10.0, y + h, -t - kCopingOverhang, kCopingOverhang, MatTrim, TrimCoping, owner, PartParapet, c.cTrim, true, true, true);
    }
}

void dome(Ctx& c, Vec2 centre, double radius, double y, int owner, double drum)
{
    Soup& s = c.r.shell;
    const int seg = 12, rings = 5;
    // Drum.
    for (int k = 0; k < seg; ++k)
    {
        const double a0 = 2.0 * kPi * k / seg, a1 = 2.0 * kPi * (k + 1) / seg;
        const Vec3 p0{centre.x + radius * std::cos(a0), y, centre.y + radius * std::sin(a0)};
        const Vec3 p1{centre.x + radius * std::cos(a1), y, centre.y + radius * std::sin(a1)};
        const Vec3 p[4] = {p0, p0 + kUp * drum, p1 + kUp * drum, p1};
        const glm::vec2 uv[4] = {uvOf(k * 50.0, y, y, TrimRender), uvOf(k * 50.0, y + drum, y, TrimRender), uvOf((k + 1) * 50.0, y + drum, y, TrimRender),
                                 uvOf((k + 1) * 50.0, y, y, TrimRender)};
        // Winding: p0 -> up -> p1 runs clockwise seen from outside for increasing angle in (x, z), which faces out.
        const Vec3 q[4] = {p[3], p[2], p[1], p[0]};
        const glm::vec2 qu[4] = {uv[3], uv[2], uv[1], uv[0]};
        const Vec3 nrm = glm::cross(q[1] - q[0], q[2] - q[0]);
        if (glm::dot(nrm, Vec3(p0.x - centre.x, 0.0, p0.z - centre.y)) < 0.0)
            s.poly(p, uv, 4, MatRender, TrimRender, owner, PartDome, -1, c.cRender);
        else
            s.poly(q, qu, 4, MatRender, TrimRender, owner, PartDome, -1, c.cRender);
    }
    const double base = y + drum;
    for (int ri = 0; ri < rings; ++ri)
    {
        const double b0 = kPi * 0.5 * ri / rings, b1 = kPi * 0.5 * (ri + 1) / rings;
        for (int k = 0; k < seg; ++k)
        {
            const double a0 = 2.0 * kPi * k / seg, a1 = 2.0 * kPi * (k + 1) / seg;
            auto at = [&](double a, double b) {
                return Vec3(centre.x + radius * std::cos(b) * std::cos(a), base + radius * std::sin(b), centre.y + radius * std::cos(b) * std::sin(a));
            };
            Vec3 p[4] = {at(a0, b0), at(a1, b0), at(a1, b1), at(a0, b1)};
            const glm::vec2 uv[4] = {{float(k / 6.0), float(ri / 2.5)}, {float((k + 1) / 6.0), float(ri / 2.5)}, {float((k + 1) / 6.0), float((ri + 1) / 2.5)},
                                     {float(k / 6.0), float((ri + 1) / 2.5)}};
            const Vec3 mid = 0.25 * (p[0] + p[1] + p[2] + p[3]);
            const Vec3 nrm = glm::cross(p[1] - p[0], p[3] - p[0]);
            if (glm::dot(nrm, mid - Vec3(centre.x, base, centre.y)) < 0.0)
            {
                std::swap(p[1], p[3]);
                const glm::vec2 u2[4] = {uv[0], uv[3], uv[2], uv[1]};
                s.poly(p, u2, ri + 1 == rings ? 4 : 4, MatRoof, TrimNone, owner, PartDome, -1, c.cRoof);
            }
            else
                s.poly(p, uv, 4, MatRoof, TrimNone, owner, PartDome, -1, c.cRoof);
        }
    }
}

void pyramidCap(Ctx& c, const Ring& ring, double y, double rise, int owner)
{
    const Vec2 ctr = centroid(ring);
    const Vec3 apex{ctr.x, y + rise, ctr.y};
    for (size_t e = 0; e < ring.size(); ++e)
    {
        const Vec2 a = ring[e], b = ring[(e + 1) % ring.size()];
        // Outward: a -> apex -> b would face in for a counter-clockwise (x, z) ring, so go b -> apex -> a... checked by normal.
        Vec3 p[3] = {{a.x, y, a.y}, {b.x, y, b.y}, apex};
        const Vec3 nrm = glm::cross(p[1] - p[0], p[2] - p[0]);
        const Vec2 mid = 0.5 * (a + b) - ctr;
        if (nrm.x * mid.x + nrm.z * mid.y < 0.0)
            std::swap(p[0], p[1]);
        const glm::vec2 uv[3] = {{0.0f, 0.0f}, {1.0f, 0.0f}, {0.5f, 1.0f}};
        c.r.shell.poly(p, uv, 3, MatRoof, TrimNone, owner, PartRoof, -1, c.cRoof);
    }
}

/** The ring with each edge moved in by its own distance (negative: out), corners where the moved edges meet. */
Ring edgesMovedIn(const Ring& ring, const std::vector<double>& in)
{
    const size_t n = ring.size();
    Ring out(n);
    for (size_t v = 0; v < n; ++v)
    {
        const size_t p = (v + n - 1) % n;
        const Vec2 np = outward(ring[p], ring[v]), nn = outward(ring[v], ring[(v + 1) % n]);
        const double dp = in[p], dn = in[v];
        const double det = np.x * nn.y - np.y * nn.x;
        if (std::abs(det) < 1e-6)
            out[v] = ring[v] - np * std::max(dp, dn);
        else
            out[v] = ring[v] + Vec2((-dp * nn.y + dn * np.y) / det, (-dn * np.x + dp * nn.x) / det);
    }
    return out;
}

/** The part of a polygon between heights lo and hi (Sutherland-Hodgman against each), uvs carried along. */
void sliceY(const std::vector<Vec3>& p, const std::vector<glm::vec2>& uv, double lo, double hi, std::vector<Vec3>& op, std::vector<glm::vec2>& ouv)
{
    std::vector<Vec3> a = p, b;
    std::vector<glm::vec2> au = uv, bu;
    for (int side = 0; side < 2; ++side)
    {
        b.clear();
        bu.clear();
        auto inside = [&](const Vec3& q) { return side == 0 ? q.y >= lo : q.y <= hi; };
        const double cut = side == 0 ? lo : hi;
        for (size_t k = 0; k < a.size(); ++k)
        {
            const size_t n = (k + 1) % a.size();
            const bool ik = inside(a[k]), in = inside(a[n]);
            if (ik)
            {
                b.push_back(a[k]);
                bu.push_back(au[k]);
            }
            if (ik != in)
            {
                const double t = (cut - a[k].y) / (a[n].y - a[k].y);
                b.push_back(a[k] + (a[n] - a[k]) * t);
                bu.push_back(au[k] + (au[n] - au[k]) * float(t));
            }
        }
        a.swap(b);
        au.swap(bu);
        if (a.size() < 3)
            break;
    }
    op = std::move(a);
    ouv = std::move(au);
}

void pitchedRoof(Ctx& c, const TierPlan& tier, const std::string& kind, int owner)
{
    // Party edges end in a gable at the party wall: pulled in by the overhang the roof adds, so the eaves never reach over
    // the neighbour's roof.
    std::vector<double> in(tier.ring.size(), 0.0);
    bool anyParty = false;
    for (size_t e = 0; e < in.size() && e < tier.sides.size(); ++e)
        if (tier.sides[e] == 1)
        {
            in[e] = c.st.overhang + kPartyGap + 1.0;
            anyParty = true;
        }
    const Ring ring = anyParty ? edgesMovedIn(tier.ring, in) : tier.ring;
    const double y = tier.top;
    lila::curve::Splines curves;
    {
        lila::curve::Spline s;
        s.kind = lila::curve::Kind::Poly;
        s.closed = true;
        for (const Vec2& q : ring)
            s.points.push_back({q.x, y, q.y});
        curves.push_back(std::move(s));
    }
    for (const Ring& h : tier.holes)
    {
        lila::curve::Spline s;
        s.kind = lila::curve::Kind::Poly;
        s.closed = true;
        for (const Vec2& q : cleanRing(h, false))
            s.points.push_back({q.x, y, q.y});
        curves.push_back(std::move(s));
    }
    // The span across the ridge sets the pitch from the envelope's roof height, else the style's.
    double across = 0.0;
    {
        const Vec2 rd = glm::length(c.spec.ridge) > 1e-9 ? glm::normalize(c.spec.ridge) : Vec2(1.0, 0.0);
        const Vec2 nd{-rd.y, rd.x};
        double lo = 1e300, hi = -1e300;
        for (const Vec2& q : ring)
        {
            lo = std::min(lo, glm::dot(q, nd));
            hi = std::max(hi, glm::dot(q, nd));
        }
        across = hi - lo;
    }
    lila::curve::RoofOptions ro;
    ro.normal = {0.0, 1.0, 0.0};
    ro.overhang = c.st.overhang;
    double pitch = c.st.pitch;
    if (kind == "sheet")
        pitch = std::min(pitch, 14.0);
    else if (c.spec.roofHeight > 1.0 && across > 1.0 && c.st.roof == "envelope")
        pitch = std::clamp(std::atan(2.0 * c.spec.roofHeight / across) * 180.0 / kPi, 8.0, 60.0);
    if (kind == "mansard")
        pitch = 60.0;
    ro.pitch = pitch;
    ro.thickness = kind == "sheet" || c.st.roofMaterial == "sheet" ? std::min(c.st.roofThickness, 8.0) : c.st.roofThickness;
    ro.uvScale = 200.0;
    if (kind == "gable" || kind == "sheet")
    {
        const Vec2 rd = glm::length(c.spec.ridge) > 1e-9 ? glm::normalize(c.spec.ridge) : Vec2(1.0, 0.0);
        for (size_t k = 0; k < ring.size(); ++k)
        {
            const Vec2 d = ring[(k + 1) % ring.size()] - ring[k];
            if (glm::length(d) > 1e-6 && std::abs(glm::dot(glm::normalize(d), rd)) < 0.35)
                ro.gables.push_back(int(k));
        }
        if (ro.gables.empty())
            ro.gableEnds = true;
    }
    for (size_t e = 0; e < tier.sides.size() && e < ring.size(); ++e)
        if (tier.sides[e] == 1 && std::find(ro.gables.begin(), ro.gables.end(), int(e)) == ro.gables.end())
            ro.gables.push_back(int(e));
    lila::curve::RoofResult rr;
    try
    {
        rr = lila::curve::roof(curves, ro);
    }
    catch (const std::exception& e)
    {
        c.r.warnings.push_back(std::string("roof: ") + e.what());
    }
    c.r.warnings.insert(c.r.warnings.end(), rr.warnings.begin(), rr.warnings.end());
    // The ridge lines, before any bevel moves them: the top edges of the slab, level and at its highest.
    std::vector<std::pair<Vec3, Vec3>> ridgeLines;
    {
        double top = -1e300;
        for (lila::geo::Index pi = 0; pi < rr.mesh.pointCapacity(); ++pi)
            if (rr.mesh.pointValid(pi))
                top = std::max(top, rr.mesh.position(pi).y);
        std::set<std::pair<lila::geo::Index, lila::geo::Index>> seen;
        for (lila::geo::Index fi = 0; fi < rr.mesh.faceCapacity(); ++fi)
        {
            if (!rr.mesh.faceValid(fi))
                continue;
            const std::vector<lila::geo::Index> fp = rr.mesh.facePoints(fi);
            for (size_t k = 0; k < fp.size(); ++k)
            {
                const lila::geo::Index i0 = fp[k], i1 = fp[(k + 1) % fp.size()];
                const Vec3 a = rr.mesh.position(i0), b = rr.mesh.position(i1);
                if (a.y > top - 1.0 && b.y > top - 1.0 && glm::length(b - a) > 40.0 && seen.insert(std::minmax(i0, i1)).second)
                    ridgeLines.push_back({a, b});
            }
        }
    }
    // The hips: sloping folds where two upward faces of the slab meet in a crest (a valley folds the other way), top end first.
    std::vector<std::pair<Vec3, Vec3>> hipLines;
    {
        auto normalOf = [&](const std::vector<lila::geo::Index>& fp) {
            Vec3 n(0.0);
            for (size_t k = 0; k < fp.size(); ++k)
                n += glm::cross(rr.mesh.position(fp[k]), rr.mesh.position(fp[(k + 1) % fp.size()]));
            return glm::length(n) > 1e-9 ? glm::normalize(n) : Vec3(0.0);
        };
        std::map<std::pair<lila::geo::Index, lila::geo::Index>, std::vector<lila::geo::Index>> byEdge;
        for (lila::geo::Index fi = 0; fi < rr.mesh.faceCapacity(); ++fi)
            if (rr.mesh.faceValid(fi))
            {
                const std::vector<lila::geo::Index> fp = rr.mesh.facePoints(fi);
                if (normalOf(fp).y < 0.2)
                    continue;
                for (size_t k = 0; k < fp.size(); ++k)
                    byEdge[std::minmax(fp[k], fp[(k + 1) % fp.size()])].push_back(fi);
            }
        for (const auto& [edge, faces] : byEdge)
        {
            if (faces.size() != 2)
                continue;
            Vec3 a = rr.mesh.position(edge.first), b = rr.mesh.position(edge.second);
            if (std::abs(a.y - b.y) < 5.0 || glm::length(b - a) < 60.0)
                continue;
            const std::vector<lila::geo::Index> f0 = rr.mesh.facePoints(faces[0]), f1 = rr.mesh.facePoints(faces[1]);
            Vec3 c1(0.0);
            for (lila::geo::Index q : f1)
                c1 += rr.mesh.position(q) / double(f1.size());
            // A crest: the other face's centre lies under this face's plane, and the faces fold by more than a crease does.
            if (glm::dot(c1 - a, normalOf(f0)) > -1.0 || glm::dot(normalOf(f0), normalOf(f1)) > 0.966)
                continue;
            if (a.y < b.y)
                std::swap(a, b);
            hipLines.push_back({a, b});
        }
    }
    // Every fold of the slab (eaves, verges, the fascia's bottom, hips and the ridge) gets a small two-step bevel, so they catch
    // the light.
    if (rr.mesh.numFaces() > 0 && ro.thickness >= 4.0)
    {
        lila::geo::FoldEdgeOptions fo;
        fo.minAngle = 10.0;
        const std::vector<lila::geo::Index> folds = lila::geo::foldEdges(rr.mesh, fo);
        lila::geo::BevelOptions bo;
        bo.offset = std::clamp(ro.thickness * 0.15, 1.0, 2.5);
        bo.segments = 2;
        if (!folds.empty())
            lila::geo::bevelEdges(rr.mesh, folds, bo);
    }
    if (rr.mesh.numFaces() == 0)
    {
        c.r.warnings.push_back("the " + kind + " roof could not be built on this footprint, so a flat roof was used");
        flatCap(c, tier.ring, tier.holes, y, MatRooftop, PartRooftop, owner, c.cRoof);
        parapet(c, tier.ring, tier.sides, y, std::max(40.0, c.st.parapet), owner, tier.neighbourTop);
        return;
    }
    const auto* partAttr = rr.mesh.faceAttrs().find("part");
    const auto parts = partAttr ? partAttr->values<int32_t>() : std::span<const int32_t>{};
    const auto* uvAttr = rr.mesh.cornerAttrs().find(lila::geo::attr::uvName(0));
    const auto uvs = uvAttr ? uvAttr->values<glm::vec2>() : std::span<const glm::vec2>{};
    const int roofMat = (c.st.roofMaterial == "sheet" || kind == "sheet" || c.spec.roofMaterial == "metal") ? MatMetal
                        : c.st.roofMaterial == "kawara"                                                      ? MatKawara
                                                                                                             : MatRoof;
    // Upturned eaves: over the overhang, from the wall line (unmoved, so walls and gables still meet the roof) out to the eave.
    double eaveY = y, ridgeY = y;
    for (lila::geo::Index pi = 0; pi < rr.mesh.pointCapacity(); ++pi)
        if (rr.mesh.pointValid(pi))
        {
            eaveY = std::min(eaveY, rr.mesh.position(pi).y);
            ridgeY = std::max(ridgeY, rr.mesh.position(pi).y);
        }
    if (kind != "hip" || c.st.eaveCurve <= 0.0)
        eaveY = y;
    // eaveSpan carries the curve up the roof past the wall line; the walls then rise by the lift there (a frieze).
    const double drop = y - eaveY, band = std::max(drop, std::clamp(c.st.eaveSpan, 0.0, 1.0) * (ridgeY - eaveY));
    const bool curve = band > 1.0;
    const double lift = std::min(c.st.eaveCurve, band * 0.9);
    const double frieze = band > drop + 1.0 ? lift * std::pow(1.0 - drop / band, 2.0) : 0.0;
    auto upturn = [&](Vec3 q) {
        const double t = std::clamp(1.0 - (q.y - eaveY) / band, 0.0, 1.0);
        q.y += lift * t * t;
        return q;
    };
    std::vector<Vec3> sp;
    std::vector<glm::vec2> suv;
    std::vector<Vec3> pts;
    std::vector<glm::vec2> uv;
    for (lila::geo::Index fi = 0; fi < rr.mesh.faceCapacity(); ++fi)
    {
        if (!rr.mesh.faceValid(fi))
            continue;
        pts.clear();
        uv.clear();
        const int part = fi < parts.size() ? parts[fi] : 0;
        // Gables and fascias are laid in their own plane: u along the face, v up it (a fascia's v across its depth, from its
        // lower edge), so a sloping verge gets the whole band rather than one stretched row of it.
        Vec3 along{1.0, 0.0, 0.0}, upFace = kUp;
        double base = y;
        if (part == 1 || part == 3)
        {
            std::vector<Vec3> fp;
            for (lila::geo::Index cr : rr.mesh.faceCorners(fi))
                fp.push_back(rr.mesh.position(rr.mesh.cornerPoint(cr)));
            Vec3 n{0.0};
            for (size_t k = 0; k < fp.size(); ++k)
                n += glm::cross(fp[k], fp[(k + 1) % fp.size()]);
            n = glm::length(n) > 1e-9 ? glm::normalize(n) : Vec3(0.0, 0.0, 1.0);
            if (part == 1)
                along = glm::length(glm::cross(kUp, n)) > 1e-6 ? glm::normalize(glm::cross(kUp, n)) : along;
            else
            {
                double best = -1.0;
                for (size_t k = 0; k < fp.size(); ++k)
                    if (const Vec3 d = fp[(k + 1) % fp.size()] - fp[k]; glm::length(d) > best)
                        best = glm::length(d), along = glm::normalize(d);
                upFace = glm::normalize(glm::cross(n, along));
                if (upFace.y < 0.0)
                    upFace = -upFace;
                base = 1e300;
                for (const Vec3& q : fp)
                    base = std::min(base, glm::dot(q, upFace));
            }
        }
        for (lila::geo::Index cr : rr.mesh.faceCorners(fi))
        {
            const Vec3 p = rr.mesh.position(rr.mesh.cornerPoint(cr));
            pts.push_back(p);
            if (part == 1)
                uv.push_back(uvOf(glm::dot(p, along), p.y, y, TrimRender));
            else if (part == 3)
                uv.push_back(uvOf(glm::dot(p, along), glm::dot(p, upFace), base, TrimBand));
            else
                uv.push_back(cr < uvs.size() ? uvs[cr] : glm::vec2(float(p.x / 200.0), float(p.z / 200.0)));
        }
        const int mat = part == 1 ? MatRender : part == 2 ? MatTrim : part == 3 ? MatTrim : roofMat;
        const int trim = part == 1 ? TrimRender : part == 3 ? TrimBand : TrimNone;
        const int pt = part == 1 ? PartGable : part == 2 ? PartSoffit : part == 3 ? PartCornice : PartRoof;
        const glm::vec4 col = part == 1 ? c.cRender : part == 0 ? c.cRoof : c.cTrim;
        if (!curve || (part == 1 && frieze <= 0.0))
        {
            c.r.shell.poly(pts.data(), uv.data(), pts.size(), mat, trim, owner, pt, -1, col);
            continue;
        }
        // Cut into bands across the overhang so the turn-up bends rather than tilts.
        constexpr int kBands = 4;
        for (int k = -1; k <= kBands; ++k)
        {
            const double lo = k < 0 ? -1e30 : eaveY + band * k / kBands, hi = k < 0 ? eaveY : k == kBands ? 1e30 : eaveY + band * (k + 1) / kBands;
            sliceY(pts, uv, lo, hi, sp, suv);
            if (sp.size() < 3)
                continue;
            for (Vec3& q : sp)
                q = upturn(q);
            c.r.shell.poly(sp.data(), suv.data(), sp.size(), mat, trim, owner, pt, -1, col);
        }
    }
    // The frieze the walls rise by under a curve that climbs past the wall line, faced both ways.
    if (frieze > 0.5)
        for (size_t k = 0; k < ring.size(); ++k)
        {
            const Vec2 a = ring[k], b = ring[(k + 1) % ring.size()];
            const Vec3 q[4] = {{a.x, y, a.y}, {b.x, y, b.y}, {b.x, y + frieze, b.y}, {a.x, y + frieze, a.y}};
            const Vec3 r[4] = {q[1], q[0], q[3], q[2]};
            const glm::vec2 fuv[4] = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
            c.r.shell.poly(q, fuv, 4, MatTrim, TrimNone, owner, PartCornice, -1, c.cTrim);
            c.r.shell.poly(r, fuv, 4, MatTrim, TrimNone, owner, PartCornice, -1, c.cTrim);
        }

    // A tiled roof's ridge carries a rounded cap of ridge tiles along it, running a little past each end: what the end tiles
    // stand on.
    constexpr double kCapR = 13.0, kCapRun = 14.0, kHipCapShort = 35.0;
    std::vector<std::tuple<Vec3, Vec3, bool>> capLines;
    for (const auto& [ra, rb] : ridgeLines)
        capLines.push_back({ra, rb, true});
    // The hips carry the same cap down to the eaves, from under the ridge's.
    for (const auto& [ha, hb] : hipLines)
        capLines.push_back({ha, hb, false});
    if (roofMat == MatKawara)
        for (const auto& [ra, rb, level] : capLines)
        {
            const Vec3 u = glm::normalize(rb - ra), side = glm::normalize(glm::cross(kUp, u)), up = glm::normalize(glm::cross(u, side));
            // A hip's cap stops short of the eaves, clear of the gutter along them.
            const Vec3 p0 = level ? ra - u * kCapRun : ra, p1 = level ? rb + u * kCapRun : rb - u * std::min(kHipCapShort, 0.3 * glm::length(rb - ra));
            constexpr int kSeg = 6;
            std::vector<Vec3> ring0, ring1;
            for (int k = 0; k <= kSeg; ++k)
            {
                const double t = kPi * k / kSeg;
                const Vec3 off = side * (std::cos(t) * kCapR) + up * (std::sin(t) * kCapR * 0.8 - 2.0);
                ring0.push_back(p0 + off), ring1.push_back(p1 + off);
            }
            const double len = glm::length(p1 - p0);
            for (int k = 0; k < kSeg; ++k)
            {
                const Vec3 q[4] = {ring0[size_t(k)], ring1[size_t(k)], ring1[size_t(k + 1)], ring0[size_t(k + 1)]};
                const glm::vec2 cuv4[4] = {{0.0f, float(k) / kSeg}, {float(len / 200.0), float(k) / kSeg}, {float(len / 200.0), float(k + 1) / kSeg},
                                         {0.0f, float(k + 1) / kSeg}};
                c.r.shell.poly(q, cuv4, 4, roofMat, TrimNone, owner, PartRoof, -1, c.cRoof);
            }
            for (const auto* capRing : {&ring0, &ring1})
            {
                std::vector<Vec3> cap(capRing->begin(), capRing->end());
                if (capRing == &ring0)
                    std::reverse(cap.begin(), cap.end());
                std::vector<glm::vec2> cuv(cap.size(), glm::vec2(0.5f));
                c.r.shell.poly(cap.data(), cuv.data(), cap.size(), roofMat, TrimNone, owner, PartRoof, -1, c.cRoof);
            }
        }

    // The ridge: its end points, for end tiles and a TV antenna.
    std::vector<Vec3> ridge;
    for (lila::geo::Index pi = 0; pi < rr.mesh.pointCapacity(); ++pi)
        if (rr.mesh.pointValid(pi) && rr.mesh.position(pi).y > ridgeY - 1.0)
        {
            const Vec3 p = rr.mesh.position(pi);
            if (std::none_of(ridge.begin(), ridge.end(), [&](const Vec3& q) { return glm::length(q - p) < 50.0; }))
                ridge.push_back(p);
        }
    Vec2 centre(0.0);
    for (const Vec2& q : ring)
        centre += q / double(ring.size());
    const std::string rpath = owner >= 0 && size_t(owner) < c.r.modules.size() ? c.r.modules[size_t(owner)].path : std::string("roof");
    // End tiles sit at a ridge's two ends, facing out along it. A pyramid's apex, or a ridge too short to hold two, has none.
    // Their size follows the roof's span: a house's are a third the height of a temple's.
    const double endTile = std::clamp(across * 0.05, 28.0, 60.0);
    // Nor where the ridge runs into a wall: a higher tier of the building, a party wall or a taller neighbour.
    auto againstWall = [&](const Vec3& q) {
        const Vec2 p2(q.x, q.z);
        auto near = [&](const Ring& r, double reach) {
            for (size_t e = 0; e < r.size(); ++e)
            {
                const Vec2 a = r[e], b = r[(e + 1) % r.size()], d = b - a;
                const double t = std::clamp(glm::dot(p2 - a, d) / std::max(glm::dot(d, d), 1e-9), 0.0, 1.0);
                if (glm::length(a + d * t - p2) < reach)
                    return int(e);
            }
            return -1;
        };
        if (c.tiers)
            for (const TierPlan& other : *c.tiers)
                if (&other != &tier && other.top > q.y - 10.0 && (inside(other.ring, p2) || near(other.ring, 80.0) >= 0))
                    return true;
        const int e = near(tier.ring, c.st.overhang + 80.0);
        return e >= 0 && ((size_t(e) < tier.sides.size() && tier.sides[size_t(e)] == 1) ||
                          (size_t(e) < tier.neighbourTop.size() && tier.neighbourTop[size_t(e)] < 1e8 && tier.neighbourTop[size_t(e)] > q.y - 10.0));
    };
    if (c.st.ridgeEnds && roofMat == MatKawara && ridge.size() >= 2 && glm::length(ridge[0] - ridge[1]) >= 200.0)
        for (size_t k = 0; k < ridge.size() && k < 4; ++k)
        {
            if (againstWall(ridge[k]))
                continue;
            const Vec3& other = ridge[k == 0 ? 1 : (k == 1 ? 0 : (k ^ 1))];
            const Vec2 along = Vec2(ridge[k].x - other.x, ridge[k].z - other.z);
            const Vec2 out = glm::length(along) > 1.0 ? along : Vec2(ridge[k].x, ridge[k].z) - centre;
            // Stood on the ridge cap over the ridge's end, where the cap (and on a hip roof the hips' caps) carry it.
            Vec3 at = ridge[k];
            at.y += kCapR * 0.4;
            c.addModule(groundModule(at, out, "roof.ridgeEnd", "ridgeEnd", rpath + "/ridgeEnd" + std::to_string(k),
                                     {endTile, endTile, endTile * 0.5}));
        }
    // The antenna's tripod straddles a real ridge, 1.2 m in from an end that is open to the sky: never on a hip's point or
    // against a wall. It sits down by its feet's drop down the slopes so they rest on the roof.
    if (ridge.size() >= 2 && glm::length(ridge[1] - ridge[0]) >= 240.0 && c.rnd(rpath + "/antenna") < c.st.antennas)
    {
        const int end = !againstWall(ridge[0]) ? 0 : !againstWall(ridge[1]) ? 1 : -1;
        if (end >= 0)
        {
            const Vec3 a = ridge[size_t(end)], b = ridge[size_t(1 - end)];
            Vec3 at = a + glm::normalize(b - a) * 120.0;
            at.y -= 12.0 * std::tan(pitch * kPi / 180.0);
            const Vec2 along = glm::normalize(Vec2(b.x - a.x, b.z - a.z));
            c.addModule(groundModule(at, Vec2(-along.y, along.x), "roof.clutter.antenna", "antenna", rpath + "/antenna", {30.0, 300.0, 30.0}));
        }
    }
    // A gutter along each eave, at its lip: the eaves of a hip roof run past the walls by the overhang at both ends.
    auto edgeLength = [&](size_t e) { return glm::length(ring[(e + 1) % ring.size()] - ring[e]); };
    auto guttered = [&](size_t e) {
        const size_t n = ring.size();
        // gableEnds gables an edge shorter than both its neighbours.
        const bool gableEnd = ro.gableEnds && edgeLength(e) < edgeLength((e + n - 1) % n) && edgeLength(e) < edgeLength((e + 1) % n);
        return !gableEnd && std::find(ro.gables.begin(), ro.gables.end(), int(e)) == ro.gables.end() && !(e < tier.sides.size() && tier.sides[e] == 1) &&
               edgeLength(e) >= 150.0;
    };
    if (c.rnd(rpath + "/gutters") < c.st.gutters)
        for (size_t e = 0; e < ring.size(); ++e)
        {
            if (!guttered(e))
                continue;
            const Vec2 a = ring[e], b = ring[(e + 1) % ring.size()];
            const double L = glm::length(b - a);
            // Hung on the fascia's face, its top just under the roof's edge. Where two meet at a corner, the even edge's runs on
            // past the corner and the odd edge's stops against it, so they never cut through each other.
            // Each end reaches the roof's corner; past it only where it meets the next eave's gutter and is the one that runs on.
            const size_t prev = (e + ring.size() - 1) % ring.size(), next = (e + 1) % ring.size();
            const double e0 = ro.overhang + (e % 2 == 0 && guttered(prev) ? 13.0 : 0.0), e1 = ro.overhang + (e % 2 == 0 && guttered(next) ? 13.0 : 0.0);
            const Vec2 u = (b - a) / L, n = outward(a, b), mid = 0.5 * (a + b) + u * (0.5 * (e1 - e0)) + n * (ro.overhang + 6.5);
            const double lip = y - ro.overhang * std::tan(pitch * kPi / 180.0) + (curve ? lift : 0.0) - 2.0;
            c.addModule(groundModule({mid.x, lip - 12.0, mid.y}, n, "roof.gutter", "gutter", rpath + "/gutter" + std::to_string(e), {L + e0 + e1, 12.0, 12.0}));
        }
}

/** Water tanks, solar water heaters, AC units, vents, antennas and rebar on a flat top, on free spots clear of its edges. */
void roofClutter(Ctx& c, const TierPlan& tier, const std::string& tierPath)
{
    const Style& st = c.st;
    // Railings along each edge of the top, on the parapet.
    if (st.railings > 0.0 && c.rnd(tierPath + "/railings") < st.railings)
        for (size_t k = 0; k < tier.ring.size(); ++k)
        {
            const Vec2 a = tier.ring[k], b = tier.ring[(k + 1) % tier.ring.size()];
            const double len = glm::length(b - a);
            if (len < 150.0 || (k < tier.sides.size() && tier.sides[k] == 1))
                continue;
            const Vec2 n = outward(a, b), mid = 0.5 * (a + b) - n * 30.0;
            c.addModule(groundModule({mid.x, tier.top + std::max(0.0, st.parapet), mid.y}, n, "roof.railing", "railing",
                                     tierPath + "/roof/railing" + std::to_string(k), {len - 60.0, 110.0, 5.0}));
        }
    if (st.waterTanks <= 0.0 && st.clutter <= 0.0 && st.rebar <= 0.0 && st.solarHeaters <= 0.0)
        return;
    LILA_ZONE();
    // Free spots on the top: a 50 cm grid inside the outline, clear of its holes and at least the margin from every edge.
    const double margin = 100.0; // the parapet plus half the widest piece (an AC unit)
    if (std::abs(signedArea(tier.ring)) < 4.0 * 10000.0)
        return;
    Vec2 lo(1e300), hi(-1e300);
    for (const Vec2& p : tier.ring)
    {
        lo = glm::min(lo, p);
        hi = glm::max(hi, p);
    }
    auto edgeDistance = [](const Ring& r, Vec2 p) {
        double d = 1e300;
        for (size_t k = 0; k < r.size(); ++k)
        {
            const Vec2 a = r[k], b = r[(k + 1) % r.size()], ab = b - a;
            const double l2 = glm::dot(ab, ab);
            const double t = l2 > 1e-12 ? std::clamp(glm::dot(p - a, ab) / l2, 0.0, 1.0) : 0.0;
            d = std::min(d, glm::length(p - (a + ab * t)));
        }
        return d;
    };
    std::vector<Vec3> spots;
    const double cell = 50.0;
    for (double z = lo.y + margin; z <= hi.y - margin; z += cell)
        for (double x = lo.x + margin; x <= hi.x - margin; x += cell)
        {
            const Vec2 p(x, z);
            if (!inside(tier.ring, p) || edgeDistance(tier.ring, p) < margin)
                continue;
            bool clear = true;
            for (const Ring& h : tier.holes)
                clear = clear && !inside(h, p) && edgeDistance(h, p) >= margin;
            if (clear)
                spots.push_back({x, tier.top, z});
        }
    if (spots.empty())
        return;
    // Deterministic picks, kept apart.
    std::vector<Vec3> taken;
    auto pick = [&](uint64_t salt, double clear) -> std::optional<Vec3> {
        for (int attempt = 0; attempt < 12; ++attempt)
        {
            const Vec3 p = spots[size_t(c.rnd(salt * 31 + uint64_t(attempt)) * double(spots.size())) % spots.size()];
            bool ok = true;
            for (const Vec3& q : taken)
                ok = ok && glm::length(Vec2(p.x - q.x, p.z - q.z)) > clear;
            if (ok)
            {
                taken.push_back(p);
                return p;
            }
        }
        return std::nullopt;
    };
    const Vec2 face = c.spec.front;
    if (c.rnd(tierPath + "/tanks") < st.waterTanks)
    {
        const int count = 1 + int(c.rnd(tierPath + "/tankCount") * 2.2);
        for (int k = 0; k < count; ++k)
            if (auto p = pick(100 + uint64_t(k), 160.0))
                c.addModule(groundModule(*p, face, "tank.water", "tank", tierPath + "/roof/tank" + std::to_string(k), {110.0, 130.0, 110.0}));
    }
    if (c.rnd(tierPath + "/solar") < st.solarHeaters)
        if (auto p = pick(150, 220.0))
            c.addModule(groundModule(*p, face, "roof.clutter.solar", "tank", tierPath + "/roof/solar", {200.0, 120.0, 150.0}, 2));
    const double area = std::abs(signedArea(tier.ring)) / 10000.0;
    const int clutter = int(std::min(8.0, area * st.clutter * 0.04 + c.rnd(tierPath + "/clutterN") * st.clutter * 2.0));
    for (int k = 0; k < clutter; ++k)
        if (auto p = pick(200 + uint64_t(k), 120.0))
        {
            const double roll = c.rnd(tierPath + "/clutter" + std::to_string(k));
            if (roll < 0.5)
                c.addModule(groundModule(*p, face, "ac.unit", "ac", tierPath + "/roof/ac" + std::to_string(k), {90.0, 70.0, 60.0}, 1));
            else if (roll < 0.8)
                c.addModule(groundModule(*p, face, "roof.clutter.vent", "vent", tierPath + "/roof/vent" + std::to_string(k), {50.0, 60.0, 50.0}));
            else
                c.addModule(groundModule(*p, face, "roof.clutter.antenna", "antenna", tierPath + "/roof/antenna" + std::to_string(k), {30.0, 300.0, 30.0}));
        }
    if (c.rnd(tierPath + "/rebar") < st.rebar)
    {
        // Rebar stands at the outer corners of the top, where the next floor's columns would rise: 55 cm in from both
        // sides (clear of a parapet), and only where that lands on the roof (an L-shaped top's inner corner is left out).
        const Ring& ring = tier.ring;
        const size_t n = ring.size();
        int placed = 0;
        const double sign = signedArea(ring) >= 0.0 ? 1.0 : -1.0;
        for (size_t k = 0; k < n && placed < 4; ++k)
        {
            const Vec2 p = ring[(k + n - 1) % n], q = ring[k], r = ring[(k + 1) % n];
            const Vec2 u = q - p, v = r - q;
            if ((u.x * v.y - u.y * v.x) * sign <= 1e-6 || glm::length(u) < 1.0 || glm::length(v) < 1.0)
                continue;
            const Vec2 a = glm::normalize(p - q), b = glm::normalize(r - q);
            const Vec2 bis = glm::normalize(a + b);
            const double half = 0.5 * std::acos(std::clamp(glm::dot(a, b), -1.0, 1.0));
            const Vec2 at = q + bis * std::min(300.0, 55.0 / std::max(std::sin(half), 0.15));
            if (!inside(ring, at))
                continue;
            c.addModule(groundModule({at.x, tier.top, at.y}, face, "rebar", "rebar", tierPath + "/roof/rebar" + std::to_string(placed), {20.0, 90.0, 20.0}));
            ++placed;
        }
    }
}

void roofs(Ctx& c, std::vector<TierPlan>& tiers)
{
    c.tiers = &tiers;
    for (size_t t = 0; t < tiers.size(); ++t)
    {
        TierPlan& tier = tiers[t];
        const std::string tp = "t" + std::to_string(t);
        if (!tier.cap.empty())
        {
            Module m;
            m.type = tier.cap == "dome" ? "dome" : "roof.hip";
            m.kind = "roof";
            m.path = tp + "/roof";
            m.origin = {centroid(tier.ring).x, tier.top, centroid(tier.ring).y};
            m.size = {200.0, 200.0, 200.0};
            m.shell = true;
            const int owner = c.addModule(std::move(m));
            flatCap(c, tier.ring, {}, tier.top, MatRooftop, PartRooftop, owner, c.cRoof);
            double minSide = 1e300;
            for (size_t e = 0; e < tier.ring.size(); ++e)
                minSide = std::min(minSide, glm::length(tier.ring[(e + 1) % tier.ring.size()] - tier.ring[e]));
            if (tier.cap == "dome")
                dome(c, centroid(tier.ring), minSide * 0.42, tier.top, owner, 40.0);
            else
                pyramidCap(c, tier.ring, tier.top, minSide * 0.8, owner);
            continue;
        }
        std::string kind = "flat";
        if (tier.roofed)
        {
            if (c.ed.roof)
                kind = *c.ed.roof;
            else if (c.st.roof == "envelope")
                kind = c.spec.roof.empty() ? "flat" : c.spec.roof;
            else
                kind = c.st.roof;
            // A style of several roof kinds picks one per building, the same for all its tiers.
            if (!c.ed.roof && !c.st.roofKinds.empty())
            {
                double total = 0.0;
                for (const auto& [k, w] : c.st.roofKinds)
                    total += std::max(0.0, w);
                double roll = c.rnd(uint64_t(0x500F)) * total;
                for (const auto& [k, w] : c.st.roofKinds)
                    if ((roll -= std::max(0.0, w)) < 0.0)
                    {
                        kind = k;
                        break;
                    }
            }
        }
        if (kind == "skillion" || kind == "shed")
            kind = "flat";
        // A style's pitched roof over a footprint wider than a house would stand as a hill: wide tiers take a flat one.
        if (!c.ed.roof && kind != "flat" && kind != "dome" && ringWidth(tier.ring) > kWidestPitched)
            kind = "flat";
        const bool flat = kind == "flat" || kind == "dome";
        // Under eaves a drainpipe stops below the roof's underside instead of running up through it.
        if (!flat)
            for (Module& d : c.r.modules)
                if (d.type == "drainpipe" && d.path.starts_with(tp + "/"))
                    d.size.y = std::min(d.size.y, tier.top - c.st.roofThickness - 6.0 - d.origin.y);
        Module m;
        m.type = flat ? "roof.flat" : kind == "sheet" ? "roof.sheet" : (c.st.roofMaterial == "tile" ? "roof.tiled" : "roof." + kind);
        if (kind == "hip" || kind == "gable")
            m.type = c.st.roofMaterial == "sheet" ? "roof.sheet" : "roof." + kind;
        m.kind = "roof";
        m.path = tp + "/roof";
        const Vec2 ctr = centroid(tier.ring);
        m.origin = {ctr.x, tier.top, ctr.y};
        m.size = {100.0, 100.0, 100.0};
        m.shell = true;
        m.data = {{"roof", kind}};
        const int owner = c.addModule(std::move(m));
        // A lower tier's top is a terrace round the tier above it.
        std::vector<Ring> holes = tier.holes;
        if (!tier.roofed)
            for (size_t u = t + 1; u < tiers.size(); ++u)
                if (std::abs(tiers[u].bottom - tier.top) < 30.0 && tiers[u].cap.empty())
                {
                    holes.push_back(tiers[u].ring);
                    break;
                }
        if (flat)
        {
            flatCap(c, tier.ring, holes, tier.top, MatRooftop, PartRooftop, owner, c.cRoof);
            const double ph = tier.roofed ? c.st.parapet : std::max(c.st.parapet, 100.0);
            if (ph > 1.0)
            {
                parapet(c, tier.ring, tier.sides, tier.top, ph, owner, tier.neighbourTop);
                for (const Ring& h : tier.holes)
                    parapet(c, cleanRing(h, false), {}, tier.top, ph, owner);
            }
            if (tier.roofed)
            {
                roofClutter(c, tier, tp);
                if (kind == "dome" || c.st.domes > 0)
                {
                    double minSide = 1e300;
                    for (size_t e = 0; e < tier.ring.size(); ++e)
                        minSide = std::min(minSide, glm::length(tier.ring[(e + 1) % tier.ring.size()] - tier.ring[e]));
                    const int domes = std::max(1, c.st.domes);
                    for (int d = 0; d < domes; ++d)
                    {
                        Module dm;
                        dm.type = "dome";
                        dm.kind = "dome";
                        dm.path = tp + "/dome" + std::to_string(d);
                        const double r = std::clamp(minSide * (domes > 1 ? 0.18 : 0.28), 120.0, 900.0);
                        Vec2 at = ctr;
                        if (domes > 1)
                        {
                            const Vec2 fwd = glm::length(c.spec.front) > 1e-9 ? glm::normalize(c.spec.front) : Vec2(0, 1);
                            at = ctr + fwd * (minSide * 0.25 * (d == 0 ? 1.0 : -1.0));
                            if (!inside(tier.ring, at))
                                at = ctr;
                        }
                        dm.origin = {at.x, tier.top, at.y};
                        dm.size = {2 * r, r + 60.0, 2 * r};
                        dm.shell = true;
                        const int downer = c.addModule(std::move(dm));
                        dome(c, at, r, tier.top, downer, 60.0);
                    }
                }
            }
        }
        else
            pitchedRoof(c, tier, kind, owner);
    }
}

// Extras --------------------------------------------------------------------------------------------------------------------

/** The front street facade's edge of the base ring, the one facing most along the front. */
int frontEdge(const Ring& ring, const std::vector<int>& sides, Vec2 front)
{
    int best = -1;
    double score = -1e300;
    for (size_t e = 0; e < ring.size(); ++e)
    {
        const double d = glm::dot(outward(ring[e], ring[(e + 1) % ring.size()]), front) + (sides[e] == 0 ? 1.0 : 0.0);
        if (d > score)
        {
            score = d;
            best = int(e);
        }
    }
    return best;
}

void extras(Ctx& c, const TierPlan& base)
{
    const Style& st = c.st;
    const Ring& ring = base.ring;
    const int fe = frontEdge(ring, base.sides, c.spec.front);
    if (fe < 0)
        return;
    const Vec2 a = ring[size_t(fe)], b = ring[(size_t(fe) + 1) % ring.size()];
    const Vec2 nrm = outward(a, b), along = glm::normalize(b - a), mid = 0.5 * (a + b);
    const std::string fp = "t0/" + base.edgeIds[size_t(fe)];

    // Portico: columns in front of the main door with a slab over them.
    if (st.columns > 0)
    {
        const int n = std::clamp(st.columns, 2, 8);
        const double span = std::min(glm::length(b - a) * 0.6, 250.0 * (n - 1));
        const double depth = 280.0;
        const double h = std::min(c.r.wallTop - c.floor0, c.H0 + (c.floors > 1 ? c.H : 0.0));
        for (int k = 0; k < n; ++k)
        {
            const Vec2 q = mid + along * (-span * 0.5 + span * k / (n - 1)) + nrm * depth;
            c.addModule(groundModule({q.x, c.floor0, q.y}, nrm, "column", "column", fp + "/portico/c" + std::to_string(k), {50.0, h, 50.0}));
        }
        // The slab runs from just inside the wall face out past the columns, clear of the roof behind the wall.
        const double slabMid = (depth + 30.0) * 0.5 - 2.0;
        Module slab = groundModule({mid.x + nrm.x * slabMid, c.floor0 + h, mid.y + nrm.y * slabMid}, nrm, "portico", "portico", fp + "/portico",
                                   {span + 120.0, 70.0, depth + 30.0});
        c.addModule(std::move(slab));
        // The porch floor stands on the ground in front of the door, not the building's lowest corner.
        const Vec2 porch = mid + nrm * depth * 0.5;
        const double porchGround = std::min(c.spec.groundAt(porch), c.floor0 - 15.0);
        c.addModule(groundModule({porch.x, porchGround, porch.y}, nrm, "steps", "steps", fp + "/portico/floor",
                                 {span + 160.0, c.floor0 - porchGround, depth + 80.0}));
    }

    // Perimeter wall round the lot, with a gate on the front, and a pool behind the house. Some lots stay open, and the
    // wall's kind (a hedge, breeze blocks) is picked per lot.
    if (st.perimeterWall > 0.0 && c.rnd("site/walled") < st.walledShare)
    {
        std::string wallType = "wall.perimeter";
        {
            double total = 0.0;
            for (const auto& [kind, w] : st.perimeterKinds)
                total += std::max(0.0, w);
            double roll = c.rnd("site/wallKind") * total;
            for (const auto& [kind, w] : st.perimeterKinds)
                if ((roll -= std::max(0.0, w)) < 0.0)
                {
                    wallType = kind.empty() ? "wall.perimeter" : "wall.perimeter." + kind;
                    break;
                }
        }
        // Clear of a portico's columns; never past half the gap to a neighbour, and short of a party line.
        const double off = std::max(std::clamp(std::max(c.spec.setbackFront, c.spec.setbackSide), 250.0, 900.0), st.columns > 0 ? 560.0 : 0.0);
        std::vector<double> in(ring.size(), -off);
        for (size_t e = 0; e < ring.size(); ++e)
        {
            const double clear = e < base.clear.size() ? base.clear[e] : 1e9;
            if (base.sides[e] == 1)
                in[e] = kPartyGap;
            else if (clear < 1e8)
                in[e] = -std::max(0.0, std::min(off, clear * 0.5 - 20.0));
            // On the street side the lot ends at the building's front setback: the wall stands inside it, never in the street.
            if (base.sides[e] == 0 && c.spec.setbackFront > 0.0)
                in[e] = std::max(in[e], -std::max(0.0, c.spec.setbackFront - 25.0));
        }
        // A side whose wall would stand within 2 m of the neighbour's shares one wall with it, on the line halfway between: only
        // the lot facing the positive way builds it, so two walls never run side by side.
        std::vector<char> shared(ring.size(), 0);
        for (size_t e = 0; e < ring.size(); ++e)
        {
            const double clear = e < base.clear.size() ? base.clear[e] : 1e9;
            if (base.sides[e] != 1 && clear < 1e8 && clear - 2.0 * std::min(off, clear * 0.5 - 20.0) < 200.0)
            {
                in[e] = -clear * 0.5;
                const Vec2 nn = outward(ring[e], ring[(e + 1) % ring.size()]);
                shared[e] = nn.x > 1e-6 || (std::abs(nn.x) <= 1e-6 && nn.y > 0.0) ? 1 : 2;
            }
        }
        const Ring wall = edgesMovedIn(ring, in);
        const size_t n = wall.size();
        std::vector<char> drawn(n, 0);
        for (size_t e = 0; e < n; ++e)
            drawn[e] = base.sides[e] != 1 && in[e] <= -30.0 && shared[e] != 2 && glm::length(wall[(e + 1) % n] - wall[e]) >= 50.0;
        // One mitred band round the lot, cut for the gate; each side a shell module rules can swap.
        auto band = [&](size_t e, BandEnd s0, BandEnd s1, const std::string& id) {
            const Vec2 p = wall[e], q = wall[(e + 1) % n];
            // The module covers only this band's stretch of the side, short of a gate cut at either end.
            const double L = glm::length(q - p);
            const Vec2 u = L > 1e-9 ? (q - p) / L : Vec2(1.0, 0.0);
            const Vec2 m2 = p + u * (0.5 * (s0.gap + L - s1.gap));
            const double g = c.spec.groundAt(m2);
            const double low = std::min({g, c.spec.groundAt(p), c.spec.groundAt(q)}) - 20.0, top = g + st.perimeterWall;
            // Pieces each from just under their own lowest ground to the wall's height over their highest: a wall steps down a
            // slope, as block walls are built, instead of one straight piece floating off it. A run is halved while its ground
            // varies more than 20 cm and it is longer than 2.5 m, so flat runs stay whole.
            std::vector<std::pair<double, double>> runs;
            std::function<void(double, double)> split = [&](double b0, double b1) {
                const Vec2 e0 = p + u * b0, e1 = p + u * b1, mid = p + u * (0.5 * (b0 + b1));
                const double h0 = c.spec.groundAt(e0), h1 = c.spec.groundAt(e1), hm = c.spec.groundAt(mid);
                if (b1 - b0 > 250.0 && std::max({h0, h1, hm}) - std::min({h0, h1, hm}) > 20.0)
                {
                    split(b0, 0.5 * (b0 + b1));
                    split(0.5 * (b0 + b1), b1);
                }
                else
                    runs.push_back({b0, b1});
            };
            split(s0.gap, L - s1.gap);
            // A hedge is laid as pieces of about 150 cm, so none is stretched or squashed far from its model's length.
            if (wallType.ends_with(".hedge"))
            {
                std::vector<std::pair<double, double>> pieces;
                for (const auto [b0, b1] : runs)
                {
                    const int k = std::max(1, int(std::lround((b1 - b0) / 150.0)));
                    for (int i = 0; i < k; ++i)
                        pieces.push_back({b0 + (b1 - b0) * i / k, b0 + (b1 - b0) * (i + 1) / k});
                }
                runs = std::move(pieces);
            }
            int owner = -1;
            for (size_t k = 0; k < runs.size(); ++k)
            {
                const auto [b0, b1] = runs[k];
                const Vec2 e0 = p + u * b0, e1 = p + u * b1, mid = 0.5 * (e0 + e1);
                const double h0 = c.spec.groundAt(e0), h1 = c.spec.groundAt(e1), hm = c.spec.groundAt(mid);
                const double base = std::min({h0, h1, hm}) - 10.0, crown = std::max({h0, h1, hm}) + st.perimeterWall;
                Module m = groundModule({mid.x, base, mid.y}, outward(p, q), wallType, "perimeter", k == 0 ? id : id + "/p" + std::to_string(k),
                                        {b1 - b0, crown - base, 30.0});
                m.shell = true;
                // Items are made at the style's wall height: they stretch from it to the piece's.
                m.data = {{"nominalHeight", st.perimeterWall + 10.0}};
                const int added = c.addModule(std::move(m));
                if (k == 0)
                    owner = added;
            }
            ringBand(c.r.shell, wall, e, s0, s1, low, top - 8.0, -15.0, 15.0, MatRender, TrimRender, owner, PartWall, c.cRender, false, false, true);
            ringBand(c.r.shell, wall, e, s0, s1, top - 8.0, top, -18.0, 18.0, MatTrim, TrimCoping, owner, PartParapet, c.cTrim, true, true, true);
        };
        for (size_t e = 0; e < n; ++e)
        {
            if (!drawn[e])
                continue;
            const Vec2 p = wall[e], q = wall[(e + 1) % n];
            const double L = glm::length(q - p);
            const BandEnd start{drawn[(e + n - 1) % n] != 0, 0.0}, end{drawn[(e + 1) % n] != 0, 0.0};
            const std::string id = "site/w" + std::to_string(e);
            if (st.gate && int(e) == fe && L > 600.0)
            {
                const double gw = 420.0;
                // A drive: the opening stays open and a car stands inside it, nose to the street where the yard is deep enough,
                // else along the wall.
                const double yard = -in[e];
                const Vec2 face = outward(p, q), u = (q - p) / L;
                const bool noseOut = yard >= 420.0;
                auto carAt = [&](double centre) { return p + u * centre - face * (noseOut ? std::min(yard * 0.5, 240.0) : yard * 0.5); };
                // The car stands at least 3 m from every ground-floor door and step, at whichever end of the wall allows it.
                auto clear = [&](Vec2 at) {
                    for (const Module& m : c.r.modules)
                        if ((m.type.starts_with("door") || m.type == "steps") && m.origin.y < c.floor0 + 100.0 &&
                            glm::length(Vec2(m.origin.x, m.origin.z) - at) < 300.0)
                            return false;
                    return true;
                };
                double gc = L * 0.5;
                bool drive = false;
                if (c.rnd("site/parking") < st.parking && yard >= 220.0)
                    for (const double centre : {gw * 0.5 + 80.0, L - gw * 0.5 - 80.0})
                        if (clear(carAt(centre)))
                        {
                            gc = centre;
                            drive = true;
                            break;
                        }
                // The walls run up to the gate's posts, a centimetre short so their ends never lie in the posts' faces.
                band(e, start, {false, L - gc + gw * 0.5 + 1.0}, id + "a");
                band(e, {false, gc + gw * 0.5 + 1.0}, end, id + "b");
                const Vec2 gq = p + (q - p) * (gc / L);
                if (drive)
                {
                    const Vec2 at = carAt(gc);
                    c.addModule(groundModule({at.x, c.spec.groundAt(at), at.y}, noseOut ? face : glm::normalize(q - p), "vehicle.car", "car",
                                             "site/car", {150.0, 150.0, 340.0}));
                }
                else
                {
                    Module g = groundModule({gq.x, c.spec.groundAt(gq), gq.y}, face, "gate", "gate", "site/gate", {gw, st.perimeterWall + 40.0, 20.0});
                    c.addModule(std::move(g));
                }
            }
            else
                band(e, start, end, id);
        }
        // A post where the wall turns or ends: straight pieces leave a notch at a bend, and block walls are built with a pier there.
        if (!wallType.ends_with(".hedge"))
            for (size_t v = 0; v < n; ++v)
            {
                const bool before = drawn[(v + n - 1) % n] != 0, after = drawn[v] != 0;
                if (!before && !after)
                    continue;
                // Where this wall meets a side the neighbour walls, the neighbour's wall and post stand there already.
                if (shared[(v + n - 1) % n] == 2 || shared[v] == 2)
                    continue;
                const Vec2 at = wall[v], prev = wall[(v + n - 1) % n], next = wall[(v + 1) % n];
                const Vec2 d0 = glm::normalize(at - prev), d1 = glm::normalize(next - at);
                if (before && after && glm::dot(d0, d1) > std::cos(12.0 * kPi / 180.0))
                    continue;
                Vec2 face = (before ? outward(prev, at) : Vec2(0.0)) + (after ? outward(at, next) : Vec2(0.0));
                face = glm::length(face) > 1e-9 ? glm::normalize(face) : outward(at, next);
                double lo = 1e9, hi = -1e9;
                for (const Vec2 q : {at, at - d0 * 20.0, at + d1 * 20.0})
                {
                    const double h = c.spec.groundAt(q);
                    lo = std::min(lo, h), hi = std::max(hi, h);
                }
                Module m = groundModule({at.x, lo - 10.0, at.y}, face, "wall.post", "perimeter", "site/post" + std::to_string(v),
                                        {30.0, hi + st.perimeterWall - (lo - 10.0), 30.0});
                m.shell = true;
                m.data = {{"nominalHeight", st.perimeterWall + 10.0}};
                c.addModule(std::move(m));
            }
        if (st.pool && off >= 400.0)
        {
            const Vec2 ctr = centroid(ring);
            double depth = 0.0;
            for (const Vec2& q : ring)
                depth = std::max(depth, glm::dot(q - ctr, -c.spec.front));
            const Vec2 at = ctr - glm::normalize(c.spec.front) * (depth + std::min(off * 0.5, 350.0));
            c.addModule(groundModule({at.x, c.spec.groundAt(at), at.y}, c.spec.front, "pool", "pool", "site/pool", {700.0, 0.0, std::min(off * 0.8, 400.0)}));
        }
    }
}

// Foot clutter ----------------------------------------------------------------------------------------------------------

/** Whether a slot of this type keeps the ground in front of it clear (doors, steps, gates) or already stands there. */
/**
 * Props on the ground (clutter, yard junk, potted plants) whose footprint runs into a lot wall, post, gate or hedge are
 * dropped: whatever placed them, nothing stands inside a wall. Hedges count as deep as their leaves reach.
 */
void dropPropsInWalls(Ctx& c)
{
    struct Rect
    {
        Vec2 c, ax[2];
        double e[2];
    };
    auto rectOf = [](const Module& m, double depth) {
        const Vec2 x = glm::normalize(Vec2(m.x.x, m.x.z) + Vec2(1e-12, 0.0)), z = glm::normalize(Vec2(m.z.x, m.z.z) + Vec2(0.0, 1e-12));
        return Rect{{m.origin.x, m.origin.z}, {x, z}, {m.size.x * 0.5, depth * 0.5}};
    };
    auto meet = [](const Rect& a, const Rect& b) {
        for (const Rect* r : {&a, &b})
            for (const Vec2& L : r->ax)
            {
                const double ra = a.e[0] * std::abs(glm::dot(a.ax[0], L)) + a.e[1] * std::abs(glm::dot(a.ax[1], L));
                const double rb = b.e[0] * std::abs(glm::dot(b.ax[0], L)) + b.e[1] * std::abs(glm::dot(b.ax[1], L));
                if (std::abs(glm::dot(b.c - a.c, L)) >= ra + rb)
                    return false;
            }
        return true;
    };
    std::vector<Rect> walls;
    for (const Module& m : c.r.modules)
        if (m.type.starts_with("wall.perimeter") || m.type == "wall.post" || m.type == "gate")
            walls.push_back(rectOf(m, m.type == "wall.perimeter.hedge" ? std::max(m.size.z, 75.0) : m.size.z));
    if (walls.empty())
        return;
    std::erase_if(c.r.modules, [&](const Module& m) {
        if (!m.type.starts_with("prop.") && m.type != "plant.potted")
            return false;
        const Rect r = rectOf(m, m.size.z);
        return std::ranges::any_of(walls, [&](const Rect& w) { return meet(r, w); });
    });
}

bool keepsGroundClear(const std::string& type)
{
    for (const char* p : {"door", "shopfront", "steps", "gate", "stairs", "shutter.rollup", "atm", "phone", "plant.", "prop.", "utility.", "portico", "column", "pool"})
        if (type.starts_with(p))
            return true;
    return false;
}

/**
 * Clutter by the building's condition: small things at the foot of its open walls (prop.clutter.<band>) and, on worse kept
 * lots with room, bigger things further out in the yard (prop.yard.<band>). Clear of doors, steps and each other.
 */
void footClutter(Ctx& c, const TierPlan& base)
{
    if (c.st.footClutter <= 0.0)
        return;
    const double cond = conditionOf(c.spec, c.ed, c.st);
    const std::string band = conditionBand(cond);
    const Ring& ring = base.ring;
    std::vector<Vec2> taken;
    std::vector<std::pair<Vec2, Vec2>> walls; // perimeter walls and gates, as segments
    for (const Module& m : c.r.modules)
    {
        if (keepsGroundClear(m.type) && m.origin.y < c.floor0 + 50.0)
            taken.push_back({m.origin.x, m.origin.z});
        if (m.type.starts_with("wall.perimeter") || m.type == "wall.post" || m.type == "gate")
        {
            const Vec2 o(m.origin.x, m.origin.z), x = glm::normalize(Vec2(m.x.x, m.x.z) + Vec2(1e-12, 0.0));
            walls.push_back({o - x * (m.size.x * 0.5), o + x * (m.size.x * 0.5)});
        }
    }
    auto clearOf = [&](Vec2 p, double r) {
        for (const Vec2& q : taken)
            if (glm::length(p - q) < r)
                return false;
        for (const auto& [w0, w1] : walls)
        {
            const Vec2 d = w1 - w0;
            const double t = std::clamp(glm::dot(p - w0, d) / std::max(glm::dot(d, d), 1e-9), 0.0, 1.0);
            if (glm::length(p - (w0 + d * t)) < r * 0.5 + 30.0)
                return false;
        }
        for (const Vec2& q : c.spec.entrances)
            if (glm::length(p - q) < 180.0)
                return false;
        return true;
    };
    // Items per metre of open wall: one every 20 m or so on a new house, every 3 to 4 m on a derelict one.
    const double perM = c.st.footClutter * (0.05 + 0.3 * std::pow(cond, 1.5));
    const double yardPerM = band == "new" ? 0.0 : c.st.footClutter * 0.04 * (cond - 0.2);
    for (size_t e = 0; e < ring.size(); ++e)
    {
        if (base.sides[e] == 1)
            continue;
        const double clear = e < base.clear.size() ? base.clear[e] : 1e9;
        if (clear < 120.0)
            continue;
        const Vec2 a = ring[e], b = ring[(e + 1) % ring.size()];
        const double L = glm::length(b - a);
        if (L < 200.0)
            continue;
        const Vec2 u = (b - a) / L, out = outward(a, b);
        const std::string ep = "site/clutter" + std::to_string(e);
        auto place = [&](int i, double reach, const char* kind, Vec3 size, const std::string& type, double near) {
            const std::string_view k(kind);
            const std::string id = ep + (k == "yard" ? "/y" : k == "garden" ? "/g" : "/c") + std::to_string(i);
            const double s = 60.0 + c.rnd(id + "/s") * (L - 120.0);
            const Vec2 p = a + u * s + out * reach;
            if (!clearOf(p, near))
                return;
            // Standing things face out or along the wall, by turns.
            const Vec2 facing = c.rnd(id + "/f") < 0.5 ? out : (c.rnd(id + "/g") < 0.5 ? u : -u);
            Module m = groundModule({p.x, c.spec.groundAt(p), p.y}, facing, type, kind, id, size, int(c.rnd(id + "/v") * 8.0));
            // Small things settle on the slope under them (up to 25 degrees); plants and yard pieces stand upright.
            if (k == "clutter")
            {
                constexpr double kStep = 30.0;
                Vec3 n(c.spec.groundAt(p - Vec2(kStep, 0.0)) - c.spec.groundAt(p + Vec2(kStep, 0.0)), 2.0 * kStep,
                       c.spec.groundAt(p - Vec2(0.0, kStep)) - c.spec.groundAt(p + Vec2(0.0, kStep)));
                n = glm::normalize(n);
                if (n.y < std::cos(25.0 * kPi / 180.0))
                    n = glm::normalize(Vec3(n.x, 0.0, n.z) * std::sin(25.0 * kPi / 180.0) / std::max(1e-9, glm::length(Vec3(n.x, 0.0, n.z))) +
                                       Vec3(0.0, std::cos(25.0 * kPi / 180.0), 0.0));
                m.y = n;
                m.x = glm::normalize(glm::cross(m.y, m.z));
                m.z = glm::cross(m.x, m.y);
            }
            c.addModule(std::move(m));
            taken.push_back(p);
        };
        const int n = int(L / 100.0 * perM + c.rnd(ep + "/n"));
        for (int i = 0; i < n; ++i)
            place(i, 65.0 + c.rnd(ep + "/d" + std::to_string(i)) * 15.0, "clutter", {80.0, 80.0, 60.0}, "prop.clutter." + band, 110.0);
        if (clear >= 350.0 && yardPerM > 0.0)
        {
            const int ny = int(L / 100.0 * yardPerM + c.rnd(ep + "/ny"));
            const double far = std::min(clear * 0.4, 260.0);
            for (int i = 0; i < ny; ++i)
                place(i, 120.0 + c.rnd(ep + "/yd" + std::to_string(i)) * std::max(0.0, far - 120.0), "yard", {200.0, 150.0, 150.0},
                      "prop.yard." + band, 220.0);
        }
        // Ivy up the walls of a neglected building, from the ground.
        if (c.st.ivy > 0.0 && cond > 0.45 && L >= 350.0)
        {
            const double chance = c.st.ivy * std::min(1.0, (cond - 0.45) * 2.5);
            for (int i = 0; i < 2; ++i)
                if (c.rnd(ep + "/ivy" + std::to_string(i)) < chance * (i == 0 ? 1.0 : 0.4))
                {
                    const double s = 160.0 + c.rnd(ep + "/ivys" + std::to_string(i)) * (L - 320.0);
                    const Vec2 p = a + u * s;
                    // Never over a door, and never past the eaves.
                    bool byDoor = false;
                    for (const Module& m : c.r.modules)
                        byDoor = byDoor || (m.type.starts_with("door") && glm::length(Vec2(m.origin.x, m.origin.z) - p) < 250.0);
                    const double ground = c.spec.groundAt(p);
                    double h = std::min(380.0, base.top - ground - 30.0);
                    // Below any window, boarded or not, on this stretch of wall; none at all when it sits too low.
                    for (const Module& m : c.r.modules)
                    {
                        const bool opening = m.kind == "window" || m.kind == "boards" || m.type.starts_with("window") ||
                                             m.type.starts_with("shutter") || m.type.starts_with("grille") || m.type == "shopfront";
                        const Vec2 q(m.origin.x, m.origin.z);
                        if (opening && std::abs(glm::dot(q - p, u)) < 170.0 + m.size.x * 0.5 && std::abs(glm::dot(q - a, Vec2(-u.y, u.x))) < 60.0 &&
                            m.origin.y < ground + h)
                            h = std::min(h, m.origin.y - ground - 25.0);
                    }
                    if (byDoor || h < 150.0)
                        continue;
                    const Frame f = frameOf(a, b, 0.0);
                    c.addModule(wallModule(f, s, ground, -1.0, "facade.ivy", "ivy", ep + "/ivy" + std::to_string(i), {300.0, h, 20.0},
                                           int(c.rnd(ep + "/ivyv" + std::to_string(i)) * 4.0)));
                }
        }
        // A garden on a well kept lot with room: a clipped tree here and there among shrubs, more the richer the owner.
        if (clear >= 300.0 && c.st.gardens > 0.0 && cond < 0.55)
        {
            const double gardenPerM = c.st.gardens * 0.03 * (1.0 - cond / 0.55) * (0.6 + 0.4 * double(c.spec.wealth));
            const int ng = int(L / 100.0 * gardenPerM + c.rnd(ep + "/ng"));
            const double far = std::min(clear * 0.45, 300.0);
            for (int i = 0; i < ng; ++i)
            {
                const bool tree = c.rnd(ep + "/gt" + std::to_string(i)) < 0.35;
                place(i, 80.0 + c.rnd(ep + "/gd" + std::to_string(i)) * std::max(0.0, far - 80.0), "garden",
                      tree ? Vec3(250.0, 350.0, 250.0) : Vec3(100.0, 90.0, 100.0), tree ? "plant.garden.tree" : "plant.garden.shrub", tree ? 260.0 : 120.0);
            }
        }
    }
}

// Proxies -------------------------------------------------------------------------------------------------------------------

void proxies(Ctx& c, const std::vector<TierPlan>& tiers)
{
    Result& r = c.r;
    for (const TierPlan& t : tiers)
    {
        for (int pass = 0; pass < 2; ++pass)
        {
            Soup& s = pass == 0 ? r.hlod : r.far;
            const double bottom = pass == 1 ? c.groundLo - 20.0 : t.bottom;
            const double top = t.top;
            const size_t n = t.ring.size();
            for (size_t e = 0; e < n; ++e)
            {
                const Vec2 a = t.ring[e], b = t.ring[(e + 1) % n];
                const double L = glm::length(b - a);
                if (L < 1.0)
                    continue;
                const Frame f = frameOf(a, b, 0.0);
                const glm::vec2 uv[4] = {uvOf(0, bottom, bottom, -1), uvOf(0, top, bottom, -1), uvOf(L, top, bottom, -1), uvOf(L, bottom, bottom, -1)};
                quad(s, f.at(0.0, bottom), kUp * (top - bottom), f.u * L, uv, MatRender, TrimNone, -1, PartWall, -1, c.cRender);
            }
            std::vector<Vec2> pts;
            std::vector<uint32_t> tris;
            triangulateWithHoles(t.ring, pass == 0 ? t.holes : std::vector<Ring>{}, pts, tris);
            for (size_t k = 0; k + 2 < tris.size(); k += 3)
            {
                const Vec2 q[3] = {pts[tris[k]], pts[tris[k + 2]], pts[tris[k + 1]]};
                const Vec3 p[3] = {{q[0].x, top, q[0].y}, {q[1].x, top, q[1].y}, {q[2].x, top, q[2].y}};
                s.poly(p, nullptr, 3, MatRooftop, TrimNone, -1, PartRooftop, -1, c.cRoof);
            }
            if (pass == 1)
                break;
        }
    }
    // HLOD keeps pitched roofs as shapes: copy the roof faces of the shell.
    for (size_t f = 0, off = 0; f < r.shell.sizes.size(); off += r.shell.sizes[f], ++f)
    {
        const int part = r.shell.part[f];
        if (part != PartRoof && part != PartGable && part != PartDome)
            continue;
        r.hlod.poly(r.shell.pts.data() + off, r.shell.uvs.data() + off, r.shell.sizes[f], r.shell.mat[f], TrimNone, -1, part, -1, r.shell.colour[f]);
    }
}

Palette paletteFor(const Ctx& c)
{
    const Style& st = c.st;
    Palette p;
    auto pickIndex = [&](size_t n, uint64_t salt) { return n == 0 ? 0 : int(std::min<double>(double(n) - 1.0, c.rnd(salt) * double(n))); };
    p.renderIndex = pickIndex(st.renders.size(), 11);
    p.trimIndex = pickIndex(st.trims.size(), 12);
    p.roofIndex = pickIndex(st.roofs.size(), 13);
    const float jitter = float(0.94 + c.rnd(14) * 0.12);
    p.render = st.renders[size_t(p.renderIndex)] * jitter;
    p.trim = st.trims[size_t(p.trimIndex)];
    p.roof = st.roofs[size_t(p.roofIndex)];
    p.base = st.bases[size_t(pickIndex(st.bases.size(), 15))];
    // Better kept buildings sit at the clean end of the style's dirt range.
    p.dirt = float(st.dirt.x + (st.dirt.y - st.dirt.x) * (0.75 * conditionOf(c.spec, c.ed, c.st) + 0.25 * c.rnd(16)));
    if (!c.spec.colour.empty())
    {
        p.render = hexColour(c.spec.colour, p.render);
        p.renderIndex = -1;
    }
    if (!c.spec.roofColour.empty())
    {
        p.roof = hexColour(c.spec.roofColour, p.roof);
        p.roofIndex = -1;
    }
    if (c.ed.palette.contains("render") && c.ed.palette["render"].is_string())
    {
        p.render = hexColour(c.ed.palette["render"].get<std::string>(), p.render);
        p.renderIndex = -1;
    }
    if (c.ed.palette.contains("trim") && c.ed.palette["trim"].is_string())
    {
        p.trim = hexColour(c.ed.palette["trim"].get<std::string>(), p.trim);
        p.trimIndex = -1;
    }
    if (c.ed.palette.contains("roof") && c.ed.palette["roof"].is_string())
    {
        p.roof = hexColour(c.ed.palette["roof"].get<std::string>(), p.roof);
        p.roofIndex = -1;
    }
    if (c.ed.palette.contains("dirt") && c.ed.palette["dirt"].is_number())
        p.dirt = c.ed.palette["dirt"].get<float>();
    return p;
}
} // namespace

bool isBusiness(const Spec& s)
{
    static const char* kShops[] = {"shop", "retail", "commercial", "restaurant", "bar", "cafe", "pharmacy", "bank", "supermarket",
                                   "fast_food", "pub", "kiosk", "office", "hotel", "market", "marketplace", "cantina", "nightclub"};
    if (!s.businesses.empty())
        return true;
    for (const char* k : kShops)
        if (s.program == k || s.groundUse == k)
            return true;
    return s.groundUse == "commercial" || s.use == "commercial" || s.use == "mixed";
}

json Palette::toJson() const
{
    return {{"render", colourHex(render)}, {"trim", colourHex(trim)}, {"roof", colourHex(roof)}, {"base", colourHex(base)}, {"dirt", dirt},
            {"renderIndex", renderIndex}, {"trimIndex", trimIndex}, {"roofIndex", roofIndex}};
}

glm::dmat4 Module::frame() const
{
    glm::dmat4 m(1.0);
    m[0] = glm::dvec4(x, 0.0);
    m[1] = glm::dvec4(y, 0.0);
    m[2] = glm::dvec4(z, 0.0);
    m[3] = glm::dvec4(origin, 1.0);
    return m;
}

std::shared_ptr<const Result> generate(const Spec& spec, const Style& style, const Edits& ed, const Options& opts)
{
    LILA_ZONE();
    auto out = std::make_shared<Result>();
    Result& r = *out;
    r.id = spec.id;
    Spec sp = spec;
    if (sp.sides.size() != sp.footprint.size())
        sp.sides.resize(sp.footprint.size(), 0);
    Ctx c{sp, style, ed, r};
    c.key = spec.key ^ (ed.seed ? fnv(std::to_string(*ed.seed)) : 0ull);
    if (ed.floorHeight)
    {
        c.st.floorHeight = std::clamp(*ed.floorHeight, 200.0, 1200.0);
        c.st.groundHeight = std::max(c.st.groundHeight, c.st.floorHeight);
    }
    r.style = style.id;
    if (spec.footprint.size() < 3 || std::abs(signedArea(spec.footprint)) < 1e4)
    {
        r.warnings.push_back("the footprint is smaller than a square metre");
        return out;
    }

    // Ground, floors and heights.
    std::tie(c.groundLo, c.groundHi) = spec.groundRange();
    // Stepping needs to know where the ground is high: only with sampled corners.
    c.slope = spec.sloped();
    c.floor0 = c.groundHi + c.st.plinth;
    const bool given = ed.floors.has_value();
    c.floors = given ? std::clamp(*ed.floors, 1, 120) : std::clamp(spec.floors, c.st.minFloors, c.st.maxFloors);
    c.H0 = c.st.groundHeight;
    c.H = c.st.floorHeight;
    if (!given && c.floors == spec.floors && spec.top > c.floor0 + 200.0 && !ed.floorHeight)
    {
        // Fit the storeys to the envelope's height, within reason, so imported heights hold.
        const bool pitched = spec.roof == "hip" || spec.roof == "gable" || spec.roof == "mansard" || spec.roof == "dome";
        const double wallTop = spec.top - (pitched ? spec.roofHeight : 0.0);
        const double want = wallTop - c.floor0, have = c.H0 + (c.floors - 1) * c.H;
        if (want > 100.0 && have > 1.0)
        {
            const double k = std::clamp(want / have, 0.8, 1.3);
            c.H0 *= k;
            c.H *= k;
        }
    }
    c.business = isBusiness(spec);
    r.enterable = ed.enterable.value_or(c.st.enterable);
    c.glazing = r.enterable ? 10 : 0;
    c.program = interiorProgramFor(spec, style, ed.interior.is_object() ? ed.interior.value("program", std::string()) : std::string());
    r.floors = c.floors;
    r.palette = paletteFor(c);
    c.cRender = glm::vec4(r.palette.render, r.palette.dirt);
    c.cTrim = glm::vec4(r.palette.trim, r.palette.dirt);
    c.cBase = glm::vec4(r.palette.base, r.palette.dirt);
    c.cRoof = glm::vec4(r.palette.roof, r.palette.dirt);
    r.shell.reserve(512);

    std::vector<TierPlan> tiers;
    {
        LILA_ZONE_N("buildings.tiers");
        tiers = planTiers(c);
        for (TierPlan& tier : tiers)
            measureTier(c, tier);
        addTowers(c, tiers);
    }
    if (tiers.empty())
    {
        r.warnings.push_back("no tier could be laid on the footprint");
        return out;
    }
    {
        LILA_ZONE_N("buildings.facades");
        for (size_t t = 0; t < tiers.size(); ++t)
            if (!tiers[t].cap.empty())
                measureTier(c, tiers[t]);
        for (size_t t = 0; t < tiers.size(); ++t)
        {
            const TierPlan& tier = tiers[t];
            for (size_t e = 0; e < tier.ring.size(); ++e)
                emitFacade(c, tier, int(t), e, false, -1, tier.ring, tier.sides[e], tier.edgeIds[e]);
            for (size_t h = 0; h < tier.holes.size(); ++h)
            {
                const Ring hole = cleanRing(tier.holes[h], false);
                for (size_t e = 0; e < hole.size(); ++e)
                    emitFacade(c, tier, int(t), e, true, int(h), hole, 2, "f" + std::to_string(e));
            }
        }
    }
    {
        LILA_ZONE_N("buildings.roofs");
        roofs(c, tiers);
    }
    {
        LILA_ZONE_N("buildings.extras");
        extras(c, tiers.front());
        footClutter(c, tiers.front());
        dropPropsInWalls(c);
    }

    // Floor plates and the core (W4).
    for (size_t t = 0; t < tiers.size(); ++t)
        for (const TierPlan::Floor& fl : tiers[t].floors)
        {
            FloorPlate p;
            p.tier = int(t);
            p.floor = fl.index;
            p.y = fl.y0;
            p.height = fl.y1 - fl.y0;
            p.outline = cleanRing(offsetRing(tiers[t].ring, -c.st.wallThickness));
            p.holes = tiers[t].holes;
            p.ring = tiers[t].ring;
            p.wall = c.st.wallThickness;
            p.tower = !tiers[t].cap.empty();
            r.plates.push_back(std::move(p));
        }
    {
        const Ring& base = tiers.front().ring;
        Vec2 core = centroid(base);
        if (!inside(base, core))
        {
            const Ring in = cleanRing(offsetRing(base, -200.0));
            core = in.size() >= 3 ? centroid(in) : base.front();
        }
        r.core = core;
        r.coreSize = c.floors > 1 ? 450.0 : 0.0;
    }

    if (opts.proxies)
    {
        LILA_ZONE_N("buildings.proxies");
        proxies(c, tiers);
    }

    // Bounds.
    r.lo = Vec3(1e300);
    r.hi = Vec3(-1e300);
    for (const Vec3& p : r.shell.pts)
    {
        r.lo = glm::min(r.lo, p);
        r.hi = glm::max(r.hi, p);
    }
    for (Soup* s : {&r.shell, &r.hlod, &r.far})
        s->shrink();
    r.modules.shrink_to_fit();
    r.bays.shrink_to_fit();
    r.facades.shrink_to_fit();
    r.plates.shrink_to_fit();
    r.openings.shrink_to_fit();
    return out;
}
} // namespace buildings
