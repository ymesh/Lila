// settlementRoadMesh builds road, sidewalk and crosswalk meshes; settlementFurniture places street furniture (through
// the Set Dressing extension's place command when realized); settlementNames names streets and districts;
// settlementLanes and settlementTransit return the lane graph, bus and tram routes and their checks.

#include "Settlement.h"
#include "Streetscape.h"

#include <lila/Command.h>
#include <lila/Deformer.h>
#include <lila/Extension.h>
#include <lila/GeometryNodes.h>
#include <lila/Graph.h>
#include <lila/Log.h>
#include <lila/Mesh.h>
#include <lila/Node.h>
#include <lila/Profile.h>
#include <lila/Slots.h>
#include <lila/Transform.h>

#include <glm/gtc/matrix_transform.hpp>

#include <algorithm>
#include <cctype>
#include <map>
#include <set>
#include <unordered_map>

using namespace lila;

namespace settlement
{
namespace
{
using scene::Graph;
using scene::Node;
using StreetT = ArgType;

/** The slot type a furniture kind fills. */
std::string furnitureSlotType(const std::string& kind)
{
    static const std::map<std::string, std::string> types = {
        {"lamp", "lamp.street"},         {"lantern", "lamp.lantern"},        {"tree", "tree.street"},
        {"parkTree", "tree.broadleaf"}, {"yardTree", "tree"},              {"palm", "tree.palm"},
        {"signal", "sign.traffic.signal"}, {"stopSign", "sign.traffic.stop"}, {"yieldSign", "sign.traffic.yield"},
        {"streetSign", "sign.street"},   {"namePlaque", "sign.street.plaque"}, {"bench", "furniture.bench"},
        {"bin", "furniture.bin"},        {"bollard", "furniture.bollard"},   {"hydrant", "furniture.hydrant"},
        {"well", "furniture.well"},      {"stall", "furniture.stall"},       {"cart", "furniture.cart"},
        {"utilityPole", "utility.pole"}, {"guardrail", "road.guardrail"}, {"parkedCar", "vehicle.car"}, {"retainingWall", "lot.retainingWall"}, {"stopMarking", "road.marking.stop"}, {"vendingMachine", "furniture.vending"}, {"phoneBox", "furniture.phoneBox"},
        {"busStop", "furniture.busStop"}, {"manhole", "furniture.manhole"}, {"garbageNet", "furniture.garbageNet"},
        {"coinLocker", "furniture.coinLocker"}, {"koban", "police.koban"}};
    auto it = types.find(kind);
    return it != types.end() ? it->second : "furniture." + kind;
}

/**
 * cm above the ground the overhead wires leave a utility pole: the tops of a pole's lower crossarm insulators. A
 * utility.wire item is laid from there, its cables across it on its local z, which the pole's crossarm (its local x) lines
 * up with.
 */
constexpr double kWireHeight = 1026.0;

/** A utility.wire slot from p0 to p1: +X along the span, scaled so a 100 cm piece reaches. */
slots::Slot wireBetween(const glm::dmat4& world, const std::string& owner, const std::string& root, const std::string& path, glm::dvec3 p0, glm::dvec3 p1)
{
    const glm::dvec3 span = p1 - p0;
    const double len = glm::length(span);
    const glm::dvec3 x = span / len, z = glm::normalize(glm::cross(x, glm::dvec3(0.0, 1.0, 0.0))), y = glm::cross(z, x);
    glm::dmat4 m(1.0);
    m[0] = glm::dvec4(x * (len / 100.0), 0.0);
    m[1] = glm::dvec4(y, 0.0);
    m[2] = glm::dvec4(z, 0.0);
    m[3] = glm::dvec4(p0 + span * 0.5, 1.0);
    slots::Slot s;
    s.id = slots::makeId(owner, path);
    s.type = "utility.wire";
    s.owner = owner;
    s.regions = {root};
    s.tags = {"furniture", "utilityWire"};
    s.transform = world * m;
    return s;
}

/** A utility.wire slot from pole a's top to pole b's. */
slots::Slot wireSlot(const glm::dmat4& world, const std::string& owner, const std::string& root, const FurniturePlacement& a, const FurniturePlacement& b)
{
    return wireBetween(world, owner, root, "wire/" + slots::hex(a.id) + "-" + slots::hex(b.id), a.p + glm::dvec3(0.0, kWireHeight, 0.0),
                       b.p + glm::dvec3(0.0, kWireHeight, 0.0));
}

/**
 * Service drops: a utility.wire.drop from the nearest utility pole within kReach to each building, ending
 * on the side of its footprint nearest the pole, under its eaves.
 */
void addServiceDrops(const glm::dmat4& world, const std::string& root, const Layout& l, const Ground& ground,
                     const std::vector<FurniturePlacement>& placed, std::vector<slots::Slot>& out)
{
    constexpr double kReach = 2500.0, kDropBelow = 80.0;
    // Poles binned on a grid of the reach, so each building looks at the few round it.
    std::unordered_map<int64_t, std::vector<const FurniturePlacement*>> poles;
    auto cellOf = [](double v) { return int64_t(std::floor(v / kReach)); };
    auto binKey = [](int64_t x, int64_t z) { return (x << 32) ^ (z & 0xFFFFFFFFll); };
    for (const FurniturePlacement& p : placed)
        if (p.kind == "utilityPole")
            poles[binKey(cellOf(p.p.x), cellOf(p.p.z))].push_back(&p);
    if (poles.empty())
        return;
    auto closest = [](Vec2 q, Vec2 a, Vec2 b) {
        const Vec2 d = b - a;
        const double len2 = glm::dot(d, d);
        return len2 > 1e-9 ? a + d * std::clamp(glm::dot(q - a, d) / len2, 0.0, 1.0) : a;
    };
    // The point of the footprint nearest q.
    auto wallNear = [&](const std::vector<Vec2>& pts, Vec2 q) {
        Vec2 best = pts[0];
        for (size_t k = 0; k < pts.size(); ++k)
            if (const Vec2 c = closest(q, pts[k], pts[(k + 1) % pts.size()]); glm::length(c - q) < glm::length(best - q))
                best = c;
        return best;
    };
    for (const Envelope& env : l.envelopes)
    {
        const std::vector<Vec2>& pts = env.footprint.pts;
        if (pts.size() < 3 || env.height <= 0.0)
            continue;
        const FurniturePlacement* pole = nullptr;
        Vec2 wall(0.0);
        double best = kReach;
        Vec2 lo(1e300), hi(-1e300);
        for (const Vec2& q : pts)
            lo = glm::min(lo, q), hi = glm::max(hi, q);
        for (int64_t x = cellOf(lo.x) - 1; x <= cellOf(hi.x) + 1; ++x)
            for (int64_t z = cellOf(lo.y) - 1; z <= cellOf(hi.y) + 1; ++z)
                if (const auto it = poles.find(binKey(x, z)); it != poles.end())
                    for (const FurniturePlacement* p : it->second)
                    {
                        const Vec2 at(p->p.x, p->p.z);
                        if (const Vec2 w = wallNear(pts, at); glm::length(w - at) < best)
                            best = glm::length(w - at), pole = p, wall = w;
                    }
        if (!pole)
            continue;
        const Vec2 at(pole->p.x, pole->p.z);
        const Vec2 out2 = glm::length(at - wall) > 1.0 ? glm::normalize(at - wall) : env.front;
        // 5 m over the ground at that wall, not over the building's lowest corner: on a slope that side can stand metres higher.
        const double y = std::min(env.top - 40.0, std::max(env.ground, ground.surfaceHeight(wall)) + 500.0);
        const glm::dvec3 p0 = pole->p + glm::dvec3(0.0, kWireHeight - kDropBelow, 0.0), p1(wall.x + out2.x * 8.0, y, wall.y + out2.y * 8.0);
        slots::Slot s = wireBetween(world, root + "/drops", root, "drop/" + slots::hex(pole->id) + "-" + slots::hex(env.key), p0, p1);
        s.type = "utility.wire.drop";
        s.tags.push_back("serviceDrop");
        out.push_back(std::move(s));
    }
}

/**
 * Wires between neighbouring utility poles of each street, as utility.wire slots (see wireSlot). Poles further apart than
 * kMaxSpan get none. The pole at each end of a street's line also wires to the nearest pole of another street, so the lines
 * carry on across junctions.
 */
void addWireSpans(const glm::dmat4& world, const std::string& root, const std::vector<FurniturePlacement>& placed, std::vector<slots::Slot>& out)
{
    constexpr double kMaxSpan = 6000.0, kAcross = 3500.0;
    std::set<std::pair<uint64_t, uint64_t>> wired;
    std::vector<const FurniturePlacement*> ends;
    std::map<uint64_t, std::vector<const FurniturePlacement*>> byStreet;
    for (const FurniturePlacement& p : placed)
        if (p.kind == "utilityPole" && p.street)
            byStreet[p.street].push_back(&p);
    for (auto& [street, poles] : byStreet)
    {
        if (poles.size() < 2)
            continue;
        // In order along the street: by projection on the line through its two furthest-apart poles.
        const glm::dvec3 a = poles.front()->p;
        const FurniturePlacement* far = *std::max_element(poles.begin(), poles.end(), [&](auto* x, auto* y) { return glm::length(x->p - a) < glm::length(y->p - a); });
        const glm::dvec3 dir = far->p - a;
        std::sort(poles.begin(), poles.end(), [&](auto* x, auto* y) { return glm::dot(x->p - a, dir) < glm::dot(y->p - a, dir); });
        const std::string owner = root + "/street/" + slots::hex(street);
        for (size_t k = 0; k + 1 < poles.size(); ++k)
        {
            const double len = glm::length(poles[k + 1]->p - poles[k]->p);
            if (len < 100.0 || len > kMaxSpan)
                continue;
            out.push_back(wireSlot(world, owner, root, *poles[k], *poles[k + 1]));
            wired.insert(std::minmax(poles[k]->id, poles[k + 1]->id));
        }
        ends.push_back(poles.front());
        ends.push_back(poles.back());
    }
    for (auto& [street, poles] : byStreet)
        if (poles.size() == 1)
            ends.push_back(poles.front());
    for (const FurniturePlacement* e : ends)
    {
        const FurniturePlacement* best = nullptr;
        double bestD = kAcross;
        for (const auto& [street, poles] : byStreet)
            if (street != e->street)
                for (const FurniturePlacement* q : poles)
                    if (const double d = glm::length(q->p - e->p); d < bestD && d >= 100.0)
                        bestD = d, best = q;
        if (best && wired.insert(std::minmax(e->id, best->id)).second)
            out.push_back(wireSlot(world, root + "/junctions", root, *e, *best));
    }
}

/**
 * Turns each utility pole so its crossarms (local x) run across the wires it carries: x along the wire's own z, so every
 * cable meets its insulator. A pole between two spans takes their mean direction; one with no wires keeps its heading.
 */
void turnPolesAcrossWires(std::vector<slots::Slot>& out)
{
    std::unordered_map<std::string, glm::dvec3> along;
    std::vector<size_t> poles;
    for (size_t k = 0; k < out.size(); ++k)
        if (out[k].type == "utility.pole")
            poles.push_back(k);
    auto poleNear = [&](const glm::dvec3& q) -> slots::Slot* {
        for (size_t k : poles)
            if (const glm::dvec3 p(out[k].transform[3]); glm::length(glm::dvec2(p.x - q.x, p.z - q.z)) < 1.0)
                return &out[k];
        return nullptr;
    };
    for (const slots::Slot& w : out)
    {
        if (w.type != "utility.wire")
            continue;
        const glm::dvec3 span = glm::dvec3(w.transform[0]) * 100.0, mid(w.transform[3]);
        const glm::dvec3 d = glm::normalize(glm::dvec3(span.x, 0.0, span.z));
        for (const glm::dvec3& end : {mid - span * 0.5, mid + span * 0.5})
            if (slots::Slot* p = poleNear(end))
            {
                glm::dvec3& sum = along.try_emplace(p->id, glm::dvec3(0.0)).first->second;
                sum += glm::dot(sum, d) < 0.0 ? -d : d;
            }
    }
    for (size_t k : poles)
    {
        slots::Slot& p = out[k];
        const auto it = along.find(p.id);
        if (it == along.end() || glm::length(it->second) < 1e-9)
            continue;
        const glm::dvec3 d = glm::normalize(it->second), across = glm::normalize(glm::cross(d, glm::dvec3(0.0, 1.0, 0.0)));
        const glm::dvec3 up = glm::normalize(glm::dvec3(p.transform[1]));
        const double sx = glm::length(glm::dvec3(p.transform[0])), sz = glm::length(glm::dvec3(p.transform[2]));
        p.transform[0] = glm::dvec4(across * sx, 0.0);
        p.transform[2] = glm::dvec4(glm::normalize(glm::cross(across, up)) * sz, 0.0);
    }
}

/**
 * Writes the placements as slots into <mesh>_FurnitureSlots under the settlement mesh: ids are the owner (the street, or
 * the settlement's junctions or squares) plus kind and the placement's stable id, so slot rules and overrides outlive
 * regenerating. Returns writeSet's stats.
 */
json writeFurnitureSlots(Graph& g, const Rebuilt& r, const std::vector<FurniturePlacement>& placed, const json& edits, const json& assets)
{
    Node* mesh = g.find(r.mesh);
    if (!mesh)
        return nullptr;
    const glm::dmat4 world = std::get<glm::dmat4>(g.value({mesh->id(), scene::Transform::kWorldMatrix}));
    const std::string root = "settlement:" + mesh->name();
    std::vector<slots::Slot> out;
    out.reserve(placed.size());
    for (const FurniturePlacement& p : placed)
    {
        slots::Slot s;
        const std::string owner = p.street ? root + "/street/" + slots::hex(p.street) : p.junction >= 0 ? root + "/junctions" : root + "/squares";
        s.id = slots::makeId(owner, p.kind + "/" + slots::hex(p.id));
        s.type = furnitureSlotType(p.kind);
        s.owner = owner;
        s.regions = {root, "profile:" + p.profile};
        s.tags = {"furniture", p.kind};
        // Kinds the game's systems look up: witnesses run to a phone or a koban, missions stash in lockers.
        if (p.kind == "phoneBox")
            s.tags.push_back("payphone");
        if (p.kind == "phoneBox" || p.kind == "koban" || p.kind == "coinLocker")
            s.tags.push_back("gameplay");
        s.transform = world * glm::translate(glm::dmat4(1.0), p.p) * glm::rotate(glm::dmat4(1.0), glm::radians(p.heading), glm::dvec3(0, 1, 0)) *
                      glm::scale(glm::dmat4(1.0), p.scale);
        s.payload.unrealMesh = furnitureAsset(edits, p.kind);
        if (assets.is_object() && assets.contains(p.kind) && assets[p.kind].is_string())
            s.payload.item = assets[p.kind].get<std::string>();
        out.push_back(std::move(s));
    }
    addWireSpans(world, root, placed, out);
    addServiceDrops(world, root, r.layout, r.ground, placed, out);
    turnPolesAcrossWires(out);
    return slots::writeSet(g, mesh->name() + "_FurnitureSlots", mesh->id(), out, "settlementFurniture");
}

std::string settlementOf(const Args& a, const char* cmd)
{
    const std::vector<std::string> names = a.objects();
    if (names.size() != 1)
        throw CommandError(std::string(cmd) + ": give one settlement");
    return names[0];
}

json pointJson(const glm::dvec3& p) { return json::array({p.x, p.y, p.z}); }

std::string streetBaseName(const Rebuilt& r)
{
    const std::string& path = r.mesh.empty() ? r.modifier : r.mesh;
    std::string leaf = path.substr(path.find_last_of('|') == std::string::npos ? 0 : path.find_last_of('|') + 1);
    for (char& c : leaf)
        if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_')
            c = '_';
    return leaf.empty() ? std::string("Settlement") : leaf;
}

/** A new mesh object holding m (face attributes kept). Returns its path. */
std::string meshObject(Graph& g, geo::Mesh m, const std::string& name)
{
    const json made = ops::execute("createMesh", {{"points", json::array()}, {"faces", json::array()}, {"name", name}});
    const std::string path = made.is_string() ? made.get<std::string>() : made.at(0).get<std::string>();
    g.setValue({g.find(path)->id(), scene::MeshNode::kInMesh, -1}, scene::MeshPtr(std::make_shared<geo::Mesh>(std::move(m))));
    return path;
}

/** Terrain roads laid for this settlement's streets ("<settlement>/street/<street id>"), by street id. */
/**
 * Deletes the meshes terrainRoadBuild made for this settlement's streets: built street by street they overlap at every
 * junction, with guardrails across each other, so the settlement's own street meshes replace them.
 */
void removeTerrainBuiltStreets(Graph& g, const std::string& prefix)
{
    json paths = json::array();
    for (scene::NodeId n : g.nodes())
        if (const Node* node = g.node(n))
            if (const int i = node->type().attrIndex("terrainRoad"); i >= 0 && node->as<std::string>(i).rfind(prefix, 0) == 0)
                paths.push_back(g.fullPath(n));
    if (!paths.empty())
        ops::execute("delete", {{"args", paths}});
}

std::map<uint64_t, std::string> terrainStreetRoads(const Rebuilt& r, std::string* why)
{
    std::map<uint64_t, std::string> out;
    const std::string ground = r.values.value("ground", std::string());
    if (ground.empty())
    {
        *why = "flat ground: no terrain";
        return out;
    }
    if (!ops::find("terrainRoads") || !ops::find("terrainRoadBuild"))
    {
        *why = "the Terrain extension (terrainRoads, terrainRoadBuild) is not loaded";
        return out;
    }
    json roads;
    try
    {
        roads = ops::execute("terrainRoads", {{"args", {ground}}});
    }
    catch (const std::exception&)
    {
        *why = "the ground '" + ground + "' is not a terrain";
        return out;
    }
    const std::string prefix = (r.mesh.empty() ? r.modifier : r.mesh) + "/street/";
    const json layers = roads.value("layers", json::object());
    for (const auto& [layer, list] : layers.items())
        for (const json& road : list)
        {
            const std::string id = road.value("id", std::string());
            if (id.rfind(prefix, 0) == 0)
                try
                {
                    out[std::stoull(id.substr(prefix.size()))] = id;
                }
                catch (const std::exception&)
                {
                }
        }
    if (out.empty())
        *why = "the terrain has no roads laid for this settlement's streets (ids " + prefix + "<street id>)";
    return out;
}

std::vector<FlagDef> laneFlags()
{
    return {{"busRoutes", "br", StreetT::Int, int64_t(-1), "Bus routes (each out and back); -1 from the style: none in medieval ones, else one per two districts, at most 4."},
            {"tramRoutes", "tr", StreetT::Int, int64_t(-1), "Tram routes on the arterials' inner lanes; -1: one in cities with arterials."},
            {"busStopSpacing", "bs", StreetT::Float, 40000.0, "cm between bus stops.", {}, {}, 2000.0},
            {"tramStopSpacing", "ts", StreetT::Float, 60000.0, "cm between tram stops.", {}, {}, 2000.0},
            {"lanes", "ln", StreetT::Bool, false, "Also every lane (points, mode, direction, street) and link (movement, phase)."}};
}

TransitOptions transitOptions(const Args& a)
{
    TransitOptions o;
    o.busRoutes = int(a.get<int64_t>("busRoutes", -1));
    o.tramRoutes = int(a.get<int64_t>("tramRoutes", -1));
    o.busStopSpacing = a.get<double>("busStopSpacing", 40000.0);
    o.tramStopSpacing = a.get<double>("tramStopSpacing", 60000.0);
    return o;
}

json namesJson(const Layout& l)
{
    std::map<uint64_t, json> streets;
    for (size_t e = 0; e < l.graph.edges.size(); ++e)
        if (l.graph.isStreet(int(e)))
        {
            const StreetEdge& x = l.graph.edges[e];
            if (!streets.contains(x.street))
                streets[x.street] = {{"id", x.street}, {"name", streetName(l, x.street)}, {"class", className(x.cls)}};
        }
    json s = json::array(), d = json::array();
    for (auto& [id, j] : streets)
        s.push_back(std::move(j));
    for (const District& x : l.districts)
    {
        json outline = json::array();
        for (const Vec2& p : x.outline.pts)
            outline.push_back({p.x, p.y});
        d.push_back({{"id", x.id}, {"name", x.name}, {"areaM2", x.area}, {"center", json::array({x.center.x, x.center.y})}, {"outline", outline}});
    }
    return {{"culture", l.culture}, {"cultures", cultureNames()}, {"streets", s}, {"districts", d}};
}
} // namespace

void registerStreetscapeCommands(ext::Context& ctx)
{
    ctx.registerCommand({
        .name = "settlementRoadMesh",
        .doc = "Builds a settlement's roads as meshes under a group <settlement>_Streetscape, made again on every call. They are the "
               "street geometry the settlement mesh draws, split in two. <name>_Roads has the carriageways, junction patches and "
               "dead-end tracks. <name>_Sidewalks has everything raised by a curb. Both are welded and hard only along creases. "
               "Faces are coloured by surface with the Settlement_ materials. Crosswalk stripes at signalised and stop junctions "
               "go in <name>_Markings. Medieval styles get cobble and packed earth with no kerbs or markings. Face attributes "
               "street, class, path and material.\n\n"
               "On a Terrain, builder='auto' builds streets already laid as terrain roads (ids <settlement>/street/<street id>) "
               "with terrainRoadBuild instead (builder says which was used, and why); the default, own, builds every street here and "
               "removes meshes terrainRoadBuild made for them before. Returns the meshes, areas in m2 (roads, "
               "junctions, sidewalks, curb returns, markings), counts, and crosswalk decal placements.",
        .positionalDoc = "settlement mesh or its modifier",
        .flags = {{"segment", "sg", StreetT::Float, 500.0, "Longest step between cross-sections, cm.", {}, {}, 10.0},
                  {"markings", "mk", StreetT::String, "both", "Crosswalks as mesh stripes, decal placements (returned), both or none.",
                   {"both", "mesh", "decals", "none"}},
                  {"surface", "sf", StreetT::String, "auto", "Paving for every road. auto picks it from the style and class.", {"auto", "asphalt", "cobble", "earth", "paving"}},
                  {"builder", "bd", StreetT::String, "own", "own builds every street here, with its junctions, sidewalks and markings. auto uses terrainRoadBuild for streets laid as terrain roads and builds the rest here.",
                   {"auto", "own"}},
                  {"name", "n", StreetT::String, nullptr, "Base name of the meshes (default the settlement's)."}},
        .run = [](const Args& a) -> json {
            LILA_ZONE();

            const char* cmd = "settlementRoadMesh";
            Graph& g = Graph::current();
            const Rebuilt r = rebuildSettlement(g, settlementOf(a, cmd), cmd);
            RoadMeshOptions o;
            o.segment = a.get<double>("segment", 500.0);
            // Stripes and decals sit on the street mesh's carriageway, which stands kRoadTop over the ground.
            o.lift = kRoadTop + 1.0;
            const std::string markings = a.get<std::string>("markings", "both");
            o.markings = markings == "both" || markings == "mesh";
            if (const std::string surface = a.get<std::string>("surface", "auto"); surface != "auto")
            {
                if (!parseSurface(surface, &o.surface))
                    throw CommandError(std::string(cmd) + ": unknown surface '" + surface + "'");
                o.forceSurface = true;
            }
            RoadNetwork net = roadNetwork(r.layout, r.ground);
            json out = json::object();
            std::string why;
            std::map<uint64_t, std::string> terrainRoads;
            if (a.get<std::string>("builder", "own") == "auto")
                terrainRoads = terrainStreetRoads(r, &why);
            else
            {
                why = "builder='own'";
                removeTerrainBuiltStreets(g, (r.mesh.empty() ? r.modifier : r.mesh) + "/street/");
            }
            if (!terrainRoads.empty())
            {
                json ids = json::array();
                for (const auto& [street, id] : terrainRoads)
                    ids.push_back(id);
                out["terrainBuilt"] = ops::execute("terrainRoadBuild", {{"args", {r.values.value("ground", std::string())}}, {"ids", ids}});
                // The rest keep their junctions, renumbered; crosswalks and phases name ends by index, so they go.
                std::vector<int> remap(net.lines.size(), -1);
                std::vector<StreetLine> kept;
                for (size_t k = 0; k < net.lines.size(); ++k)
                    if (!terrainRoads.contains(net.lines[k].street))
                    {
                        remap[k] = int(kept.size());
                        kept.push_back(net.lines[k]);
                    }
                for (Junction& j : net.junctions)
                {
                    std::erase_if(j.ends, [&](const RoadEnd& e) { return remap[size_t(e.line)] < 0; });
                    for (RoadEnd& e : j.ends)
                        e.line = remap[size_t(e.line)];
                    j.crosswalks.clear();
                    j.phases.clear();
                    j.walks.clear();
                }
                net.lines = std::move(kept);
                net.parking.clear();
            }
            out["builder"] = terrainRoads.empty() ? "own" : net.lines.empty() ? "terrain" : "mixed";
            out["builderNote"] = terrainRoads.empty() ? "settlement mesher: " + why
                                                      : std::to_string(terrainRoads.size()) + " streets built by terrainRoadBuild, the rest here";
            if (!terrainRoads.empty() && !net.lines.empty())
                log::warn("{}: {} streets built by terrainRoadBuild. Junctions they meet are patched here without crosswalks", cmd, terrainRoads.size());

            std::set<uint64_t> skip;
            for (const auto& [street, id] : terrainRoads)
                skip.insert(street);
            // Street materials: Settlement_Asphalt 0, _Dirt 2, _Paving 3.
            const int forced = !o.forceSurface ? -1 : o.surface == Surface::Asphalt ? 0 : o.surface == Surface::Earth ? 2 : 3;
            StreetMeshes sm = streetMeshes(r.layout, r.ground, o.segment, skip, forced);
            o.trims = &sm.trims;
            o.carriageHalf = &sm.carriageHalf;
            o.onCarriageway = overTopFaces(sm.roads);
            RoadMeshes m = roadMeshes(r.layout, net, r.ground, o);
            const std::string base = a.get<std::string>("name", streetBaseName(r));
            // The workspace's naming policy may have stored the last group under another spelling.
            const std::string groupName = base + "_Streetscape";
            Node* old = g.find(groupName);
            if (!old)
                if (const scene::NodeType* transform = scene::types::find("transform"))
                    old = g.find(g.namingPolicy().conform(*transform, groupName));
            if (old)
                ops::execute("delete", {{"args", {old->path()}}});
            json children = json::array();
            ensureSettlementMaterials(g);
            const size_t roadFaces = sm.roads.numFaces(), walkFaces = sm.sidewalks.numFaces(), markFaces = m.markings.numFaces();
            children.push_back(meshObject(g, std::move(sm.roads), base + "_Roads"));
            children.push_back(meshObject(g, std::move(sm.sidewalks), base + "_Sidewalks"));
            if (markFaces > 0)
                children.push_back(meshObject(g, std::move(m.markings), base + "_Markings"));
            const json group = ops::execute("group", {{"args", children}, {"name", groupName}});
            json decals = json::array();
            if (markings == "both" || markings == "decals")
                for (const DecalPlacement& d : m.crosswalks)
                    decals.push_back({{"point", pointJson(d.p)}, {"width", d.width}, {"depth", d.depth}, {"heading", d.heading}, {"junction", d.junction}});
            out["group"] = group;
            out["meshes"] = children;
            out["faces"] = {{"roads", roadFaces}, {"sidewalks", walkFaces}, {"markings", markFaces}};
            out["areaM2"] = {{"roads", m.roadArea}, {"junctions", m.junctionArea}, {"sidewalks", m.sidewalkArea},
                             {"curbReturns", m.curbReturnArea}, {"markings", m.markingArea}};
            out["roads"] = net.lines.size();
            out["junctions"] = net.junctions.size();
            out["curbReturns"] = m.curbReturns;
            out["crosswalks"] = decals;
            out["medieval"] = medievalStyle(r.layout);
            return out;
        },
        .examples = {"r = settlementRoadMesh('Settlement')\nr['areaM2']['roads'], r['curbReturns']",
                     "settlementRoadMesh('Village', surface='cobble', markings='none')"},
    });

    ctx.registerCommand({
        .name = "settlementFurniture",
        .doc = "Places street furniture. Every road gets its road profile's set (lamps, street trees, benches, bins, "
               "hydrants, or lanterns in medieval styles). Signals go on each approach of signalised junctions, stop and yield "
               "signs by junction control, and a street-name sign at each junction. Medieval squares get a well, market "
               "stalls and carts. Modern squares get benches and trees, with bollards along the main streets. Trees go in parks (the "
               "park set, parkTree on a grid of its spacing) and behind houses (the yard set, yardTree, more often the wider the "
               "house is against its spacing). A vacant set fills lots with no building: each lot takes one of its rules (gravel "
               "parking, a vegetable plot, weeds) on a grid square to its street side, spacing across and minWidth deep; a rule with where back goes only on open "
               "lots, which are bare ground. A junction set with a curveMirror "
               "rule puts a curve mirror across each unsignalled T-junction from the street ending there, and a stopMarking rule paints "
               "the stop word before each stop line. A guardrail rule in a "
               "road profile's set rails its edges where the ground falls away, one segment per spacing. A retaining set's rule puts "
               "retaining walls on lot street sides that stand above the street (minWidth cm, 80 by default). Every "
               "placement has a stable id that unrelated edits don't change.\n\n"
               "Use sets= to replace a profile's rules, as {profile: [{kind, spacing, where, sides, minWidth}]}. In it, "
               "where is kerb, back, verge, median or edge and sides is both, alternate, right or left. With realize=True it places "
               "a Set Dressing library asset for each kind in assets= (lamp defaults to Road/StreetLight) through its place "
               "command. Kinds without an asset are listed in missingAssets. With store=True the settlement stores sets=. Use "
               "engineAssets= to name the engine asset per kind (default /Game/Settlement/Furniture/SM_<Kind>). The layout's "
               "placements, which exports and Send to Unreal read, use both. Returns counts by kind and by profile, the "
               "sets used and the placements.",
        .positionalDoc = "settlement mesh or its modifier",
        .flags = {{"sets", "st", StreetT::Any, nullptr, "Furniture rules per road profile, over the built-in ones."},
                  {"kinds", "k", StreetT::List, nullptr, "Only these kinds."},
                  {"realize", "rz", StreetT::Bool, false, "Place library assets in the scene (needs the Set Dressing extension)."},
                  {"assets", "as", StreetT::Any, nullptr, "{kind: library asset id} for realize."},
                  {"limit", "lm", StreetT::Int, int64_t(2000), "Most placements returned in the list (counts cover all).", {}, {}, 0.0},
                  {"store", "sr", StreetT::Bool, false, "Keep sets= with the settlement, so its placements (exports, Send to Unreal) use them."},
                  {"engineAssets", "ea", StreetT::Any, nullptr, "{kind: engine asset path} the settlement's placements use. The settlement stores it."},
                  {"slots", "sl", StreetT::Bool, true,
                   "Write the placements as slots (<mesh>_FurnitureSlots, not with kinds=). The viewport draws them and slot rules swap them (lamp.street, "
                   "tree.street, sign.street, sign.traffic, furniture.*)."}},
        .run = [](const Args& a) -> json {
            LILA_ZONE();

            const char* cmd = "settlementFurniture";
            Graph& g = Graph::current();
            const std::string target = settlementOf(a, cmd);
            Rebuilt r = rebuildSettlement(g, target, cmd);
            const bool medieval = medievalStyle(r.layout);
            std::vector<FurnitureSet> sets;
            json editsUsed;
            try
            {
                const json raw = ops::execute("getAttr", {{"args", {r.modifier + ".edits"}}});
                json edits = parseEdits(raw.is_string() ? raw.get<std::string>() : std::string());
                const bool storeSets = a.get<bool>("store", false) && a.has("sets");
                if (storeSets || a.has("engineAssets"))
                {
                    if (a.has("engineAssets") && !a.flags["engineAssets"].is_object())
                        throw std::runtime_error("engineAssets is {kind: asset path}");
                    applyFurnitureJson(furnitureSets(medieval), a.flags.value("sets", json()));
                    json& f = edits["furniture"];
                    if (!f.is_object())
                        f = json::object();
                    if (storeSets)
                        f["sets"] = a.flags["sets"];
                    if (a.has("engineAssets"))
                        f["assets"] = a.flags["engineAssets"];
                    ops::execute("setAttr", {{"args", {r.modifier + ".edits", edits.dump()}}});
                    r = rebuildSettlement(g, target, cmd);
                }
                sets = applyFurnitureJson(furnitureSetsFor(r.layout, edits), a.flags.value("sets", json()));
                editsUsed = edits;
            }
            catch (const std::runtime_error& e)
            {
                throw CommandError(std::string(cmd) + ": " + e.what());
            }
            const RoadNetwork net = roadNetwork(r.layout, r.ground);
            std::vector<FurniturePlacement> placed = placeFurniture(r.layout, net, r.ground, sets);
            if (a.has("kinds"))
            {
                std::set<std::string> keep;
                for (const json& k : a.flags["kinds"])
                    keep.insert(k.get<std::string>());
                std::erase_if(placed, [&](const FurniturePlacement& p) { return !keep.contains(p.kind); });
            }
            json byKind = json::object(), byProfile = json::object(), list = json::array();
            const size_t limit = size_t(std::max<int64_t>(0, a.get<int64_t>("limit", 2000)));
            for (const FurniturePlacement& p : placed)
            {
                byKind[p.kind] = byKind.value(p.kind, 0) + 1;
                json& prof = byProfile[p.profile];
                if (prof.is_null())
                    prof = json::object();
                prof[p.kind] = prof.value(p.kind, 0) + 1;
                if (list.size() < limit)
                {
                    json j = {{"id", p.id}, {"kind", p.kind}, {"point", pointJson(p.p)}, {"heading", p.heading}, {"profile", p.profile}};
                    if (p.street)
                        j["street"] = p.street;
                    if (p.junction >= 0)
                        j["junction"] = p.junction;
                    if (p.block >= 0)
                        j["block"] = p.block;
                    list.push_back(std::move(j));
                }
            }
            json setsJson = json::object();
            for (const FurnitureSet& s : sets)
                setsJson[s.profile] = toJson(s);
            json out = {{"count", placed.size()}, {"byKind", byKind}, {"byProfile", byProfile}, {"sets", setsJson},
                        {"medieval", medieval}, {"placements", list}, {"layoutPlacements", r.layout.placements.size()}};
            // A kinds= run lists a subset; the slot set keeps the full run.
            if (a.get<bool>("slots", true) && !a.has("kinds"))
                out["slots"] = writeFurnitureSlots(g, r, placed, editsUsed, a.flags.value("assets", json()));
            if (a.get<bool>("realize", false))
            {
                if (!ops::find("place"))
                    throw CommandError(std::string(cmd) + ": realize needs the place command. Load the Set Dressing (Stagehand) extension");
                json assets = {{"lamp", "Road/StreetLight"}};
                if (a.has("assets"))
                {
                    if (!a.flags["assets"].is_object())
                        throw CommandError(std::string(cmd) + ": assets is {kind: asset id}");
                    assets.update(a.flags["assets"]);
                }
                std::set<std::string> missing;
                json roots = json::array();
                std::map<std::string, std::string> failed;
                for (const FurniturePlacement& p : placed)
                {
                    if (!assets.contains(p.kind) || !assets[p.kind].is_string())
                    {
                        missing.insert(p.kind);
                        continue;
                    }
                    if (failed.contains(p.kind))
                        continue;
                    try
                    {
                        const json made = ops::execute("place", {{"args", {assets[p.kind]}}, {"at", pointJson(p.p)}, {"snap", false}, {"rotate", p.heading}});
                        if (made.is_array() && !made.empty())
                            roots.push_back(made[0].value("root", made[0].value("name", json())));
                    }
                    catch (const std::exception& e)
                    {
                        failed[p.kind] = e.what();
                    }
                }
                out["placed"] = roots.size();
                out["missingAssets"] = missing;
                out["failedAssets"] = failed;
                if (!missing.empty())
                    log::warn("{}: no library asset for {} kinds (assets= names them), so their placements are data only", cmd, missing.size());
            }
            return out;
        },
        .examples = {"f = settlementFurniture('Settlement')\nf['byKind']['lamp'], f['byProfile']['avenue']",
                     "settlementFurniture('Settlement', sets={'street': [{'kind': 'lamp', 'spacing': 2500, 'sides': 'both'}]}, kinds=['lamp'])",
                     "settlementFurniture('Settlement', realize=True, assets={'bench': 'Street/Bench'})"},
    });

    ctx.registerCommand({
        .name = "settlementNames",
        .doc = "Street and district names. Every street through its junctions has one name, stable by the ids of the "
               "streets in it. Naming cultures are oldEnglish, latin, french, spanish, usGrid with numbered streets and avenues, "
               "or sector codes. Districts are the quarters between arterials. Use culture= to set the settlement's "
               "culture (default from its style). district= with name= renames a district. Street names change with "
               "settlementEditStreet(name=). Names save with the scene and go out in settlementExport. Returns the culture, "
               "every street's name by stable id and the districts (id, name, area, center, outline in cm).",
        .positionalDoc = "settlement mesh or its modifier",
        .flags = {{"culture", "cu", StreetT::String, nullptr, "Naming culture (namingCultures). Leave empty for the style's."},
                  {"district", "d", StreetT::Int, nullptr, "A district's id, with name=."},
                  {"name", "n", StreetT::String, nullptr, "The district's new name. Empty goes back to the culture's."}},
        .run = [](const Args& a) -> json {
            LILA_ZONE();

            const char* cmd = "settlementNames";
            Graph& g = Graph::current();
            const std::string target = settlementOf(a, cmd);
            Rebuilt r = rebuildSettlement(g, target, cmd);
            if (a.has("culture") || a.has("district"))
            {
                const json raw = ops::execute("getAttr", {{"args", {r.modifier + ".edits"}}});
                json edits;
                try
                {
                    edits = parseEdits(raw.is_string() ? raw.get<std::string>() : std::string());
                }
                catch (const std::exception& e)
                {
                    throw CommandError(std::string(cmd) + ": " + e.what());
                }
                json& naming = edits["naming"];
                if (!naming.is_object())
                    naming = json::object();
                if (a.has("culture"))
                {
                    const std::string c = a.get<std::string>("culture");
                    const std::vector<std::string> known = cultureNames();
                    if (!c.empty() && std::ranges::find(known, c) == known.end())
                        throw CommandError(std::string(cmd) + ": unknown culture '" + c + "'");
                    naming["culture"] = c;
                }
                if (a.has("district"))
                {
                    if (!a.has("name"))
                        throw CommandError(std::string(cmd) + ": district= needs name=");
                    const uint64_t id = uint64_t(a.get<int64_t>("district"));
                    if (std::ranges::find_if(r.layout.districts, [&](const District& d) { return d.id == id; }) == r.layout.districts.end())
                        throw CommandError(std::string(cmd) + ": no district with id " + std::to_string(id));
                    json& districts = naming["districts"];
                    if (!districts.is_object())
                        districts = json::object();
                    if (a.get<std::string>("name").empty())
                        districts.erase(std::to_string(id));
                    else
                        districts[std::to_string(id)] = a.get<std::string>("name");
                }
                ops::execute("setAttr", {{"args", {r.modifier + ".edits", edits.dump()}}});
                r = rebuildSettlement(g, target, cmd);
            }
            return namesJson(r.layout);
        },
        .examples = {"settlementNames('Settlement', culture='french')['streets'][0]['name']",
                     "d = settlementNames('Settlement')['districts'][0]['id']\nsettlementNames('Settlement', district=d, name='Old Town')"},
    });

    ctx.registerCommand({
        .name = "settlementLanes",
        .doc = "Returns the lane graph a traffic system reads. It has lanes per road per direction, and pedestrian lanes on "
               "sidewalks and footpaths. Links are the movements junctions allow (through, left, right, U-turns at dead ends, corners, "
               "crosswalks, unmarked crossings) with each signalised movement's phase. Bus and tram routes are included. In checks, "
               "each mode has its strongly connected components, lanes that cannot reach an exit and exits that cannot be reached. "
               "It also lists conflicting greens (protected movements of one phase that cross or merge), unphased approaches and "
               "unreachable transit routes, and is ok when all are empty. Changes nothing.",
        .positionalDoc = "settlement mesh or its modifier",
        .flags = laneFlags(),
        .undoable = false,
        .run = [](const Args& a) -> json {
            LILA_ZONE();

            const char* cmd = "settlementLanes";
            const Rebuilt r = rebuildSettlement(Graph::current(), settlementOf(a, cmd), cmd);
            const RoadNetwork net = roadNetwork(r.layout, r.ground);
            LaneGraph lanes = laneGraph(r.layout, net);
            addTransit(lanes, r.layout, net, transitOptions(a));
            json out = toJson(lanes, a.get<bool>("lanes", false));
            out["checks"] = checkLaneGraph(lanes, net);
            return out;
        },
        .examples = {"c = settlementLanes('Settlement')['checks']\nc['ok'], c['modes']['vehicle']['components']"},
    });

    ctx.registerCommand({
        .name = "settlementTransit",
        .doc = "Bus and tram routes through the lane graph. Buses run along arterials and collectors, and trams on the arterials' "
               "inner lanes. Each route goes between two districts across the centre and back. Its stops are placed by "
               "spacing and named by their street. Each route says whether it is reachable (every lane leads to the next, and its far end leads "
               "back to the start) and notes any fallback (a bus route that had to use minor streets). Changes nothing.",
        .positionalDoc = "settlement mesh or its modifier",
        .flags = laneFlags(),
        .undoable = false,
        .run = [](const Args& a) -> json {
            LILA_ZONE();

            const char* cmd = "settlementTransit";
            const Rebuilt r = rebuildSettlement(Graph::current(), settlementOf(a, cmd), cmd);
            const RoadNetwork net = roadNetwork(r.layout, r.ground);
            LaneGraph lanes = laneGraph(r.layout, net);
            addTransit(lanes, r.layout, net, transitOptions(a));
            const json all = toJson(lanes, false);
            size_t stops = 0;
            for (const TransitRoute& t : lanes.routes)
                stops += t.stops.size();
            return {{"routes", all["routes"]}, {"stops", stops}, {"unreachable", checkLaneGraph(lanes, net)["unreachableRoutes"]}};
        },
        .examples = {"t = settlementTransit('Settlement', busRoutes=2, tramRoutes=1)\n[(r['name'], len(r['stops'])) for r in t['routes']]"},
    });
}
} // namespace settlement
