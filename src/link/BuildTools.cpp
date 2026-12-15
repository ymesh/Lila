#include "link/BuildTools.h"

#include "core/Log.h"
#include "core/Paths.h"
#include "core/Profile.h"
#include "link/PluginInstall.h"
#include "link/UnrealLink.h"
#include "ops/Command.h"
#include "vcs/Process.h"

#include <algorithm>
#include <fstream>
#include <regex>
#include <sstream>
#include <stdexcept>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace lila::link
{
using json = nlohmann::json;

namespace
{
json readJson(const fs::path& p)
{
    std::ifstream in(p, std::ios::binary);
    if (!in)
        return json();
    json j = json::parse(in, nullptr, false);
    return j.is_discarded() ? json() : j;
}

std::vector<std::string> strings(const json& j, const char* key)
{
    std::vector<std::string> out;
    if (j.is_object() && j.contains(key) && j[key].is_array())
        for (const json& v : j[key])
            if (v.is_string())
                out.push_back(v.get<std::string>());
    return out;
}

#ifdef _WIN32
std::optional<std::wstring> registryString(HKEY root, const std::wstring& key, const std::wstring& value)
{
    DWORD size = 0;
    if (RegGetValueW(root, key.c_str(), value.c_str(), RRF_RT_REG_SZ, nullptr, nullptr, &size) != ERROR_SUCCESS || size == 0)
        return std::nullopt;
    std::wstring out(size / sizeof(wchar_t), L'\0');
    if (RegGetValueW(root, key.c_str(), value.c_str(), RRF_RT_REG_SZ, nullptr, out.data(), &size) != ERROR_SUCCESS)
        return std::nullopt;
    out.resize(wcslen(out.c_str()));
    return out;
}
#endif

bool isEngineRoot(const fs::path& p)
{
    std::error_code ec;
    return fs::exists(p / "Engine" / "Build" / "Build.version", ec);
}

std::string cacheKeySafe(std::string s)
{
    for (char& c : s)
        if (!std::isalnum(static_cast<unsigned char>(c)) && c != '.' && c != '-' && c != '_')
            c = '_';
    return s;
}

std::string pluginVersionOf(const fs::path& uplugin)
{
    const json j = readJson(uplugin);
    return j.is_object() ? j.value("VersionName", std::string()) : std::string();
}

/** For the error a failed build throws: the output's error lines, or its last lines when none says error. */
std::string buildErrors(const std::string& text, size_t lines)
{
    std::vector<std::string> all, errors;
    std::istringstream in(text);
    for (std::string line; std::getline(in, line);)
    {
        line = vcs::trim(line);
        if (line.empty())
            continue;
        all.push_back(line);
        if (line.find(": error") != std::string::npos || line.find(": fatal error") != std::string::npos || line.starts_with("ERROR:") ||
            line.find("longer than 260 characters") != std::string::npos)
            errors.push_back(line);
    }
    const std::vector<std::string>& pick = errors.empty() ? all : errors;
    std::string out;
    const size_t from = errors.empty() ? (pick.size() > lines ? pick.size() - lines : 0) : 0;
    for (size_t i = from; i < std::min(pick.size(), from + lines); ++i)
        out += pick[i] + "\n";
    return out;
}

/** A path with backslashes, as cmd.exe and batch files expect. */
std::string nativePath(fs::path p)
{
    const std::u8string s = p.make_preferred().u8string();
    return std::string(s.begin(), s.end());
}

/** A short folder for one build: <temp>/LLB/<hash of the cache folder>. */
fs::path shortBuildDir(const fs::path& cache)
{
    return fs::temp_directory_path() / "LLB" / std::format("{:08x}", uint32_t(std::hash<std::string>{}(paths::toUtf8(cache))));
}

int compareVersions(const std::vector<int>& a, const std::vector<int>& b)
{
    for (size_t i = 0; i < std::max(a.size(), b.size()); ++i)
    {
        const int x = i < a.size() ? a[i] : 0, y = i < b.size() ? b[i] : 0;
        if (x != y)
            return x < y ? -1 : 1;
    }
    return 0;
}

/** Copies a plugin's source, leaving out what a build makes. */
void copyPluginSource(const fs::path& from, const fs::path& to)
{
    fs::create_directories(to);
    for (const fs::directory_entry& e : fs::directory_iterator(from))
    {
        const std::string name = paths::toUtf8(e.path().filename());
        if (name == "Binaries" || name == "Intermediate")
            continue;
        if (e.is_directory())
            fs::copy(e.path(), to / e.path().filename(), fs::copy_options::recursive | fs::copy_options::overwrite_existing);
        else
            fs::copy_file(e.path(), to / e.path().filename(), fs::copy_options::overwrite_existing);
    }
}
} // namespace

std::optional<fs::path> engineRootFor(const fs::path& uproject)
{
    const json j = readJson(uproject);
    const std::string association = j.is_object() ? j.value("EngineAssociation", std::string()) : std::string();
    // An empty association is a project inside an engine tree.
    if (association.empty())
    {
        for (fs::path p = uproject.parent_path(); !p.empty() && p != p.root_path(); p = p.parent_path())
            if (isEngineRoot(p))
                return p;
        return std::nullopt;
    }
#ifdef _WIN32
    const std::wstring wide = paths::fromUtf8(association).wstring();
    if (auto dir = registryString(HKEY_CURRENT_USER, L"Software\\Epic Games\\Unreal Engine\\Builds", wide); dir && isEngineRoot(*dir))
        return fs::path(*dir);
    if (auto dir = registryString(HKEY_LOCAL_MACHINE, L"SOFTWARE\\EpicGames\\Unreal Engine\\" + wide, L"InstalledDirectory"); dir && isEngineRoot(*dir))
        return fs::path(*dir);
#endif
    if (isEngineRoot(paths::fromUtf8(association)))
        return paths::fromUtf8(association);
    return std::nullopt;
}

EngineBuild engineBuild(const fs::path& engineRoot)
{
    EngineBuild b;
    const json v = readJson(engineRoot / "Engine" / "Build" / "Build.version");
    if (v.is_object())
    {
        b.version = std::format("{}.{}.{}", v.value("MajorVersion", 0), v.value("MinorVersion", 0), v.value("PatchVersion", 0));
        b.branch = v.value("BranchName", std::string());
        b.changelist = v.value("CompatibleChangelist", v.value("Changelist", 0));
    }
    b.buildId = binariesBuildId(engineRoot / "Engine" / "Binaries");
    return b;
}

std::vector<int> parseVersion(const std::string& text)
{
    std::vector<int> out;
    std::istringstream in(text);
    for (std::string part; std::getline(in, part, '.');)
    {
        try
        {
            out.push_back(std::stoi(part));
        }
        catch (const std::exception&)
        {
            break;
        }
    }
    return out;
}

bool inVersionRange(const std::string& version, const std::string& range)
{
    const size_t dash = range.find('-');
    const std::vector<int> v = parseVersion(version);
    const std::vector<int> lo = parseVersion(range.substr(0, dash));
    const std::vector<int> hi = dash == std::string::npos ? lo : parseVersion(range.substr(dash + 1));
    return compareVersions(v, lo) >= 0 && compareVersions(v, hi) <= 0;
}

std::vector<std::string> installedToolsets()
{
    std::vector<std::string> out;
#ifdef _WIN32
    const char* pf = std::getenv("ProgramFiles(x86)");
    const fs::path vswhere = fs::path(pf ? pf : "C:\\Program Files (x86)") / "Microsoft Visual Studio" / "Installer" / "vswhere.exe";
    if (!fs::exists(vswhere))
        return out;
    const vcs::ProcessResult r = vcs::systemRunner()->run({.argv = {paths::toUtf8(vswhere), "-products", "*", "-requires",
                                                                    "Microsoft.VisualStudio.Component.VC.Tools.x86.x64", "-property",
                                                                    "installationPath", "-utf8"},
                                                           .timeoutMs = 20000});
    std::istringstream lines(r.out);
    for (std::string line; std::getline(lines, line);)
    {
        const std::string dir = vcs::trim(line);
        std::error_code ec;
        if (!dir.empty())
            for (const fs::directory_entry& e : fs::directory_iterator(paths::fromUtf8(dir) / "VC" / "Tools" / "MSVC", ec))
                if (e.is_directory() && fs::exists(e.path() / "bin" / "Hostx64" / "x64" / "cl.exe", ec))
                    out.push_back(paths::toUtf8(e.path().filename()));
    }
#endif
    return out;
}

std::vector<std::string> installedWindowsSdks()
{
    std::vector<std::string> out;
#ifdef _WIN32
    fs::path root;
    if (auto kits = registryString(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows Kits\\Installed Roots", L"KitsRoot10"))
        root = *kits;
    else
        root = "C:\\Program Files (x86)\\Windows Kits\\10";
    std::error_code ec;
    for (const fs::directory_entry& e : fs::directory_iterator(root / "Include", ec))
        if (fs::exists(e.path() / "um" / "Windows.h", ec) || fs::exists(e.path() / "um" / "windows.h", ec))
            out.push_back(paths::toUtf8(e.path().filename()));
#endif
    return out;
}

Toolchain checkToolchain(const fs::path& engineRoot, const std::optional<std::vector<std::string>>& toolsets,
                         const std::optional<std::vector<std::string>>& sdks)
{
    LILA_ZONE();

    Toolchain t;
    t.engineRoot = engineRoot;
    t.engine = engineBuild(engineRoot);
    t.runUat = fs::exists(engineRoot / "Engine" / "Build" / "BatchFiles" / "RunUAT.bat");
    if (!t.runUat)
        t.missing.push_back("the engine's RunUAT (Engine/Build/BatchFiles/RunUAT.bat) is missing. Reinstall or verify the engine");

    const json sdk = readJson(engineRoot / "Engine" / "Config" / "Windows" / "Windows_SDK.json");
    const std::string minCpp = sdk.value("MinimumVisualCppVersion", std::string("14.38.33130"));
    const std::vector<std::string> banned = strings(sdk, "BannedVisualCppVersions");
    const std::string minSdk = sdk.value("MinVersion", std::string("10.0.19041.0"));
    const std::string maxSdk = sdk.value("MaxVersion", std::string("10.9.99999.0"));

    t.toolsets = toolsets ? *toolsets : installedToolsets();
    std::ranges::sort(t.toolsets, [](const std::string& a, const std::string& b) { return compareVersions(parseVersion(a), parseVersion(b)) > 0; });
    for (const std::string& v : t.toolsets)
        if (compareVersions(parseVersion(v), parseVersion(minCpp)) >= 0 &&
            std::ranges::none_of(banned, [&](const std::string& range) { return inVersionRange(v, range); }))
        {
            t.toolset = v;
            break;
        }
    if (t.toolset.empty())
        t.missing.push_back(t.toolsets.empty() ? "the Visual Studio C++ build tools"
                                               : "a Visual Studio C++ toolset Unreal " + t.engine.version + " accepts (" +
                                                     [&] {
                                                         std::string found;
                                                         for (const std::string& v : t.toolsets)
                                                             found += (found.empty() ? "" : ", ") + v;
                                                         return found;
                                                     }() +
                                                     " are too old or known bad)");

    t.sdks = sdks ? *sdks : installedWindowsSdks();
    std::ranges::sort(t.sdks, [](const std::string& a, const std::string& b) { return compareVersions(parseVersion(a), parseVersion(b)) > 0; });
    for (const std::string& v : t.sdks)
        if (inVersionRange(v, minSdk + "-" + maxSdk))
        {
            t.sdk = v;
            break;
        }
    if (t.sdk.empty())
        t.missing.push_back("a Windows SDK from " + minSdk + " on");

    // The engine's own list, without the IDE: the workloads and the Unreal and Clang extras are for editing, not building.
    t.components.push_back("Microsoft.VisualStudio.Workload.VCTools");
    for (const std::string& c : strings(sdk, "VisualStudioSuggestedComponents"))
        if (c == "Microsoft.VisualStudio.Component.VC.Tools.x86.x64" || c.starts_with("Microsoft.VisualStudio.Component.Windows1") ||
            c.starts_with("Microsoft.Net.Component."))
            t.components.push_back(c);
    for (const std::string& c : strings(sdk, "VisualStudio2022SuggestedComponents"))
        t.components.push_back(c);
    if (std::ranges::find(t.components, "Microsoft.VisualStudio.Component.VC.Tools.x86.x64") == t.components.end())
        t.components.push_back("Microsoft.VisualStudio.Component.VC.Tools.x86.x64");
    return t;
}

json toJson(const Toolchain& t)
{
    return {{"engine", paths::toUtf8(t.engineRoot)},
            {"engineVersion", t.engine.version},
            {"runUat", t.runUat},
            {"toolsets", t.toolsets},
            {"toolset", t.toolset},
            {"sdks", t.sdks},
            {"sdk", t.sdk},
            {"missing", t.missing},
            {"ready", t.ready()},
            {"installArgs", buildToolsArgs(t)},
            {"url", kBuildToolsUrl}};
}

std::vector<std::string> buildToolsArgs(const Toolchain& t)
{
    std::vector<std::string> args = {"--passive", "--wait", "--norestart", "--nocache"};
    for (const std::string& c : t.components)
    {
        args.push_back("--add");
        args.push_back(c);
    }
    return args;
}

std::vector<std::string> buildPluginArgs(const fs::path& engineRoot, const fs::path& uplugin, const fs::path& packageDir)
{
    const fs::path uat = engineRoot / "Engine" / "Build" / "BatchFiles" / "RunUAT.bat";
    return {"cmd.exe", "/c", nativePath(uat), "BuildPlugin", "-Plugin=" + nativePath(uplugin), "-Package=" + nativePath(packageDir), "-NoTargetPlatforms",
            "-unattended", "-nop4"};
}

fs::path pluginBuildCache(const EngineBuild& engine, const std::string& lilaLinkVersion)
{
    const std::string key = cacheKeySafe(std::format("UE{}-CL{}-{}-LilaLink{}", engine.version, engine.changelist,
                                                 engine.buildId.empty() ? std::string("nobuildid") : engine.buildId, lilaLinkVersion));
    return paths::userConfigDir() / "cache" / "lilalink-builds" / key;
}

std::optional<double> buildProgress(const std::string& line)
{
    static const std::regex re(R"(\[(\d+)/(\d+)\])");
    std::smatch m;
    if (!std::regex_search(line, m, re))
        return std::nullopt;
    const double done = std::stod(m[1]), total = std::stod(m[2]);
    return total > 0 ? std::optional(std::clamp(done / total, 0.0, 1.0)) : std::nullopt;
}

std::string binariesBuildId(const fs::path& binaries)
{
    const json modules = readJson(binaries / "Win64" / "UnrealEditor.modules");
    return modules.is_object() ? modules.value("BuildId", std::string()) : std::string();
}

json buildPluginForEngine(const fs::path& engineRoot, const fs::path& source, const std::function<void(double, const std::string&)>& onProgress)
{
    LILA_ZONE();

    const std::string version = pluginVersionOf(source / "LilaLink.uplugin");
    if (version.empty())
        throw std::runtime_error("no LilaLink source at " + paths::toUtf8(source) + ". Reinstall Lila");
    const Toolchain tools = checkToolchain(engineRoot);
    const fs::path cache = pluginBuildCache(tools.engine, version);
    const fs::path log = cache / "build.log";
    auto result = [&](bool cached) {
        return json{{"binaries", paths::toUtf8(cache / "Binaries")}, {"cached", cached}, {"log", paths::toUtf8(log)}, {"version", version},
                    {"engine", tools.engine.version}};
    };
    // A kept build counts only while it still matches the engine's modules (an engine hotfix changes the BuildId).
    if (fs::exists(cache / "Binaries") && (tools.engine.buildId.empty() || binariesBuildId(cache / "Binaries") == tools.engine.buildId))
    {
        log::info("LilaLink {} for Unreal {} comes from an earlier build", version, tools.engine.version);
        return result(true);
    }
    if (!tools.ready())
    {
        std::string missing;
        for (const std::string& m : tools.missing)
            missing += (missing.empty() ? "" : "; ") + m;
        throw std::runtime_error("building LilaLink for Unreal " + tools.engine.version + " needs " + missing +
                                 ". File > Install LilaLink in Project... offers to install them");
    }

    std::error_code ec;
    // UnrealBuildTool refuses paths over 260 characters, and the build's own folders run deep, so it works in a short one.
    const fs::path work = shortBuildDir(cache);
    const fs::path staged = work / "s" / "LilaLink";
    const fs::path package = work / "p";
    fs::remove_all(work, ec);
    fs::create_directories(cache);
    copyPluginSource(source, staged);

    std::string pending;
    vcs::ProcessSpec spec{.argv = buildPluginArgs(engineRoot, staged / "LilaLink.uplugin", package),
                          .cwd = engineRoot / "Engine" / "Build" / "BatchFiles"};
    spec.onOutput = [&](std::string_view chunk) {
        pending.append(chunk);
        for (size_t nl; (nl = pending.find('\n')) != std::string::npos; pending.erase(0, nl + 1))
        {
            const std::string line = vcs::trim(pending.substr(0, nl));
            if (onProgress)
                if (std::optional<double> f = buildProgress(line))
                    onProgress(*f, line);
        }
    };
    if (onProgress)
        onProgress(0.0, "Starting Unreal's build tool");
    log::info("Building LilaLink {} for Unreal {} with {}", version, tools.engine.version, paths::toUtf8(engineRoot));
    const vcs::ProcessResult r = vcs::systemRunner()->run(spec);
    {
        std::ofstream out(log, std::ios::binary | std::ios::trunc);
        out << r.out << r.err;
    }
    const bool builtOk = r.started && r.exitCode == 0 && fs::exists(package / "Binaries");
    const std::string built = builtOk ? binariesBuildId(package / "Binaries") : std::string();
    if (!builtOk || (!tools.engine.buildId.empty() && built != tools.engine.buildId))
    {
        fs::remove_all(work, ec);
        if (!r.started)
            throw std::runtime_error("couldn't start RunUAT: " + r.err);
        if (!builtOk)
            throw std::runtime_error(std::format("building LilaLink for Unreal {} failed (exit code {}). The full log is {}\n{}",
                                                 tools.engine.version, r.exitCode, paths::toUtf8(log), buildErrors(r.out + r.err, 10)));
        throw std::runtime_error(std::format("the LilaLink build is for engine build {}, not {} that Unreal {} loads. The log is {}", built,
                                             tools.engine.buildId, tools.engine.version, paths::toUtf8(log)));
    }
    fs::remove_all(cache / "Binaries", ec);
    fs::rename(package / "Binaries", cache / "Binaries", ec);
    if (ec)
        fs::copy(package / "Binaries", cache / "Binaries", fs::copy_options::recursive | fs::copy_options::overwrite_existing);
    fs::remove_all(work, ec);
    if (onProgress)
        onProgress(1.0, "Built");
    log::info("Built LilaLink {} for Unreal {}", version, tools.engine.version);
    return result(false);
}

void registerBuildToolsCommands()
{
    using T = ArgType;
    ops::registerCommand({
        .name = "unrealToolchain",
        .doc = "Checks what building LilaLink for a project's engine needs against what this computer has. Returns {engine, "
               "engineVersion, runUat, toolsets, toolset, sdks, sdk, missing, ready, installArgs, url}. installArgs are the "
               "Visual Studio Build Tools installer's arguments for the components the engine asks for.",
        .positionalDoc = "projectDir",
        .flags = {{"project", "p", T::String, nullptr, "The project folder or its .uproject."}},
        .undoable = false,
        .run = [](const Args& a) -> json {
            std::string project = a.get<std::string>("project", "");
            if (project.empty() && !a.positional.empty() && a.positional[0].is_string())
                project = a.positional[0].get<std::string>();
            if (project.empty())
                throw CommandError("unrealToolchain: give the Unreal project's folder");
            try
            {
                const fs::path uproject = findUproject(paths::fromUtf8(project));
                const std::optional<fs::path> engine = engineRootFor(uproject);
                if (!engine)
                    throw std::runtime_error("can't find the Unreal engine " + paths::toUtf8(uproject.filename()) +
                                             " uses. Open the project in Unreal once, so the launcher registers its engine");
                return toJson(checkToolchain(*engine));
            }
            catch (const std::exception& e)
            {
                throw CommandError(std::string("unrealToolchain: ") + e.what());
            }
        },
    });
}
} // namespace lila::link
