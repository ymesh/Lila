// Settlement streetscape: road and sidewalk meshes, furniture per road profile, street and district names, the lane
// graph's checks and transit routes.

#include "TestUtil.h"
#include "SettlementCore.h"
#include "Streetscape.h"

#include "extensions/ExtensionManager.h"
#include "gn/NodeLib.h"
#include "ops/Command.h"
#include "scene/Graph.h"

#include <doctest/doctest.h>

#include <cmath>
#include <filesystem>
#include <fstream>
#include <map>
#include <random>
#include <set>

using namespace lila;
using namespace settlement;
using namespace settlementtest;

namespace
{
Options styled(const char* name, bool blocks = true)
{
    Options o;
    REQUIRE(builtinProfile(name, &o.profile));
    o.blocks = blocks;
    return o;
}

double lengthXZ(const std::vector<glm::dvec3>& pts)
{
    double len = 0.0;
    for (size_t k = 0; k + 1 < pts.size(); ++k)
        len += glm::length(glm::dvec2(pts[k + 1].x - pts[k].x, pts[k + 1].z - pts[k].z));
    return len;
}

std::vector<int32_t> faceInts(const geo::Mesh& m, const char* name)
{
    std::span<const int32_t> v = m.faceAttrs().get<int32_t>(name);
    return {v.begin(), v.end()};
}

std::map<uint64_t, std::string> namesById(const Layout& l)
{
    std::map<uint64_t, std::string> out;
    for (size_t e = 0; e < l.graph.edges.size(); ++e)
        if (l.graph.isStreet(int(e)))
            out[l.graph.edges[e].street] = streetName(l, l.graph.edges[e].street);
    return out;
}
} // namespace

TEST_CASE("settlement streetscape: road meshes cover each road's carriageway, patch junctions, round kerbs and mark crosswalks")
{
    Site site{.size = 120000.0};
    const Layout l = build(site, Ground::plane(), styled("usTown", false));
    const RoadNetwork net = roadNetwork(l, Ground::plane());
    REQUIRE(net.junctions.size() > 10);
    const RoadMeshes m = roadMeshes(l, net, Ground::plane());

    // Carriageway area is twice the half width times the length of every road with lanes.
    double expected = 0.0, walk = 0.0;
    for (const StreetLine& line : net.lines)
    {
        const RoadSection s = roadSection(l, line);
        expected += 2.0 * s.carriage * lengthXZ(line.pts) / kM2;
        walk += 2.0 * (s.sidewalk + s.verge) * lengthXZ(line.pts) / kM2;
    }
    CHECK(m.roadArea == doctest::Approx(expected).epsilon(0.03));
    CHECK(m.sidewalkArea == doctest::Approx(walk).epsilon(0.08)); // mitred bends add a little
    CHECK(m.junctionArea > 0.0);
    CHECK(m.roads.numFaces() > net.lines.size());

    int ends = 0, crosswalks = 0;
    for (const Junction& j : net.junctions)
    {
        ends += int(j.ends.size());
        crosswalks += int(j.crosswalks.size());
    }
    CHECK(m.curbReturns > 0);
    CHECK(m.curbReturns <= ends);
    CHECK(m.curbReturnArea > 0.0);
    CHECK(int(m.crosswalks.size()) == crosswalks);
    CHECK(m.markingArea > 0.0);
    for (const DecalPlacement& d : m.crosswalks)
    {
        CHECK(d.depth == 300.0);
        CHECK(d.width > 0.0);
    }
    // Every face tagged; sidewalks hold sidewalks, kerbs and returns only.
    const std::vector<int32_t> parts = faceInts(m.sidewalks, "part");
    REQUIRE(parts.size() == m.sidewalks.numFaces());
    std::set<int32_t> kinds(parts.begin(), parts.end());
    CHECK(kinds.count(int32_t(RoadPart::Sidewalk)));
    CHECK(kinds.count(int32_t(RoadPart::Curb)));
    CHECK(kinds.count(int32_t(RoadPart::CurbReturn)));
    CHECK_FALSE(kinds.count(int32_t(RoadPart::Carriageway)));
    CHECK(kinds.count(int32_t(RoadPart::Skirt)));
    // Skirts hang below the ground and face away from the road: round a curb return, away from its junction.
    const std::vector<int32_t> junctions = faceInts(m.sidewalks, "junction");
    int returnSkirts = 0;
    for (geo::Index f = 0; f < m.sidewalks.numFaces(); ++f)
    {
        if (parts[f] != int32_t(RoadPart::Skirt) || junctions[f] < 0)
            continue;
        glm::dvec3 mid(0.0);
        const std::vector<geo::Index> pts = m.sidewalks.facePoints(f);
        for (geo::Index p : pts)
            mid += m.sidewalks.position(p) / double(pts.size());
        const glm::dvec3 away = mid - net.junctions[size_t(junctions[f])].p;
        CHECK(glm::dot(m.sidewalks.faceNormal(f), glm::dvec3(away.x, 0.0, away.z)) > 0.0);
        ++returnSkirts;
    }
    CHECK(returnSkirts > 0);
    // Road faces face up.
    for (geo::Index f = 0; f < std::min<geo::Index>(m.roads.numFaces(), 200); ++f)
        CHECK(m.roads.faceNormal(f).y > 0.9);

    // Medieval: cobble and earth edge to edge, a gutter, no kerbs or markings.
    Options mo = styled("medievalTown", false);
    const Layout ml = build(Site{.size = 60000.0}, Ground::plane(), mo);
    const RoadNetwork mnet = roadNetwork(ml, Ground::plane());
    const RoadMeshes mm = roadMeshes(ml, mnet, Ground::plane());
    CHECK(medievalStyle(ml));
    CHECK(mm.sidewalks.numFaces() == 0);
    CHECK(mm.markings.numFaces() == 0);
    CHECK(mm.curbReturns == 0);
    double medievalExpected = 0.0;
    for (const StreetLine& line : mnet.lines)
        medievalExpected += line.width * lengthXZ(line.pts) / kM2;
    CHECK(mm.roadArea == doctest::Approx(medievalExpected).epsilon(0.03));
    std::set<int32_t> surfaces;
    for (int32_t s : faceInts(mm.roads, "surface"))
        surfaces.insert(s);
    CHECK(surfaces.count(int32_t(Surface::Cobble)));
    CHECK_FALSE(surfaces.count(int32_t(Surface::Asphalt)));
    double lowest = 1e9;
    const std::vector<int32_t> medievalParts = faceInts(mm.roads, "part");
    for (geo::Index f = 0; f < mm.roads.numFaces(); ++f)
        if (medievalParts[f] != int32_t(RoadPart::Skirt))
            for (geo::Index p : mm.roads.facePoints(f))
                lowest = std::min(lowest, mm.roads.position(p).y);
    CHECK(lowest == doctest::Approx(2.0 - 8.0)); // lift less the gutter
}

