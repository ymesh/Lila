#include "mayacompat/MayaCompat.h"

#include "mayacompat/Commands.h"
#include "ops/Undo.h"

#include <cstdlib>
#include <format>
#include <utility>

namespace lila::mayacompat
{
namespace
{
std::map<std::string, Command, std::less<>>& table()
{
    static std::map<std::string, Command, std::less<>> t;
    return t;
}

const char* modeName(Mode m)
{
    return m == Query ? "query" : m == Edit ? "edit" : "create";
}

/** Maya takes 0/1, True/False and on/off for boolean flags alike. */
bool truthy(const json& v)
{
    if (v.is_boolean())
        return v.get<bool>();
    if (v.is_number())
        return v.get<double>() != 0.0;
    if (v.is_string())
    {
        const std::string s = v.get<std::string>();
        return s == "on" || s == "true" || s == "yes" || s == "1";
    }
    return !v.is_null();
}

json untuple(json v)
{
    if (v.is_object() && v.contains("__tuple__"))
        return json(v["__tuple__"]);
    return v;
}

[[noreturn]] void badValue(const Command& c, const Flag& f, const json& v)
{
    throw CommandError(std::format("Invalid arguments for flag '{}' of {}: {}", f.name, c.name, v.dump()));
}

double number(const Command& c, const Flag& f, const json& v)
{
    if (v.is_boolean())
        return v.get<bool>() ? 1.0 : 0.0;
    if (v.is_number())
        return v.get<double>();
    if (v.is_string())
    {
        const std::string s = v.get<std::string>();
        char* end = nullptr;
        const double d = std::strtod(s.c_str(), &end);
        if (!s.empty() && end == s.c_str() + s.size())
            return d;
    }
    badValue(c, f, v);
}

/** "1:10" as [1, 10], ":" as open at both ends, a lone value as both. */
json range(const Command& c, const Flag& f, const json& v)
{
    if (v.is_array())
    {
        if (v.empty() || v.size() > 2)
            badValue(c, f, v);
        return json::array({v[0], v.size() > 1 ? v[1] : v[0]});
    }
    if (v.is_string())
    {
        const std::string s = v.get<std::string>();
        if (const size_t colon = s.find(':'); colon != std::string::npos)
        {
            const auto side = [&](const std::string& t) { return t.empty() ? json() : json(number(c, f, json(t))); };
            return json::array({side(s.substr(0, colon)), side(s.substr(colon + 1))});
        }
        const double d = number(c, f, v);
        return json::array({d, d});
    }
    return json::array({v, v});
}

json single(const Command& c, const Flag& f, json v)
{
    v = untuple(std::move(v));
    const bool scalar = f.type == FlagType::Int || f.type == FlagType::Float || f.type == FlagType::String;
    if (scalar && v.is_array() && v.size() == 1)
        v = json(v[0]);
    switch (f.type)
    {
    case FlagType::Bool: return truthy(v);
    case FlagType::Int: return int64_t(number(c, f, v));
    case FlagType::Float: return number(c, f, v);
    case FlagType::String:
        if (v.is_number() || v.is_boolean())
            return v.dump();
        if (!v.is_string())
            badValue(c, f, v);
        return v;
    case FlagType::Vec3:
        if (v.is_array() && v.size() == 1)
            v = untuple(json(v[0]));
        if (!v.is_array() || v.size() != 3)
            badValue(c, f, v);
        return json::array({number(c, f, v[0]), number(c, f, v[1]), number(c, f, v[2])});
    case FlagType::Tuple:
        if (!v.is_array() || int(v.size()) != f.count)
            badValue(c, f, v);
        return v;
    case FlagType::Range: return range(c, f, v);
    case FlagType::List: return v.is_array() ? v : json::array({v});
    case FlagType::Any:
    case FlagType::Script: break;
    }
    return v;
}

/** Python gives a multi flag one value or a list of them; a list of plain values for a wide flag is one value. */
json value(const Command& c, const Flag& f, json v)
{
    if (!f.multi)
        return single(c, f, std::move(v));
    v = untuple(std::move(v));
    const bool wide = f.type == FlagType::Vec3 || f.type == FlagType::Tuple || f.type == FlagType::Range;
    json out = json::array();
    if (!v.is_array() || (wide && !v.empty() && !v[0].is_structured()))
        out.push_back(single(c, f, std::move(v)));
    else
        for (const json& item : v)
            out.push_back(single(c, f, item));
    return out;
}

void flatten(const json& v, std::vector<std::string>& out)
{
    if (v.is_object() && v.contains("__tuple__"))
        flatten(v["__tuple__"], out);
    else if (v.is_array())
        for (const json& item : v)
            flatten(item, out);
    else if (v.is_string())
        out.push_back(v.get<std::string>());
    else if (!v.is_null())
        out.push_back(v.dump());
}

bool takeMode(const Command& c, json& flags, const char* longName, const char* shortName)
{
    bool on = false;
    for (const char* key : {longName, shortName})
        if (auto it = flags.find(key); it != flags.end() && !c.flag(key))
        {
            on = on || truthy(*it);
            flags.erase(it);
        }
    return on;
}

Call parse(const Command& c, json objects, json flags)
{
    Call call;
    call.objects = objects.is_array() ? std::move(objects) : json::array({std::move(objects)});
    const bool query = takeMode(c, flags, "query", "q");
    const bool edit = takeMode(c, flags, "edit", "e");
    if (query && edit)
        throw CommandError(std::format("{}: the query and edit flags can't be used together", c.name));
    call.mode = query ? Query : edit ? Edit : Create;

    for (const auto& [key, given] : flags.items())
    {
        const Flag* f = c.flag(key);
        if (!f)
            throw Unsupported(std::format("cmds.{}: flag '{}'", c.name, key));
        if (!(f->modes & call.mode))
            throw Unsupported(std::format("cmds.{}: flag '{}' in {} mode", c.name, f->name, modeName(call.mode)));
        // Python passes None for an option it leaves out.
        if (given.is_null() && f->type != FlagType::Any)
            continue;
        if (call.mode != Query || f->queryValue)
            call.flags[f->name] = value(c, *f, given);
        else if (truthy(given))
            call.flags[f->name] = true;
    }
    return call;
}
} // namespace

bool Call::on(std::string_view flag) const
{
    auto it = flags.find(flag);
    return it != flags.end() && truthy(*it);
}

std::vector<std::string> Call::strings(std::string_view flag) const
{
    std::vector<std::string> out;
    if (auto it = flags.find(flag); it != flags.end())
        flatten(*it, out);
    return out;
}

std::vector<std::string> Call::names() const
{
    std::vector<std::string> out;
    flatten(objects, out);
    return out;
}

const Flag* Command::flag(std::string_view longOrShort) const
{
    for (const Flag& f : flags)
        if (f.name == longOrShort || (!f.shortName.empty() && f.shortName == longOrShort))
            return &f;
    return nullptr;
}

void registerCommand(Command c)
{
    std::string name = c.name;
    table().insert_or_assign(std::move(name), std::move(c));
}

const Command* find(std::string_view name)
{
    auto it = table().find(name);
    return it == table().end() ? nullptr : &it->second;
}

std::vector<const Command*> all()
{
    std::vector<const Command*> out;
    for (const auto& [name, c] : table())
        out.push_back(&c);
    return out;
}

std::map<std::string, int>& unsupportedLog()
{
    static std::map<std::string, int> log;
    return log;
}

std::map<std::string, int>& callLog()
{
    static std::map<std::string, int> log;
    return log;
}

namespace
{

/** Old names in a result, as plain names, paths and plug names, swapped for the new ones. */
void remapNames(json& v, const std::vector<std::pair<std::string, std::string>>& renames)
{
    if (v.is_array() || v.is_object())
    {
        for (json& item : v)
            remapNames(item, renames);
        return;
    }
    if (!v.is_string())
        return;
    std::string s = v.get<std::string>();
    std::string out;
    for (size_t at = 0; at <= s.size();)
    {
        const size_t end = std::min(s.find_first_of("|.", at), s.size());
        std::string segment = s.substr(at, end - at);
        for (const auto& [from, to] : renames)
            if (segment == from)
                segment = to;
        out += segment;
        if (end < s.size())
            out += s[end];
        if (end < s.size() && s[end] == '.')
        {
            out += s.substr(end + 1);
            break;
        }
        at = end + 1;
    }
    v = out;
}

struct CallScope
{
    CallScope() { beginCall(); }
    ~CallScope()
    {
        if (!ended)
            try
            {
                endCall();
            }
            catch (...)
            {
            }
    }
    std::vector<std::pair<std::string, std::string>> end()
    {
        ended = true;
        return endCall();
    }
    bool ended = false;
};
} // namespace

namespace
{
struct TimeChange final : UndoAction
{
    double from = 0.0, to = 0.0;
    void set(double t) { ops::execute("currentTime", {{"args", {t}}}); }
    void undo() override { set(from); }
    void redo() override { set(to); }
    bool selectionOnly() const override { return true; }
};
} // namespace

void recordTimeChange(double from, double to)
{
    if (from == to)
        return;
    auto a = std::make_unique<TimeChange>();
    a->from = from;
    a->to = to;
    UndoStack::get().record(std::move(a));
}

json execute(std::string_view name, json objects, json flags)
{
    ++callLog()[std::string(name)];
    try
    {
        const Command* c = find(name);
        if (!c)
            throw Unsupported(std::format("cmds.{}", name));
        Call call = parse(*c, std::move(objects), std::move(flags));
        if (call.mode == Query)
            return c->run(call);
        const auto named = [&](json result, CallScope& scope) {
            if (const auto renames = scope.end(); !renames.empty())
                remapNames(result, renames);
            return result;
        };
        if (!c->undoable || c->scripted)
        {
            CallScope scope;
            return named(c->run(call), scope);
        }
        UndoChunk chunk{std::string(name)};
        CallScope scope;
        return named(c->run(call), scope);
    }
    catch (const Unsupported& e)
    {
        ++unsupportedLog()[e.missing];
        throw;
    }
    catch (const std::invalid_argument& e)
    {
        throw CommandError(std::format("{}: {}", name, e.what()));
    }
    // A command reaching for an object it wasn't given: Maya's error for too few, not an IndexError.
    catch (const std::out_of_range&)
    {
        throw CommandError(std::format("{}: Not enough objects or values.", name));
    }
}

void registerCommands()
{
    static bool done = false;
    if (std::exchange(done, true))
        return;
    registerNodeCommands();
    registerAttrCommands();
    registerTransformCommands();
}
} // namespace lila::mayacompat
