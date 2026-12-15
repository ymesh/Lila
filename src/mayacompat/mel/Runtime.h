#pragma once

#include "mayacompat/MayaCompat.h"
#include "mayacompat/mel/Ast.h"
#include "mayacompat/mel/Mel.h"

#include <exception>
#include <filesystem>
#include <optional>
#include <unordered_map>

namespace lila::mayacompat::mel
{
/** An argument of a command or built-in as it was written. */
struct Arg
{
    Value value; // of an unquoted on, true or yes, 1
    Argument::Kind kind = Argument::Plain;
    std::string text; // of a Flag or Word

    /** A flag's value as text: a word stays the word. */
    std::string str() const { return kind == Argument::Plain ? toString(value) : text; }
};

/** A built-in's arguments. */
struct Args
{
    const char* name;
    std::vector<Arg>& items;
    Frame& frame;

    size_t size() const { return items.size(); }
    Value value(size_t i) const { return items[need(i)].value; }
    std::string str(size_t i) const { return items[need(i)].str(); }
    int32_t integer(size_t i) const { return toInt(value(i)); }
    double number(size_t i) const { return toFloat(value(i)); }
    Vec vec(size_t i) const { return toVec(value(i)); }
    /** The caller's own array when its type matches, so changes reach it. */
    template <class P> P array(size_t i, Type t) const
    {
        Value v = convert(value(i), t);
        return v.as<P>();
    }
    Strings strings(size_t i) const { return array<Strings>(i, Type::StringArray); }
    size_t need(size_t i) const;
    void count(size_t least, size_t most) const;

    /** Takes a flag out of the arguments. */
    bool flag(std::string_view longName, std::string_view shortName = {});
    std::optional<std::string> option(std::string_view longName, std::string_view shortName = {});
    std::vector<std::string> options(std::string_view longName, std::string_view shortName = {});
    /** Raises Unsupported for a flag nothing took. */
    void noFlags() const;

private:
    size_t find(std::string_view longName, std::string_view shortName) const;
};

struct BuiltinDef
{
    const char* name;
    BuiltinFn fn;
};
void addMathBuiltins(std::unordered_map<std::string, BuiltinDef>& table);
void addStringBuiltins(std::unordered_map<std::string, BuiltinDef>& table);
void addArrayBuiltins(std::unordered_map<std::string, BuiltinDef>& table);
void addFileBuiltins(std::unordered_map<std::string, BuiltinDef>& table);
void addCoreBuiltins(std::unordered_map<std::string, BuiltinDef>& table);
const std::unordered_map<std::string, BuiltinDef>& builtinTable();

struct Runtime
{
    std::unordered_map<std::string, std::unique_ptr<Value>> globals;
    std::unordered_map<std::string, std::shared_ptr<Proc>> procs;
    /** Bumped when a proc is defined, so call sites look their name up again. */
    uint64_t generation = 1;
    /** Files being run, innermost last. */
    std::vector<std::string> files;
    int depth = 0;
    /** MEL is what runs, rather than Python it called. */
    bool inMel = false;
    std::vector<std::function<void()>> deferred;

    std::function<json(const std::string&)> python;
    std::function<void(std::function<void()>)> defer;
    std::function<void(Output, const std::string&)> output;
    /** File and line of the exception in flight. */
    std::optional<std::pair<std::string, int>> errorAt;
    std::string pending; // printed text whose line has not ended

    Value* globalCell(const std::string& name);
};
Runtime& runtime();

void print(const std::string& text);
void write(Output kind, const std::string& line);
void flushPrint();
void warn(const std::string& message);

/** Parses source, or returns the parse of the same text from last time. */
std::shared_ptr<Script> compile(const std::string& source, const std::string& filename);
std::shared_ptr<Script> parse(const std::string& source, const std::string& filename);
Value run(const std::shared_ptr<Script>& script);
Value runSource(const std::string& source, const std::string& filename);
Value runFile(const std::filesystem::path& path);
Value callProc(const std::shared_ptr<Proc>& proc, std::vector<Value> args);
Value runCommand(const Command& c, const std::vector<Arg>& args);
/** The command with ready-made objects and flags, for built-ins written on the commands. */
Value command(const char* name, json objects, json flags);
Value runPython(const std::string& source);
void deferTask(std::function<void()> task);

/** A script by the name source takes, from MAYA_SCRIPT_PATH and then the folder of the script that asks. Empty when absent. */
std::filesystem::path findScript(const std::string& name);

/**
 * Marks where an exception left a script, as it unwinds. Locating by destructor rather than by catching and rethrowing
 * keeps deep recursion cheap: MSVC holds the stack of a throw until its catch block ends.
 */
struct Trace
{
    const Frame& frame;
    int line = 0;
    int uncaught = std::uncaught_exceptions();
    explicit Trace(const Frame& f) : frame(f) {}
    Trace(const Trace&) = delete;
    ~Trace();
};
/** Rethrows the exception being handled as an Error or an Unsupported carrying the location Trace marked. */
[[noreturn]] void rethrowLocated();

/** Throws when little of the thread's stack is left. */
void checkStack();
/** As checkStack, without throwing. */
bool stackLow();
} // namespace lila::mayacompat::mel
