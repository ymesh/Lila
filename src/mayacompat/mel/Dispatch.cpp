#include "mayacompat/mel/Runtime.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <format>
#include <set>

namespace lila::mayacompat::mel
{
namespace dispatchimpl
{
/** An argument with arrays and vectors opened out, which is how a command sees them. */
struct Item
{
    Value value;
    Argument::Kind kind = Argument::Plain;
    const std::string* text = nullptr;
    size_t argument = 0;
};

std::vector<Item> flatten(const std::vector<Arg>& args)
{
    std::vector<Item> out;
    out.reserve(args.size());
    for (size_t i = 0; i < args.size(); ++i)
    {
        const Arg& a = args[i];
        const Type t = a.value.type();
        if (isArray(t))
        {
            const size_t n = arraySize(a.value);
            for (size_t k = 0; k < n; ++k)
            {
                Value e = element(a.value, int(k));
                if (e.type() == Type::Vector)
                    for (int c = 0; c < 3; ++c)
                        out.push_back({Value(e.as<Vec>()[c]), a.kind, nullptr, i});
                else
                    out.push_back({std::move(e), a.kind, nullptr, i});
            }
        }
        else if (t == Type::Vector)
            for (int c = 0; c < 3; ++c)
                out.push_back({Value(a.value.as<Vec>()[c]), a.kind, nullptr, i});
        else if (t == Type::Matrix)
            for (const double d : a.value.as<Matrix>()->m)
                out.push_back({Value(d), a.kind, nullptr, i});
        else if (!a.value.none())
            out.push_back({a.value, a.kind, a.kind == Argument::Plain ? nullptr : &a.text, i});
    }
    return out;
}

bool isMode(std::string_view name)
{
    return name == "q" || name == "query" || name == "e" || name == "edit";
}

/** The flag an argument names, empty when it is a value. A string that spells one of the command's flags counts. */
std::string_view flagName(const Command& c, const Item& item)
{
    if (item.kind == Argument::Flag)
        return std::string_view(*item.text).substr(1);
    if (item.kind != Argument::Plain || item.value.type() != Type::String)
        return {};
    const std::string& s = item.value.as<std::string>();
    if (s.size() < 2 || s[0] != '-' || !std::isalpha(static_cast<unsigned char>(s[1])))
        return {};
    const std::string_view name = std::string_view(s).substr(1);
    return c.flag(name) || isMode(name) ? name : std::string_view();
}

/** Commands whose objects are numbers, so a number after a bare flag is theirs. */
bool takesNumbers(std::string_view command)
{
    static const std::set<std::string_view> names = {"move", "rotate", "scale", "print", "undo", "redo", "polySplit", "softSelect"};
    return names.contains(command);
}

/** Whether what follows a Bool flag is its value: MEL writes a switch alone and a state with on/off or 0/1. */
bool boolValue(const Command& c, const Item& item)
{
    if (item.kind == Argument::Word)
        return item.value.type() == Type::Int;
    switch (item.value.type())
    {
    case Type::Int:
    case Type::Float:
    {
        const double d = toFloat(item.value);
        return !takesNumbers(c.name) && (d == 0.0 || d == 1.0);
    }
    case Type::String:
    {
        const std::string& s = item.value.as<std::string>();
        return s == "true" || s == "false" || s == "on" || s == "off" || s == "yes" || s == "no";
    }
    default: return false;
    }
}

std::string text(const Item& item)
{
    return item.text ? *item.text : toString(item.value);
}

/** "1:10", "1:", ":10", ":" or one number, as [start, end] with null for an open end. */
json range(const std::string& s)
{
    const auto side = [](const std::string& t) { return t.empty() ? json() : json(std::strtod(t.c_str(), nullptr)); };
    const size_t colon = s.find(':');
    if (colon == std::string::npos)
        return json::array({side(s), side(s)});
    return json::array({side(s.substr(0, colon)), side(s.substr(colon + 1))});
}

json scalar(const Flag& f, const Item& item)
{
    switch (f.type)
    {
    case FlagType::String:
    case FlagType::Script: return text(item);
    case FlagType::Range:
        if (item.value.type() == Type::String)
            return range(item.value.as<std::string>());
        return json::array({toJson(item.value), toJson(item.value)});
    default: return toJson(item.value);
    }
}

size_t width(const Flag& f)
{
    return f.type == FlagType::Vec3 ? 3 : f.type == FlagType::Tuple ? size_t(std::max(f.count, 1)) : 1;
}

/** Reads a flag's value from items at `i`, moving past it. */
json take(const Command& c, const Flag& f, const std::vector<Item>& items, size_t& i)
{
    const auto available = [&](size_t k) { return k < items.size() && items[k].kind != Argument::Flag; };
    if (f.type == FlagType::Bool)
        return available(i) && boolValue(c, items[i]) ? json(truth(items[i++].value)) : json(true);

    const bool wide = f.type == FlagType::Vec3 || f.type == FlagType::Tuple;
    const size_t n = width(f);
    for (size_t k = 0; k < n; ++k)
        if (!available(i + k))
            throw CommandError(std::format("Flag '-{}' of {} must be passed {} argument{}.", f.name, c.name, n, n == 1 ? "" : "s"));
    if (f.type == FlagType::List)
    {
        json list = json::array();
        const size_t argument = items[i].argument;
        while (i < items.size() && items[i].argument == argument)
            list.push_back(toJson(items[i++].value));
        return list;
    }
    if (f.type == FlagType::Any && f.count > 1)
    {
        json list = json::array();
        while (int(list.size()) < f.count && available(i))
            list.push_back(scalar(f, items[i++]));
        if (int(list.size()) != f.count)
            throw CommandError(std::format("Flag '-{}' of {} must be passed {} arguments.", f.name, c.name, f.count));
        return list;
    }
    if (!wide)
        return scalar(f, items[i++]);
    json values = json::array();
    for (size_t k = 0; k < n; ++k)
    {
        const Item& item = items[i++];
        values.push_back(f.type == FlagType::Vec3 || !item.text ? toJson(item.value) : json(*item.text));
    }
    return values;
}
} // namespace dispatchimpl

Value runCommand(const Command& c, const std::vector<Arg>& args)
{
    using namespace dispatchimpl;
    const std::vector<Item> items = flatten(args);
    bool query = false;
    for (const Item& item : items)
        if (const std::string_view name = flagName(c, item); (name == "q" || name == "query") && !c.flag(name))
            query = true;

    json objects = json::array();
    json flags = json::object();
    for (size_t i = 0; i < items.size();)
    {
        const std::string_view name = flagName(c, items[i]);
        if (name.empty())
        {
            objects.push_back(toJson(items[i++].value));
            continue;
        }
        ++i;
        const Flag* f = c.flag(name);
        // Unknown flags go through too: execute names them in its error.
        if (!f || (query && !f->queryValue))
        {
            flags[f ? f->name : std::string(name)] = true;
            continue;
        }
        json v = take(c, *f, items, i);
        if (f->multi)
            flags[f->name].push_back(std::move(v));
        else
            flags[f->name] = std::move(v);
    }
    return fromJson(execute(c.name, std::move(objects), std::move(flags)));
}

Value command(const char* name, json objects, json flags)
{
    return fromJson(execute(name, std::move(objects), std::move(flags)));
}
} // namespace lila::mayacompat::mel