TEST_CASE("settlement streetscape: sidewalks round a bend tighter than they are wide pinch instead of folding, are welded and skirted")
{
    const Layout l = build(Site{.size = 120000.0}, Ground::plane(), styled("usTown", false));
    RoadNetwork net = roadNetwork(l, Ground::plane());
    REQUIRE(!net.lines.empty());
    StreetLine hairpin = net.lines.front();
    const RoadSection s = roadSection(l, hairpin);
    REQUIRE(s.sidewalk > 0.0);
    // A right-angle bend whose radius is a third of the half width, sampled finer than the sweep's step.
    const double r = s.half() / 3.0;
    hairpin.pts.clear();
    hairpin.pts.push_back({-3000.0, 0.0, 0.0});
    for (int i = 0; i <= 12; ++i)
        hairpin.pts.push_back({r * std::sin(0.5 * kPi * i / 12.0), 0.0, r - r * std::cos(0.5 * kPi * i / 12.0)});
    hairpin.pts.push_back({r, 0.0, r + 3000.0});
    net.lines = {hairpin};
    net.junctions.clear();
    const RoadMeshes m = roadMeshes(l, net, Ground::plane());

    for (const geo::Mesh* mesh : {&m.roads, &m.sidewalks})
    {
        const std::vector<int32_t> parts = faceInts(*mesh, "part");
        int folded = 0;
        for (geo::Index f = 0; f < mesh->numFaces(); ++f)
        {
            if (parts[f] == int32_t(RoadPart::Curb) || parts[f] == int32_t(RoadPart::Skirt))
                continue;
            std::vector<glm::dvec3> q;
            for (geo::Index p : mesh->facePoints(f))
                q.push_back(mesh->position(p));
            // Each corner turns the same way seen from above: a folded quad has one that turns back.
            for (size_t k = 0; k < q.size(); ++k)
            {
                const glm::dvec3 &a = q[k], &b = q[(k + 1) % q.size()], &c = q[(k + 2) % q.size()];
                if ((b.x - a.x) * (c.z - a.z) - (b.z - a.z) * (c.x - a.x) > 1e-3)
                {
                    ++folded;
                    break;
                }
            }
        }
        CHECK(folded == 0);
    }
    // Neighbouring pieces share their points, and the outer edges have skirts below the ground.
    CHECK(m.sidewalks.numPoints() < 2 * m.sidewalks.numFaces());
    const std::vector<int32_t> parts = faceInts(m.sidewalks, "part");
    CHECK(std::count(parts.begin(), parts.end(), int32_t(RoadPart::Skirt)) > 0);
    for (geo::Index f = 0; f < m.sidewalks.numFaces(); ++f)
    {
        const glm::dvec3 mid = m.sidewalks.position(m.sidewalks.facePoints(f).front());
        if (parts[f] == int32_t(RoadPart::Skirt) && mid.x < -1000.0)
            CHECK(m.sidewalks.faceNormal(f).z * mid.z > 0.0); // the straight leg runs along x: away from it is away from z = 0
    }
    double lowest = 1e9;
    for (geo::Index p = 0; p < m.sidewalks.numPoints(); ++p)
        lowest = std::min(lowest, m.sidewalks.position(p).y);
    CHECK(lowest == doctest::Approx(-RoadMeshOptions{}.skirt));
}

