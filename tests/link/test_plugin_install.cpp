#include <doctest/doctest.h>

#include "TestUtil.h"

#include "core/Paths.h"
#include "core/SystemMemory.h"
#include "link/PluginInstall.h"
#include "link/UnrealLink.h"

#include <fstream>
#include <sstream>

using namespace lila;
using namespace lila::link;
using namespace linktest;
using json = nlohmann::json;
namespace fs = std::filesystem;

namespace
{
std::string read(const fs::path& p)
{
    std::ifstream in(p, std::ios::binary);
    std::stringstream s;
    s << in.rdbuf();
    return s.str();
}

bool enabled(const std::string& text, const std::string& name)
{
    const json j = json::parse(text);
    for (const json& p : j.value("Plugins", json::array()))
        if (p.value("Name", std::string()) == name)
            return p.value("Enabled", false);
    return false;
}
} // namespace

TEST_CASE("enablePluginInUproject adds or enables the entry and keeps the rest as written")
{
    SUBCASE("no Plugins array: one is added in the file's indent")
    {
        const std::string in = "{\n\t\"FileVersion\": 3,\n\t\"EngineAssociation\": \"5.9\"\n}\n";
        const std::string out = enablePluginInUproject(in, "LilaLink");
        CHECK(enabled(out, "LilaLink"));
        CHECK(out.starts_with("{\n\t\"FileVersion\": 3,\n\t\"EngineAssociation\": \"5.9\",\n\t\"Plugins\": [\n\t\t{\n\t\t\t\"Name\": \"LilaLink\""));
        CHECK(out.ends_with("\t]\n}\n"));
    }
    SUBCASE("one-line Plugins array stays on one line")
    {
        const std::string in = "{\n\t\"Plugins\": [ { \"Name\": \"Vroom\", \"Enabled\": true } ]\n}";
        const std::string out = enablePluginInUproject(in, "LilaLink");
        CHECK(out == "{\n\t\"Plugins\": [ { \"Name\": \"Vroom\", \"Enabled\": true }, { \"Name\": \"LilaLink\", \"Enabled\": true } ]\n}");
    }
    SUBCASE("multi-line array gets an entry like its others, CRLF kept")
    {
        const std::string in = "{\r\n\t\"Plugins\": [\r\n\t\t{\r\n\t\t\t\"Name\": \"ModelingToolsEditorMode\",\r\n\t\t\t\"Enabled\": true\r\n\t\t}\r\n\t]\r\n}\r\n";
        const std::string out = enablePluginInUproject(in, "LilaLink");
        CHECK(enabled(out, "LilaLink"));
        CHECK(enabled(out, "ModelingToolsEditorMode"));
        CHECK(out.find("\t\t},\r\n\t\t{\r\n\t\t\t\"Name\": \"LilaLink\",\r\n\t\t\t\"Enabled\": true\r\n\t\t}\r\n\t]") != std::string::npos);
        CHECK(out.find("\n") == out.find("\r\n") + 1);
    }
    SUBCASE("a disabled entry is switched on in place, other keys left alone")
    {
        const std::string in = R"({"Plugins": [{"Name": "LilaLink", "Enabled": false, "MarketplaceURL": "x"}], "Modules": []})";
        CHECK(enablePluginInUproject(in, "LilaLink") == R"({"Plugins": [{"Name": "LilaLink", "Enabled": true, "MarketplaceURL": "x"}], "Modules": []})");
    }
    SUBCASE("an enabled entry is left as it is")
    {
        const std::string in = R"({"Plugins": [{"Name": "LilaLink", "Enabled": true}]})";
        CHECK(enablePluginInUproject(in, "LilaLink") == in);
    }
    SUBCASE("a plugin named only inside another key's value doesn't count")
    {
        const std::string in = R"({"Description": "LilaLink", "Plugins": []})";
        const std::string out = enablePluginInUproject(in, "LilaLink");
        CHECK(enabled(out, "LilaLink"));
        CHECK(json::parse(out)["Description"] == "LilaLink");
    }
    CHECK_THROWS(enablePluginInUproject("[1, 2]", "LilaLink"));
}

