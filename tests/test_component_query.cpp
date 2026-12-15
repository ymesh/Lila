#include <doctest/doctest.h>

#include "TestUtil.h"

#include "ops/Command.h"
#include "scene/Components.h"
#include "scene/Graph.h"

#include <map>

using namespace lila;
using namespace testutil;

namespace
{
std::string cube()
{
    run("newScene");
    return run("polyCube", {{"width", 20}, {"height", 10}, {"depth", 30}, {"subdivisionsX", 2}, {"position", {0, 5, 0}}})[0];
}
} // namespace

TEST_CASE("findComponents filters by normal, side, box, extreme and direction")
{
    std::string m = cube();
    json top = run("findComponents", {{"args", {m}}, {"kind", "face"}, {"normal", {0, 1, 0}}});
    CHECK(top.size() == 2);
    json topPlus = run("findComponents", {{"args", {m}}, {"kind", "face"}, {"normal", {0, 1, 0}}, {"side", "+x"}});
    REQUIRE(topPlus.size() == 1);
    json info = run("componentInfo", {{"args", {m}}, {"kind", "face"}, {"ids", topPlus}});
    REQUIRE(info.size() == 1);
    CHECK(info[0]["center"][0].get<double>() == doctest::Approx(5.0));
    CHECK(info[0]["center"][1].get<double>() == doctest::Approx(10.0));
    CHECK(info[0]["normal"][1].get<double>() == doctest::Approx(1.0));
    CHECK(info[0]["neighbors"].size() == 4);

    // Open box sides: everything above y=9 is the top two faces.
    json above = run("findComponents", {{"args", {m}}, {"kind", "face"}, {"box", {{nullptr, 9, nullptr}, {nullptr, nullptr, nullptr}}}});
    CHECK(above == top);

    json front = run("findComponents", {{"args", {m}}, {"kind", "face"}, {"extreme", "+z"}, {"count", 2}});
    for (const json& f : run("componentInfo", {{"args", {m}}, {"kind", "face"}, {"ids", front}}))
        CHECK(f["normal"][2].get<double>() == doctest::Approx(1.0));

    json centre = run("findComponents", {{"args", {m}}, {"kind", "vertex"}, {"side", "center"}});
    CHECK(centre.size() == 4);
    json vertical = run("findComponents", {{"args", {m}}, {"kind", "edge"}, {"direction", {0, 1, 0}}});
    CHECK(vertical.size() == 6);
    CHECK_THROWS_AS(run("findComponents", {{"args", {m}}, {"kind", "face"}, {"direction", {0, 1, 0}}}), CommandError);
}

TEST_CASE("selectComponentsWhere selects and feeds mesh edits; meshInfo reports health")
{
    std::string m = cube();
    run("setSymmetry", {{"args", {m}}, {"axis", "x"}});
    json sel = run("selectComponentsWhere", {{"args", {m}}, {"kind", "face"}, {"normal", {0, 0, 1}}, {"side", "+x"}});
    CHECK(sel.size() == 1);
    CHECK(run("selectMode") == "face");
    run("polyExtrude", {{"thickness", 5}});
    json info = run("meshInfo", {{"args", {m}}});
    // Symmetry mirrors the face; the pair touches the seam, so it extrudes as one region: 10 faces + 6 sides.
    CHECK(info["faces"] == 16);
    CHECK(info["closed"] == true);
    CHECK(info["shells"] == 1);
    CHECK(info["quads"] == 16);
    CHECK(info["symmetry"] == "x");
    CHECK(info["worldBoundsMax"][2].get<double>() == doctest::Approx(20.0));

    run("selectComponentsWhere", {{"args", {m}}, {"kind", "face"}, {"normal", {0, 0, 1}}, {"deselect", true}});
    CHECK(run("componentSelection").empty());
}

TEST_CASE("meshCheck finds floating parts and shell= selects one")
{
    std::string m = cube();
    json ok = run("meshCheck", {{"args", {m}}});
    CHECK(ok["ok"] == true);
    CHECK(ok["shells"] == 1);
    CHECK(ok["issues"].empty());

    std::string ball = run("polyCube", {{"width", 4}, {"height", 4}, {"depth", 4}, {"position", {0, 20, 0}}})[0];
    std::string both = run("polyCombine", {{"args", {m, ball}}, {"name", "Both"}});
    json bad = run("meshCheck", {{"args", {both}}});
    CHECK(bad["ok"] == false);
    CHECK(bad["shells"] == 2);
    REQUIRE(bad["shellList"].size() == 2);
    CHECK(bad["shellList"][0]["faces"] == 10);
    CHECK(bad["shellList"][1]["faces"] == 6);
    CHECK(bad["shellList"][1]["box"][0][1].get<double>() == doctest::Approx(18.0));
    CHECK(run("meshCheck", {{"args", {both}}, {"expectShells", 2}})["ok"] == true);

    json small = run("findComponents", {{"args", {both}}, {"kind", "face"}, {"shell", 1}});
    CHECK(small.size() == 6);
    json brief = run("componentInfo", {{"args", {both}}, {"kind", "face"}, {"ids", small}, {"fields", {"id", "center"}}});
    REQUIRE(brief.size() == 6);
    CHECK(brief[0].size() == 2);
    CHECK(brief[0]["center"][1].get<double>() > 17.0);
}

