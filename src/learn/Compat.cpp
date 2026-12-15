#include "learn/Compat.h"

#include "core/Aliases.h"
#include "core/Paths.h"
#include "core/Version.h"
#include "ops/Command.h"
#include "scene/Node.h"

#include <fstream>
#include <set>

namespace lila::compat
{
namespace fs = std::filesystem;

namespace
{
std::function<json()>& uiNames()
{
    static std::function<json()> fn;
    return fn;
}

std::set<std::string>& coreCommands()
{
    static std::set<std::string> names;
    return names;
}

bool builtIn(const std::string* owner)
{
    return !owner || owner->empty() || *owner == "lila";
}

std::set<std::string> asSet(const json& list)
{
    std::set<std::string> out;
    if (list.is_array())
        for (const json& v : list)
            if (v.is_string())
                out.insert(v.get<std::string>());
    return out;
}

bool aliased(const char* kind, const std::string& name)
{
    return aliases::peek(kind, name).has_value();
}
} // namespace

void markCoreCommands()
{
    for (const CommandDef* def : ops::all())
        coreCommands().insert(def->name);
}

json dump()
{
    json commands = json::object(), uiCommands = json::object();
    for (const CommandDef* def : ops::all())
    {
        if (!def->owner.empty() || def->scripted)
            continue;
        json flags = json::array();
        for (const FlagDef& f : def->flags)
            flags.push_back(f.name);
        const bool core = coreCommands().empty() || coreCommands().contains(def->name);
        (core ? commands : uiCommands)[def->name] = flags;
    }
    json types = json::object();
    for (const scene::NodeType* t : scene::types::all())
    {
        if (!builtIn(scene::types::registry().ownerOf(t->name)))
            continue;
        json attrs = json::array();
        for (const scene::AttrDef& a : t->attrs)
        {
            attrs.push_back(a.name);
            if (a.type == scene::PlugType::Vec3)
                for (const std::string& c : a.childNames)
                    if (!c.empty())
                        attrs.push_back(c);
        }
        types[t->name] = attrs;
    }
    json out = {{"format", 1}, {"lila", version::number()}, {"commands", commands}, {"nodeTypes", types}};
    if (uiNames())
    {
        json ui = uiNames()();
        ui["commands"] = uiCommands;
        out["ui"] = ui;
    }
    return out;
}

void setUiNames(std::function<json()> fn)
{
    uiNames() = std::move(fn);
}

std::vector<std::string> check(const json& release, const json& current)
{
    std::vector<std::string> problems;
    const std::string from = release.value("lila", std::string("?"));
    if (release.contains("commands") && current.contains("commands"))
    {
        const json& now = current["commands"];
        for (auto& [name, flags] : release["commands"].items())
        {
            std::string at = name;
            if (!now.contains(name))
            {
                std::optional<std::string> renamed = aliases::peek("command", name);
                if (!renamed || !now.contains(*renamed))
                {
                    problems.push_back("command " + name + " (in " + from + ") is gone without an alias");
                    continue;
                }
                at = *renamed;
            }
            const std::set<std::string> have = asSet(now[at]);
            for (const std::string& f : asSet(flags))
                if (!have.contains(f) && !aliased("flag", at + "." + f) && !aliased("flag", name + "." + f))
                    problems.push_back("flag " + name + "." + f + " (in " + from + ") is gone without an alias");
        }
    }
    if (release.contains("nodeTypes") && current.contains("nodeTypes"))
    {
        const json& now = current["nodeTypes"];
        for (auto& [type, attrs] : release["nodeTypes"].items())
        {
            std::string at = type;
            if (!now.contains(type))
            {
                std::optional<std::string> renamed = aliases::peek("nodeType", type);
                if (!renamed || !now.contains(*renamed))
                {
                    problems.push_back("node type " + type + " (in " + from + ") is gone without an alias");
                    continue;
                }
                at = *renamed;
            }
            const std::set<std::string> have = asSet(now[at]);
            for (const std::string& a : asSet(attrs))
                if (!have.contains(a) && !aliased("attr", at + "." + a) && !aliased("attr", "*." + a))
                    problems.push_back("attr " + type + "." + a + " (in " + from + ") is gone without an alias");
        }
    }
    if (release.contains("ui") && current.contains("ui"))
        for (std::string& p : check(json{{"lila", from}, {"commands", release["ui"].value("commands", json::object())},
                                         {"actions", release["ui"].value("actions", json::array())},
                                         {"panels", release["ui"].value("panels", json::array())}},
                                    json{{"commands", current["ui"].value("commands", json::object())},
                                         {"actions", current["ui"].value("actions", json::array())},
                                         {"panels", current["ui"].value("panels", json::array())}}))
            problems.push_back(std::move(p));
    for (const char* kind : {"actions", "panels"})
    {
        if (!release.contains(kind) || !current.contains(kind))
            continue;
        const std::set<std::string> have = asSet(current[kind]);
        const char* aliasKind = std::string_view(kind) == "actions" ? "action" : "panel";
        for (const std::string& id : asSet(release[kind]))
            if (!have.contains(id) && !aliased(aliasKind, id))
                problems.push_back(std::string(aliasKind) + " " + id + " (in " + from + ") is gone without an alias");
    }
    return problems;
}

std::vector<std::string> checkReleases(const fs::path& dir)
{
    std::vector<std::string> problems;
    const json now = dump();
    std::error_code ec;
    if (!fs::is_directory(dir, ec))
        return {"no release dumps in " + paths::toUtf8(dir)};
    for (const auto& e : fs::directory_iterator(dir, ec))
    {
        const fs::path file = e.path() / "registry.json";
        if (!fs::exists(file))
            continue;
        std::ifstream in(file, std::ios::binary);
        try
        {
            for (std::string& p : check(json::parse(in), now))
                problems.push_back(std::move(p));
        }
        catch (const std::exception& ex)
        {
            problems.push_back(paths::toUtf8(file) + ": " + ex.what());
        }
    }
    return problems;
}
} // namespace lila::compat
