#include <doctest/doctest.h>

#include "ops/Command.h"
#include "scene/Graph.h"
#include "scene/Ink.h"
#include "scene/Materials.h"

using namespace lila;
using namespace lila::scene;

namespace inkTests
{
json inkCmd(const char* name, json call = json::object()) { return ops::execute(name, call); }
Node& inkNode(const std::string& name) { return *Graph::current().find(name); }
} // namespace inkTests
using namespace inkTests;

TEST_CASE("Ink: name patterns")
{
    CHECK(ink::nameMatches("*", "Anything"));
    CHECK(ink::nameMatches("Rock*", "Rock12"));
    CHECK(ink::nameMatches("R?ck", "Rock"));
    CHECK(ink::nameMatches("*Wall*", "OldWallBroken"));
    CHECK_FALSE(ink::nameMatches("Rock*", "BigRock"));
    CHECK_FALSE(ink::nameMatches("R?ck", "Rck"));
    CHECK(ink::nameMatches("", ""));
}

TEST_CASE("Ink: Line Sets, presets, membership by name, parent and object set, priority order")
{
    inkCmd("newScene");
    const std::string hero = inkCmd("polyCube", {{"name", "Hero"}})[0];
    const std::string rock = inkCmd("polyCube", {{"name", "Rock1"}})[0];
    const std::string crate = inkCmd("polyCube", {{"name", "Crate"}})[0];
    Graph& g = Graph::current();

    const std::string toon = inkCmd("inkSet", {{"name", "Toon"}, {"preset", "Toon"}});
    CHECK(inkNode(toon).as<double>(ink::kWidth) == doctest::Approx(1.0));
    CHECK(inkNode(toon).as<int64_t>(ink::kWidthUnits) == 1); // cm: thinner with distance
    CHECK(inkNode(toon).as<bool>(ink::kIntersections));
    CHECK(ink::coversAll(inkNode(toon)));
    CHECK(ink::includes(g, inkNode(toon), inkNode(crate).id()));
    CHECK_THROWS_AS(inkCmd("inkSet", {{"preset", "Nope"}}), CommandError);

    const std::string rocks = inkCmd("inkSet", {{"name", "Rocks"}, {"include", "Rock*"}});
    CHECK_FALSE(ink::coversAll(inkNode(rocks)));
    CHECK(ink::includes(g, inkNode(rocks), inkNode(rock).id()));
    CHECK_FALSE(ink::includes(g, inkNode(rocks), inkNode(hero).id()));

    // A parent's name takes its children; an object set's name takes its members.
    const std::string grp = inkCmd("group", {{"args", {crate}}, {"name", "Props"}});
    inkCmd("setAttr", {{"args", {rocks + ".include", "Rock* Props"}}});
    CHECK(ink::includes(g, inkNode(rocks), inkNode("Crate").id()));
    inkCmd("setAttr", {{"args", {rocks + ".exclude", "Crate"}}});
    CHECK_FALSE(ink::includes(g, inkNode(rocks), inkNode("Crate").id()));
    inkCmd("setAttr", {{"args", {rocks + ".include", "Heroes"}}});
    inkCmd("setAttr", {{"args", {rocks + ".exclude", ""}}});
    inkCmd("createSet", {{"args", {hero}}, {"name", "Heroes"}});
    CHECK(ink::includes(g, inkNode(rocks), inkNode(hero).id()));

    // Drawing order: priority, then name.
    inkCmd("setAttr", {{"args", {rocks + ".priority", -1}}});
    std::vector<Node*> order = ink::sets(g);
    REQUIRE(order.size() == 2);
    CHECK(order[0]->name() == rocks);
    inkCmd("setAttr", {{"args", {rocks + ".enabled", false}}});
    CHECK(ink::sets(g).size() == 1);
    CHECK(inkCmd("inkSet", {{"existing", true}}) == toon);
}

TEST_CASE("Ink: inkInclude puts objects in and out of a Line Set by name")
{
    inkCmd("newScene");
    const std::string a = inkCmd("polyCube", {{"name", "Alpha"}})[0];
    const std::string b = inkCmd("polyCube", {{"name", "Beta"}})[0];
    Graph& g = Graph::current();
    const std::string all = inkCmd("inkSet", {{"name", "All"}});
    inkCmd("inkInclude", {{"args", {a}}, {"set", all}, {"on", false}});
    CHECK_FALSE(ink::includes(g, inkNode(all), inkNode(a).id()));
    CHECK(ink::includes(g, inkNode(all), inkNode(b).id()));
    inkCmd("inkInclude", {{"args", {a}}, {"set", all}, {"on", true}});
    CHECK(ink::includes(g, inkNode(all), inkNode(a).id()));
    CHECK(ink::coversAll(inkNode(all)));

    const std::string some = inkCmd("inkSet", {{"name", "Some"}, {"include", "Beta"}});
    inkCmd("inkInclude", {{"args", {a}}, {"set", some}});
    CHECK(ink::includes(g, inkNode(some), inkNode(a).id()));
    // Taking out the last named object keeps the list, so the set does not take in everything.
    inkCmd("inkInclude", {{"args", {b}}, {"set", some}, {"on", false}});
    inkCmd("inkInclude", {{"args", {a}}, {"set", some}, {"on", false}});
    CHECK_FALSE(ink::includes(g, inkNode(some), inkNode(a).id()));
    CHECK_FALSE(ink::includes(g, inkNode(some), inkNode(b).id()));
    inkCmd("undo");
    CHECK(ink::includes(g, inkNode(some), inkNode(a).id()));
}

TEST_CASE("Ink: object overrides add attrs, undo, and clear")
{
    inkCmd("newScene");
    const std::string cube = inkCmd("polyCube", {{"name", "Box"}})[0];
    CHECK(inkNode(cube).type().attrIndex(ink::kObjectWidth) < 0);
    inkCmd("inkObject", {{"args", {cube}}, {"width", 2.5}, {"color", {1.0, 0.0, 0.0}}});
    const json got = inkCmd("inkObject", {{"args", {cube}}});
    const json& o = got.begin().value();
    CHECK(o["width"].get<double>() == doctest::Approx(2.5));
    CHECK(o["colorMix"].get<double>() == doctest::Approx(1.0));
    CHECK(o["lines"].get<bool>());
    inkCmd("inkObject", {{"args", {cube}}, {"lines", false}});
    CHECK_FALSE(inkCmd("inkObject", {{"args", {cube}}}).begin().value()["lines"].get<bool>());
    inkCmd("undo");
    CHECK(inkCmd("inkObject", {{"args", {cube}}}).begin().value()["lines"].get<bool>());
    inkCmd("inkObject", {{"args", {cube}}, {"clear", true}});
    CHECK(inkNode(cube).type().attrIndex(ink::kObjectWidth) < 0);
}

TEST_CASE("Ink: materials carry ink attrs")
{
    inkCmd("newScene");
    const std::string m = inkCmd("createMaterial", {{"args", {"M_Ink"}}});
    const Node* n = materials::find(Graph::current(), m);
    REQUIRE(n);
    CHECK(n->as<bool>(material::kInkLines));
    CHECK(n->as<double>(material::kInkWidth) == doctest::Approx(1.0));
    inkCmd("setAttr", {{"args", {m + ".inkLines", false}}});
    CHECK_FALSE(n->as<bool>(material::kInkLines));
}