TEST_CASE("settlement streetscape: furniture follows each road profile's set, junction control and squares, with stable ids")
{
    Site site{.size = 120000.0};
    SitePath avenue;
    avenue.id = 1;
    avenue.profile = "avenue";
    avenue.cls = StreetClass::Arterial;
    avenue.pts = {{-55000, std::nan(""), 1500}, {55000, std::nan(""), 1500}};
    site.paths.push_back(avenue);
    const Layout l = build(site, Ground::plane(), styled("usTown"));
    const RoadNetwork net = roadNetwork(l, Ground::plane());
    const std::vector<FurnitureSet> sets = furnitureSets(false);
    const std::vector<FurniturePlacement> placed = placeFurniture(l, net, Ground::plane(), sets);

    // Lamps on avenues: alternate sides, one per 30 m slot of each avenue line.
    int lampSlots = 0, hydrants = 0, treeSlots = 0;
    for (const StreetLine& line : net.lines)
    {
        const std::string& prof = l.roads[size_t(line.profile)].name;
        const double len = lengthXZ(line.pts);
        if (prof == "avenue" && len >= 1500.0)
            lampSlots += std::max(1, int(len / 3000.0));
        if (prof == "avenue" && roadSection(l, line).sidewalk >= 250.0 && len >= 500.0)
            treeSlots += 2 * std::max(1, int(len / 1000.0));
        if ((prof == "avenue" || prof == "street" || prof == "parkedStreet") && len >= 4500.0)
            hydrants += std::max(1, int(len / 9000.0));
    }
    std::map<std::string, std::map<std::string, int>> byProfile;
    std::set<uint64_t> ids;
    for (const FurniturePlacement& p : placed)
    {
        ++byProfile[p.profile][p.kind];
        CHECK(ids.insert(p.id).second);
        CHECK(p.id <= kStreetscapeIdMask);
    }
    REQUIRE(lampSlots > 0);
    CHECK(byProfile["avenue"]["lamp"] == lampSlots);
    CHECK(byProfile["avenue"]["tree"] == treeSlots);
    int hydrantCount = 0;
    for (const char* p : {"avenue", "street", "parkedStreet"})
        hydrantCount += byProfile[p]["hydrant"];
    CHECK(hydrantCount == hydrants);

    int signalEnds = 0, stopEnds = 0;
    for (const Junction& j : net.junctions)
        for (const RoadEnd& e : j.ends)
            if (e.vehicle)
            {
                signalEnds += j.control == Control::Signal;
                stopEnds += j.control == Control::Stop;
            }
    REQUIRE(signalEnds > 0);
    CHECK(byProfile["junction"]["signal"] == signalEnds);
    CHECK(byProfile["junction"]["stopSign"] == stopEnds);
    CHECK(byProfile["junction"]["streetSign"] > 0);
    // A modern square: benches round it and trees on it.
    const Layout city = build(Site{.size = 120000.0}, Ground::plane(), styled("europeanCity"));
    std::map<std::string, int> square;
    int plazas = 0;
    for (const Block& b : city.blocks)
        plazas += b.use == Use::Plaza;
    REQUIRE(plazas == 1);
    for (const FurniturePlacement& p : placeFurniture(city, roadNetwork(city, Ground::plane()), Ground::plane(), sets))
        if (p.profile == "plaza")
            ++square[p.kind];
    CHECK(square["bench"] > 0);

    // The same layout gives the same ids; a set given as data changes only its profile.
    const std::vector<FurniturePlacement> again = placeFurniture(l, net, Ground::plane(), sets);
    REQUIRE(again.size() == placed.size());
    for (size_t k = 0; k < placed.size(); ++k)
        CHECK(again[k].id == placed[k].id);
    const std::vector<FurnitureSet> custom = applyFurnitureJson(sets, json::parse(R"({"avenue": [{"kind": "lamp", "spacing": 1500, "sides": "both"}]})"));
    std::map<std::string, int> avenueKinds;
    for (const FurniturePlacement& p : placeFurniture(l, net, Ground::plane(), custom))
        if (p.profile == "avenue")
            ++avenueKinds[p.kind];
    CHECK(avenueKinds.size() == 1);
    CHECK(avenueKinds["lamp"] > 2 * lampSlots);
    CHECK_THROWS(applyFurnitureJson(sets, json::parse(R"({"avenue": [{"kind": "lamp", "where": "roof"}]})")));

    // The layout's placements: one per piece, same ids as text, asset by kind, turned about +Y only.
    Layout withPlacements = l;
    const json edits = json::parse(R"({"furniture": {"assets": {"lamp": "/Game/City/SM_Lamp"}}})");
    addFurniturePlacements(withPlacements, Ground::plane(), edits);
    REQUIRE(withPlacements.placements.size() == placed.size());
    for (size_t k = 0; k < placed.size(); ++k)
    {
        const Placement& p = withPlacements.placements[k];
        CHECK(p.id == std::to_string(placed[k].id));
        CHECK(p.asset == (placed[k].kind == "lamp" ? std::string("/Game/City/SM_Lamp") : furnitureAsset(json(), placed[k].kind)));
        CHECK(glm::length(p.rotation) == doctest::Approx(1.0));
        CHECK(p.rotation.x == 0.0);
        CHECK(p.rotation.z == 0.0);
        CHECK(p.position == placed[k].p);
        CHECK(p.tags.size() == 4);
    }
    CHECK(furnitureAsset(json(), "bench") == "/Game/Settlement/Furniture/SM_Bench");

    // Medieval: lanterns, a well and market stalls on the square, no signals, hydrants or signs.
    const Layout ml = build(Site{.size = 60000.0}, Ground::plane(), styled("medievalTown"));
    const RoadNetwork mnet = roadNetwork(ml, Ground::plane());
    std::map<std::string, int> medieval;
    for (const FurniturePlacement& p : placeFurniture(ml, mnet, Ground::plane(), furnitureSets(true)))
        ++medieval[p.kind];
    CHECK(medieval["lantern"] > 0);
    CHECK(medieval["well"] == 1);
    CHECK(medieval["marketStall"] > 4);
    CHECK(medieval["cart"] > 0);
    CHECK(medieval["signal"] == 0);
    CHECK(medieval["hydrant"] == 0);
    CHECK(medieval["stopSign"] == 0);
}

