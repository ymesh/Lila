#include "mcp/AgentHelpers.h"

#include "core/Log.h"
#include "core/Paths.h"
#include "core/Workspace.h"
#include "mcp/McpServer.h"
#include "python/Python.h"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <sstream>

namespace lila::mcp
{
namespace
{
namespace fs = std::filesystem;

/** The folder holding the agent_helpers package: the open workspace's .lila, else Lila's config folder. */
fs::path helpersParent()
{
    const Workspace& ws = Workspace::get();
    return ws.isOpen() ? ws.root() / ".lila" : paths::userConfigDir();
}

fs::path helpersDir() { return helpersParent() / "agent_helpers"; }

std::string pyQuote(const std::string& s)
{
    std::string out = "'";
    for (char c : s)
        out += c == '\\' ? std::string("\\\\") : c == '\'' ? std::string("\\'") : std::string(1, c);
    return out + "'";
}

/** The first line of a module's docstring, read from its file. */
std::string summaryOf(const fs::path& file)
{
    std::ifstream in(file, std::ios::binary);
    std::string first;
    std::getline(in, first);
    for (const char* quote : {"\"\"\"", "'''"})
        if (first.starts_with(quote))
        {
            first = first.substr(3);
            if (size_t end = first.find(quote); end != std::string::npos)
                first.resize(end);
            return first;
        }
    return {};
}
} // namespace

void ensureHelperPath()
{
    static std::string added;
    const std::string parent = paths::toUtf8(helpersParent());
    if (parent == added)
        return;
    python::run("import sys\n_p = " + pyQuote(parent) + "\nif _p not in sys.path:\n    sys.path.insert(0, _p)\nsys.modules.pop('agent_helpers', None)\ndel _p",
                "<agent_helpers>");
    added = parent;
}

std::string helperList()
{
    std::string out;
    std::error_code ec;
    for (const fs::directory_entry& e : fs::directory_iterator(helpersDir(), ec))
        if (e.path().extension() == ".py" && e.path().stem() != "__init__")
            out += "- agent_helpers." + paths::toUtf8(e.path().stem()) + ": " + summaryOf(e.path()) + "\n";
    return out;
}

void registerAgentHelpers()
{
    Server& s = Server::get();
    s.addTool({
        .name = "save_helper",
        .description = "Keep a tested Python function for later calls and later sessions in this project: `import agent_helpers.<name>` "
                       "in execute_python. The code is imported once to check it. read_guide(topic=\"helpers\") lists the helpers.",
        .inputSchema = {{"type", "object"},
                        {"properties",
                         {{"name", {{"type", "string"}, {"description", "Module name, letters, digits and _."}}},
                          {"doc", {{"type", "string"}, {"description", "One line: what it does and how to call it."}}},
                          {"code", {{"type", "string"}, {"description", "Module source. Import what it uses (import lila.ops as ops)."}}}}},
                        {"required", {"name", "doc", "code"}}},
        .run = [](const json& args) -> std::string {
            const std::string name = args.value("name", "");
            if (name.empty() || std::isdigit(static_cast<unsigned char>(name[0])) ||
                !std::all_of(name.begin(), name.end(), [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; }))
                throw std::runtime_error("name must be letters, digits and _, not starting with a digit");
            std::string doc = args.value("doc", "");
            std::erase(doc, '\n');
            std::erase(doc, '"');
            const fs::path dir = helpersDir();
            std::error_code ec;
            fs::create_directories(dir, ec);
            if (!fs::exists(dir / "__init__.py"))
                std::ofstream(dir / "__init__.py") << "\"\"\"Python helpers agents saved for this project with save_helper.\"\"\"\n";
            const fs::path file = dir / (name + ".py");
            const fs::path previous = dir / (name + ".py.previous");
            if (fs::exists(file))
                fs::copy_file(file, previous, fs::copy_options::overwrite_existing, ec);
            std::ofstream(file, std::ios::binary) << "\"\"\"" << doc << "\"\"\"\n\n" << args.value("code", "") << "\n";
            ensureHelperPath();
            const auto recent = log::since(0, 1);
            const uint64_t mark = recent.empty() ? 0 : recent.back().seq;
            const python::Result r = python::run("import importlib, sys\nsys.modules.pop('agent_helpers." + name +
                                                     "', None)\nimportlib.import_module('agent_helpers." + name + "')",
                                                 "<save_helper>");
            if (!r.ok)
            {
                if (fs::exists(previous))
                    fs::rename(previous, file, ec);
                else
                    fs::remove(file, ec);
                std::string why;
                for (const LogEntry& e : log::since(mark, 200))
                    if (e.level >= LogLevel::Error)
                        why += e.text;
                throw std::runtime_error("The module did not import, so it was not kept:\n" + why);
            }
            fs::remove(previous, ec);
            return "Saved agent_helpers." + name + " in " + paths::toUtf8(file) + ". Use it with: import agent_helpers." + name;
        },
    });
    s.addResource({
        .uri = "lila://guide/helpers",
        .name = "Agent helpers",
        .description = "Python helpers agents saved for this project with save_helper",
        .read = [] {
            std::string list = helperList();
            return list.empty() ? std::string("No helpers saved yet. save_helper keeps a tested function for later calls.\n")
                                : "Import these in execute_python:\n" + list;
        },
    });
}
} // namespace lila::mcp