TEST_CASE("with symmetry, scaling a pair clear of the plane keeps each part in place")
{
    run("newScene");
    std::string m = run("polyCube", {{"width", 20}, {"height", 10}, {"depth", 30}, {"subdivisionsX", 4}})[0];
    run("setSymmetry", {{"args", {m}}, {"axis", "x"}});
    run("selectComponentsWhere", {{"args", {m}}, {"kind", "face"}, {"normal", {0, -1, 0}}, {"side", "+x"}, {"extreme", "+x"}});
    run("polyExtrude", {{"thickness", 5}});
    run("scaleComponents", {{"by", {0.5, 1, 0.5}}});
    json caps = run("componentInfo", {{"args", {m}}, {"kind", "face"}, {"fields", {"center", "area"}}});
    REQUIRE(caps.size() == 2);
    for (const json& c : caps)
    {
        CHECK(std::abs(c["center"][0].get<double>()) == doctest::Approx(7.5));
        CHECK(c["area"].get<double>() == doctest::Approx(5.0 * 30.0 * 0.25));
    }
}

TEST_CASE("with symmetry, the side clicked holds the manipulator")
{
    run("newScene");
    std::string m = run("polyCube", {{"width", 20}, {"height", 10}, {"depth", 30}, {"subdivisionsX", 4}})[0];
    run("setSymmetry", {{"args", {m}}, {"axis", "x"}});
    for (const char* side : {"-x", "+x"})
    {
        json face = run("findComponents", {{"args", {m}}, {"kind", "face"}, {"normal", {0, -1, 0}}, {"side", side}, {"extreme", side}});
        REQUIRE(face.size() == 1);
        run("selectComponents", {{"args", {m}}, {"faces", face}, {"symmetric", true}});
        REQUIRE(run("componentInfo", {{"args", {m}}, {"kind", "face"}, {"fields", {"id"}}}).size() == 2);
        const double x = scene::symmetricSelectionCenter().x;
        CHECK(x == doctest::Approx(side[0] == '-' ? -7.5 : 7.5));
        auto [node, ids] = *scene::components::selected(scene::ComponentMode::Face).begin();
        CHECK(scene::drivingSide(node, scene::ComponentMode::Face, ids) == scene::components::Ids(face.begin(), face.end()));
    }
}

TEST_CASE("select clear and an empty replace drop component selections too")
{
    using namespace lila::scene;
    for (const json& call : {json{{"clear", true}}, json{{"args", json::array()}}})
    {
        run("newScene");
        const std::string m = run("polyCube")[0];
        const NodeId id = Graph::current().find(m)->id();
        components::select(id, ComponentMode::Face, {0, 1, 2});
        REQUIRE_FALSE(components::selected(id, ComponentMode::Face).empty());
        run("select", call);
        CHECK(components::selected(id, ComponentMode::Face).empty());
        CHECK(Graph::current().selection().empty());
    }
}

TEST_CASE("findComponents outline= gives the rim of a face pick, sharp= the hard edges")
{
    std::string m = cube();
    json rim = run("findComponents", {{"args", {m}}, {"kind", "edge"}, {"normal", {0, 1, 0}}, {"outline", true}});
    // Two top faces side by side: their outline is 6 edges, the shared middle edge is not on it.
    CHECK(rim.size() == 6);
    for (const json& e : run("componentInfo", {{"args", {m}}, {"kind", "edge"}, {"ids", rim}}))
        CHECK(e["center"][1].get<double>() == doctest::Approx(10.0));
    json rimAlongZ = run("findComponents", {{"args", {m}}, {"kind", "edge"}, {"normal", {0, 1, 0}}, {"outline", true}, {"direction", {0, 0, 1}}});
    CHECK(rimAlongZ.size() == 2);

    // The box's corners are 16 edges (the 4 along x are split in two); the 4 edges splitting its flat sides are not hard.
    json hard = run("findComponents", {{"args", {m}}, {"kind", "edge"}, {"sharp", 30}});
    CHECK(hard.size() == 16);
    json flat = run("findComponents", {{"args", {m}}, {"kind", "edge"}, {"sharp", 0.5}});
    CHECK(flat == hard);
    CHECK_THROWS_AS(run("findComponents", {{"args", {m}}, {"kind", "face"}, {"sharp", 30}}), CommandError);
    CHECK_THROWS_AS(run("findComponents", {{"args", {m}}, {"kind", "face"}, {"outline", true}}), CommandError);
}

