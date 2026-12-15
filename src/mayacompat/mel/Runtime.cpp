#include "mayacompat/mel/Runtime.h"

#include "core/Log.h"
#include "core/Paths.h"

#include <algorithm>
#include <cstdlib>
#include <format>
#include <fstream>
#include <iterator>
#include <utility>

namespace lila::mayacompat::mel
{
namespace runtimeimpl
{
constexpr size_t kCachedScripts = 4096;
constexpr size_t kCachedLength = 16 * 1024;

#ifdef _WIN32
constexpr char kPathSeparator = ';';
#else
constexpr char kPathSeparator = ':';
#endif

/** Restores what the runtime tracks about the running script, however it ends. */
struct Running
{
    Runtime& rt;
    int depth;
    size_t files;
    bool inMel;
    Running(Runtime& r, const std::string& filename) : rt(r), depth(r.depth), files(r.files.size()), inMel(r.inMel)
    {
        ++rt.depth;
        rt.inMel = true;
        if (!filename.empty())
            rt.files.push_back(filename);
    }
    ~Running()
    {
        rt.depth = depth;
        rt.inMel = inMel;
        rt.files.resize(files);
    }
};

std::string located(const std::string& file, int line, const std::string& message)
{
    if (file.empty())
        return std::format("Error occurred during execution of MEL script\nline {}: {}", line, message);
    return std::format("Error occurred during execution of MEL script\nfile: {} line {}: {}", file, line, message);
}

/** Outermost entry from C++ or Python: gives errors their location, and ends with the printing and the deferred work. */
template <class F> json entry(F f, Type* type = nullptr)
{
    Runtime& rt = runtime();
    Value v;
    try
    {
        v = f();
        if (type)
            *type = v.type();
    }
    catch (...)
    {
        if (rt.depth == 0)
            flushPrint();
        rethrowLocated();
    }
    if (rt.depth > 0)
        return toJson(v);
    flushPrint();
    // A task may defer another: that one waits its turn rather than looping here.
    for (auto& task : std::exchange(rt.deferred, {}))
        task();
    flushPrint();
    return toJson(v);
}

std::shared_ptr<Proc> localProc(const Frame& f, const std::string& name)
{
    auto it = f.script->locals.find(name);
    return it == f.script->locals.end() ? nullptr : std::make_shared<Proc>(Proc{f.script->shared_from_this(), it->second});
}

bool resolve(const Frame& f, const std::string& name, CallExpr::Target& t)
{
    Runtime& rt = runtime();
    t = {};
    t.generation = rt.generation;
    if (!f.script->locals.empty())
        t.proc = localProc(f, name);
    if (!t.proc)
        if (auto it = rt.procs.find(name); it != rt.procs.end())
            t.proc = it->second;
    if (t.proc)
        return true;
    if (auto it = builtinTable().find(name); it != builtinTable().end())
    {
        t.builtin = it->second.fn;
        return true;
    }
    t.command = find(name);
    return t.command != nullptr;
}

/** A proc nobody has defined may be in a script named after it. */
bool autoSource(const std::string& name)
{
    const std::filesystem::path path = findScript(name);
    if (path.empty())
        return false;
    runFile(path);
    return true;
}
} // namespace runtimeimpl

using namespace runtimeimpl;

Error::Error(std::string f, int l, std::string m) : CommandError(located(f, l, m)), file(std::move(f)), line(l), message(std::move(m)) {}

Runtime& runtime()
{
    static Runtime rt;
    return rt;
}

Value* Runtime::globalCell(const std::string& name)
{
    auto& cell = globals[name];
    if (!cell)
        cell = std::make_unique<Value>();
    return cell.get();
}

void write(Output kind, const std::string& line)
{
    Runtime& rt = runtime();
    if (rt.output)
        return rt.output(kind, line);
    const LogLevel level = kind == Output::Warning ? LogLevel::Warning : kind == Output::Error ? LogLevel::Error : LogLevel::Output;
    log::write(level, line);
}

void print(const std::string& text)
{
    Runtime& rt = runtime();
    rt.pending += text;
    const size_t end = rt.pending.rfind('\n');
    if (end == std::string::npos)
        return;
    const std::string lines = rt.pending.substr(0, end);
    rt.pending.erase(0, end + 1);
    write(Output::Print, lines);
}

void flushPrint()
{
    Runtime& rt = runtime();
    if (!rt.pending.empty())
        write(Output::Print, std::exchange(rt.pending, {}));
}

void warn(const std::string& message)
{
    write(Output::Warning, message);
}

Trace::~Trace()
{
    if (std::uncaught_exceptions() <= uncaught)
        return;
    Runtime& rt = runtime();
    if (!rt.errorAt)
        rt.errorAt.emplace(frame.script->filename, line);
}

void rethrowLocated()
{
    const auto at = std::exchange(runtime().errorAt, std::nullopt).value_or(std::pair<std::string, int>{});
    try
    {
        throw;
    }
    catch (const Error&)
    {
        throw;
    }
    catch (const CommandCancelled&)
    {
        throw;
    }
    catch (const Unsupported& e)
    {
        if (at.second == 0 || std::string_view(e.what()).find(" line ") != std::string_view::npos)
            throw;
        Unsupported out(std::format("{} ({} line {})", e.missing, at.first.empty() ? "MEL" : at.first, at.second));
        out.missing = e.missing;
        throw out;
    }
    catch (const std::exception& e)
    {
        throw Error(at.first, std::max(at.second, 1), e.what());
    }
}

std::shared_ptr<Script> compile(const std::string& source, const std::string& filename)
{
    if (source.size() > kCachedLength || !filename.empty())
        return parse(source, filename);
    static std::unordered_map<std::string, std::shared_ptr<Script>> cache;
    if (auto it = cache.find(source); it != cache.end())
        return it->second;
    auto script = parse(source, filename);
    if (cache.size() >= kCachedScripts)
        cache.clear();
    cache.emplace(source, script);
    return script;
}

Value run(const std::shared_ptr<Script>& script)
{
    checkStack();
    Running running(runtime(), script->filename);
    Frame f;
    f.script = script.get();
    f.slots.resize(size_t(script->slots));
    Value last;
    Trace trace(f);
    for (const StmtPtr& s : script->items)
    {
        trace.line = s->line;
        if (const auto* e = dynamic_cast<const ExprStmt*>(s.get()))
        {
            last = e->expr->eval(f);
            continue;
        }
        if (s->exec(f) == Flow::Return)
            return f.result;
        if (dynamic_cast<const ProcStmt*>(s.get()))
            continue;
        const auto* d = dynamic_cast<const Declare*>(s.get());
        last = d && d->items.back().init ? *d->items.back().var->cell(f) : Value();
    }
    return last;
}

Value runSource(const std::string& source, const std::string& filename)
{
    return run(compile(source, filename));
}

Value runFile(const std::filesystem::path& path)
{
    std::ifstream in(path, std::ios::binary);
    if (!in)
        throw CommandError(std::format("Cannot open file \"{}\".", paths::toUtf8(path)));
    std::string source((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (source.starts_with("\xEF\xBB\xBF"))
        source.erase(0, 3);
    return run(parse(source, paths::toUtf8(path)));
}

Value callProc(const std::shared_ptr<Proc>& proc, std::vector<Value> args)
{
    const ProcDef& def = *proc->def;
    if (args.size() != def.params.size())
        throw CommandError(std::format("Wrong number of arguments on call to {}: {} given, {} expected.", def.name, args.size(), def.params.size()));
    checkStack();
    // Keeps the proc's body alive if the call redefines it.
    const std::shared_ptr<Script> script = proc->script;
    Frame f;
    f.script = script.get();
    f.slots.resize(size_t(def.slots));
    for (size_t i = 0; i < args.size(); ++i)
        f.slots[i] = convert(args[i], def.params[i].type);
    args.clear();
    // The block clears its own variables, which come after the parameters.
    const Flow flow = def.body->exec(f);
    Value out;
    if (flow == Flow::Return)
        out = def.returns == Type::None ? f.result : convert(f.result, def.returns);
    else
        out = defaultValue(def.returns);
    if (!isArray(out.type()) && out.type() != Type::Matrix)
        return out;
    f.result = Value();
    f.slots.clear();
    // Storage something else still holds, such as a global, is copied so the caller can't change it.
    Value own;
    store(own, out);
    return own;
}

Value CallExpr::eval(Frame& f) const
{
    if (target.generation != runtime().generation || (!target.proc && !target.builtin && !target.command))
        if (!resolve(f, name, target) && (!autoSource(name) || !resolve(f, name, target)))
        {
            const std::string what = "mel: " + name;
            ++unsupportedLog()[what];
            throw Unsupported(what);
        }
    if (target.proc)
    {
        const std::shared_ptr<Proc> proc = target.proc;
        std::vector<Value> values;
        values.reserve(args.size());
        for (const Argument& a : args)
            values.push_back(a.value->eval(f));
        return callProc(proc, std::move(values));
    }
    const Target to = target;
    std::vector<Arg> given;
    given.reserve(args.size());
    for (const Argument& a : args)
        given.push_back({a.value->eval(f), a.kind, a.text});
    if (to.builtin)
    {
        Args list{name.c_str(), given, f};
        return to.builtin(list);
    }
    return runCommand(*static_cast<const Command*>(to.command), given);
}

Value runPython(const std::string& source)
{
    Runtime& rt = runtime();
    if (!rt.python)
        throw Unsupported("mel: python without a Python interpreter");
    flushPrint();
    const bool inMel = std::exchange(rt.inMel, false);
    struct Restore
    {
        bool& flag;
        bool value;
        ~Restore() { flag = value; }
    } restore{rt.inMel, inMel};
    return fromJson(rt.python(source));
}

void deferTask(std::function<void()> task)
{
    Runtime& rt = runtime();
    auto safe = [task = std::move(task)] {
        try
        {
            entry([&] {
                task();
                return Value();
            });
        }
        catch (const std::exception& e)
        {
            write(Output::Error, e.what());
        }
    };
    if (rt.defer)
        rt.defer(std::move(safe));
    else
        rt.deferred.push_back(std::move(safe));
}

std::filesystem::path findScript(const std::string& name)
{
    namespace fs = std::filesystem;
    if (name.empty())
        return {};
    std::error_code ec;
    const auto existing = [&](const fs::path& p) -> fs::path {
        if (fs::is_regular_file(p, ec))
            return p;
        if (p.extension() != ".mel")
        {
            fs::path mel = p;
            mel += ".mel";
            if (fs::is_regular_file(mel, ec))
                return mel;
        }
        return {};
    };
    const fs::path path = paths::fromUtf8(name);
    if (path.is_absolute())
        return existing(path);
    if (const char* list = std::getenv("MAYA_SCRIPT_PATH"))
    {
        std::string_view rest = list;
        while (!rest.empty())
        {
            const size_t end = std::min(rest.find(kPathSeparator), rest.size());
            if (end > 0)
                if (fs::path p = existing(paths::fromUtf8(rest.substr(0, end)) / path); !p.empty())
                    return p;
            rest.remove_prefix(std::min(end + 1, rest.size()));
        }
    }
    const auto& files = runtime().files;
    for (auto it = files.rbegin(); it != files.rend(); ++it)
        if (fs::path p = existing(paths::fromUtf8(*it).parent_path() / path); !p.empty())
            return p;
    return {};
}

// Public API

json eval(const std::string& source, const std::string& filename)
{
    return entry([&] { return runSource(source, filename); });
}

json evalTyped(const std::string& source, std::string& type)
{
    static const char* const names[] = {"", "int", "float", "string", "vector", "matrix", "int[]", "float[]", "string[]", "vector[]"};
    Type t = Type::None;
    json out = entry([&] { return runSource(source, ""); }, &t);
    type = names[size_t(t)];
    return out;
}

void check(const std::string& source, const std::string& filename)
{
    parse(source, filename);
}

json sourceFile(const std::filesystem::path& path)
{
    return entry([&] { return runFile(path); });
}

json global(const std::string& name)
{
    auto it = runtime().globals.find(name);
    return it == runtime().globals.end() ? json() : toJson(*it->second);
}

void setGlobal(const std::string& name, const json& value)
{
    store(*runtime().globalCell(name), fromJson(value));
}

bool callable(const std::string& name)
{
    return runtime().procs.contains(name) || builtinTable().contains(name) || find(name) != nullptr;
}

std::vector<std::string> builtins()
{
    std::vector<std::string> out;
    for (const auto& [name, def] : builtinTable())
        out.push_back(name);
    std::sort(out.begin(), out.end());
    return out;
}

bool running()
{
    return runtime().inMel;
}

void setPythonHook(std::function<json(const std::string&)> hook)
{
    runtime().python = std::move(hook);
}

void setDeferHook(std::function<void(std::function<void()>)> hook)
{
    runtime().defer = std::move(hook);
}

void setOutputHook(std::function<void(Output, const std::string&)> hook)
{
    flushPrint();
    runtime().output = std::move(hook);
}
} // namespace lila::mayacompat::mel
