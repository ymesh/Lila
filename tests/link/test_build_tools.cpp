#include <doctest/doctest.h>

#include "TestUtil.h"

#include "core/Paths.h"
#include "link/BuildTools.h"
#include "link/PluginInstall.h"

#include <fstream>
#include <sstream>

using namespace lila;
using namespace lila::link;
using namespace linktest;
using json = nlohmann::json;
namespace fs = std::filesystem;

namespace
{
std::string readText(const fs::path& p)
{
    std::ifstream in(p, std::ios::binary);
    std::stringstream s;
    s << in.rdbuf();
    return s.str();
}

void write(const fs::path& p, const std::string& text)
{
    fs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary) << text;
}

/** An engine folder with what the toolchain check and build reads, as UE 5.8 ships them. */
fs::path fakeEngine(const char* name, bool runUat = true)
{
    const fs::path engine = tempDir(name);
    write(engine / "Engine" / "Build" / "Build.version",
          R"({"MajorVersion": 5, "MinorVersion": 8, "PatchVersion": 4, "CompatibleChangelist": 55116800, "BranchName": "++UE5+Release-5.8"})");
    write(engine / "Engine" / "Binaries" / "Win64" / "UnrealEditor.modules", R"({"BuildId": "55116800", "Modules": {}})");
    write(engine / "Engine" / "Config" / "Windows" / "Windows_SDK.json", R"({
        "MainVersion": "10.0.22621.0", "MinVersion": "10.0.19041.0", "MaxVersion": "10.9.99999.0",
        "MinimumVisualCppVersion": "14.38.33130",
        "BannedVisualCppVersions": ["14.50.0-14.50.35722", "14.44.0-14.44.35210", "14.40.0-14.43.99999", "14.39.0-14.39.99999"],
        "VisualStudioSuggestedComponents": ["Microsoft.Net.Component.4.6.2.TargetingPack", "Microsoft.VisualStudio.Component.VC.Tools.x86.x64",
            "Microsoft.VisualStudio.Component.Windows11SDK.22621", "Microsoft.VisualStudio.Component.VC.Llvm.Clang",
            "Microsoft.VisualStudio.Workload.CoreEditor", "Microsoft.VisualStudio.Workload.NativeGame", "Component.Unreal.Ide"],
        "VisualStudio2022SuggestedComponents": ["Microsoft.VisualStudio.Component.VC.14.44.17.14.x86.x64", "Microsoft.VisualStudio.Component.VC.14.44.17.14.ATL"]
    })");
    if (runUat)
        write(engine / "Engine" / "Build" / "BatchFiles" / "RunUAT.bat", "@echo off\n");
    return engine;
}
} // namespace

TEST_CASE("versions compare by number and ranges include their ends")
{
    CHECK(parseVersion("14.44.35211") == std::vector<int>{14, 44, 35211});
    CHECK(inVersionRange("14.44.35207", "14.44.0-14.44.35210"));
    CHECK_FALSE(inVersionRange("14.44.35211", "14.44.0-14.44.35210"));
    CHECK(inVersionRange("14.41.34120", "14.40.0-14.43.99999"));
    CHECK(inVersionRange("10.0.26100.0", "10.0.19041.0-10.9.99999.0"));
}

TEST_CASE("checkToolchain takes the engine's minimum and banned compilers and its SDK range into account")
{
    const fs::path engine = fakeEngine("toolchain");
    // This machine's mix: a banned 14.44 and 14.50, and a 14.38 that is the minimum.
    Toolchain t = checkToolchain(engine, std::vector<std::string>{"14.44.35207", "14.50.35717", "14.38.33130"}, std::vector<std::string>{"10.0.22621.0"});
    CHECK(t.engine.version == "5.8.4");
    CHECK(t.toolset == "14.38.33130");
    CHECK(t.sdk == "10.0.22621.0");
    CHECK(t.ready());

    t = checkToolchain(engine, std::vector<std::string>{"14.44.35207", "14.37.32822"}, std::vector<std::string>{"10.0.18362.0"});
    CHECK_FALSE(t.ready());
    REQUIRE(t.missing.size() == 2);
    CHECK(t.missing[0].find("14.44.35207, 14.37.32822") != std::string::npos);
    CHECK(t.missing[1].find("10.0.19041.0") != std::string::npos);

    t = checkToolchain(engine, std::vector<std::string>{}, std::vector<std::string>{});
    CHECK(t.missing[0] == "the Visual Studio C++ build tools");

    CHECK_FALSE(checkToolchain(fakeEngine("toolchain_nouat", false), std::vector<std::string>{"14.38.33130"},
                               std::vector<std::string>{"10.0.22621.0"})
                    .ready());
}

