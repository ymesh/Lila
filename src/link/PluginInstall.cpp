#include "link/PluginInstall.h"

#include "core/Log.h"
#include "core/Paths.h"
#include "core/Profile.h"
#include "core/SystemMemory.h"
#include "link/BuildTools.h"
#include "link/UnrealLink.h"
#include "ops/Command.h"

#include <fstream>
#include <sstream>
#include <stdexcept>

namespace lila::link
{
namespace fs = std::filesystem;
using json = nlohmann::json;

namespace
{
/** Index just past the string starting at i (a quote). */
size_t skipString(const std::string& t, size_t i)
{
    for (++i; i < t.size(); ++i)
    {
        if (t[i] == '\\')
            ++i;
        else if (t[i] == '"')
            return i + 1;
    }
    throw std::runtime_error("unterminated string in .uproject");
}

/** The index of the bracket closing the one at open. */
size_t matching(const std::string& t, size_t open)
{
    int depth = 0;
    for (size_t i = open; i < t.size();)
    {
        const char c = t[i];
        if (c == '"')
        {
            i = skipString(t, i);
            continue;
        }
        if (c == '{' || c == '[')
            ++depth;
        else if ((c == '}' || c == ']') && --depth == 0)
            return i;
        ++i;
    }
    throw std::runtime_error("unbalanced brackets in .uproject");
}

/** Where the value of a key of the object at open starts, or npos. Nested objects are skipped. */
size_t valueOf(const std::string& t, size_t open, const std::string& key)
{
    const size_t close = matching(t, open);
    for (size_t i = open + 1; i < close;)
    {
        const char c = t[i];
        if (c == '{' || c == '[')
        {
            i = matching(t, i) + 1;
            continue;
        }
        if (c != '"')
        {
            ++i;
            continue;
        }
        const size_t end = skipString(t, i);
        size_t j = t.find_first_not_of(" \t\r\n", end);
        if (j != std::string::npos && t[j] == ':')
        {
            if (t.compare(i + 1, end - i - 2, key) == 0)
                return t.find_first_not_of(" \t\r\n", j + 1);
            i = j + 1;
            continue;
        }
        i = end;
    }
    return std::string::npos;
}

/** The whitespace starting the line that holds pos. */
std::string lineIndent(const std::string& t, size_t pos)
{
    const size_t start = t.rfind('\n', pos);
    const size_t from = start == std::string::npos ? 0 : start + 1;
    const size_t end = t.find_first_not_of(" \t", from);
    return t.substr(from, (end == std::string::npos ? t.size() : end) - from);
}

/** The last non-space index before pos. */
size_t lastContent(const std::string& t, size_t pos) { return t.find_last_not_of(" \t\r\n", pos - 1); }

std::string newline(const std::string& t) { return t.find("\r\n") != std::string::npos ? "\r\n" : "\n"; }

std::string entry(const std::string& name, const std::string& indent, const std::string& unit, const std::string& nl)
{
    return indent + "{" + nl + indent + unit + "\"Name\": \"" + name + "\"," + nl + indent + unit + "\"Enabled\": true" + nl + indent + "}";
}

/** Indent unit: what the top-level keys are indented by, a tab when the file is on one line. */
std::string indentUnit(const std::string& t, size_t root)
{
    const size_t key = t.find('"', root);
    const std::string unit = key == std::string::npos ? std::string() : lineIndent(t, key);
    return unit.empty() || t.find('\n', root) > key ? std::string("\t") : unit;
}

std::string readText(const fs::path& p)
{
    std::ifstream in(p, std::ios::binary);
    if (!in)
        throw std::runtime_error("can't read " + paths::toUtf8(p));
    std::stringstream s;
    s << in.rdbuf();
    return s.str();
}

std::string pluginVersion(const fs::path& uplugin)
{
    if (!fs::exists(uplugin))
        return {};
    const json j = json::parse(readText(uplugin), nullptr, false);
    return j.is_object() ? j.value("VersionName", std::string()) : std::string();
}

/** The project's editor, if one is running: its port file names a live process. */
bool editorRunning(const fs::path& projectDir)
{
    for (const Instance& i : readPortFiles({projectDir}))
        if (i.pid > 0 && processRunning(static_cast<unsigned long>(i.pid)))
            return true;
    return false;
}

/** A running editor keeps its project log open without delete sharing, so the log can't be renamed. */
bool logLocked(const fs::path& projectDir)
{
    std::error_code ec;
    for (const fs::directory_entry& e : fs::directory_iterator(projectDir / "Saved" / "Logs", ec))
    {
        if (e.path().extension() != ".log" || paths::toUtf8(e.path().stem()).find("-backup-") != std::string::npos)
            continue;
        fs::path probe = e.path();
        probe += ".lilaprobe";
        fs::rename(e.path(), probe, ec);
        if (ec)
            return true;
        fs::rename(probe, e.path(), ec);
    }
    return false;
}

/** A DLL the editor has loaded can't be renamed on Windows, so this catches editors that left no port file. */
bool binariesLocked(const fs::path& plugin)
{
    std::error_code ec;
    if (!fs::exists(plugin / "Binaries", ec))
        return false;
    for (const fs::directory_entry& e : fs::recursive_directory_iterator(plugin / "Binaries", ec))
    {
        if (e.path().extension() != ".dll")
            continue;
        fs::path probe = e.path();
        probe += ".lilaprobe";
        fs::rename(e.path(), probe, ec);
        if (ec)
            return true;
        fs::rename(probe, e.path(), ec);
    }
    return false;
}

void copySource(const fs::path& from, const fs::path& to)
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

fs::path findUproject(const fs::path& projectDir)
{
    if (projectDir.extension() == ".uproject")
    {
        if (!fs::exists(projectDir))
            throw std::runtime_error("no such project: " + paths::toUtf8(projectDir));
        return projectDir;
    }
    std::vector<fs::path> found;
    std::error_code ec;
    for (const fs::directory_entry& e : fs::directory_iterator(projectDir, ec))
        if (e.path().extension() == ".uproject")
            found.push_back(e.path());
    if (found.empty())
        throw std::runtime_error("no .uproject in " + paths::toUtf8(projectDir) + ": pick the Unreal project's folder");
    if (found.size() > 1)
        throw std::runtime_error("more than one .uproject in " + paths::toUtf8(projectDir) + ": pass the .uproject itself");
    return found.front();
}

std::string enablePluginInUproject(const std::string& text, const std::string& name)
{
    const json parsed = json::parse(text, nullptr, false);
    if (!parsed.is_object())
        throw std::runtime_error("the .uproject isn't a JSON object");
    std::string t = text;
    const std::string nl = newline(t);
    const size_t root = t.find('{');
    const std::string unit = indentUnit(t, root);
    const size_t plugins = valueOf(t, root, "Plugins");

    if (plugins == std::string::npos || t[plugins] != '[')
    {
        if (plugins != std::string::npos)
            throw std::runtime_error("the .uproject's Plugins isn't a list");
        const size_t close = matching(t, root);
        const size_t last = lastContent(t, close);
        const std::string list = unit + "\"Plugins\": [" + nl + entry(name, unit + unit, unit, nl) + nl + unit + "]";
        t = t.substr(0, last + 1) + (t[last] == '{' ? "" : ",") + nl + list + nl + t.substr(close);
    }
    else
    {
        const size_t close = matching(t, plugins);
        bool found = false;
        for (size_t i = t.find('{', plugins); i != std::string::npos && i < close; i = t.find('{', matching(t, i) + 1))
        {
            const size_t value = valueOf(t, i, "Name");
            if (value == std::string::npos || t[value] != '"' || t.substr(value + 1, skipString(t, value) - value - 2) != name)
                continue;
            found = true;
            const size_t enabled = valueOf(t, i, "Enabled");
            if (enabled != std::string::npos)
            {
                const size_t end = t.find_first_of(",}\r\n \t", enabled);
                t = t.substr(0, enabled) + "true" + t.substr(end);
            }
            else
            {
                const size_t objClose = matching(t, i);
                const size_t last = lastContent(t, objClose);
                t = t.substr(0, last + 1) + ", \"Enabled\": true" + t.substr(last + 1);
            }
            break;
        }
        if (!found)
        {
            const size_t last = lastContent(t, close);
            const bool empty = t[last] == '[';
            const bool multiline = t.find('\n', plugins) < close || empty;
            std::string add;
            if (multiline)
                add = (empty ? "" : ",") + nl + entry(name, lineIndent(t, plugins) + unit, unit, nl) + (empty ? nl + lineIndent(t, plugins) : "");
            else
                add = std::string(empty ? " " : ", ") + "{ \"Name\": \"" + name + "\", \"Enabled\": true }";
            t = t.substr(0, last + 1) + add + t.substr(last + 1);
        }
    }

    const json check = json::parse(t, nullptr, false);
    bool ok = false;
    if (check.is_object() && check.contains("Plugins"))
        for (const json& p : check["Plugins"])
            ok = ok || (p.value("Name", std::string()) == name && p.value("Enabled", false));
    if (!ok)
        throw std::runtime_error("couldn't enable " + name + " in the .uproject. Enable it in Unreal's Plugins window instead");
    return t;
}

bool projectEditorOpen(const fs::path& projectDir)
{
    return editorRunning(projectDir) || logLocked(projectDir) || binariesLocked(projectDir / "Plugins" / "LilaLink");
}

json installPlugin(const fs::path& projectDir, const fs::path& source, bool build, const std::function<void(double, const std::string&)>& onProgress)
{
    LILA_ZONE();

    const fs::path from = source.empty() ? paths::ueDir() / "LilaLink" : source;
    if (!fs::exists(from / "LilaLink.uplugin"))
        throw std::runtime_error("this Lila has no LilaLink source at " + paths::toUtf8(from) + ". Reinstall Lila");
    const fs::path uproject = findUproject(projectDir);
    const fs::path project = uproject.parent_path();
    const fs::path to = project / "Plugins" / "LilaLink";
    if (projectEditorOpen(project))
        throw std::runtime_error("the Unreal editor has " + paths::toUtf8(uproject.stem()) +
                                 " open. Close it, then install LilaLink again");

    // Built first, so a failed build leaves the project as it was.
    json built = json::object();
    if (build)
    {
        const std::optional<fs::path> engine = engineRootFor(uproject);
        if (!engine)
            throw std::runtime_error("can't find the Unreal engine " + paths::toUtf8(uproject.filename()) +
                                     " uses. Open the project in Unreal once, so the launcher registers its engine");
        built = buildPluginForEngine(*engine, from, onProgress);
    }

    const std::string previous = pluginVersion(to / "LilaLink.uplugin");
    const std::string text = readText(uproject);
    const std::string enabled = enablePluginInUproject(text, "LilaLink");

    if (fs::exists(to))
        fs::remove_all(to);
    copySource(from, to);
    if (build)
        fs::copy(paths::fromUtf8(built.value("binaries", std::string())), to / "Binaries", fs::copy_options::recursive | fs::copy_options::overwrite_existing);
    if (enabled != text)
    {
        std::ofstream out(uproject, std::ios::binary | std::ios::trunc);
        out << enabled;
        if (!out)
            throw std::runtime_error("can't write " + paths::toUtf8(uproject));
    }
    addConfiguredProject(project);

    const std::string version = pluginVersion(to / "LilaLink.uplugin");
    log::info("Installed LilaLink {} in {}{}. {}", version, paths::toUtf8(uproject.stem()),
              previous.empty() ? std::string() : " (replacing " + previous + ")",
              build ? "It is built, so the project opens without a rebuild prompt" : "Unreal builds it the next time the project opens");
    return {{"project", paths::toUtf8(project)},
            {"uproject", paths::toUtf8(uproject)},
            {"plugin", paths::toUtf8(to)},
            {"version", version},
            {"previousVersion", previous},
            {"enabled", enabled != text},
            {"built", build},
            {"cached", built.value("cached", false)},
            {"log", built.value("log", std::string())}};
}

void registerPluginInstallCommands()
{
    using T = ArgType;
    ops::registerCommand({
        .name = "unrealInstallPlugin",
        .doc = "Build the LilaLink plugin that comes with this Lila for an Unreal project's engine, then put it in the project's "
               "Plugins folder, replacing an older copy, and enable it in the .uproject. The project then opens without a rebuild "
               "prompt. Builds are kept per engine and LilaLink version. The project's editor must be closed, and building needs "
               "the C++ tools unrealToolchain reports. Returns {project, uproject, plugin, version, previousVersion, enabled, "
               "built, cached, log}.",
        .positionalDoc = "projectDir",
        .flags = {{"project", "p", T::String, nullptr, "The project folder or its .uproject."},
                  {"build", "b", T::Bool, true, "Build it here. Off, only the source goes in and Unreal offers to compile it."}},
        .undoable = false,
        .run = [](const Args& a) -> json {
            std::string project = a.get<std::string>("project", "");
            if (project.empty() && !a.positional.empty() && a.positional[0].is_string())
                project = a.positional[0].get<std::string>();
            if (project.empty())
                throw CommandError("unrealInstallPlugin: give the Unreal project's folder");
            try
            {
                return installPlugin(paths::fromUtf8(project), {}, a.get<bool>("build", true));
            }
            catch (const fs::filesystem_error& e)
            {
                throw CommandError(std::string("unrealInstallPlugin: ") + e.what());
            }
            catch (const std::runtime_error& e)
            {
                throw CommandError(std::string("unrealInstallPlugin: ") + e.what());
            }
        },
    });
}
} // namespace lila::link