TEST_CASE("contactCheck finds crossing, nested, touching and floating meshes")
{
    run("newScene");
    run("polyCube", {{"name", "Floor"}, {"width", 200}, {"height", 10}, {"depth", 200}, {"position", {0, -5, 0}}});
    run("polyCube", {{"name", "Crate"}, {"width", 20}, {"height", 20}, {"depth", 20}, {"position", {0, 10.3, 0}}});
    run("polyCube", {{"name", "Sunk"}, {"width", 20}, {"height", 20}, {"depth", 20}, {"position", {50, 5, 0}}});
    run("polyCube", {{"name", "Sat"}, {"width", 20}, {"height", 20}, {"depth", 20}, {"position", {-50, 10, 0}}});
    run("polyCube", {{"name", "Buried"}, {"width", 4}, {"height", 4}, {"depth", 4}, {"position", {60, -5, 60}}});
    run("polyCube", {{"name", "Away"}, {"width", 4}, {"height", 4}, {"depth", 4}, {"position", {0, 200, 0}}});
    run("select", {{"clear", true}});

    std::map<std::string, json> byPair;
    for (const json& c : run("contactCheck", json::object()))
        byPair[c["a"].get<std::string>() + "/" + c["b"].get<std::string>()] = c;
    auto find = [&](const std::string& x, const std::string& y) {
        auto it = byPair.find(x + "/" + y);
        if (it == byPair.end())
            it = byPair.find(y + "/" + x);
        return it == byPair.end() ? json() : it->second;
    };
    REQUIRE(find("Floor", "Crate").is_object());
    CHECK(find("Floor", "Crate")["kind"] == "gap");
    CHECK(find("Floor", "Crate")["distance"].get<double>() == doctest::Approx(0.3).epsilon(0.01));
    CHECK(find("Floor", "Crate")["smaller"] == "Crate");
    CHECK(find("Floor", "Sunk")["kind"] == "intersecting");
    CHECK(find("Floor", "Sat")["kind"] == "contact");
    CHECK(find("Floor", "Buried")["kind"] == "inside");
    CHECK(find("Floor", "Buried")["inner"] == "Buried");
    CHECK(find("Floor", "Away").is_null());
    CHECK(run("contactCheck", {{"gap", 0.1}}).size() == byPair.size() - 1);

    // An open sheet: resting on it touches, passing through it crosses.
    run("polyPlane", {{"name", "Sheet"}, {"width", 100}, {"depth", 100}, {"position", {0, 0, 300}}});
    run("polyCube", {{"name", "OnSheet"}, {"width", 10}, {"height", 10}, {"depth", 10}, {"position", {0, 5, 300}}});
    run("polyCube", {{"name", "ThroughSheet"}, {"width", 10}, {"height", 10}, {"depth", 10}, {"position", {30, 0, 300}}});
    json sheet = run("contactCheck", {{"args", {"Sheet", "OnSheet", "ThroughSheet"}}, {"only", true}});
    std::map<std::string, std::string> sheetKinds;
    for (const json& c : sheet)
        sheetKinds[c["a"].get<std::string>() == "Sheet" ? c["b"].get<std::string>() : c["a"].get<std::string>()] = c["kind"];
    CHECK(sheetKinds["OnSheet"] == "contact");
    CHECK(sheetKinds["ThroughSheet"] == "intersecting");
    run("delete", {{"args", {"Sheet", "OnSheet", "ThroughSheet"}}});

    // Flush side by side, overlapping by 1.5: every corner lies on the other's faces, but the face centres are inside.
    run("polyCube", {{"name", "BookA"}, {"width", 4}, {"height", 24}, {"depth", 17}, {"position", {200, 12, 0}}});
    run("polyCube", {{"name", "BookB"}, {"width", 4}, {"height", 24}, {"depth", 17}, {"position", {202.5, 12, 0}}});
    CHECK(run("contactCheck", {{"args", {"BookA", "BookB"}}, {"only", true}})[0]["kind"] == "intersecting");
    run("delete", {{"args", {"BookA", "BookB"}}});
    // Beams crossing like a plus.
    // Off centre and through the top of the post: no corner, face centre or sampled edge point is inside the other.
    run("polyCube", {{"name", "BeamA"}, {"width", 100}, {"height", 6}, {"depth", 6}, {"position", {320, 65, 0}}});
    run("polyCube", {{"name", "BeamB"}, {"width", 10}, {"height", 40}, {"depth", 100}, {"position", {300, 50, 0}}});
    CHECK(run("contactCheck", {{"args", {"BeamA", "BeamB"}}, {"only", true}})[0]["kind"] == "intersecting");
    run("delete", {{"args", {"BeamA", "BeamB"}}});

    // A selected mesh is checked against the whole scene, so the floor under it is found.
    run("select", {{"args", {"Crate"}}});
    json crate = run("contactCheck", json::object());
    REQUIRE(crate.size() == 1);
    CHECK(crate[0]["kind"] == "gap");
    CHECK(run("contactCheck", {{"args", {"Crate", "Sat"}}, {"only", true}}).empty());
    CHECK(run("contactCheck", {{"args", {"Floor", "Sat"}}, {"only", true}}).size() == 1);
    run("select", {{"clear", true}});
}

