#include <doctest/doctest.h>

#include "TestUtil.h"

#include "extensions/ExtensionManager.h"
#include "io/References.h"
#include "maya/Maya.h"
#include "scene/Graph.h"

#include <algorithm>
#include <filesystem>
#include <fstream>

using namespace lila;
using namespace puptest;
namespace fs = std::filesystem;

namespace
{
/** A left leg defined as a HumanIK character, with a scrap of its control rig. */
constexpr const char* kHumanIkScene = R"(//Maya ASCII 2024 scene
requires maya "2024";
currentUnit -l centimeter -a degree -t film;
createNode joint -n "hips";
	setAttr ".t" -type "double3" 0 100 0 ;
createNode joint -n "thigh_l" -p "hips";
	setAttr ".t" -type "double3" 10 0 0 ;
createNode joint -n "knee_l" -p "thigh_l";
	setAttr ".t" -type "double3" 0 -45 4 ;
createNode joint -n "ankle_l" -p "knee_l";
	setAttr ".t" -type "double3" 0 -45 -4 ;
createNode joint -n "ball_l" -p "ankle_l";
	setAttr ".t" -type "double3" 0 -7 12 ;
createNode joint -n "toe_l" -p "ball_l";
	setAttr ".t" -type "double3" 0 0 8 ;
createNode transform -n "Hero_Ctrl_Reference";
createNode hikFKJoint -n "Hero_Ctrl_Hips" -p "Hero_Ctrl_Reference";
createNode hikIKEffector -n "Hero_Ctrl_LeftAnkleEffector" -p "Hero_Ctrl_Reference";
createNode HIKCharacterNode -n "Hero";
connectAttr "hips.ch" "Hero.Hips";
connectAttr "thigh_l.ch" "Hero.LeftUpLeg";
connectAttr "knee_l.ch" "Hero.LeftLeg";
connectAttr "ankle_l.ch" "Hero.LeftFoot";
connectAttr "ball_l.ch" "Hero.LeftToeBase";
)";

maya::ImportResult importHumanIk()
{
    const fs::path file = fs::temp_directory_path() / "lila_humanik_test.ma";
    std::ofstream(file) << kHumanIkScene;
    io::refs::clear();
    run("newScene");
    maya::ImportResult r = maya::importMaya(graph(), file);
    REQUIRE(r.ok);
    return r;
}

bool mentions(const std::vector<std::string>& lines, const std::string& text)
{
    return std::ranges::any_of(lines, [&](const std::string& l) { return l.find(text) != std::string::npos; });
}
} // namespace

TEST_CASE("puppeteer: a HumanIK character from Maya becomes a Puppeteer character")
{
    loadPuppeteer();
    const maya::ImportResult r = importHumanIk();
    CHECK(mentions(r.converted, "HumanIK character 'Hero' to Puppeteer character"));
    CHECK(!mentions(r.skipped, "HumanIK"));
    CHECK(!mentions(r.skipped, "hikIKEffector"));
    CHECK(!graph().find("Hero_Ctrl_Reference"));
    CHECK(!graph().find("Hero_Ctrl_Hips"));

    const json info = run("puppeteerCharacterInfo", {{"args", {"Hero"}}});
    CHECK(info["root"] == "hips");
    std::vector<std::string> kinds;
    for (const json& e : info["elements"])
        kinds.push_back(e["type"].get<std::string>());
    CHECK(std::ranges::count(kinds, "ikChain") == 1);
    CHECK(std::ranges::count(kinds, "reverseFoot") == 1);
}

TEST_CASE("puppeteer: without Puppeteer a HumanIK character is reported and its control rig kept")
{
    extensions::ExtensionManager& em = extensions::ExtensionManager::get();
    run("newScene");
    if (ops::find("puppeteerCharacter"))
        em.unload("Puppeteer");
    const maya::ImportResult r = importHumanIk();
    CHECK(mentions(r.warnings, "Puppeteer extension is not loaded"));
    CHECK(mentions(r.skipped, "HumanIK node 'Hero'"));
    CHECK(graph().find("Hero_Ctrl_Reference"));
    loadPuppeteer();
}
