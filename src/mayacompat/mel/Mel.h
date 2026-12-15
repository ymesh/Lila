#pragma once

#include "core/Export.h"
#include "ops/Command.h"

#include <filesystem>
#include <functional>
#include <string>
#include <vector>

/**
 * A MEL interpreter over the Maya Compatibility command table. Scripts run at global scope; global variables and global
 * procs last for the session. Main thread only.
 */
namespace lila::mayacompat::mel
{
/** An uncaught MEL error. what() carries the file and line, message does not. */
struct Error : CommandError
{
    Error(std::string file, int line, std::string message);
    std::string file;
    int line = 0;
    std::string message;
};

/**
 * Runs MEL and returns the value of its last statement: null, a number, a string or an array; a vector is
 * {"__tuple__": [x, y, z]}. Throws Error, or Unsupported for something Lila lacks.
 */
LILA_SCENE_API json eval(const std::string& source, const std::string& filename = "");
/** The same, with the MEL type of the value in type: "", "int", "float", "string", "vector", "matrix", or one of those with []. */
LILA_SCENE_API json evalTyped(const std::string& source, std::string& type);

/** Parses MEL without running it. Throws Error for a syntax error. */
LILA_SCENE_API void check(const std::string& source, const std::string& filename = "");

/** The same, giving the script as JSON: a list of statements, each {"kind", "line", ...} as Dump.cpp writes them. */
LILA_SCENE_API json dump(const std::string& source, const std::string& filename = "");

/** Runs a .mel file. */
LILA_SCENE_API json sourceFile(const std::filesystem::path& path);

/** A global variable's value, null when it is not declared. The name has no '$'. */
LILA_SCENE_API json global(const std::string& name);
/** Declares or sets a global variable, typed by the value when it is new. */
LILA_SCENE_API void setGlobal(const std::string& name, const json& value);

/** Whether a global proc, a built-in or a command of this name can be called. */
LILA_SCENE_API bool callable(const std::string& name);
/** Names of the procs and commands the interpreter provides itself, sorted. */
LILA_SCENE_API std::vector<std::string> builtins();

/** Whether MEL is what is calling: true inside a command MEL runs, false inside python(). */
LILA_SCENE_API bool running();

/** Runs Python source in __main__ and returns the value when it is one expression. */
LILA_SCENE_API void setPythonHook(std::function<json(const std::string&)> hook);

/** Runs a task when the app is idle. Without one, deferred MEL runs when the outermost eval ends. */
LILA_SCENE_API void setDeferHook(std::function<void(std::function<void()>)> hook);

enum class Output : uint8_t
{
    Print,
    Warning,
    Error,
    Trace,
};
/** Receives print, warning, error and trace text, whole lines at a time. The default writes to the log. */
LILA_SCENE_API void setOutputHook(std::function<void(Output, const std::string&)> hook);
} // namespace lila::mayacompat::mel
