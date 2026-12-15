#define DOCTEST_CONFIG_IMPLEMENT
#include <doctest/doctest.h>

#include "ops/Command.h"
#include "core/MainQueue.h"
#include "core/PrefStore.h"
#include "io/SceneFile.h"
#include "scene/Node.h"
#include "scene/SceneCommands.h"

#include <cstdlib>
#include <filesystem>
#include <string>

#ifdef _WIN32
#include <process.h>
static int currentPid() { return _getpid(); }
#else
#include <unistd.h>
static int currentPid() { return int(getpid()); }
#endif

int main(int argc, char** argv)
{
    // Keep tests out of the real user prefs, and their partial registry out of the source tree's stubs. Each process
    // gets its own prefs, so runs from other build dirs at the same time don't write over this one's files.
    auto dir = std::filesystem::temp_directory_path() / "lila_tests" / ("config-" + std::to_string(currentPid()));
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
#ifdef _WIN32
    _putenv_s("LILA_CONFIG_DIR", dir.string().c_str());
    _putenv_s("LILA_NO_STUB_WRITE", "1");
#else
    setenv("LILA_CONFIG_DIR", dir.string().c_str(), 1);
    setenv("LILA_NO_STUB_WRITE", "1", 1);
#endif
    lila::mainq::init();
    lila::ops::registerBuiltins();
    lila::scene::types::registerBuiltins();
    lila::scene::registerCommands();
    lila::io::registerCommands();

    doctest::Context ctx(argc, argv);
    const int result = ctx.run();
    lila::PrefStore::get().stop();
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    return result;
}