TEST_CASE("Build Tools arguments install the engine's own components without its IDE parts")
{
    const Toolchain t = checkToolchain(fakeEngine("toolchain_args"), std::vector<std::string>{}, std::vector<std::string>{});
    const std::vector<std::string> args = buildToolsArgs(t);
    auto has = [&](const std::string& a) { return std::ranges::find(args, a) != args.end(); };
    CHECK(args[0] == "--passive");
    CHECK(has("--wait"));
    CHECK(has("Microsoft.VisualStudio.Workload.VCTools"));
    CHECK(has("Microsoft.VisualStudio.Component.VC.Tools.x86.x64"));
    CHECK(has("Microsoft.VisualStudio.Component.Windows11SDK.22621"));
    CHECK(has("Microsoft.Net.Component.4.6.2.TargetingPack"));
    CHECK(has("Microsoft.VisualStudio.Component.VC.14.44.17.14.x86.x64"));
    CHECK_FALSE(has("Microsoft.VisualStudio.Workload.CoreEditor"));
    CHECK_FALSE(has("Microsoft.VisualStudio.Workload.NativeGame"));
    CHECK_FALSE(has("Component.Unreal.Ide"));
    CHECK_FALSE(has("Microsoft.VisualStudio.Component.VC.Llvm.Clang"));
    CHECK_FALSE(has("--quiet"));
}

TEST_CASE("RunUAT BuildPlugin builds for the editor, and its progress comes from UnrealBuildTool's counter")
{
    const fs::path engine = fakeEngine("uat");
    const std::vector<std::string> uat = buildPluginArgs(engine, "D:/Cache/source/LilaLink/LilaLink.uplugin", "D:/Cache/package");
    REQUIRE(uat.size() >= 6);
    CHECK(uat[0] == "cmd.exe");
    CHECK(uat[2].ends_with("Engine\\Build\\BatchFiles\\RunUAT.bat"));
    CHECK(uat[3] == "BuildPlugin");
    CHECK(uat[4] == "-Plugin=D:\\Cache\\source\\LilaLink\\LilaLink.uplugin");
    CHECK(uat[5] == "-Package=D:\\Cache\\package");
    CHECK(std::ranges::find(uat, "-NoTargetPlatforms") != uat.end());
    CHECK(*buildProgress("[12/48] Compile [x64] Module.LilaLink.cpp") == doctest::Approx(0.25));
    CHECK_FALSE(buildProgress("Running UnrealBuildTool"));
}

TEST_CASE("installPlugin builds before touching the project, and a kept build for the same engine goes in with its binaries")
{
    const fs::path engine = fakeEngine("install_engine");
    const EngineBuild b = engineBuild(engine);
    CHECK(b.buildId == "55116800");
    const fs::path source = tempDir("install_source");
    write(source / "LilaLink.uplugin", R"({"VersionName": "9.9.1"})");
    write(source / "Source" / "LilaLink" / "LilaLink.Build.cs", "// module");

    const fs::path project = tempDir("install_built");
    write(project / "Game.uproject", json{{"FileVersion", 3}, {"EngineAssociation", paths::toUtf8(engine)}}.dump());
    CHECK(engineRootFor(project / "Game.uproject") == engine);

    // Nothing kept and no RunUAT: the build can't run, and the project is left alone.
    fs::remove(engine / "Engine" / "Build" / "BatchFiles" / "RunUAT.bat");
    CHECK_THROWS_WITH(installPlugin(project, source, true), doctest::Contains("RunUAT"));
    CHECK_FALSE(fs::exists(project / "Plugins"));

    // A build kept for another engine build doesn't count.
    const fs::path cache = pluginBuildCache(b, "9.9.1");
    write(cache / "Binaries" / "Win64" / "UnrealEditor.modules", R"({"BuildId": "11111111", "Modules": {}})");
    CHECK_THROWS(installPlugin(project, source, true));

    write(cache / "Binaries" / "Win64" / "UnrealEditor.modules", R"({"BuildId": "55116800", "Modules": {"LilaLink": "UnrealEditor-LilaLink.dll"}})");
    write(cache / "Binaries" / "Win64" / "UnrealEditor-LilaLink.dll", "built");
    const json r = installPlugin(project, source, true);
    CHECK(r["built"] == true);
    CHECK(r["cached"] == true);
    const fs::path plugin = project / "Plugins" / "LilaLink";
    CHECK(readText(plugin / "Binaries" / "Win64" / "UnrealEditor-LilaLink.dll") == "built");
    CHECK(binariesBuildId(plugin / "Binaries") == "55116800");
    CHECK(fs::exists(plugin / "Source" / "LilaLink" / "LilaLink.Build.cs"));
    CHECK(readText(project / "Game.uproject").find("LilaLink") != std::string::npos);
}

TEST_CASE("installPlugin refuses while the project's log is held open by an editor")
{
    const fs::path project = tempDir("install_log");
    write(project / "Game.uproject", "{}");
    write(project / "Saved" / "Logs" / "Game.log", "LogInit: started");
    {
        std::ofstream held(project / "Saved" / "Logs" / "Game.log", std::ios::app);
#ifdef _WIN32
        CHECK(projectEditorOpen(project));
        CHECK_THROWS_WITH(installPlugin(project, {}, false), doctest::Contains("Close it"));
#endif
    }
    CHECK_FALSE(projectEditorOpen(project));
}
