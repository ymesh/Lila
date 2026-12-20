#include "learn/Recorder.h"

#include "core/Log.h"
#include "core/Paths.h"
#include "core/Progress.h"
#include "core/Version.h"
#include "io/SceneFile.h"
#include "learn/Checks.h"
#include "learn/Ghosts.h"
#include "ops/Command.h"
#include "ops/Undo.h"
#include "stream/ChangeStream.h"

#include <cctype>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <format>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <thread>

namespace lila::learn::recorder
{
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

namespace
{
/** Runs the recording's file writes in order on one thread, so the journal stays in the order things happened. */
class Writer
{
public:
    ~Writer() { finish(); }

    void post(std::function<void()> task)
    {
        {
            std::scoped_lock lock(mMutex);
            mTasks.push_back(std::move(task));
            if (!mThread.joinable())
                mThread = std::thread([this] { run(); });
        }
        mWake.notify_one();
    }

    /** Waits for every task posted so far, then stops the thread. */
    void finish()
    {
        {
            std::scoped_lock lock(mMutex);
            if (!mThread.joinable())
                return;
            mStopping = true;
        }
        mWake.notify_one();
        mThread.join();
        std::scoped_lock lock(mMutex);
        mThread = {};
        mStopping = false;
    }

private:
    void run()
    {
        for (;;)
        {
            std::function<void()> task;
            {
                std::unique_lock lock(mMutex);
                mWake.wait(lock, [&] { return !mTasks.empty() || mStopping; });
                if (mTasks.empty())
                    return;
                task = std::move(mTasks.front());
                mTasks.pop_front();
            }
            try
            {
                task();
            }
            catch (const std::exception& e)
            {
                log::warn("Apprentice: recording write failed: {}", e.what());
            }
        }
    }