TEST_CASE("settlement streetscape: street and district names are stable by id, overridable, and follow the culture")
{
    // A grid, whose streets keep their ids through unrelated edits, named in Old English.
    Site site{.size = 120000.0};
    site.culture = "oldEnglish";
    const Options o = styled("usTown", false);
    const Layout a = build(site, Ground::plane(), o);
    CHECK(a.culture == "oldEnglish");
    const std::map<uint64_t, std::string> before = namesById(a);
    REQUIRE(before.size() > 10);
    std::set<std::string> distinct;
    for (const auto& [id, name] : before)
    {
        CHECK_FALSE(name.empty());
        distinct.insert(name);
    }
    CHECK(distinct.size() > 5);
    REQUIRE(!a.districts.empty());
    for (const District& d : a.districts)
    {
        CHECK_FALSE(d.name.empty());
        CHECK(d.area > 0.0);
    }
    CHECK(namesById(build(site, Ground::plane(), o)) == before); // every run

    // Another street's profile changed and one street renamed: every other street keeps its name.
    auto it = before.begin();
    const uint64_t changed = it->first, renamed = std::next(it, 3)->first;
    Site edited = site;
    edited.overrides.push_back({.street = changed, .profile = "street"});
    edited.overrides.push_back({.street = renamed, .name = "Pilgrims Way"});
    const Layout b = build(edited, Ground::plane(), o);
    const std::map<uint64_t, std::string> after = namesById(b);
    CHECK(streetName(b, renamed) == "Pilgrims Way");
    int kept = 0, compared = 0;
    for (const auto& [id, name] : before)
    {
        if (!after.contains(id) || name == before.at(renamed))
            continue;
        ++compared;
        kept += after.at(id) == name;
    }
    CHECK(compared > 10);
    CHECK(kept == compared);
    for (size_t k = 0; k < a.districts.size() && k < b.districts.size(); ++k)
    {
        CHECK(b.districts[k].id == a.districts[k].id);
        CHECK(b.districts[k].name == a.districts[k].name);
    }

    // An exclusion in one corner leaves almost every name where it was.
    Site added = site;
    added.exclusions.push_back({1, "", "", {{40000, 40000}, {58000, 40000}, {58000, 58000}, {40000, 58000}}, 0.0});
    const std::map<uint64_t, std::string> withFar = namesById(build(added, Ground::plane(), o));
    int same = 0, shared = 0;
    for (const auto& [id, name] : before)
        if (withFar.contains(id))
        {
            ++shared;
            same += withFar.at(id) == name;
        }
    REQUIRE(shared > 10);
    CHECK(double(same) / shared > 0.9);

    // Cultures: French words first, numbered US grid streets, sector codes; an unknown culture is an error.
    Site french = site;
    french.culture = "french";
    bool frenchWord = true;
    for (const auto& [id, name] : namesById(build(french, Ground::plane(), o)))
        frenchWord &= name.starts_with("Rue") || name.starts_with("Avenue") || name.starts_with("Boulevard") || name.starts_with("Ruelle") ||
                      name.starts_with("Passage") || name.starts_with("Impasse") || name.starts_with("All") || name.starts_with("Sentier") ||
                      name.starts_with("Escalier");
    CHECK(frenchWord);
    const Layout grid = build(Site{.size = 120000.0}, Ground::plane(), o);
    CHECK(grid.culture == "usGrid");
    int numbered = 0;
    for (const auto& [id, name] : namesById(grid))
        numbered += name.find("1st") != std::string::npos || name.find("2nd") != std::string::npos || name.find("3rd") != std::string::npos ||
                    name.find("th Street") != std::string::npos || name.find("th Avenue") != std::string::npos;
    CHECK(numbered > 5);
    Site sector = site;
    sector.culture = "sector";
    for (const auto& [id, name] : namesById(build(sector, Ground::plane(), o)))
        CHECK((name.starts_with("Trunk") || name.starts_with("Corridor") || name.starts_with("Spur") || name.starts_with("Duct") ||
               name.starts_with("Walkway")));
    Site bad = site;
    bad.culture = "klingon";
    CHECK_THROWS(build(bad, Ground::plane(), o));
    CHECK(toJson(a)["streets"][0].contains("name"));
    CHECK(toJson(a)["districts"].size() == a.districts.size());
}

