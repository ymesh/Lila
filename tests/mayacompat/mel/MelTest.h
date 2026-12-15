#pragma once

#include <doctest/doctest.h>

#include "mayacompat/MayaCompat.h"
#include "mayacompat/mel/Mel.h"

#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace meltest
{
using lila::json;
namespace mel = lila::mayacompat::mel;
namespace mc = lila::mayacompat;

/** What scripts printed, warned and raised while this is in scope. */
struct Capture
{
    std::string printed, warnings, errors, traces;
    Capture()
    {
        mel::setOutputHook([this](mel::Output kind, const std::string& line) {
            std::string& to = kind == mel::Output::Print     ? printed
                              : kind == mel::Output::Warning ? warnings
                              : kind == mel::Output::Error   ? errors
                                                             : traces;
            to += line + "\n";
        });
    }
    ~Capture() { mel::setOutputHook({}); }
};

/** The value of the last statement as JSON text. */
inline std::string run(const std::string& source)
{
    return mel::eval(source).dump();
}

/** In a block, so the variables are the test's own. */
inline std::string local(const std::string& source)
{
    return run("global string $meltestOut; global proc meltestRun() { global string $meltestOut; " + source + " } meltestRun; $meltestOut;");
}

/** The value of an expression after some statements, inside a proc. */
inline std::string value(const std::string& statements, const std::string& expression, const std::string& type)
{
    return run("global proc " + type + " meltestValue() {\n" + statements + "\nreturn (" + expression + ");\n}\nmeltestValue();");
}

inline std::string failure(const std::string& source)
{
    try
    {
        mel::eval(source);
    }
    catch (const mel::Error& e)
    {
        return e.message;
    }
    catch (const mc::Unsupported& e)
    {
        return "unsupported " + e.missing;
    }
    return {};
}

/** Last call of the fake commands: {"command", "objects", "flags", "mode"}. */
json& lastCall();
/** Registers fakeCmd, fakeMove and the rest of the commands the tests call. */
void registerFakes();

struct Folder
{
    std::filesystem::path path;
    explicit Folder(const std::string& name) : path(std::filesystem::temp_directory_path() / "lila_mel_tests" / name)
    {
        std::filesystem::create_directories(path);
    }
    void file(const std::string& name, const std::string& text) const
    {
        std::filesystem::create_directories((path / name).parent_path());
        std::ofstream(path / name, std::ios::binary) << text;
    }
    std::string str() const { return path.generic_string(); }
};

inline void setEnv(const char* name, const std::string& value)
{
#ifdef _WIN32
    _putenv_s(name, value.c_str());
#else
    setenv(name, value.c_str(), 1);
#endif
}
} // namespace meltest
