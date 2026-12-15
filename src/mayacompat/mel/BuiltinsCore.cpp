#include "mayacompat/mel/Runtime.h"

#include "core/Paths.h"

#include <chrono>
#include <ctime>
#include <format>

namespace lila::mayacompat::mel
{
namespace coreimpl
{
std::string joined(Args& a, const char* separator)
{
    std::string out;
    for (size_t i = 0; i < a.size(); ++i)
        out += (i ? separator : "") + a.str(i);
    return out;
}

Value evaluate(Args& a)
{
    return runSource(joined(a, " "), "");
}

Value evaluateEcho(Args& a)
{
    const std::string source = joined(a, " ");
    print(source + "\n");
    return runSource(source, "");
}

Value evaluateDeferred(Args& a)
{
    a.flag("lowestPriority", "lp");
    a.flag("lowPriority", "low");
    a.flag("evaluateNext", "en");
    if (a.flag("list", "ls"))
        throw Unsupported("mel: evalDeferred: flag '-list'");
    a.noFlags();
    deferTask([source = joined(a, " ")] { runSource(source, ""); });
    return {};
}

Value source(Args& a)
{
    a.count(1, 1);
    const std::filesystem::path path = findScript(a.str(0));
    if (path.empty())
        throw CommandError(std::format("Cannot find file \"{}\" for source statement.", a.str(0)));
    return runFile(path);
}

Value exists(Args& a)
{
    a.count(1, 1);
    const std::string name = a.str(0);
    return Value(callable(name) || a.frame.script->locals.contains(name) || !findScript(name).empty());
}

Value whatIs(Args& a)
{
    a.count(1, 1);
    const std::string name = a.str(0);
    const auto& globals = runtime().globals;
    if (name.starts_with('$'))
        if (auto it = globals.find(name.substr(1)); it != globals.end() && !it->second->none())
            return std::format("{} variable", typeName(it->second->type()));
    const auto& procs = runtime().procs;
    if (auto it = procs.find(name); it != procs.end())
    {
        const std::string& file = it->second->script->filename;
        return file.empty() ? std::string("Mel procedure entered interactively.") : std::format("Mel procedure found in: {}", file);
    }
    if (callable(name))
        return "Command";
    if (const auto path = findScript(name); !path.empty())
        return std::format("Script found in: {}", paths::toUtf8(path));
    return "Unknown";
}

Value python(Args& a)
{
    return runPython(joined(a, "\n"));
}

Value printValue(Args& a)
{
    for (const Arg& arg : a.items)
        print(arg.kind == Argument::Plain ? printed(arg.value) : arg.str());
    return {};
}

/** Flags error and warning share; they change how Maya shows the message, not what happens. */
std::string message(Args& a)
{
    a.option("showLineNumber", "sl");
    a.flag("noContext", "n");
    return joined(a, " ");
}

Value error(Args& a)
{
    throw CommandError(message(a));
}

Value warning(Args& a)
{
    flushPrint();
    warn(message(a));
    return {};
}

Value trace(Args& a)
{
    const bool where = a.flag("where", "w");
    const std::string file = a.frame.script->filename;
    write(Output::Trace, where && !file.empty() ? file + ": " + joined(a, " ") : joined(a, " "));
    return {};
}

/** Seconds since the session began, or since -startTime. */
Value timer(Args& a)
{
    using Clock = std::chrono::steady_clock;
    static const Clock::time_point begin = Clock::now();
    const double now = std::chrono::duration<double>(Clock::now() - begin).count();
    if (const auto start = a.option("startTime", "st"))
        return now - toFloat(Value(*start));
    a.noFlags();
    return now;
}

Value date(Args& a)
{
    std::string f = "YYYY/MM/DD hh:mm:ss";
    if (const auto given = a.option("format", "f"))
        f = *given;
    else if (a.flag("date", "d"))
        f = "YYYY/MM/DD";
    else if (a.flag("time", "t"))
        f = "hh:mm:ss";
    else if (a.flag("shortDate", "sd"))
        f = "MM/DD";
    else if (a.flag("shortTime", "st"))
        f = "hh:mm";
    a.noFlags();
    const std::time_t now = std::time(nullptr);
    std::tm t{};
#ifdef _WIN32
    localtime_s(&t, &now);
#else
    localtime_r(&now, &t);
#endif
    const int year = t.tm_year + 1900;
    const std::pair<std::string_view, std::string> fields[] = {
        {"YYYY", std::format("{:04}", year)},     {"CC", std::format("{:02}", year / 100)}, {"YY", std::format("{:02}", year % 100)},
        {"MM", std::format("{:02}", t.tm_mon + 1)}, {"DD", std::format("{:02}", t.tm_mday)},  {"hh", std::format("{:02}", t.tm_hour)},
        {"mm", std::format("{:02}", t.tm_min)},   {"ss", std::format("{:02}", t.tm_sec)},
    };
    std::string out;
    for (size_t i = 0; i < f.size();)
    {
        bool replaced = false;
        for (const auto& [key, value] : fields)
            if (f.compare(i, key.size(), key) == 0)
            {
                out += value;
                i += key.size();
                replaced = true;
                break;
            }
        if (!replaced)
            out += f[i++];
    }
    return out;
}

Value applicationVersion(Args& a)
{
    a.count(0, 0);
    return 2024.0;
}

Value firstParent(Args& a)
{
    a.count(1, 1);
    json flags = json::object();
    flags["parent"] = true;
    flags["path"] = true;
    const Value parents = command("listRelatives", json::array({a.str(0)}), std::move(flags));
    return isArray(parents.type()) ? element(parents, 0) : Value(toString(parents));
}

Value selectedNodes(Args& a)
{
    a.count(0, 0);
    json flags = json::object();
    flags["selection"] = true;
    flags["objectsOnly"] = true;
    return convert(command("ls", json::array(), std::move(flags)), Type::StringArray);
}

Value doDelete(Args& a)
{
    a.count(0, 0);
    return command("delete", json::array(), json::object());
}

/** Running other programs is left to the tool's Python, which can. */
Value unsupported(Args& a)
{
    const std::string what = std::string("mel: ") + a.name;
    ++unsupportedLog()[what];
    throw Unsupported(what);
}
} // namespace coreimpl

void addCoreBuiltins(std::unordered_map<std::string, BuiltinDef>& table)
{
    using namespace coreimpl;
    static constexpr BuiltinDef defs[] = {
        {"eval", evaluate},
        {"evalEcho", evaluateEcho},
        {"evalDeferred", evaluateDeferred},
        {"source", source},
        {"exists", exists},
        {"whatIs", whatIs},
        {"python", python},
        {"print", printValue},
        {"error", error},
        {"warning", warning},
        {"trace", trace},
        {"timerX", timer},
        {"date", date},
        {"getApplicationVersionAsFloat", applicationVersion},
        {"firstParentOf", firstParent},
        {"selectedNodes", selectedNodes},
        {"doDelete", doDelete},
        {"system", unsupported},
        {"exec", unsupported},
        {"popen", unsupported},
        {"pclose", unsupported},
    };
    for (const BuiltinDef& d : defs)
        table.emplace(d.name, d);
}

const std::unordered_map<std::string, BuiltinDef>& builtinTable()
{
    static const auto table = [] {
        std::unordered_map<std::string, BuiltinDef> t;
        addMathBuiltins(t);
        addStringBuiltins(t);
        addArrayBuiltins(t);
        addFileBuiltins(t);
        addCoreBuiltins(t);
        return t;
    }();
    return table;
}

size_t Args::need(size_t i) const
{
    if (i >= items.size())
        throw CommandError(std::format("Wrong number of arguments on call to {}.", name));
    return i;
}

void Args::count(size_t least, size_t most) const
{
    noFlags();
    if (items.size() < least || items.size() > most)
        throw CommandError(std::format("Wrong number of arguments on call to {}.", name));
}

size_t Args::find(std::string_view longName, std::string_view shortName) const
{
    for (size_t i = 0; i < items.size(); ++i)
    {
        const Arg& item = items[i];
        std::string_view s;
        if (item.kind == Argument::Flag)
            s = item.text;
        else if (item.kind == Argument::Plain && item.value.type() == Type::String)
            s = item.value.as<std::string>();
        if (!s.starts_with('-'))
            continue;
        s.remove_prefix(1);
        if (s == longName || (!shortName.empty() && s == shortName))
            return i;
    }
    return items.size();
}

bool Args::flag(std::string_view longName, std::string_view shortName)
{
    const size_t i = find(longName, shortName);
    if (i == items.size())
        return false;
    items.erase(items.begin() + ptrdiff_t(i));
    return true;
}

std::optional<std::string> Args::option(std::string_view longName, std::string_view shortName)
{
    const size_t i = find(longName, shortName);
    if (i == items.size())
        return std::nullopt;
    if (i + 1 >= items.size())
        throw CommandError(std::format("Flag '-{}' of {} must be passed a value.", longName, name));
    std::string value = items[i + 1].str();
    items.erase(items.begin() + ptrdiff_t(i), items.begin() + ptrdiff_t(i) + 2);
    return value;
}

std::vector<std::string> Args::options(std::string_view longName, std::string_view shortName)
{
    std::vector<std::string> out;
    while (auto value = option(longName, shortName))
        out.push_back(std::move(*value));
    return out;
}

void Args::noFlags() const
{
    for (const Arg& a : items)
        if (a.kind == Argument::Flag)
        {
            const std::string what = std::format("mel: {}: flag '{}'", name, a.text.substr(1));
            ++unsupportedLog()[what];
            throw Unsupported(what);
        }
}
} // namespace lila::mayacompat::mel