    std::mutex mMutex;
    std::condition_variable mWake;
    std::deque<std::function<void()>> mTasks;
    std::thread mThread;
    bool mStopping = false;
};

struct State
{
    bool active = false;
    Options options;
    fs::path dir;
    /** Written only from writer's thread while recording. */
    std::ofstream journal;
    Writer writer;
    Clock::time_point started;
    std::string startedIso;
    double lastCheckpoint = 0.0;
    int checkpoints = 0;
    int markers = 0;
    int commands = 0;
    int lines = 0;
    json checkpointList = json::array();
    std::set<std::string> commandNames;
    uint64_t subscription = 0;
    std::map<int, std::function<void()>> listeners;
    int nextListener = 1;
    bool installed = false;
    bool writingCheckpoint = false;
    std::string lastCommand;
    /** The edit run in progress, as "command|first argument"; empty when there is none. */
    std::string pendingEdit;
    /** The run's checkpoint, rewritten while the run goes on, so its last write is the scene where the step ends. */
    std::string pendingFile;
    /** The scene changed since pendingFile was last written. */
    bool dirty = false;
    /** Steps so far for liveSteps(); the last is the one in progress. */
    json live = json::array();
};

/** "polyQuadSphere" -> "Poly quad sphere", a step's name until a tool names it. */
std::string commandTitle(std::string_view command)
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


State& state()
{
    static State s;
    return s;
}

void liveBoundary()
{
    json& live = state().live;
    if (live.empty() || !live.back()["commands"].empty() || live.back().value("interactive", false))
        live.push_back({{"title", ""}, {"commands", json::array()}});
}

double now()
{
    State& s = state();
    return std::chrono::duration<double>(Clock::now() - s.started).count();
}

void write(json event)
{
    State& s = state();
    if (!s.active || !s.journal)
        return;
    if (!event.contains("t"))
        event["t"] = now();
    s.writer.post([line = event.dump()] {
        State& s = state();
        s.journal << line << '\n';
        s.journal.flush();
    });
    ++s.lines;
}

void notify()
{
    auto listeners = state().listeners;
    for (auto& [id, fn] : listeners)
        fn();
}

/** Commands that read and don't change anything are left out; selection and scene changes stay, as replay needs them. */
bool worthRecording(const CommandDef* def, std::string_view name)
{
    if (name.starts_with("lesson") || name == "aliases")
        return false;
    if (name.starts_with("select") || name == "newScene" || name == "openScene" || name == "undo" || name == "redo")
        return true;
    return def && def->undoable;
}

std::string checkpoint(const std::string& reason, json extra = json::object(), std::string rel = {})
{
    State& s = state();
    if (rel.empty())
        rel = std::format("checkpoints/{:04}.lila", s.checkpoints++);
    // The scene is read here; converting, measuring and writing it run on the writer, so a dense scene doesn't stall the UI.
    s.writingCheckpoint = true;
    std::function<void()> scene, ghost;
    std::function<json()> summary;
    try
    {
        scene = io::prepareCopy(s.dir / rel);
    }
    catch (const std::exception& e)
    {
        s.writingCheckpoint = false;
        log::warn("Apprentice: checkpoint {} not written: {}", rel, e.what());
        return {};
    }
    try
    {
        ghost = ghosts::prepare(s.dir / paths::fromUtf8(ghosts::besideCheckpoint(rel)));
    }
    catch (const std::exception& e)
    {
        log::warn("Apprentice: ghost for {} not written: {}", rel, e.what());
    }
    summary = checks::summarizeDeferred();
    s.writingCheckpoint = false;
    const double t = now();
    s.lastCheckpoint = t;
    s.checkpointList.push_back({{"file", rel}, {"t", t}, {"reason", reason}, {"line", s.lines}});
    json event = {{"type", "checkpoint"}, {"t", t}, {"file", rel}, {"reason", reason}};
    event.update(extra);
    s.writer.post([rel, scene = std::move(scene), ghost = std::move(ghost), summary = std::move(summary), event = std::move(event)]() mutable {
        try
        {
            scene();
        }
        catch (const std::exception& e)
        {
            log::warn("Apprentice: checkpoint {} not written: {}", rel, e.what());
        }
        try
        {
            if (ghost)
                ghost();
        }
        catch (const std::exception& e)
        {
            log::warn("Apprentice: ghost for {} not written: {}", rel, e.what());
        }
        event["summary"] = summary();
        State& s = state();
        s.journal << event.dump() << '\n';
        s.journal.flush();
    });
    ++s.lines;
    return rel;
}

void writeManifest()
{
    State& s = state();
    json signatures = json::object();
    for (const std::string& name : s.commandNames)
        if (const CommandDef* def = ops::find(name))
        {
            json flags = json::array();
            for (const FlagDef& f : def->flags)
                flags.push_back(f.name);
            signatures[name] = flags;
        }
    json m = {{"format", 1},
              {"kind", "lilaRecording"},
              {"lila", version::number()},
              {"started", s.startedIso},
              {"duration", now()},
              {"markers", s.markers},
              {"commands", s.commands},
              {"checkpoints", s.checkpointList},
              {"signatures", signatures}};
    std::ofstream out(s.dir / "recording.json", std::ios::binary);
    out << m.dump(2) << '\n';
}

/** What makes two edits the same step: the command and the first thing it names. */
std::string editKey(std::string_view name, const json& call)
{
    std::string key(name);
    if (call.is_object())
        if (auto it = call.find("args"); it != call.end())
        {
            const json first = it->is_array() ? (it->empty() ? json() : (*it)[0]) : *it;
            key += "|" + (first.is_string() ? first.get<std::string>() : first.dump());
        }
    return key;
}

/** Writes the edit run's checkpoint when the scene changed since it was last written (auto steps). */
void savePending()
{
    State& s = state();
    if (!s.active || !s.options.autoSteps || !s.dirty || s.pendingFile.empty() || io::loading() || UndoStack::get().chunkOpen())
        return;
    s.dirty = false;
    checkpoint("auto", json::object(), s.pendingFile);
}

/**
 * An edit with key `key` was just made. A different key from the run in progress starts a new step: the previous run's
 * checkpoint, last written before this edit ran, is where its step ends.
 */
void editMade(const std::string& key)
{
    State& s = state();
    if (key != s.pendingEdit)
    {
        if (!s.pendingEdit.empty())
            liveBoundary();
        s.pendingEdit = key;
        s.pendingFile = std::format("checkpoints/{:04}.lila", s.checkpoints++);
    }
    s.dirty = true;
}

void onExecute(const ExecuteEvent& e)
{
    State& s = state();
    if (s.writingCheckpoint)
        return;
    static uint64_t undoBefore = 0;
    if (!e.done)
    {
        // Before anything runs, the run's checkpoint catches up: if this call is the next edit, it holds the scene
        // before it.
        if (!e.name.starts_with("lesson"))
            savePending();
        undoBefore = UndoStack::get().newestId();
        return;
    }
    if (!s.active || !e.ok)
        return;
    const CommandDef* def = ops::find(e.name);
    if (!worthRecording(def, e.name))
        return;
    // Panels refresh by calling undoable commands as queries; a call counts when it left an undo step, or ran inside
    // a chunk someone else opened (adjust-last-op re-running the newest step, a tool's drag).
    const bool alwaysKept = e.name.starts_with("select") || e.name == "newScene" || e.name == "openScene" || e.name == "undo" || e.name == "redo";
    const bool inChunk = UndoStack::get().chunkOpen();
    if (!alwaysKept && !inChunk && UndoStack::get().newestId() == undoBefore)
        return;
    const std::string source = ops::agentCalling() ? "agent" : e.source == CallSource::UI ? "ui" : "script";
    json event = {{"type", "command"}, {"command", std::string(e.name)}, {"call", e.call.is_null() ? json::object() : e.call}, {"source", source}};
    // Re-running the command just recorded with new settings (adjust-last-op) replaces that call in the lesson.
    if (inChunk && s.lastCommand == e.name)
        event["amends"] = true;
    s.lastCommand = std::string(e.name);
    // A selection belongs to the step after it, so the run's checkpoint keeps the scene from before it.
    if (e.name.starts_with("select"))
        ;
    else if (e.name == "undo" || e.name == "redo" || event.value("amends", false))
        s.dirty = !s.pendingEdit.empty();
    else
    {
        editMade(editKey(e.name, e.call));
        if (!s.live.empty())
        {
            json& step = s.live.back();
            step["commands"].push_back(std::string(e.name));
            if (step.value("title", std::string()).empty() || !step.value("named", false))
                step["title"] = commandTitle(e.name);
        }
        notify();
    }
    if (def && def->version != 1)
        event["v"] = def->version;
    write(std::move(event));
    s.commandNames.insert(std::string(e.name));
    ++s.commands;
    tick();
}

void onStream(const json& m)
{
    State& s = state();
    if (!s.active || s.writingCheckpoint)
        return;
    const std::string type = m.value("type", std::string());
    if (type == "resync")
    {
        write({{"type", "resync"}, {"reason", m.value("reason", std::string())}});
        return;
    }
    if (type != "group")
        return;
    json created = json::array(), deleted = json::array(), kinds = json::object();
    json selection;
    for (const json& c : m.value("changes", json::array()))
    {
        const std::string kind = c.value("kind", std::string());
        kinds[kind] = kinds.value(kind, 0) + 1;
        if (kind == "created")
            created.push_back(c.value("path", std::string()));
        else if (kind == "deleted")
            deleted.push_back(c.value("path", std::string()));
        else if (kind == "selection")
            selection = c.value("paths", json::array());
    }
    json g = {{"type", "group"}, {"command", m.value("command", std::string())}, {"source", m.value("source", std::string())}, {"kinds", kinds}};
    if (!created.empty())
        g["created"] = created;
    if (!deleted.empty())
        g["deleted"] = deleted;
    if (m.value("undo", false))
        g["undo"] = true;
    if (m.value("redo", false))
        g["redo"] = true;
    write(g);
    // Strokes and other tool edits have no command; a run of them is one step.
    // An open chunk means a command is about to amend the newest step (adjust-last-op takes its result back first).
    if (m.value("source", std::string()) == "interactive" && !UndoStack::get().chunkOpen() && (kinds.contains("value") || kinds.contains("created") || kinds.contains("deleted")))
    {
        editMade("interactive");
        if (!s.live.empty() && !s.live.back().value("interactive", false))
        {
            s.live.back()["interactive"] = true;
            if (s.live.back().value("title", std::string()).empty())
                s.live.back()["title"] = m.value("command", std::string()).empty() ? std::string("Tool edits") : m.value("command", std::string());
            notify();
        }
    }
    if (!selection.is_null())
        write({{"type", "selection"}, {"paths", selection}});
}
} // namespace

fs::path recordingsDir()
{
    return paths::userConfigDir() / "recordings";
}

void install()
{
    State& s = state();
    if (s.installed)
        return;
    s.installed = true;
    ops::addExecuteListener(onExecute);
}

bool start(const Options& options, std::string* err)
{
    install();
    State& s = state();
    if (s.active)
    {
        if (err)
            *err = "already recording to " + paths::toUtf8(s.dir);
        return false;
    }
    const auto wall = std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now());
    s.startedIso = std::format("{:%FT%TZ}", wall);
    fs::path dir = options.dir;
    if (dir.empty())
    {
        // Named by local time, as the author remembers when they recorded.
        const auto local = std::chrono::zoned_time(std::chrono::current_zone(), wall).get_local_time();
        dir = recordingsDir() / std::format("{:%Y-%m-%d_%H%M%S}", local);
        for (int n = 2; fs::exists(dir); ++n)
            dir = recordingsDir() / std::format("{:%Y-%m-%d_%H%M%S}-{}", local, n);
    }
    std::error_code ec;
    fs::create_directories(dir / "checkpoints", ec);
    s.journal = std::ofstream(dir / "journal.jsonl", std::ios::binary | std::ios::trunc);
    if (ec || !s.journal)
    {
        if (err)
            *err = "can't write " + paths::toUtf8(dir);
        return false;
    }
    s.options = options;
    s.dir = dir;
    s.started = Clock::now();
    s.lastCheckpoint = 0.0;
    s.checkpoints = s.markers = s.commands = s.lines = 0;
    s.lastCommand.clear();
    s.pendingEdit.clear();
    s.pendingFile.clear();
    s.dirty = false;
    s.live = json::array({json{{"title", ""}, {"commands", json::array()}}});
    s.checkpointList = json::array();
    s.commandNames.clear();
    s.active = true;
    write({{"type", "start"}, {"lila", version::number()}, {"scene", paths::toUtf8(io::currentPath())}});
    checkpoint("start");
    s.subscription = stream::subscribe(onStream, {}, "apprentice.recorder");
    log::info("Apprentice: recording to {}", paths::toUtf8(dir));
    notify();
    return true;
}