TEST_CASE("moveToContact sets an object down on another, drops it, or pushes it against one")
{
    run("newScene");
    run("polyCube", {{"name", "Floor"}, {"width", 200}, {"height", 10}, {"depth", 200}, {"position", {0, -5, 0}}});
    run("polyCube", {{"name", "Table"}, {"width", 80}, {"height", 70}, {"depth", 50}, {"position", {30, 35, 0}}});
    run("polyCube", {{"name", "Cup"}, {"width", 8}, {"height", 10}, {"depth", 8}, {"position", {-60, 40, 60}}});
    run("polyCube", {{"name", "Wall"}, {"width", 200}, {"height", 100}, {"depth", 10}, {"position", {0, 50, -100}}});

    json r = run("moveToContact", {{"args", {"Cup"}}, {"on", "Table"}, {"center", true}});
    CHECK(r["touching"] == "Table");
    json box = run("meshCheck", {{"args", {"Cup"}}})["box"];
    CHECK(box[0][1].get<double>() == doctest::Approx(70.0).epsilon(1e-3));
    CHECK(box[0][0].get<double>() == doctest::Approx(26.0).epsilon(1e-3));

    run("move", {{"args", {"Cup"}}, {"to", {-60, 40, 60}}});
    run("moveToContact", {{"args", {"Cup"}}, {"drop", true}, {"gap", 0.5}});
    CHECK(run("meshCheck", {{"args", {"Cup"}}})["box"][0][1].get<double>() == doctest::Approx(0.5).epsilon(1e-3));

    r = run("moveToContact", {{"args", {"Table"}}, {"against", "Wall"}, {"direction", {0, 0, -1}}});
    CHECK(r["touching"] == "Wall");
    CHECK(run("meshCheck", {{"args", {"Table"}}})["box"][0][2].get<double>() == doctest::Approx(-95.0).epsilon(1e-3));
    CHECK_THROWS_AS(run("moveToContact", {{"args", {"Cup"}}, {"against", "Wall"}}), CommandError);
    CHECK_THROWS_AS(run("moveToContact", {{"args", {"Cup"}}, {"against", "Wall"}, {"direction", {0, 1, 0}}}), CommandError);
}

TEST_CASE("expect states targets and checkTargets reports what is off")
{
    run("newScene");
    run("polyCube", {{"name", "Floor"}, {"width", 200}, {"height", 10}, {"depth", 200}, {"position", {0, -5, 0}}});
    run("polyCube", {{"name", "Crate"}, {"width", 60}, {"height", 64}, {"depth", 60}, {"position", {0, 40, 0}}});
    json t = run("expect", {{"args", {"Crate"}}, {"size", {60, 60, 60}}, {"bottom", 0}, {"closed", true}, {"shells", 1}, {"on", {"Floor"}}});
    CHECK_FALSE(t["ok"].get<bool>());
    const std::string failures = t["failures"].dump();
    CHECK(failures.find("size y 64") != std::string::npos);
    CHECK(failures.find("bottom 8") != std::string::npos);
    CHECK(failures.find("not resting on Floor: gap") == std::string::npos); // 8 cm off is apart, not a near gap
    CHECK(failures.find("not resting on Floor") != std::string::npos);
    CHECK(failures.find("shells") == std::string::npos);

    run("setAttr", {{"args", {"Crate.scale", 1, 60.0 / 64.0, 1}}});
    run("moveToContact", {{"args", {"Crate"}}, {"on", "Floor"}});
    json all = run("checkTargets");
    REQUIRE(all.size() == 1);
    CHECK(all[0]["ok"].get<bool>());
    run("expect", {{"args", {"Ghost"}}, {"bottom", 0}});
    CHECK(run("checkTargets")[1]["failures"][0] == "missing");
    CHECK(run("clearTargets", {{"args", {"Ghost"}}}) == 1);
    run("newScene");
    CHECK(run("checkTargets").empty());
}
