#include "learn/Progress.h"

#include "core/Log.h"
#include "core/Paths.h"

#include <chrono>
#include <fstream>

namespace lila::learn::progress
{
namespace fs = std::filesystem;

namespace
{
constexpr int kProgressFormat = 1;

fs::path file()
{
    return paths::userConfigDir() / "lessons" / "progress.json";
}

json& doc()
{
    static json d;
    static bool loaded = false;
    if (!loaded)
    {
        loaded = true;
        reload();
    }
    return d;
}

void save()
{
    const json& d = doc();
    std::error_code ec;
    fs::create_directories(file().parent_path(), ec);
    const fs::path tmp = file().string() + ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary);
        if (!out)
        {
            log::warn("Apprentice: can't write {}", paths::toUtf8(file()));
            return;
        }
        out << d.dump(2) << '\n';
    }
    fs::rename(tmp, file(), ec);
    if (ec)
        log::warn("Apprentice: can't write {}: {}", paths::toUtf8(file()), ec.message());
}

json& entry(const std::string& id)
{
    json& lessons = doc()["lessons"];
    if (!lessons.contains(id))
        lessons[id] = {{"steps", json::object()}, {"chapters", json::object()}};
    return lessons[id];
}

const json* existing(const std::string& id)
{
    const json& lessons = doc()["lessons"];
    auto it = lessons.find(id);
    return it == lessons.end() ? nullptr : &*it;
}

std::string now()
{
    return std::format("{:%FT%TZ}", std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now()));
}
} // namespace

void reload()
{
    json& d = doc();
    d = json::object();
    std::ifstream in(file(), std::ios::binary);
    if (in)
    {
        try
        {
            d = json::parse(in);
        }
        catch (const std::exception& e)
        {
            log::warn("Apprentice: {} is damaged ({}); starting fresh", paths::toUtf8(file()), e.what());
            d = json::object();
        }
    }
    if (!d.is_object())
        d = json::object();
    d["format"] = kProgressFormat;
    if (!d.contains("lessons") || !d["lessons"].is_object())
        d["lessons"] = json::object();
}

bool started(const std::string& id)
{
    const json* e = existing(id);
    return e && e->value("started", std::string()).size() > 0;
}

bool finished(const std::string& id)
{
    const json* e = existing(id);
    return e && e->value("finished", false);
}

StepState step(const Lesson& lesson, const Step& s)
{
    StepState st;
    const json* e = existing(lesson.id);
    if (!e)
        return st;
    const json steps = e->value("steps", json::object());
    auto it = steps.find(s.id);
    if (it == steps.end() || !it->value("done", false))
        return st;
    if (it->value("hash", std::string()) != stepHash(s))
    {
        st.updated = true;
        return st;
    }
    st.done = true;
    st.closeEnough = it->value("closeEnough", false);
    return st;
}

int stepsDone(const Lesson& lesson)
{
    int n = 0;
    for (const Chapter& c : lesson.chapters)
        for (const Step& s : c.steps)
            n += step(lesson, s).done ? 1 : 0;
    return n;
}

bool chapterDone(const Lesson& lesson, int chapter)
{
    if (chapter < 0 || chapter >= int(lesson.chapters.size()) || lesson.chapters[chapter].steps.empty())
        return false;
    for (const Step& s : lesson.chapters[chapter].steps)
        if (!step(lesson, s).done)
            return false;
    return true;
}

std::string resumeStep(const Lesson& lesson)
{
    if (const json* e = existing(lesson.id))
    {
        const std::string current = e->value("current", std::string());
        if (!current.empty() && lesson.findStep(current))
            return current;
    }
    for (const Chapter& c : lesson.chapters)
        for (const Step& s : c.steps)
            if (!step(lesson, s).done)
                return s.id;
    return lesson.chapters.empty() || lesson.chapters.front().steps.empty() ? std::string() : lesson.chapters.front().steps.front().id;
}

fs::path scenePath(const std::string& id)
{
    return paths::userConfigDir() / "lessons" / "work" / (id + ".lila");
}

fs::path scene(const std::string& id)
{
    const json* e = existing(id);
    if (!e)
        return {};
    const fs::path p = paths::fromUtf8(e->value("scene", std::string()));
    std::error_code ec;
    return !p.empty() && fs::exists(p, ec) ? p : fs::path();
}

void markStarted(const Lesson& lesson)
{
    json& e = entry(lesson.id);
    if (e.value("started", std::string()).empty())
        e["started"] = now();
    e["version"] = lesson.version;
    save();
}

void markStep(const Lesson& lesson, const Step& s, bool closeEnough)
{
    json& e = entry(lesson.id);
    e["steps"][s.id] = {{"done", true}, {"hash", stepHash(s)}, {"version", lesson.version}, {"closeEnough", closeEnough}, {"at", now()}};
    save();
}

void setCurrent(const Lesson& lesson, const std::string& stepId)
{
    entry(lesson.id)["current"] = stepId;
    save();
}

void setScene(const std::string& id, const fs::path& p)
{
    entry(id)["scene"] = paths::toUtf8(p);
    save();
}

bool markFinished(const Lesson& lesson)
{
    json& e = entry(lesson.id);
    if (e.value("finished", false))
        return false;
    e["finished"] = true;
    e["finishedAt"] = now();
    save();
    return true;
}

bool markChapterReported(const Lesson& lesson, int chapter)
{
    if (chapter < 0 || chapter >= int(lesson.chapters.size()))
        return false;
    json& e = entry(lesson.id);
    const std::string id = lesson.chapters[chapter].id;
    if (e["chapters"].value(id, false))
        return false;
    e["chapters"][id] = true;
    save();
    return true;
}

void reset(const std::string& id)
{
    doc()["lessons"].erase(id);
    save();
}

std::string mode(const std::string& id)
{
    const json* e = existing(id);
    return e ? e->value("mode", std::string()) : std::string();
}

void setMode(const Lesson& lesson, const std::string& m)
{
    entry(lesson.id)["mode"] = m;
    save();
}

json raw(const std::string& id)
{
    const json* e = existing(id);
    return e ? *e : json();
}
} // namespace lila::learn::progress
