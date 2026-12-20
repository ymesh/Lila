#pragma once

#include "core/Export.h"
#include "ops/Command.h"

#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <vector>

/**
 * Maya Compatibility: Maya's script commands on Lila's scene, for tools written against maya.cmds and MEL. The commands
 * live in a table of their own, apart from ops::registry(), so Lila's namespace, stubs and docs never see them. Main thread
 * only.
 *
 * Values are JSON. A Python tuple (getAttr of a compound) is {"__tuple__": [...]}; tuple() makes one and MEL flattens it.
 */
namespace lila::mayacompat
{
enum Mode : uint8_t
{
    Create = 1,
    Query = 2,
    Edit = 4,
    CreateEdit = Create | Edit,
    CreateQuery = Create | Query,
    QueryEdit = Query | Edit,
    AllModes = Create | Query | Edit,
};

/** What a flag's value is. Bool flags take no value in MEL, and no flag takes one in query mode unless queryValue. */
enum class FlagType : uint8_t
{
    Bool,
    Int,
    Float,
    String,
    Vec3,   // three numbers
    Tuple,  // `count` values
    Range,  // (start, end); one number is both ends, null an open end
    List,   // any list of values
    Any,
    Script, // a Python callable or source; only commands registered from Python have these
};

struct Flag
{
    std::string name;
    std::string shortName;
    FlagType type = FlagType::Bool;
    uint8_t modes = Create;
    /** May be given several times: the value is always a list. */
    bool multi = false;
    /** Values a Tuple flag takes, and how many MEL gives an Any one. */
    int count = 1;
    /** Takes its value in query mode too (attributeQuery -node). */
    bool queryValue = false;
};

struct Call
{
    Mode mode = Create;
    json objects = json::array();
    json flags = json::object(); // by long name

    bool has(std::string_view flag) const { return flags.contains(flag); }
    /** A Bool flag given and true, or, in query mode, a flag being asked for. */
    LILA_SCENE_API bool on(std::string_view flag) const;
    template <class T> T get(std::string_view flag, const T& fallback = T{}) const
    {
        auto it = flags.find(flag);
        return it == flags.end() || it->is_null() ? fallback : it->template get<T>();
    }
    /** A flag's strings: a multi flag's, a list's, or the one given. */
    LILA_SCENE_API std::vector<std::string> strings(std::string_view flag) const;
    /** Positional objects flattened to strings. */
    LILA_SCENE_API std::vector<std::string> names() const;
};

struct Command
{
    std::string name;
    std::vector<Flag> flags;
    std::function<json(Call&)> run;
    bool undoable = true;
    /** Registered from Python (the UI commands). */
    bool scripted = false;

    LILA_SCENE_API const Flag* flag(std::string_view longOrShort) const;
};

/** Something Maya has that Lila does not support yet; `what` names it ("cmds.foo: flag 'bar'"). */
struct Unsupported : CommandError
{
    explicit Unsupported(const std::string& what)
        : CommandError(what + " is not supported by Lila's Maya Compatibility yet. Help > Request Feature to ask for it."), missing(what)
    {
    }
    std::string missing;
};

LILA_SCENE_API void registerCommand(Command c);
LILA_SCENE_API const Command* find(std::string_view name);
LILA_SCENE_API std::vector<const Command*> all();

/**
 * Runs a command: flags by long or short name, with "query"/"q" and "edit"/"e" choosing the mode. One undo step, inside the
 * open chunk when there is one. Throws Unsupported for an unknown command or flag, CommandError for anything else.
 */
LILA_SCENE_API json execute(std::string_view name, json objects, json flags);

/** Records a time change as an undo step, as Maya's currentTime is; it leaves the scene saved. Seconds. */
LILA_SCENE_API void recordTimeChange(double from, double to);

/** Maya's current namespace, "" for the root. */
LILA_SCENE_API void setCurrentNamespace(std::string ns);
LILA_SCENE_API const std::string& currentNamespace();
/**
 * Bracket one command call. When the outermost call ends with a namespace current, the nodes it made with no namespace of
 * their own move into it, as Maya names them at creation; endCall gives the renames, old short name to new.
 */
LILA_SCENE_API void beginCall();
/** A name given from the root (":name"): what this call makes under it stays out of the current namespace. */
LILA_SCENE_API void keepAtRoot(const std::string& name);
LILA_SCENE_API std::vector<std::pair<std::string, std::string>> endCall();

inline json tuple(json values)
{
    json t = json::object();
    t["__tuple__"] = std::move(values);
    return t;
}

/** Registers every built-in command. Idempotent. */
LILA_SCENE_API void registerCommands();

/** Calls that raised Unsupported, counted by what was missing: the harness's work list. */
LILA_SCENE_API std::map<std::string, int>& unsupportedLog();
/** Calls made, counted by command name. */
LILA_SCENE_API std::map<std::string, int>& callLog();
} // namespace lila::mayacompat