TEST_CASE("settlement streetscape: lane graph is strongly connected per mode, greens never conflict, transit routes are reachable")
{
    const Layout l = build(Site{.size = 160000.0}, Ground::plane(), styled("europeanCity", false));
    const RoadNetwork net = roadNetwork(l, Ground::plane());
    LaneGraph g = laneGraph(l, net);
    int vehicle = 0, pedestrian = 0;
    for (const Lane& x : g.lanes)
        (x.mode == LaneMode::Vehicle ? vehicle : pedestrian)++;
    CHECK(vehicle > 50);
    CHECK(pedestrian > 50);
    std::map<Movement, int> moves;
    for (const LaneLink& k : g.links)
        ++moves[k.move];
    CHECK(moves[Movement::Through] > 0);
    CHECK(moves[Movement::Left] > 0);
    CHECK(moves[Movement::Right] > 0);
    CHECK(moves[Movement::Corner] > 0);

    addTransit(g, l, net);
    int bus = 0, tram = 0;
    for (const TransitRoute& r : g.routes)
    {
        INFO(r.name, " ", r.note);
        CHECK(r.reachable);
        CHECK(r.stops.size() >= 2);
        CHECK(r.length > 0.0);
        bus += r.mode == "bus";
        tram += r.mode == "tram";
        for (const TransitStop& s : r.stops)
            CHECK(std::ranges::find(r.lanes, s.lane) != r.lanes.end());
    }
    CHECK(bus >= 2);
    CHECK(tram == 2); // one route, out and back

    const json c = checkLaneGraph(g, net);
    INFO(c.dump());
    CHECK(c["modes"]["vehicle"]["components"] == 1);
    CHECK(c["modes"]["pedestrian"]["components"] == 1);
    CHECK(c["modes"]["vehicle"]["cannotReachExit"].empty());
    CHECK(c["conflictingGreens"].empty());
    CHECK(c["unphasedApproaches"].empty());
    CHECK(c["ok"] == true);
    CHECK(checkLanes(l, Ground::plane())["ok"] == true);

    // Junction phases are the ones the lanes move in, extra skewed-junction phases included, and every crosswalk walks
    // in a phase that holds the traffic over it.
    int walksChecked = 0;
    for (const LaneLink& k : g.links)
    {
        if (k.junction < 0 || k.phase < 0)
            continue;
        const Junction& j = net.junctions[size_t(k.junction)];
        REQUIRE(size_t(k.phase) < j.phases.size());
        const Lane& from = g.lanes[size_t(k.from)];
        if (from.mode == LaneMode::Vehicle)
        {
            bool listed = false;
            for (int e : j.phases[size_t(k.phase)])
                listed |= j.ends[size_t(e)].line == from.line && j.ends[size_t(e)].start == (from.dir < 0);
            CHECK(listed);
        }
        else if (k.move == Movement::Crosswalk)
            ++walksChecked;
    }
    CHECK(walksChecked > 0);
    for (const Junction& j : net.junctions)
    {
        if (j.control != Control::Signal)
            continue;
        REQUIRE(j.walks.size() == j.phases.size());
        for (size_t w = 0; w < j.crosswalks.size(); ++w)
        {
            bool walks = false;
            for (size_t p = 0; p < j.phases.size(); ++p)
                if (std::ranges::find(j.walks[p], int(w)) != j.walks[p].end())
                {
                    walks = true;
                    CHECK(std::ranges::find(j.phases[p], j.crosswalks[w].end) == j.phases[p].end());
                }
            CHECK(walks);
        }
    }

    // Every movement of a signalised junction given green together, none yielding, is caught.
    LaneGraph bad = laneGraph(l, net);
    int junction = -1;
    for (size_t j = 0; j < net.junctions.size() && junction < 0; ++j)
        if (net.junctions[j].control == Control::Signal && net.junctions[j].phases.size() >= 2)
            junction = int(j);
    REQUIRE(junction >= 0);
    for (LaneLink& k : bad.links)
        if (k.junction == junction && k.phase >= 0)
        {
            k.phase = 0;
            k.yields = false;
        }
    const json cb = checkLaneGraph(bad, net);
    CHECK_FALSE(cb["conflictingGreens"].empty());
    CHECK(cb["ok"] == false);

    // A one-way street off a two-way one, cut off at a dead end: its lanes cannot get out.
    Options o = styled("europeanCity", false);
    o.profile.pattern = Pattern::None;
    Site oneWay{.size = 160000.0};
    SitePath main;
    main.id = 2;
    main.cls = StreetClass::Collector;
    main.pts = {{-30000, std::nan(""), 3000}, {30000, std::nan(""), 3000}};
    oneWay.paths.push_back(main);
    SitePath spur;
    spur.id = 1;
    spur.cls = StreetClass::Local;
    spur.profile = "spur";
    spur.pts = {{3000, std::nan(""), 3000}, {3000, std::nan(""), -9000}};
    oneWay.paths.push_back(spur);
    RoadProfile p;
    REQUIRE(builtinRoadProfile("street", &p));
    p.name = "spur";
    p.oneWay = true;
    oneWay.roadProfiles.push_back(p);
    const Layout lw = build(oneWay, Ground::plane(), o);
    const json cw = checkLanes(lw, Ground::plane(), {.busRoutes = 0, .tramRoutes = 0});
    CHECK(cw["ok"] == false);
    CHECK(cw["modes"]["vehicle"]["components"].get<int>() > 1);

    // Medieval styles run no buses or trams by default.
    const Layout ml = build(Site{.size = 60000.0}, Ground::plane(), styled("medievalTown", false));
    const RoadNetwork mnet = roadNetwork(ml, Ground::plane());
    LaneGraph mg = laneGraph(ml, mnet);
    addTransit(mg, ml, mnet);
    CHECK(mg.routes.empty());
    CHECK(checkLaneGraph(mg, mnet)["modes"]["vehicle"]["components"] == 1);
}

