#include "learn/Authoring.h"

#include "core/Paths.h"
#include "io/SceneFile.h"
#include "learn/Checks.h"
#include "learn/Ghosts.h"
#include "learn/Replay.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <format>
#include <map>
#include <optional>
#include <set>

namespace lila::learn::authoring
{
namespace fs = std::filesystem;

namespace
{
std::optional<Draft>& draftSlot()
{
    static std::optional<Draft> d;
    return d;
}

/** model, uv, texture, or empty for commands that don't say (selection, undo). */
std::string areaOf(const std::string& command)
{
    if (command.starts_with("select") || command == "undo" || command == "redo")
        return {};
    if (command.starts_with("uv"))
        return "uv";
    for (const char* word : {"aterial", "exture", "aint", "bake", "Bake", "ayer", "olor"})
        if (command.find(word) != std::string::npos)
            return "texture";
    return "model";
}

std::string areaOf(const Step& s)
{
    std::map<std::string, int> votes;
    for (const Call& c : s.solution)
        if (std::string a = areaOf(c.command); !a.empty())
            ++votes[a];
    std::string best;
    int most = 0;
    for (const auto& [a, n] : votes)
        if (n > most)
            best = a, most = n;
    return best;
}

const char* areaTitle(const std::string& area)
{
    if (area == "uv")
        return "UVs";
    if (area == "texture")
        return "Texture";
    return "Model";
}

/** "polyExtrude" -> "Poly extrude", a fallback step title. */
std::string commandTitle(const std::string& command)
{
    std::string out;
    for (char c : command)
    {
        if (std::isupper(static_cast<unsigned char>(c)) && !out.empty())
            out += ' ', out += char(std::tolower(static_cast<unsigned char>(c)));
        else
            out += c;
    }
    if (!out.empty())
        out[0] = char(std::toupper(static_cast<unsigned char>(out[0])));
    return out;
}

void copyFile(const fs::path& from, const fs::path& to)
{
    std::error_code ec;
    // Re-saving a package over itself: the file is already where it goes.
    if (fs::exists(to, ec) && fs::equivalent(from, to, ec))
        return;
    fs::create_directories(to.parent_path(), ec);
    fs::copy_file(from, to, fs::copy_options::overwrite_existing, ec);
    if (ec)
        throw std::runtime_error("can't copy " + paths::toUtf8(from) + ": " + ec.message());
}
/**
 * Marks a step that changed the scene in ways its commands don't cover: edits from interactive tools (a sculpt or paint
 * stroke) or from a command the recorder left out. Replaying its commands would not get to its end.
 */
void markReplayable(Step& s, const replay::Recording& rec, double from, double to, bool includeAgent)
{
    std::set<std::string> ran = {"undo", "redo"};
    std::vector<double> amendTimes;
    for (const Call& c : rec.commandsBetween(from, to, true))
        if (includeAgent || c.source != "agent")
        {
            ran.insert(c.command);
            if (c.amends)
                amendTimes.push_back(c.time);
        }
    std::string why;
    for (const json& e : rec.events)
    {
        const double t = e.value("t", 0.0);
        if (t <= from || t > to || e.value("type", std::string()) != "group")
            continue;
        const json kinds = e.value("kinds", json::object());
        bool edits = false;
        for (const char* k : {"created", "deleted", "value", "connection", "renamed", "reparented"})
            edits = edits || kinds.contains(k);
        if (!edits)
            continue;
        const std::string command = e.value("command", std::string());
        // Adjust-last-op first takes the old result back, which the stream reports as an interactive edit.
        if (std::ranges::any_of(amendTimes, [t](double at) { return at >= t && at - t < 0.05; }))
            continue;
        if (e.value("source", std::string()) == "interactive" || !ran.contains(command))
        {
            why = command.empty() ? "an interactive edit" : command;
            break;
        }
    }
    s.extra.erase("replay");
    s.extra.erase("replayNote");
    if (!why.empty())
    {
        s.extra["replay"] = false;
        s.extra["replayNote"] = why;
    }
}
} // namespace

std::vector<Call> collapseUndos(std::vector<Call> calls)
{
    for (const Call& c : calls)
        if (c.command == "redo")
            return calls;
    std::vector<Call> out;
    for (Call& c : calls)
    {
        // An adjust-last-op re-run stands in for the call it adjusted.
        if (c.amends)
        {
            for (auto it = out.rbegin(); it != out.rend(); ++it)
                if (it->command == c.command)
                {
                    out.erase(std::next(it).base());
                    break;
                }
            c.amends = false;
            out.push_back(std::move(c));
            continue;
        }
        if (c.command == "undo")
        {
            // Selection commands are undoable too, so an undo takes back the newest call of any kind.
            if (!out.empty())
                out.pop_back();
            continue;
        }
        out.push_back(std::move(c));
    }
    return out;
}

Lesson fromRecording(const fs::path& recordingDir, const FromRecordingOptions& o)
{
    replay::Recording rec = replay::load(recordingDir);
    if (rec.checkpoints.empty())
        throw std::runtime_error("the recording has no checkpoints");

    Lesson l;
    l.title = o.title.empty() ? "Untitled lesson" : o.title;
    l.id = o.id.empty() ? idFromTitle(l.title) : o.id;
    l.testedWith = rec.manifest.value("lila", std::string());
    l.minLila = l.testedWith;

    // Boundaries: the start, every marker, and the end when work followed the last marker.
    // An edit run's checkpoint is rewritten while the run goes on; its last write is where that step ends.
    std::map<std::string, const replay::Checkpoint*> lastWrite;
    for (const replay::Checkpoint& c : rec.checkpoints)
        if (c.reason == "auto")
            lastWrite[c.file] = &c;
    auto editsBetween = [&](double from, double to) {
        if (!rec.commandsBetween(from, to, o.includeAgent).empty())
            return true;
        for (const json& e : rec.events)
        {
            const double t = e.value("t", 0.0);
            if (t <= from || t > to || e.value("type", std::string()) != "group")
                continue;
            const json kinds = e.value("kinds", json::object());
            for (const char* k : {"created", "deleted", "value", "connection", "renamed", "reparented"})
                if (kinds.contains(k))
                    return true;
        }
        return false;
    };
    std::vector<const replay::Checkpoint*> bounds;
    for (const replay::Checkpoint& c : rec.checkpoints)
    {
        if (!(c.reason == "start" || c.reason == "marker" || (c.reason == "auto" && lastWrite[c.file] == &c)))
            continue;
        // A boundary with nothing done since the last one (a marker right after an edit run) moves that one instead of
        // making an empty step, so the marker's note names the run.
        if (bounds.size() > 1 && !editsBetween(bounds.back()->time, c.time))
            bounds.back() = &c;
        else
            bounds.push_back(&c);
    }
    const replay::Checkpoint* end = nullptr;
    for (const replay::Checkpoint& c : rec.checkpoints)
        if (c.reason == "end")
            end = &c;
    if (end && !bounds.empty() && !rec.commandsBetween(bounds.back()->time, end->time, o.includeAgent).empty())
        bounds.push_back(end);
    if (bounds.size() < 2)
        throw std::runtime_error("the recording has no step: nothing in the scene changed while it recorded");

    Chapter chapter{"ch1", l.title, {}, json::object()};
    for (size_t i = 1; i < bounds.size(); ++i)
    {
        const replay::Checkpoint& a = *bounds[i - 1];
        const replay::Checkpoint& b = *bounds[i];
        Step s;
        s.id = std::format("s{}", i);
        s.solution = collapseUndos(rec.commandsBetween(a.time, b.time, o.includeAgent));
        s.title = !b.note.empty() ? b.note : !s.solution.empty() ? commandTitle(s.solution.back().command) : std::format("Step {}", i);
        s.startCheckpoint = paths::toUtf8(rec.dir / paths::fromUtf8(a.file));
        s.endCheckpoint = paths::toUtf8(rec.dir / paths::fromUtf8(b.file));
        s.startTime = a.time;
        s.endTime = b.time;

        std::set<std::string> seen;
        for (const json& e : rec.events)
        {
            const double t = e.value("t", 0.0);
            if (t <= a.time || t > b.time)
                continue;
            const std::string type = e.value("type", std::string());
            if ((type == "action" || type == "tool") && e.contains("id"))
            {
                const std::string id = e.value("id", std::string());
                // Looking around (framing, views, windows) is how the author works, not what the step teaches.
                const bool edits = e.contains("edits") ? e.value("edits", true)
                                                       : !(id.starts_with("viewport.") || id.starts_with("camera.") || id.starts_with("view.") ||
                                                           id.starts_with("window.") || id.starts_with("display.") || id.starts_with("help."));
                if (!id.empty() && (edits || type == "tool") && seen.insert("action:" + id).second)
                    s.targets.push_back({"action", id, e.value("label", std::string()), true});
            }
        }
        // Without a note, the last tool used names the step as the menu does ("Extrude" rather than "Poly extrude").
        if (b.note.empty())
            for (auto t = s.targets.rbegin(); t != s.targets.rend(); ++t)
                if (!t->label.empty())
                {
                    s.title = t->label;
                    break;
                }
        // Scripted takes have no UI actions; the commands still give Show me something to point at.
        if (s.targets.empty())
            for (const Call& c : s.solution)
                if (!c.command.starts_with("select") && seen.insert("command:" + c.command).second)
                    s.targets.push_back({"command", c.command, {}, false});

        s.checks = checks::suggest(a.summary, b.summary, s.solution);
        // Most suggestions are what the author would pick; an attribute value is often incidental, so it waits for them.
        for (Check& c : s.checks)
            if (c.type != "attribute")
                c.state = "accepted";
        markReplayable(s, rec, a.time, b.time, o.includeAgent);
        chapter.steps.push_back(std::move(s));
    }
    l.chapters.push_back(std::move(chapter));
    l.minutes = std::max(1, int(std::round(rec.duration / 60.0)));
    if (o.autoChapter)
        autoChapter(l);
    return l;
}

void autoChapter(Lesson& l)
{
    std::vector<Step> steps;
    for (Chapter& c : l.chapters)
        for (Step& s : c.steps)
            steps.push_back(std::move(s));
    l.chapters.clear();
    std::string area;
    double lastEnd = 0.0;
    for (Step& s : steps)
    {
        std::string a = areaOf(s);
        if (a.empty())
            a = area.empty() ? "model" : area;
        const bool gap = !l.chapters.empty() && s.startTime - lastEnd >= 120.0;
        if (l.chapters.empty() || a != area || gap)
        {
            Chapter c;
            c.id = std::format("ch{}", l.chapters.size() + 1);
            c.title = areaTitle(a);
            l.chapters.push_back(std::move(c));
            area = a;
        }
        lastEnd = s.endTime;
        l.chapters.back().steps.push_back(std::move(s));
    }
}

int flatIndex(const Lesson& l, const std::string& stepId)
{
    int i = 0;
    for (const Chapter& c : l.chapters)
        for (const Step& s : c.steps)
        {
            if (s.id == stepId)
                return i;
            ++i;
        }
    return -1;
}

Step* stepAt(Lesson& l, int flat)
{
    int i = 0;
    for (Chapter& c : l.chapters)
        for (Step& s : c.steps)
            if (i++ == flat)
                return &s;
    return nullptr;
}

bool regenerate(Lesson& l, int from, const fs::path& workDir, std::string* err)
{
    std::error_code ec;
    fs::create_directories(workDir, ec);
    static int counter = 0;
    for (int k = from; Step* s = stepAt(l, k); ++k)
    {
        try
        {
            replay::openCheckpoint(l.resolve(s->startCheckpoint));
        }
        catch (const std::exception& e)
        {
            if (err)
                *err = std::format("step '{}': {}", s->title, e.what());
            return false;
        }
        // Interactive edits (strokes) have no commands, so a step that has them can't be rebuilt from a changed start.
        if (!s->replayable())
        {
            if (err)
                *err = std::format("step '{}' was done with interactive tools and can't be replayed. Re-record it instead.", s->title);
            return false;
        }
        std::string why;
        if (!replay::run(s->solution, nullptr, &why))
        {
            if (err)
                *err = std::format("step '{}' no longer replays: {}", s->title, why);
            return false;
        }
        const fs::path out = workDir / std::format("regen_{:04}.lila", ++counter);
        io::saveCopy(out);
        ghosts::write(paths::fromUtf8(ghosts::besideCheckpoint(paths::toUtf8(out))));
        s->endCheckpoint = paths::toUtf8(out);
        if (Step* next = stepAt(l, k + 1))
            next->startCheckpoint = s->endCheckpoint;
    }
    return true;
}

bool trim(Lesson& l, const std::string& stepId, std::vector<int> indices, const fs::path& workDir, std::string* err)
{
    const int k = flatIndex(l, stepId);
    Step* s = stepAt(l, k);
    if (!s)
    {
        if (err)
            *err = "no step " + stepId;
        return false;
    }
    std::ranges::sort(indices, std::greater<>());
    for (int i : indices)
        if (i >= 0 && i < int(s->solution.size()))
            s->solution.erase(s->solution.begin() + i);
    return regenerate(l, k, workDir, err);
}

bool replaceStep(Lesson& l, const std::string& stepId, const fs::path& recordingDir, const fs::path& workDir, std::string* err)
{
    const int k = flatIndex(l, stepId);
    Step* s = stepAt(l, k);
    if (!s)
    {
        if (err)
            *err = "no step " + stepId;
        return false;
    }
    replay::Recording rec;
    try
    {
        rec = replay::load(recordingDir);
    }
    catch (const std::exception& e)
    {
        if (err)
            *err = e.what();
        return false;
    }
    if (rec.checkpoints.empty())
    {
        if (err)
            *err = "the re-recording has no checkpoints";
        return false;
    }
    const replay::Checkpoint& first = rec.checkpoints.front();
    const replay::Checkpoint& last = rec.checkpoints.back();
    s->solution = collapseUndos(rec.commandsBetween(first.time, last.time, true));
    markReplayable(*s, rec, first.time, last.time, true);
    s->endCheckpoint = paths::toUtf8(rec.dir / paths::fromUtf8(last.file));
    // Keep the author's accepted checks; refresh the suggestions from the new take.
    std::erase_if(s->checks, [](const Check& c) { return c.state == "suggested"; });
    for (Check& c : checks::suggest(first.summary, last.summary, s->solution))
    {
        c.id = "r" + c.id;
        s->checks.push_back(std::move(c));
    }
    if (Step* next = stepAt(l, k + 1))
    {
        next->startCheckpoint = s->endCheckpoint;
        return regenerate(l, k + 1, workDir, err);
    }
    return true;
}

bool mergeIntoPrevious(Lesson& l, const std::string& stepId, std::string* err)
{
    const int k = flatIndex(l, stepId);
    Step* s = stepAt(l, k);
    Step* prev = k > 0 ? stepAt(l, k - 1) : nullptr;
    if (!s || !prev)
    {
        if (err)
            *err = s ? "the first step has nothing before it" : "no step " + stepId;
        return false;
    }
    prev->solution.insert(prev->solution.end(), s->solution.begin(), s->solution.end());
    prev->endCheckpoint = s->endCheckpoint;
    prev->endTime = s->endTime;
    for (const Target& t : s->targets)
        if (std::ranges::none_of(prev->targets, [&](const Target& p) { return p.kind == t.kind && p.id == t.id; }))
            prev->targets.push_back(t);
    // The earlier step's checks described its own end; the merged step ends where the later one did.
    prev->checks = s->checks;
    if (!s->replayable())
    {
        prev->extra["replay"] = false;
        prev->extra["replayNote"] = s->extra.value("replayNote", std::string());
    }
    for (Chapter& c : l.chapters)
        std::erase_if(c.steps, [&](const Step& x) { return x.id == stepId; });
    std::erase_if(l.chapters, [](const Chapter& c) { return c.steps.empty(); });
    return true;
}

bool removeStep(Lesson& l, const std::string& stepId, const fs::path& workDir, std::string* err)
{
    const int k = flatIndex(l, stepId);
    Step* s = stepAt(l, k);
    if (!s)
    {
        if (err)
            *err = "no step " + stepId;
        return false;
    }
    const std::string start = s->startCheckpoint;
    for (Chapter& c : l.chapters)
        std::erase_if(c.steps, [&](const Step& x) { return x.id == stepId; });
    std::erase_if(l.chapters, [](const Chapter& c) { return c.steps.empty(); });
    if (Step* next = stepAt(l, k))
    {
        next->startCheckpoint = start;
        return regenerate(l, k, workDir, err);
    }
    return true;
}

fs::path save(const Lesson& lesson, const fs::path& root, const fs::path& recording)
{
    if (!validId(lesson.id))
        throw std::runtime_error("lesson id '" + lesson.id + "' is not valid");
    const fs::path dir = root / paths::fromUtf8(lesson.id);
    const fs::path staged = dir / "checkpoints.new";
    const fs::path stagedGhosts = dir / "ghosts.new";
    std::error_code ec;
    for (const fs::path& d : {staged, stagedGhosts})
    {
        fs::remove_all(d, ec);
        fs::create_directories(d, ec);
    }

    Lesson out = lesson;
    std::map<fs::path, std::string> copied;
    int next = 0;
    auto place = [&](std::string& stored) {
        if (stored.empty())
            return;
        const fs::path from = lesson.resolve(stored);
        auto it = copied.find(from);
        if (it == copied.end())
        {
            const int index = next++;
            const std::string name = std::format("{:03}.lila", index);
            copyFile(from, staged / name);
            // Ghosts are optional: a lesson without them still saves and runs.
            const fs::path ghost = lesson.resolve(ghosts::besideCheckpoint(stored));
            if (std::error_code gec; fs::exists(ghost, gec))
                copyFile(ghost, stagedGhosts / std::format("{:03}.json", index));
            it = copied.emplace(from, "checkpoints/" + name).first;
        }
        stored = it->second;
    };
    for (Chapter& c : out.chapters)
        for (Step& s : c.steps)
        {
            place(s.startCheckpoint);
            place(s.endCheckpoint);
        }
    for (auto [from, to] : {std::pair{staged, dir / "checkpoints"}, std::pair{stagedGhosts, dir / "ghosts"}})
    {
        fs::remove_all(to, ec);
        fs::rename(from, to, ec);
        if (ec)
        {
            // Windows refuses to replace a folder something still has open (a scanner, a viewer): copy over it instead.
            std::error_code cec;
            fs::create_directories(to, cec);
            fs::copy(from, to, fs::copy_options::recursive | fs::copy_options::overwrite_existing, cec);
            if (cec)
                throw std::runtime_error("can't write " + paths::toUtf8(to) + ": " + cec.message());
            for (const auto& e : fs::directory_iterator(to, cec))
                if (!fs::exists(from / e.path().filename()))
                    fs::remove_all(e.path(), cec);
            fs::remove_all(from, cec);
        }
    }

    if (!recording.empty() && fs::exists(recording / "journal.jsonl"))
    {
        copyFile(recording / "journal.jsonl", dir / "recording" / "journal.jsonl");
        if (fs::exists(recording / "recording.json"))
            copyFile(recording / "recording.json", dir / "recording" / "recording.json");
        if (std::error_code aec; fs::is_directory(recording / "annotations", aec))
            for (const auto& e : fs::directory_iterator(recording / "annotations", aec))
                copyFile(e.path(), dir / "recording" / "annotations" / e.path().filename());
    }
    else if (!lesson.root.empty() && lesson.root != dir && fs::exists(lesson.root / "recording"))
        fs::copy(lesson.root / "recording", dir / "recording", fs::copy_options::recursive | fs::copy_options::overwrite_existing, ec);
    if (!lesson.thumbnail.empty())
    {
        const fs::path from = lesson.resolve(lesson.thumbnail);
        const fs::path name = "thumbnail" + from.extension().string();
        if (std::error_code tec; fs::exists(from, tec) && !fs::equivalent(from, dir / name, tec))
            copyFile(from, dir / name);
        out.thumbnail = paths::toUtf8(name);
    }

    out.root = dir;
    writePackage(out, dir);
    return dir;
}

Draft* current()
{
    return draftSlot() ? &*draftSlot() : nullptr;
}

Draft& setCurrent(Draft d)
{
    draftSlot() = std::move(d);
    return *draftSlot();
}

void clearCurrent()
{
    draftSlot().reset();
}
} // namespace lila::learn::authoring
