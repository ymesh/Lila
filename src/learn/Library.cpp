#include "learn/Library.h"

#include "core/Log.h"
#include "core/Paths.h"
#include "core/PrefStore.h"

#include <algorithm>
#include <map>
#include <memory>

namespace lila::learn::library
{
namespace fs = std::filesystem;

namespace
{
struct State
{
    std::vector<Source> sources;
    bool defaultsAdded = false;
    std::map<std::string, std::unique_ptr<Lesson>> lessons;
    std::vector<std::string> problems;
    std::map<int, std::function<void()>> listeners;
    int nextListener = 1;
    bool scanned = false;
};

State& state()
{
    static State s;
    return s;
}

/** The fixed sources, in precedence order (later wins): built-in, studio, user. Extensions slot in after built-in. */
std::vector<Source> orderedSources()
{
    State& s = state();
    std::vector<Source> out;
    out.push_back({"builtin", builtinDir(), {}});
    for (const Source& src : s.sources)
        if (src.kind == "extension")
            out.push_back(src);
    for (const json& p : PrefStore::get().value("general", "/lessons/studioPaths", json::array()))
        if (p.is_string() && !p.get<std::string>().empty())
            out.push_back({"studio", paths::fromUtf8(p.get<std::string>()), {}});
    for (const Source& src : s.sources)
        if (src.kind != "extension")
            out.push_back(src);
    out.push_back({"user", userDir(), {}});
    return out;
}

void scanSource(State& s, const Source& src)
{
    std::error_code ec;
    if (!fs::is_directory(src.dir, ec))
        return;
    std::vector<fs::path> dirs;
    for (const auto& e : fs::directory_iterator(src.dir, ec))
        if (e.is_directory() && fs::exists(e.path() / "lesson.json"))
            dirs.push_back(e.path());
    std::ranges::sort(dirs);
    for (const fs::path& dir : dirs)
    {
        try
        {
            auto l = std::make_unique<Lesson>(loadPackage(dir));
            l->source = src.kind;
            const std::string id = l->id;
            s.lessons[id] = std::move(l);
        }
        catch (const std::exception& e)
        {
            s.problems.push_back(paths::toUtf8(dir) + ": " + e.what());
        }
    }
}

void ensureScanned()
{
    if (!state().scanned)
        rescan();
}
} // namespace

void addSource(Source source)
{
    state().sources.push_back(std::move(source));
    rescan();
}

void removeSourcesOwned(const std::string& owner)
{
    std::erase_if(state().sources, [&](const Source& s) { return !owner.empty() && s.owner == owner; });
    rescan();
}

std::vector<Source> sources()
{
    return orderedSources();
}

void rescan()
{
    State& s = state();
    s.lessons.clear();
    s.problems.clear();
    for (const Source& src : orderedSources())
        scanSource(s, src);
    for (const std::string& p : s.problems)
        log::warn("Apprentice: {}", p);
    s.scanned = true;
    auto listeners = s.listeners;
    for (auto& [id, fn] : listeners)
        fn();
}

std::vector<const Lesson*> all()
{
    ensureScanned();
    std::vector<const Lesson*> out;
    for (const auto& [id, l] : state().lessons)
        out.push_back(l.get());
    return out;
}

const Lesson* find(const std::string& id)
{
    ensureScanned();
    auto it = state().lessons.find(id);
    return it == state().lessons.end() ? nullptr : it->second.get();
}

std::vector<std::string> problems()
{
    return state().problems;
}

fs::path userDir()
{
    return paths::userConfigDir() / "lessons";
}

fs::path builtinDir()
{
    return paths::resourcesDir() / "lessons";
}

fs::path sourceTreeDir()
{
#ifdef LILA_SOURCE_DIR
    const fs::path dir = paths::fromUtf8(LILA_SOURCE_DIR) / "resources";
    std::error_code ec;
    if (fs::is_directory(dir, ec))
        return dir / "lessons";
#endif
    return {};
}

int onChanged(std::function<void()> fn)
{
    State& s = state();
    const int id = s.nextListener++;
    s.listeners[id] = std::move(fn);
    return id;
}

void removeOnChanged(int id)
{
    state().listeners.erase(id);
}
} // namespace lila::learn::library
