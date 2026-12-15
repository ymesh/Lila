#include "mcp/AgentIntegration.h"

#include "core/Paths.h"
#include "core/PrefStore.h"
#include "core/Workspace.h"
#include "mcp/McpServer.h"

#include <nlohmann/json.hpp>

#include <cstdlib>
#include <fstream>
#include <functional>
#include <set>
#include <sstream>

namespace lila::mcp::agents
{
namespace
{
using json = nlohmann::json;

std::string readAll(const fs::path& p)
{
    std::ifstream in(p, std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

bool writeAll(const fs::path& p, const std::string& text, std::string* err)
{
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    if (!out)
    {
        *err = p.string() + ": cannot write (read-only or checked in? check it out and run Set Up Agent Integration again)";
        return false;
    }
    out << text;
    return bool(out);
}

std::string utf8(const fs::path& p)
{
    std::u8string s = p.generic_u8string();
    return std::string(s.begin(), s.end());
}
[[maybe_unused]] constexpr const char* kTokenScript =
    "$d=$env:LILA_CONFIG_DIR; if (!$d) { $d=Join-Path $env:APPDATA 'Lila' }; "
    "$t=(Get-Content -Raw (Join-Path $d 'mcp.json') | ConvertFrom-Json).token; @{Authorization='Bearer '+$t} | ConvertTo-Json -Compress";

[[maybe_unused]] std::string shTokenCommand()
{
#ifdef __APPLE__
    const char* fallback = "$HOME/Library/Application Support/Lila";
#else
    const char* fallback = "$HOME/.config/Lila";
#endif
    return std::string("d=\"$LILA_CONFIG_DIR\"; [ -n \"$d\" ] || d=\"") + fallback +
           "\"; printf '{\"Authorization\":\"Bearer %s\"}' \"$(sed -n 's/.*\"token\": *\"\\([^\"]*\\)\".*/\\1/p' \"$d/mcp.json\")\"";
}

/** PowerShell's -EncodedCommand form: base64 of the script as UTF-16LE (the script is ASCII). */
[[maybe_unused]] std::string encodedPowerShell(const std::string& script)
{
    static const char* digits = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string bytes;
    for (char c : script)
    {
        bytes += c;
        bytes += '\0';
    }
    std::string out;
    for (size_t i = 0; i < bytes.size(); i += 3)
    {
        unsigned v = unsigned(uint8_t(bytes[i])) << 16;
        if (i + 1 < bytes.size())
            v |= unsigned(uint8_t(bytes[i + 1])) << 8;
        if (i + 2 < bytes.size())
            v |= unsigned(uint8_t(bytes[i + 2]));
        out += digits[(v >> 18) & 63];
        out += digits[(v >> 12) & 63];
        out += i + 1 < bytes.size() ? digits[(v >> 6) & 63] : '=';
        out += i + 2 < bytes.size() ? digits[v & 63] : '=';
    }
    return out;
}

fs::path envDir(const char* name)
{
    const char* v = std::getenv(name);
    return v && *v ? fs::path(v) : fs::path();
}

std::string tomlString(const std::string& s)
{
    std::string out = "\"";
    for (char c : s)
    {
        if (c == '\\' || c == '"')
            out += '\\';
        out += c;
    }
    return out + "\"";
}

void copySkills(const fs::path& agents, const fs::path& dstRoot, SetupResult& r)
{
    std::string err;
    std::error_code dirEc;
    std::vector<fs::path> skills;
    for (const auto& entry : fs::directory_iterator(agents / "skills", dirEc))
        if (entry.is_directory())
            skills.push_back(entry.path());
    if (skills.empty())
        r.errors.push_back("missing " + utf8(agents / "skills"));
    for (const fs::path& src : skills)
    {
        fs::path dst = dstRoot / src.filename();
        std::error_code ec;
        for (const auto& entry : fs::recursive_directory_iterator(src, ec))
        {
            if (!entry.is_regular_file())
                continue;
            fs::path to = dst / fs::relative(entry.path(), src);
            if (writeAll(to, readAll(entry.path()), &err))
                r.written.push_back(utf8(to));
            else
                r.errors.push_back(err);
        }
        if (ec)
            r.errors.push_back("missing " + utf8(src));
    }
}

void writeFile(const fs::path& p, const std::string& text, SetupResult& r)
{
    std::string err;
    if (writeAll(p, text, &err))
        r.written.push_back(utf8(p));
    else
        r.errors.push_back(err);
}
} // namespace

std::string mergeMcpJson(const std::string& existing, int port)
{
    json doc = existing.empty() ? json::object() : json::parse(existing, nullptr, false);
    if (doc.is_discarded() || !doc.is_object())
        throw std::runtime_error(".mcp.json is not a JSON object. Fix or remove it first");
    if (!doc.contains("mcpServers") || !doc["mcpServers"].is_object())
        doc["mcpServers"] = json::object();
    doc["mcpServers"]["lila"] = {
        {"type", "http"},
        {"url", "${LILA_MCP_URL:-http://127.0.0.1:" + std::to_string(port) + "/mcp}"},
        {"headersHelper", tokenHelperCommand()},
    };
    return doc.dump(2) + "\n";
}

std::string tokenHelperCommand()
{
    // Claude Code runs it through the platform shell (cmd.exe on Windows) and expands ${...} in .mcp.json, so the PowerShell
    // form has no double quotes inside and the sh form no ${...}.
#ifdef _WIN32
    return "powershell -NoProfile -NonInteractive -Command \"" + std::string(kTokenScript) + "\"";
#else
    return shTokenCommand();
#endif
}

std::string mergeCodexToml(const std::string& existing, int port)
{
    // Codex runs the helper through whichever shell it uses, so the Windows form is encoded to survive cmd and PowerShell alike.
#ifdef _WIN32
    std::string helper = "powershell -NoProfile -NonInteractive -EncodedCommand " + encodedPowerShell(kTokenScript);
#else
    std::string helper = shTokenCommand();
#endif
    std::string table = "[mcp_servers.lila]\nurl = \"http://127.0.0.1:" + std::to_string(port) + "/mcp\"\nhttp_headers_helper = " +
                        tomlString(helper) + "\n";

    std::vector<std::string> lines;
    std::istringstream in(existing);
    for (std::string line; std::getline(in, line);)
        lines.push_back(line);
    auto header = [](const std::string& line) {
        size_t a = line.find_first_not_of(" \t");
        return a == std::string::npos || line[a] != '[' ? std::string() : line.substr(a, line.find_last_not_of(" \t\r") + 1 - a);
    };
    auto isLila = [](const std::string& h) { return h == "[mcp_servers.lila]" || h.starts_with("[mcp_servers.lila."); };

    std::string out;
    bool skipping = false, placed = false;
    for (const std::string& line : lines)
    {
        std::string h = header(line);
        if (!h.empty())
        {
            skipping = isLila(h);
            if (skipping && !placed)
            {
                out += table + "\n";
                placed = true;
            }
        }
        if (!skipping)
            out += line + "\n";
    }
    if (!placed)
    {
        if (!out.empty() && !out.ends_with("\n\n"))
            out += "\n";
        out += table;
    }
    while (out.ends_with("\n\n"))
        out.pop_back();
    return out;
}

std::string deepseekPatch(int port)
{
    // !!js runs in Node when dsh boots: LILA_MCP_TOKEN in Lila's terminal, else the token in Lila's mcp.json.
    std::string token =
        "process.env.LILA_MCP_TOKEN || JSON.parse(process.getBuiltinModule(\"fs\").readFileSync((process.env.LILA_CONFIG_DIR || "
        "(process.platform === \"win32\" ? process.env.APPDATA + \"/Lila\" : process.platform === \"darwin\" ? process.env.HOME + "
        "\"/Library/Application Support/Lila\" : process.env.HOME + \"/.config/Lila\")) + \"/mcp.json\", \"utf8\")).token";
    return "# Lila's MCP server for DeepSeek Harness. Start it from the project root: dsh web --patch .dsh/lila.patch.yml\n"
           "# Written by Lila (Help > Set Up Agent Integration); running that again replaces this file.\n"
           "- insert:\n"
           "    - id: mcp-lila\n"
           "      name: '@deepseek-ai/dsh-mcp-client'\n"
           "      config:\n"
           "        serverName: lila\n"
           "        transport: streamable-http\n"
           "        url: http://127.0.0.1:" +
           std::to_string(port) +
           "/mcp\n"
           "        headers:\n"
           "          Authorization: !!js '\"Bearer \" + (" +
           token + ")'\n";
}

fs::path setupRoot(const fs::path& workspace)
{
    std::error_code ec;
    fs::path ws = fs::weakly_canonical(workspace, ec);
    if (ec)
        ws = workspace;
    auto isProject = [](const fs::path& dir) {
        std::error_code e;
        if (fs::exists(dir / ".git", e))
            return true;
        for (const auto& entry : fs::directory_iterator(dir, e))
            if (entry.path().extension() == ".uproject")
                return true;
        return false;
    };
    for (fs::path p = ws;; p = p.parent_path())
    {
        if (isProject(p))
            return p;
        if (p == p.parent_path())
            break;
    }
    return ws;
}

std::string upsertBlock(const std::string& existing, const std::string& block)
{
    std::string wrapped = std::string(kBlockBegin) + "\n" + block + (block.ends_with('\n') ? "" : "\n") + kBlockEnd + "\n";
    size_t b = existing.find(kBlockBegin);
    // Any earlier version of the begin marker counts, so its wording can change without leaving duplicates.
    if (b == std::string::npos)
        b = existing.find("<!-- lila:begin");
    size_t e = b == std::string::npos ? std::string::npos : existing.find(kBlockEnd, b);
    if (b != std::string::npos && e != std::string::npos)
    {
        size_t end = e + std::string(kBlockEnd).size();
        if (end < existing.size() && existing[end] == '\r')
            ++end;
        if (end < existing.size() && existing[end] == '\n')
            ++end;
        return existing.substr(0, b) + wrapped + existing.substr(end);
    }
    if (existing.empty())
        return wrapped;
    std::string sep = existing.ends_with("\n\n") ? "" : existing.ends_with('\n') ? "\n" : "\n\n";
    return existing + sep + wrapped;
}

const std::vector<AgentInfo>& agentList()
{
    static const std::vector<AgentInfo> list{
        {Agent::Claude, "Claude Code", ".mcp.json", "CLAUDE.md", ".claude/skills"},
        {Agent::Codex, "Codex", ".codex/config.toml", "AGENTS.md", ".agents/skills"},
        {Agent::Copilot, "GitHub Copilot", ".mcp.json", "AGENTS.md", ".github/skills"},
        {Agent::Cursor, "Cursor", ".cursor/mcp.json", "AGENTS.md", ".cursor/skills"},
        {Agent::Gemini, "Gemini CLI", ".gemini/settings.json", "GEMINI.md", ".agents/skills"},
        {Agent::Junie, "Junie", ".junie/mcp/mcp.json", ".junie/guidelines.md", ".junie/skills"},
        {Agent::OpenCode, "OpenCode", ".opencode/opencode.json", "AGENTS.md", ".agents/skills"},
        {Agent::DeepSeek, "DeepSeek Harness", ".dsh/lila.patch.yml", "AGENTS.md", ".agents/skills"},
    };
    return list;
}

SetupOptions detectAgents(const fs::path& root)
{
    fs::path home = envDir("USERPROFILE");
    if (home.empty())
        home = envDir("HOME");
    auto exists = [](const fs::path& p) {
        std::error_code ec;
        return !p.empty() && fs::exists(p, ec);
    };
    auto atHome = [&](const char* rel) { return !home.empty() && exists(home / rel); };
    SetupOptions o;
    auto add = [&](Agent a, bool found) {
        if (found)
            o.agents.push_back(a);
    };
    add(Agent::Codex, exists(root / ".codex") || atHome(".codex"));
    add(Agent::Copilot, exists(root / ".github" / "copilot-instructions.md") || exists(root / ".github" / "skills") || atHome(".copilot"));
    add(Agent::Cursor, exists(root / ".cursor") || atHome(".cursor"));
    add(Agent::Gemini, exists(root / ".gemini") || atHome(".gemini"));
    add(Agent::Junie, exists(root / ".junie") || atHome(".junie"));
    add(Agent::OpenCode, exists(root / ".opencode") || exists(root / "opencode.json") || atHome(".config/opencode"));
    add(Agent::DeepSeek, exists(root / ".dsh") || exists(envDir("DSH_HOME")) || atHome(".dsh"));
    return o;
}

std::string bridgePath()
{
#ifdef _WIN32
    return utf8(paths::executableDir() / "lila-mcp.exe");
#else
    return utf8(paths::executableDir() / "lila-mcp");
#endif
}

std::string mergeJsonServer(const std::string& existing, const std::vector<std::string>& keys, const json& entry)
{
    json doc = existing.empty() ? json::object() : json::parse(existing, nullptr, false);
    if (doc.is_discarded() && !json::parse(existing, nullptr, false, true).is_discarded())
        throw std::runtime_error("has comments, which rewriting it would drop. Add the lila server by hand: " + entry.dump());
    if (doc.is_discarded() || !doc.is_object())
        throw std::runtime_error("is not a JSON object. Fix or remove it first");
    json* node = &doc;
    for (const std::string& k : keys)
    {
        if (!node->contains(k) || !(*node)[k].is_object())
            (*node)[k] = json::object();
        node = &(*node)[k];
    }
    (*node)["lila"] = entry;
    return doc.dump(2) + "\n";
}

SetupResult setUp(const fs::path& root, const SetupOptions& o)
{
    SetupResult r;
    fs::path agents = paths::resourcesDir() / "agents";
    auto merge = [&](const fs::path& p, const std::function<std::string(const std::string&)>& fn) {
        try
        {
            writeFile(p, fn(fs::exists(p) ? readAll(p) : std::string()), r);
        }
        catch (const std::exception& e)
        {
            r.errors.push_back(utf8(p) + ": " + e.what());
        }
    };
    const json stdio = {{"command", bridgePath()}};

    // Claude Code and Copilot share .mcp.json. Copilot cannot fetch the token, so with it the entry is the bridge, which
    // Claude Code runs too.
    if (o.has(Agent::Copilot))
        merge(root / ".mcp.json", [&](const std::string& t) { return mergeJsonServer(t, {"mcpServers"}, {{"type", "stdio"}, {"command", bridgePath()}}); });
    else if (o.has(Agent::Claude))
        merge(root / ".mcp.json", [&](const std::string& t) { return mergeMcpJson(t, o.port); });
    if (o.has(Agent::Codex))
        merge(root / ".codex" / "config.toml", [&](const std::string& t) { return mergeCodexToml(t, o.port); });
    if (o.has(Agent::Cursor))
        merge(root / ".cursor" / "mcp.json", [&](const std::string& t) { return mergeJsonServer(t, {"mcpServers"}, stdio); });
    if (o.has(Agent::Gemini))
        merge(root / ".gemini" / "settings.json", [&](const std::string& t) { return mergeJsonServer(t, {"mcpServers"}, stdio); });
    if (o.has(Agent::Junie))
        merge(root / ".junie" / "mcp" / "mcp.json", [&](const std::string& t) { return mergeJsonServer(t, {"mcpServers"}, stdio); });
    if (o.has(Agent::OpenCode))
        merge(root / ".opencode" / "opencode.json", [&](const std::string& t) {
            return mergeJsonServer(t, {"mcp", "servers"}, {{"type", "local"}, {"command", json::array({bridgePath()})}});
        });
    if (o.has(Agent::DeepSeek))
        writeFile(root / ".dsh" / "lila.patch.yml", deepseekPatch(o.port), r);

    std::set<std::string> instructionFiles, skillDirs;
    for (const AgentInfo& a : agentList())
        if (o.has(a.id))
        {
            instructionFiles.insert(a.instructionFile);
            skillDirs.insert(a.skillDir);
        }
    if (!instructionFiles.empty())
    {
        std::string block = readAll(agents / "workspace-block.md");
        if (block.empty())
            r.errors.push_back("missing resources/agents/workspace-block.md");
        else
            for (const std::string& name : instructionFiles)
            {
                fs::path p = root / fs::path(name);
                std::string before = fs::exists(p) ? readAll(p) : std::string();
                std::string after = upsertBlock(before, block);
                if (after != before)
                    writeFile(p, after, r);
            }
    }
    for (const std::string& dir : skillDirs)
        copySkills(agents, root / fs::path(dir), r);
    return r;
}

std::vector<std::pair<std::string, std::string>> shellVariables()
{
    std::vector<std::pair<std::string, std::string>> out{{"LILA", "1"}, {"LILA_BIN", utf8(paths::executableDir().make_preferred())}};
    Server& s = Server::get();
    int port = s.running() ? s.port() : portFromPrefs();
    out.push_back({"LILA_MCP_URL", "http://127.0.0.1:" + std::to_string(port) + "/mcp"});
    out.push_back({"LILA_MCP_TOKEN", s.running() ? s.token() : tokenFromPrefs()});
    if (Workspace::get().isOpen())
    {
        fs::path root = Workspace::get().root();
        out.push_back({"LILA_WORKSPACE", utf8(root.make_preferred())});
    }
    return out;
}

std::string workspaceState(const fs::path& root)
{
    json all = PrefStore::get().value("general", "/agents/workspaces", json::object());
    std::string key = utf8(fs::weakly_canonical(root));
    return all.is_object() && all.contains(key) && all[key].is_string() ? all[key].get<std::string>() : std::string();
}

void setWorkspaceState(const fs::path& root, const std::string& state)
{
    json all = PrefStore::get().value("general", "/agents/workspaces", json::object());
    if (!all.is_object())
        all = json::object();
    all[utf8(fs::weakly_canonical(root))] = state;
    PrefStore::get().set("general", "/agents/workspaces", all);
}
} // namespace lila::mcp::agents