TEST_CASE("installPlugin copies LilaLink's source into the project, replaces an old copy and enables it")
{
    const fs::path source = paths::ueDir() / "LilaLink";
    REQUIRE(fs::exists(source / "LilaLink.uplugin"));
    const fs::path proj = tempDir("install");
    std::ofstream(proj / "Crates.uproject") << "{\n\t\"FileVersion\": 3,\n\t\"Plugins\": [ { \"Name\": \"Vroom\", \"Enabled\": true } ]\n}\n";
    const fs::path old = proj / "Plugins" / "LilaLink";
    fs::create_directories(old / "Binaries" / "Win64");
    fs::create_directories(old / "Intermediate");
    std::ofstream(old / "LilaLink.uplugin") << R"({"VersionName": "0.5.0"})";
    std::ofstream(old / "Binaries" / "Win64" / "UnrealEditor-LilaLink.dll") << "stale";
    std::ofstream(old / "Source.removed") << "gone";

    const json r = installPlugin(proj, {}, false);
    CHECK(r["previousVersion"] == "0.5.0");
    CHECK(r["version"] == json::parse(read(source / "LilaLink.uplugin"))["VersionName"]);
    CHECK(r["enabled"] == true);
    CHECK(fs::exists(old / "Source"));
    CHECK(read(old / "LilaLink.uplugin") == read(source / "LilaLink.uplugin"));
    CHECK_FALSE(fs::exists(old / "Binaries"));
    CHECK_FALSE(fs::exists(old / "Intermediate"));
    CHECK_FALSE(fs::exists(old / "Source.removed"));
    CHECK(enabled(read(proj / "Crates.uproject"), "LilaLink"));
    CHECK(read(proj / "Crates.uproject").find("{ \"Name\": \"Vroom\", \"Enabled\": true }, { \"Name\": \"LilaLink\"") != std::string::npos);

    // Again on the same version: the .uproject is already right and stays untouched.
    CHECK(installPlugin(proj, {}, false)["enabled"] == false);
    fs::remove_all(proj);
}

TEST_CASE("installPlugin refuses while the project's editor is open and needs exactly one .uproject")
{
    const fs::path proj = tempDir("install_open");
    std::ofstream(proj / "Crates.uproject") << "{}";
    fs::create_directories(proj / "Saved" / "LilaLink");
    std::ofstream(proj / "Saved" / "LilaLink" / "port.json") << json({{"port", 8799}, {"pid", currentProcessId()}}).dump();
    CHECK_THROWS_WITH(installPlugin(proj), doctest::Contains("Close it"));
    CHECK_FALSE(fs::exists(proj / "Plugins"));
    CHECK(read(proj / "Crates.uproject") == "{}");

    fs::remove_all(proj / "Saved");
    std::ofstream(proj / "Other.uproject") << "{}";
    CHECK_THROWS_WITH(installPlugin(proj), doctest::Contains("more than one"));
    CHECK_THROWS_WITH(installPlugin(tempDir("install_empty")), doctest::Contains("no .uproject"));
    fs::remove_all(proj);
}

TEST_CASE("pluginOlderThan compares LilaLink versions by number")
{
    CHECK(pluginOlderThan("0.6.9", "0.7.0"));
    CHECK(pluginOlderThan("0.7", "0.7.1"));
    CHECK_FALSE(pluginOlderThan("0.7.0", "0.7.0"));
    CHECK_FALSE(pluginOlderThan("0.10.0", "0.7.0"));
    CHECK(pluginOlderThan("", "0.7.0"));
    CHECK(pluginOlderThan("unknown", "0.7.0"));
    CHECK_FALSE(pluginOlderThan(json::parse(read(paths::ueDir() / "LilaLink" / "LilaLink.uplugin"))["VersionName"].get<std::string>(),
                                kMinPluginVersion));
}