TEST_CASE("settlement streetscape: commands mesh roads, place furniture, name streets and districts, undo, and report lanes")
{
    if (!gn::findDecl("Settlement"))
        REQUIRE(extensions::ExtensionManager::get().load(LILA_TEST_SETTLEMENT_PACKAGE) == "Settlement");
    run("newScene");
    const json made = run("settlementCreate", {{"profile", "usTown"}, {"size", 80000.0}, {"blocks", false}});
    const std::string mesh = made["mesh"].get<std::string>();

    const json roads = run("settlementRoadMesh", {{"args", {mesh}}});
    CHECK(roads["builder"] == "own");
    CHECK(roads["areaM2"]["roads"].get<double>() > 1000.0);
    CHECK(roads["curbReturns"].get<int>() > 0);
    CHECK(roads["meshes"].size() == 3);
    CHECK(run("objExists", {{"args", {roads["meshes"][0]}}}) == true);
    const json again = run("settlementRoadMesh", {{"args", {mesh}}, {"markings", "none"}});
    CHECK(again["meshes"].size() == 2);
    CHECK(again["crosswalks"].empty());
    // Under a naming policy that drops underscores the rerun still replaces the last streetscape rather than adding one.
    {
        scene::Graph& g = scene::Graph::current();
        const scene::NamingPolicy before = g.namingPolicy();
        g.setNamingPolicy(scene::NamingPolicy::fromJson({{"enabled", true}, {"allowUnderscores", {{"*", false}}}}));
        const json first = run("settlementRoadMesh", {{"args", {mesh}}});
        const json second = run("settlementRoadMesh", {{"args", {mesh}}});
        g.setNamingPolicy(before);
        CHECK(first["group"] == second["group"]);
        CHECK(first["group"].get<std::string>().find('_') == std::string::npos);
        int groups = 0;
        for (const json& n : run("ls"))
            groups += n.get<std::string>().find("Streetscape") != std::string::npos && n.get<std::string>().find('|') == std::string::npos ? 1 : 0;
        CHECK(groups == 1);
    }

    const json f = run("settlementFurniture", {{"args", {mesh}}});
    CHECK(f["count"].get<int>() > 20);
    CHECK(f["byKind"]["lamp"].get<int>() > 0);
    CHECK(f["byKind"]["signal"].get<int>() > 0);
    CHECK(run("settlementFurniture", {{"args", {mesh}}})["placements"] == f["placements"]);
    CHECK(run("settlementFurniture", {{"args", {mesh}}, {"kinds", {"lamp"}}})["byKind"].size() == 1);
    CHECK(f["layoutPlacements"] == f["count"]);
    // The placements are slots: one per placement, ids stable across a rerun, swapped by a rule.
    CHECK(f["slots"]["written"] == f["count"]);
    const json lampSlots = run("slotFind", {{"type", "lamp.street"}, {"limit", 0}});
    CHECK(lampSlots["count"] == f["byKind"]["lamp"]);
    const json slotIds = run("slotFind", {{"limit", 0}, {"region", "settlement:"}});
    run("settlementFurniture", {{"args", {mesh}}});
    CHECK(run("slotFind", {{"limit", 0}, {"region", "settlement:"}}) == slotIds);
    run("slotRule", {{"args", {"add"}}, {"type", "lamp"}, {"unrealClass", "/Game/BP/BP_Lamp"}});
    CHECK(run("slotReport", {{"validate", false}})["byRule"]["r1"] == f["byKind"]["lamp"]);
    run("undo");
    const json stored = run("settlementFurniture", {{"args", {mesh}}, {"store", true}, {"sets", {{"lane", json::array()}, {"street", json::array()}}},
                                                    {"engineAssets", {{"lamp", "/Game/City/SM_Lamp"}}}});
    CHECK(stored["count"].get<int>() < f["count"].get<int>());
    CHECK(stored["layoutPlacements"] == stored["count"]);
    run("undo");
    CHECK(run("settlementFurniture", {{"args", {mesh}}})["count"] == f["count"]);

    const json names = run("settlementNames", {{"args", {mesh}}});
    CHECK(names["culture"] == "usGrid");
    REQUIRE(names["streets"].size() > 4);
    const json french = run("settlementNames", {{"args", {mesh}}, {"culture", "french"}});
    CHECK(french["culture"] == "french");
    const uint64_t id = french["streets"][0]["id"].get<uint64_t>();
    run("settlementEditStreet", {{"args", {mesh}}, {"id", id}, {"name", "Rue Neuve"}});
    auto nameOf = [&](uint64_t street) {
        for (const json& s : run("settlementStreets", {{"args", {mesh}}}))
            if (s["id"].get<uint64_t>() == street)
                return s["name"].get<std::string>();
        return std::string();
    };
    CHECK(nameOf(id) == "Rue Neuve");
    run("undo");
    CHECK(nameOf(id) == french["streets"][0]["name"].get<std::string>());
    run("undo");
    CHECK(run("settlementNames", {{"args", {mesh}}})["culture"] == "usGrid");
    const uint64_t district = names["districts"][0]["id"].get<uint64_t>();
    const json renamed = run("settlementNames", {{"args", {mesh}}, {"district", district}, {"name", "Old Town"}});
    bool found = false;
    for (const json& d : renamed["districts"])
        found |= d["id"].get<uint64_t>() == district && d["name"] == "Old Town";
    CHECK(found);
    CHECK_THROWS(run("settlementNames", {{"args", {mesh}}, {"culture", "klingon"}}));

    std::random_device rd;
    const auto path = std::filesystem::temp_directory_path() / ("lila_settlement_names_" + std::to_string(rd()) + ".json");
    run("settlementExport", {{"args", {mesh}}, {"path", path.string()}});
    std::ifstream in(path);
    const json exported = json::parse(in);
    in.close();
    CHECK(exported["streets"][0].contains("name"));
    CHECK(exported["districts"].size() == renamed["districts"].size());
    std::error_code ec;
    std::filesystem::remove(path, ec);

    const json lanes = run("settlementLanes", {{"args", {mesh}}});
    CHECK(lanes["checks"]["ok"] == true);
    CHECK(lanes["lanes"]["vehicle"].get<int>() > 0);
    const json transit = run("settlementTransit", {{"args", {mesh}}, {"busRoutes", 1}});
    CHECK(transit["routes"].size() >= 2);
    CHECK(transit["unreachable"].empty());
}