fs::path stop()
{
    State& s = state();
    if (!s.active)
        return {};
    stream::flush();
    savePending();
    checkpoint("end");
    write({{"type", "stop"}});
    if (s.subscription)
        stream::unsubscribe(s.subscription);
    s.subscription = 0;
    {
        lila::progress::Scope scope("Saving the recording");
        lila::progress::runOnWorker([&] { s.writer.finish(); });
    }
    writeManifest();
    s.journal.close();
    s.active = false;
    log::info("Apprentice: recording saved to {} ({} commands, {} markers)", paths::toUtf8(s.dir), s.commands, s.markers);
    notify();
    return s.dir;
}

bool active()
{
    return state().active;
}

fs::path dir()
{
    return state().dir;
}

double elapsed()
{
    return state().active ? now() : 0.0;
}

int markerCount()
{
    return state().markers;
}

int commandCount()
{
    return state().commands;
}

int marker(const std::string& noteText)
{
    State& s = state();
    if (!s.active)
        return -1;
    stream::flush();
    const int index = s.markers++;
    savePending();
    s.pendingEdit.clear();
    s.pendingFile.clear();
    if (!s.live.empty() && !noteText.empty())
    {
        s.live.back()["title"] = noteText;
        s.live.back()["named"] = true;
    }
    liveBoundary();
    checkpoint("marker", {{"marker", index}, {"note", noteText}});
    notify();
    return index;
}

void note(const std::string& type, json data)
{
    if (!state().active)
        return;
    if (!data.is_object())
        data = {{"value", data}};
    data["type"] = type;
    // The tool used names the step, as its menu does.
    State& s = state();
    if (type == "action" && data.value("edits", false) && !s.live.empty() && !s.live.back().value("named", false) && data.contains("label"))
    {
        s.live.back()["title"] = data["label"];
        s.live.back()["named"] = true;
        notify();
    }
    write(std::move(data));
}

json liveSteps()
{
    State& s = state();
    if (!s.active)
        return json::array();
    json out = json::array();
    for (size_t i = 0; i < s.live.size(); ++i)
    {
        const json& step = s.live[i];
        out.push_back({{"title", step.value("title", std::string())}, {"commands", step.value("commands", json::array())},
                       {"current", i + 1 == s.live.size()}});
    }
    return out;
}

void tick()
{
    State& s = state();
    if (!s.active || s.options.checkpointEvery <= 0.0 || io::loading())
        return;
    if (now() - s.lastCheckpoint >= s.options.checkpointEvery)
        checkpoint("periodic");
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
} // namespace lila::learn::recorder
