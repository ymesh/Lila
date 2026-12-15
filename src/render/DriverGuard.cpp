#include "render/DriverGuard.h"

#include "core/CrashHandler.h"
#include "core/Log.h"
#include "core/Paths.h"

#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <mutex>
#include <set>

#ifdef _WIN32
#include <windows.h>
#endif

namespace fs = std::filesystem;

namespace lila::render::driverGuard
{
namespace
{
std::mutex gMutex;
std::string gKey;
std::string gDriver;
std::map<std::string, bool, std::less<>> gBlocked;
std::map<std::string, bool, std::less<>> gBuilt;
std::map<std::string, std::string, std::less<>> gContent;
/** Work this run has begun and not ended: its marker is not a crash, though it carries this process's id. */
std::set<std::string, std::less<>> gBuilding;
constexpr std::string_view kComputePrefix = "compute ";

std::string keyFor(std::string_view what)
{
    auto it = gContent.find(what);
    return it == gContent.end() ? gKey : gKey + " content " + it->second;
}

fs::path dir() { return paths::userConfigDir() / "gpu-guard"; }

unsigned long ownPid()
{
#ifdef _WIN32
    return GetCurrentProcessId();
#else
    return 0;
#endif
}

bool running(unsigned long pid)
{
#ifdef _WIN32
    if (pid == 0 || pid == ownPid())
        return false;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h)
        return false;
    DWORD code = 0;
    const bool alive = GetExitCodeProcess(h, &code) && code == STILL_ACTIVE;
    CloseHandle(h);
    return alive;
#else
    (void)pid;
    return false;
#endif
}

std::string readLine(const fs::path& p, int index)
{
    std::ifstream in(p);
    std::string line;
    for (int i = 0; i <= index; ++i)
        if (!std::getline(in, line))
            return {};
    return line;
}

/**
 * Whether a crash report about pid was written after since. A process that ended without one was closed or killed (a
 * long shader compile ended from Task Manager, say), which says nothing about the driver.
 */
bool crashedSince(unsigned long pid, fs::file_time_type since)
{
    std::error_code ec;
    const std::string suffix = "_" + std::to_string(pid);
    for (const fs::directory_entry& d : fs::directory_iterator(crash::reportsDir(), ec))
        if (d.is_directory(ec) && paths::toUtf8(d.path().filename()).ends_with(suffix) && d.last_write_time(ec) >= since)
            return true;
    return false;
}

/** Turns a marker left by a process that crashed into a block, then reads whether the block matches this GPU and driver. */
bool check(std::string_view what)
{
    std::error_code ec;
    const fs::path building = dir() / (std::string(what) + ".building");
    const fs::path blockedFile = dir() / (std::string(what) + ".blocked");
    if (!gBuilding.contains(what) && fs::exists(building, ec))
    {
        const std::string key = readLine(building, 0);
        const unsigned long pid = std::stoul("0" + readLine(building, 1));
        // Another instance may be part way through the same work right now.
        if (!running(pid))
        {
            if (crashedSince(pid, fs::last_write_time(building, ec)))
            {
                fs::rename(building, blockedFile, ec);
                if (!ec && key == keyFor(what))
                    log::warn("render: the GPU driver crashed building {} last time; it stays off on this GPU until the driver or shader changes", what);
            }
            else
            {
                fs::remove(building, ec);
                log::info("render: Lila last ended without crashing while building {}; it isn't blocked", what);
            }
        }
    }
    if (!fs::exists(blockedFile, ec))
        return false;
    if (readLine(blockedFile, 0) == keyFor(what))
        return true;
    fs::remove(blockedFile, ec);
    return false;
}
} // namespace

void setDevice(std::string key)
{
    std::lock_guard lock(gMutex);
    gKey = std::move(key);
    gBlocked.clear();
    gBuilding.clear();
}

std::string device()
{
    std::lock_guard lock(gMutex);
    return gKey;
}

void setContent(std::string_view what, std::string content)
{
    std::lock_guard lock(gMutex);
    gContent.insert_or_assign(std::string(what), std::move(content));
    if (auto it = gBlocked.find(what); it != gBlocked.end())
        gBlocked.erase(it);
}

void setDriver(std::string driver)
{
    std::lock_guard lock(gMutex);
    gDriver = std::move(driver);
}

std::string driver()
{
    std::lock_guard lock(gMutex);
    return gDriver;
}

void setOutcome(std::string_view what, bool built)
{
    std::lock_guard lock(gMutex);
    gBuilt.insert_or_assign(std::string(what), built);
}

std::string outcome(std::string_view what)
{
    {
        std::lock_guard lock(gMutex);
        if (auto it = gBuilt.find(what); it != gBuilt.end())
            return it->second ? "built" : "failed";
    }
    return blocked(what) ? "blocked" : "";
}

bool blocked(std::string_view what)
{
    std::lock_guard lock(gMutex);
    if (gKey.empty())
        return false;
    auto it = gBlocked.find(what);
    if (it == gBlocked.end())
        it = gBlocked.emplace(std::string(what), check(what)).first;
    return it->second;
}

void begin(std::string_view what)
{
    std::lock_guard lock(gMutex);
    if (gKey.empty())
        return;
    std::error_code ec;
    fs::create_directories(dir(), ec);
    gBuilding.emplace(what);
    std::ofstream out(dir() / (std::string(what) + ".building"), std::ios::trunc);
    out << keyFor(what) << '\n' << ownPid() << '\n';
}

void end(std::string_view what)
{
    std::lock_guard lock(gMutex);
    if (auto it = gBuilding.find(what); it != gBuilding.end())
        gBuilding.erase(it);
    std::error_code ec;
    fs::remove(dir() / (std::string(what) + ".building"), ec);
}

void clear(std::string_view what)
{
    std::lock_guard lock(gMutex);
    std::error_code ec;
    fs::remove(dir() / (std::string(what) + ".building"), ec);
    fs::remove(dir() / (std::string(what) + ".blocked"), ec);
    gBlocked.insert_or_assign(std::string(what), false);
}

std::string computeName(std::string_view entry, uint64_t codeHash) { return std::format("{}{} {:016x}", kComputePrefix, entry, codeHash); }

std::vector<std::string> blockedCompute()
{
    std::lock_guard lock(gMutex);
    std::vector<std::string> entries;
    if (gKey.empty())
        return entries;
    std::set<std::string> names;
    std::error_code ec;
    for (const fs::directory_entry& f : fs::directory_iterator(dir(), ec))
    {
        const std::string name = paths::toUtf8(f.path().stem());
        if (name.starts_with(kComputePrefix))
            names.insert(name);
    }
    for (const std::string& name : names)
    {
        const bool on = check(name);
        gBlocked.insert_or_assign(name, on);
        if (on)
            entries.push_back(name.substr(kComputePrefix.size(), name.rfind(' ') - kComputePrefix.size()));
    }
    return entries;
}

void clearCompute()
{
    std::lock_guard lock(gMutex);
    std::error_code ec;
    for (const fs::directory_entry& f : fs::directory_iterator(dir(), ec))
        if (paths::toUtf8(f.path().filename()).starts_with(kComputePrefix))
            fs::remove(f.path(), ec);
    std::erase_if(gBlocked, [](const auto& kv) { return kv.first.starts_with(kComputePrefix); });
}
} // namespace lila::render::driverGuard