TEST_CASE("settlement streetscape: a street ending where only footpaths carry on is a dead end vehicles turn round at")
{
    // One footpath on from the end (a plain node), or two branching there (a junction).
    for (const int paths : {1, 2})
    {
        CAPTURE(paths);
        Layout l = build(Site{.size = 160000.0}, Ground::plane(), styled("europeanCity", false));
        uint64_t next = 0;
        for (const StreetEdge& e : l.graph.edges)
            next = std::max(next, e.street + 1);
        std::vector<int> spur, path;
        // From a junction, out into ground clear enough for the spur and its paths.
        const size_t nodes = l.graph.nodes.size();
        for (size_t n = 0; n < nodes && spur.empty(); ++n)
        {
            if (l.graph.degree(int(n)) < 3)
                continue;
            const Vec2 a = l.graph.nodes[n].p;
            for (const Vec2 dir : {Vec2(1, 0), Vec2(-1, 0), Vec2(0, 1), Vec2(0, -1)})
            {
                const Vec2 end = a + dir * 3000.0, side(-dir.y, dir.x);
                Vec2 hit;
                double along = 0.0;
                if (l.graph.firstCrossing(a + dir * 200.0, end + dir * 3000.0, &hit, &along) >= 0 ||
                    l.graph.firstCrossing(end - side * 3000.0, end + side * 3000.0, &hit, &along) >= 0)
                    continue;
                spur = l.graph.addStreet(a, end, StreetClass::Local);
                if (paths == 1)
                    path = l.graph.addStreet(end, end + dir * 3000.0, StreetClass::Path);
                else
                    for (const Vec2 to : {end + side * 3000.0, end - side * 3000.0})
                        for (int e : l.graph.addStreet(end, to, StreetClass::Path))
                            path.push_back(e);
                break;
            }
        }
        REQUIRE(!spur.empty());
        for (int e : spur)
            l.graph.edges[size_t(e)].street = next;
        for (size_t k = 0; k < path.size(); ++k)
            l.graph.edges[size_t(path[k])].street = next + 1 + k / std::max<size_t>(1, path.size() / size_t(paths));
        const RoadNetwork net = roadNetwork(l, Ground::plane());
        const LaneGraph g = laneGraph(l, net);
        const json c = checkLaneGraph(g, net);
        INFO(c["modes"]["vehicle"].dump());
        CHECK(c["modes"]["vehicle"]["components"] == 1);
        CHECK(c["modes"]["vehicle"]["cannotReachExit"].empty());
    }
}

TEST_CASE("settlement street regions: a town cut in tiles covers the same ground as one cut whole")
{
    // A 2.4 km grid of 12 m streets with 3 m sidewalks: big enough for 6 x 6 tiles.
    StreetRegionInput in;
    auto box = [](double x0, double y0, double x1, double y1) { return std::vector<Vec2>{{x0, y0}, {x1, y0}, {x1, y1}, {x0, y1}}; };
    for (int k = 0; k <= 16; ++k)
    {
        const double c = k * 15000.0;
        in.footprint.push_back(box(-900.0, c - 900.0, 240900.0, c + 900.0));
        in.footprint.push_back(box(c - 900.0, -900.0, c + 900.0, 240900.0));
        in.carriage.push_back(box(-600.0, c - 600.0, 240600.0, c + 600.0));
        in.carriage.push_back(box(c - 600.0, -600.0, c + 600.0, 240600.0));
    }
    in.cell = 100.0;
    auto area = [](const std::vector<std::array<Vec2, 3>>& tris) {
        double a = 0.0;
        for (const auto& t : tris)
            a += 0.5 * std::abs((t[1].x - t[0].x) * (t[2].y - t[0].y) - (t[2].x - t[0].x) * (t[1].y - t[0].y));
        return a;
    };
    StreetRegionInput whole = in;
    whole.tile = 0.0;
    const StreetRegions one = streetRegions(whole), tiled = streetRegions(in);
    INFO("road " << area(one.road) << " vs " << area(tiled.road) << ", walk " << area(one.walk) << " vs " << area(tiled.walk));
    CHECK(area(tiled.road) == doctest::Approx(area(one.road)).epsilon(1e-6));
    CHECK(area(tiled.walk) == doctest::Approx(area(one.walk)).epsilon(1e-6));
    CHECK(tiled.road.size() == tiled.roadSurface.size());
    CHECK(tiled.walk.size() == tiled.walkGrass.size());
}

