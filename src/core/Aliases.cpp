#include "core/Aliases.h"

#include "core/Log.h"
#include "core/Paths.h"

#include <fstream>
#include <map>
#include <mutex>
#include <set>

namespace lila::aliases
{
namespace
{
struct State
{
    std::mutex mutex;
    std::map<std::pair<std::string, std::string>, Alias, std::less<>> aliases;
    std::map<std::pair<std::string, std::string>, Deprecation, std::less<>> deprecated;
    std::set<std::pair<std::string, std::string>> logged;
};

State& state()
{
    static State s;
    return s;
}

const Alias* findLocked(State& s, std::string_view kind, std::string_view name)
{
    auto it = s.aliases.find(std::pair<std::string, std::string>(kind, name));
    return it == s.aliases.end() ? nullptr : &it->second;
}

std::optional<std::string> chase(State& s, std::string_view kind, std::string_view name)
{
    const Alias* a = findLocked(s, kind, name);
    if (!a)
        return std::nullopt;
    std::string current = a->newName;
    // A cycle in hand-written alias files must not hang a lookup.
    for (int hops = 0; hops < 16; ++hops)
    {
        const Alias* next = findLocked(s, kind, current);
        if (!next)
            break;
        current = next->newName;
    }
    return current;
}
} // namespace

void add(std::string kind, std::string oldName, std::string newName, std::string since)
{
    State& s = state();
    std::scoped_lock lock(s.mutex);
    auto key = std::make_pair(kind, oldName);
    s.aliases[key] = {std::move(kind), std::move(oldName), std::move(newName), std::move(since)};
}

void deprecate(Deprecation d)
{
    State& s = state();
    std::scoped_lock lock(s.mutex);
    auto key = std::make_pair(d.kind, d.name);
    s.deprecated[key] = std::move(d);
}

std::optional<std::string> peek(std::string_view kind, std::string_view oldName)
{
    State& s = state();
    std::scoped_lock lock(s.mutex);
    return chase(s, kind, oldName);
}

std::optional<std::string> resolve(std::string_view kind, std::string_view oldName)
{
    State& s = state();
    std::optional<std::string> found;
    bool first = false;
    std::string since;
    {
        std::scoped_lock lock(s.mutex);
        found = chase(s, kind, oldName);
        if (found)
        {
            first = s.logged.emplace(std::string(kind), std::string(oldName)).second;
            since = findLocked(s, kind, oldName)->since;
        }
    }
    if (found && first)
        log::info("{} '{}' is now '{}' (renamed in {})", kind, oldName, *found, since.empty() ? "an earlier version" : since);
    return found;
}

const Deprecation* deprecation(std::string_view kind, std::string_view name)
{
    State& s = state();
    std::scoped_lock lock(s.mutex);
    auto it = s.deprecated.find(std::pair<std::string, std::string>(kind, name));
    return it == s.deprecated.end() ? nullptr : &it->second;
}

std::vector<Alias> all()
{
    State& s = state();
    std::scoped_lock lock(s.mutex);
    std::vector<Alias> out;
    for (const auto& [key, a] : s.aliases)
        out.push_back(a);
    return out;
}

std::vector<std::string> oldNamesOf(std::string_view kind, std::string_view newName)
{
    State& s = state();
    std::scoped_lock lock(s.mutex);
    std::vector<std::string> out;
    for (const auto& [key, a] : s.aliases)
        if (a.kind == kind && a.newName == newName)
            out.push_back(a.oldName);
    return out;
}

void remove(std::string_view kind, std::string_view oldName)
{
    State& s = state();
    std::scoped_lock lock(s.mutex);
    if (auto it = s.aliases.find(std::pair<std::string, std::string>(kind, oldName)); it != s.aliases.end())
        s.aliases.erase(it);
}

void load(const nlohmann::json& doc, std::vector<std::string>* errors)
{
    auto problem = [&](std::string line) {
        if (errors)
            errors->push_back(std::move(line));
    };
    if (!doc.is_object())
    {
        problem("aliases: expected an object");
        return;
    }
    for (const auto& a : doc.value("aliases", nlohmann::json::array()))
    {
        if (!a.is_object() || !a.value("kind", nlohmann::json()).is_string() || !a.value("old", nlohmann::json()).is_string() ||
            !a.value("new", nlohmann::json()).is_string())
        {
            problem("aliases: an entry needs kind, old and new: " + a.dump());
            continue;
        }
        add(a["kind"], a["old"], a["new"], a.value("since", std::string()));
    }
    for (const auto& d : doc.value("deprecated", nlohmann::json::array()))
    {
        if (!d.is_object() || !d.value("kind", nlohmann::json()).is_string() || !d.value("name", nlohmann::json()).is_string())
        {
            problem("aliases: a deprecated entry needs kind and name: " + d.dump());
            continue;
        }
        deprecate({d["kind"], d["name"], d.value("replacement", std::string()), d.value("since", std::string()), d.value("removeIn", std::string())});
    }
}

void loadBuiltins()
{
    const std::filesystem::path file = paths::resourcesDir() / "aliases.json";
    std::ifstream in(file);
    if (!in)
        return;
    try
    {
        std::vector<std::string> errors;
        load(nlohmann::json::parse(in), &errors);
        for (const std::string& e : errors)
            log::warn("{}: {}", paths::toUtf8(file), e);
    }
    catch (const std::exception& e)
    {
        log::warn("{}: {}", paths::toUtf8(file), e.what());
    }
}

nlohmann::json toJson()
{
    nlohmann::json doc = {{"aliases", nlohmann::json::array()}, {"deprecated", nlohmann::json::array()}};
    State& s = state();
    std::scoped_lock lock(s.mutex);
    for (const auto& [key, a] : s.aliases)
        doc["aliases"].push_back({{"kind", a.kind}, {"old", a.oldName}, {"new", a.newName}, {"since", a.since}});
    for (const auto& [key, d] : s.deprecated)
        doc["deprecated"].push_back({{"kind", d.kind}, {"name", d.name}, {"replacement", d.replacement}, {"since", d.since}, {"removeIn", d.removeIn}});
    return doc;
}
} // namespace lila::aliases