TEST_CASE("settlement furniture: wires run pole to pole and drop to buildings; curve mirrors at T-junctions when asked")
{
    if (!gn::findDecl("Settlement"))
        REQUIRE(extensions::ExtensionManager::get().load(LILA_TEST_SETTLEMENT_PACKAGE) == "Settlement");
    run("newScene");
    const json made = run("settlementCreate", {{"profile", "japaneseTown"}, {"size", 60000.0}});
    const std::string mesh = made["mesh"].get<std::string>();
    const json f = run("settlementFurniture", {{"args", {mesh}}});
    REQUIRE(f["byKind"].value("utilityPole", 0) > 2);
    int spans = 0, drops = 0;
    const json wires = run("slotFind", {{"type", "utility.wire"}, {"limit", 0}});
    for (const json& s : wires["slots"])
    {
        const bool drop = s["id"].get<std::string>().find("/drops") != std::string::npos;
        (drop ? drops : spans) += 1;
        CHECK(s["type"] == (drop ? "utility.wire.drop" : "utility.wire"));
    }
    CHECK(spans > 0);
    CHECK(drops > 0);
    CHECK(drops <= int(run("settlementEnvelopes", {{"args", {mesh}}})["count"].get<int>()));
    // A junction set with a curveMirror rule: mirrors at T-junctions only, so none in this town's grid.
    const json mirrors = {{"junction", json::array({{{"kind", "curveMirror"}}})}};
    CHECK(run("settlementFurniture", {{"args", {mesh}}, {"sets", mirrors}})["byKind"].value("curveMirror", 0) == 0);
    // A stop marking on the stop-controlled approaches: at most one per stop sign.
    const json marked = run("settlementFurniture", {{"args", {mesh}}, {"sets", {{"junction", json::array({{{"kind", "stopMarking"}}})}}}});
    CHECK(marked["byKind"].value("stopMarking", 0) > 0);
    CHECK(marked["byKind"].value("stopMarking", 0) <= marked["byKind"].value("stopSign", -1));
    CHECK(f["byKind"].value("curveMirror", 0) == 0);
    // Ids stay put across a rerun.
    run("settlementFurniture", {{"args", {mesh}}});
    const json before = run("slotFind", {{"type", "utility.wire"}, {"limit", 0}});
    run("settlementFurniture", {{"args", {mesh}}});
    CHECK(run("slotFind", {{"type", "utility.wire"}, {"limit", 0}}) == before);

    // A grown town has T-junctions, each with one mirror.
    run("newScene");
    const std::string grown = run("settlementCreate", {{"profile", "europeanCity"}, {"size", 50000.0}, {"blocks", false}})["mesh"].get<std::string>();
    CHECK(run("settlementFurniture", {{"args", {grown}}, {"sets", mirrors}})["byKind"].value("curveMirror", 0) > 0);
}

TEST_CASE("settlement furniture: guardrails where the ground falls from a road, retaining walls where a lot stands above it")
{
    Site site{.size = 100000.0};
    const Layout l = build(site, Ground::plane(), styled("usTown"));
    // Ground rising 60 cm a metre towards +x: a street along z drops away on its -x side.
    const double r = 150000.0, h = 0.6 * r;
    const std::vector<glm::dvec3> pts = {{-r, -h, -r}, {-r, -h, r}, {r, h, r}, {r, h, -r}};
    const std::vector<geo::Index> sizes = {4}, corners = {0, 1, 2, 3};
    const Ground slope = Ground::fromMesh(geo::Mesh::fromPolygons(pts, sizes, corners), 200.0);
    std::vector<FurnitureSet> sets = furnitureSets(false);
    for (FurnitureSet& s : sets)
        if (s.profile != "park" && s.profile != "yard")
            s.rules.push_back({"guardrail", 400.0, "edge", "both", 0.0});
    int rails = 0;
    for (const FurniturePlacement& p : placeFurniture(l, roadNetwork(l, slope), slope, sets))
        if (p.kind == "guardrail")
        {
            ++rails;
            CHECK(std::sin(p.heading * 3.14159265358979 / 180.0) > 0.3); // facing uphill (+x), to the road
        }
    CHECK(rails > 10);
    // Retaining walls on terraces standing above their street, facing it: downhill, -x. Ground in level terraces 10 m deep
    // rising 2 m a step towards +x; on the even slope above there are none, being hillside.
    std::vector<glm::dvec3> stairs;
    std::vector<geo::Index> stairSizes, stairCorners;
    // An 11 m step out of phase with the town's grid, so street edges land on every part of it.
    for (double x = -r + 370.0, y = -h; x < r; x += 1100.0, y += 200.0)
        for (const auto& [x0, x1, y0, y1] : {std::array<double, 4>{x, x + 1000.0, y, y}, std::array<double, 4>{x + 1000.0, x + 1100.0, y, y + 200.0}})
        {
            const geo::Index base = geo::Index(stairs.size());
            stairs.insert(stairs.end(), {{x0, y0, -r}, {x0, y0, r}, {x1, y1, r}, {x1, y1, -r}});
            stairSizes.push_back(4);
            stairCorners.insert(stairCorners.end(), {base, base + 1, base + 2, base + 3});
        }
    const Ground terraces = Ground::fromMesh(geo::Mesh::fromPolygons(stairs, stairSizes, stairCorners), 100.0);
    sets.push_back({"retaining", {{"retainingWall", 400.0, "edge", "both", 0.0}}});
    int hillside = 0;
    for (const FurniturePlacement& p : placeFurniture(l, roadNetwork(l, slope), slope, sets))
        hillside += p.kind == "retainingWall";
    CHECK(hillside == 0);
    int walls = 0;
    for (const FurniturePlacement& p : placeFurniture(l, roadNetwork(l, terraces), terraces, sets))
        if (p.kind == "retainingWall")
        {
            ++walls;
            CHECK(std::sin(p.heading * 3.14159265358979 / 180.0) < -0.3);
            CHECK(p.scale.y > 0.5);
        }
    CHECK(walls > 10);
    // On flat ground nothing falls away.
    int flat = 0;
    for (const FurniturePlacement& p : placeFurniture(l, roadNetwork(l, Ground::plane()), Ground::plane(), sets))
        flat += p.kind == "guardrail" || p.kind == "retainingWall";
    CHECK(flat == 0);
}
