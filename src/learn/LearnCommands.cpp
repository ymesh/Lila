#include "learn/LearnCommands.h"

#include "core/Aliases.h"
#include "core/Events.h"
#include "core/Paths.h"
#include "core/PrefStore.h"
#include "learn/Authoring.h"
#include "learn/Compat.h"
#include "learn/Checks.h"
#include "learn/Library.h"
#include "learn/Progress.h"
#include "learn/Recorder.h"
#include "learn/Replay.h"
#include "learn/Runner.h"
#include "learn/Verify.h"
#include "ops/Command.h"

#include <format>
#include <fstream>

namespace lila::learn
{
namespace fs = std::filesystem;
using T = ArgType;

namespace
{
fs::path gLastRecording;

json recorderStatus()
{
    return {{"recording", recorder::active()},
            {"dir", paths::toUtf8(recorder::active() ? recorder::dir() : gLastRecording)},
            {"elapsed", recorder::elapsed()},
            {"markers", recorder::markerCount()},
            {"commands", recorder::commandCount()}};
}

authoring::Draft& draftOrThrow(const char* command)
{
    authoring::Draft* d = authoring::current();
    if (!d)
        throw CommandError(std::string(command) + ": no lesson draft. Make one with lessonFromRecording, or open one with lessonDraft(open=...)");
    return *d;
}

Step& stepOrThrow(Lesson& l, const std::string& id, const char* command)
{
    Step* s = l.findStep(id);
    if (!s)
        throw CommandError(std::format("{}: no step '{}'", command, id));
    return *s;
}

fs::path workDirFor(const authoring::Draft& d)
{
    if (!d.recording.empty())
        return d.recording / "edits";
    return recorder::recordingsDir() / ("edit-" + d.lesson.id);
}

fs::path gRerecordDir;
std::string gRerecordStep;
} // namespace

json fullJson(const Lesson& l)
{
    json doc = toJson(l);
    for (size_t c = 0; c < l.chapters.size(); ++c)
    {
        doc["chapters"][c]["title"] = l.chapters[c].title;
        for (size_t i = 0; i < l.chapters[c].steps.size(); ++i)
        {
            const Step& s = l.chapters[c].steps[i];
            json& sj = doc["chapters"][c]["steps"][i];
            sj["title"] = s.title;
            sj["text"] = s.text;
            sj["hints"] = s.hints;
            for (size_t k = 0; k < s.checks.size(); ++k)
                sj["checks"][k]["label"] = checks::label(s.checks[k]);
        }
    }
    doc["root"] = paths::toUtf8(l.root);
    doc["source"] = l.source;
    return doc;
}

void registerCommands()
{
    recorder::install();
    // Closing Lila mid-lesson saves the learner's scene for Resume, like Pause.
    events::subscribe(events::Event::Shutdown, [](const events::EventData&) { runner::stop(); }, "apprentice");
    // An extension's lessons ship in its lessons folder and go with it.
    events::subscribe(events::Event::ExtensionLoaded, [](const events::EventData& e) {
        std::error_code ec;
        const fs::path base = fs::is_directory(e.path, ec) ? e.path : e.path.parent_path();
        if (fs::is_directory(base / "lessons", ec))
            library::addSource({"extension", base / "lessons", e.name});
    }, "apprentice");
    events::subscribe(events::Event::ExtensionUnloaded, [](const events::EventData& e) { library::removeSourcesOwned(e.name); }, "apprentice");
    // Mode and tool switches go into recordings, for the editor to suggest what Show Me points at.
    events::subscribe(events::Event::ModeChanged, [](const events::EventData& e) { recorder::note("mode", {{"name", e.name}}); }, "apprentice");

    ops::registerCommand({
        .name = "aliases",
        .doc = "Old names of renamed public things, so saved calls and lessons keep working. With add, registers one: "
               "aliases(add=['command', 'oldName', 'newName', '0.28.0']).",
        .flags = {{"kind", "", T::String, nullptr, "Only aliases of this kind (command, flag, action, panel, nodeType, attr)."},
                  {"add", "", T::List, nullptr, "[kind, old, new, since]: registers an alias for this session."},
                  {"resolve", "", T::List, nullptr, "[kind, name]: the current name, or None."}},
        .undoable = false,
        .run = [](const Args& a) -> json {
            if (a.has("add"))
            {
                const json v = a.flags["add"];
                if (!v.is_array() || v.size() < 3)
                    throw CommandError("aliases: add takes [kind, old, new, since]");
                aliases::add(v[0], v[1], v[2], v.size() > 3 ? v[3].get<std::string>() : std::string());
            }
            if (a.has("resolve"))
            {
                const json v = a.flags["resolve"];
                if (!v.is_array() || v.size() != 2)
                    throw CommandError("aliases: resolve takes [kind, name]");
                std::optional<std::string> now = aliases::peek(v[0].get<std::string>(), v[1].get<std::string>());
                return now ? json(*now) : json();
            }
            json out = json::array();
            const std::string kind = a.get<std::string>("kind");
            for (const aliases::Alias& al : aliases::all())
                if (kind.empty() || al.kind == kind)
                    out.push_back({{"kind", al.kind}, {"old", al.oldName}, {"new", al.newName}, {"since", al.since}});
            return out;
        },
    });

    ops::registerCommand({
        .name = "registryDump",
        .doc = "Lila's public names: built-in commands with their flags and node types with their attrs, plus actions and "
               "panels when the UI is loaded. A release commits it to compat/releases/<version>/registry.json.",
        .flags = {{"path", "", T::String, nullptr, "Write it to this file as well as returning it."}},
        .undoable = false,
        .run = [](const Args& a) -> json {
            json d = compat::dump();
            if (a.has("path"))
            {
                const fs::path p = paths::fromUtf8(a.get<std::string>("path"));
                std::error_code ec;
                fs::create_directories(p.parent_path(), ec);
                std::ofstream(p, std::ios::binary) << d.dump(1) << '\n';
            }
            return d;
        },
    });

    ops::registerCommand({
        .name = "compatCheck",
        .doc = "Public names a release had that are gone now without an alias in resources/aliases.json, one line each. "
               "Empty when nothing was lost.",
        .flags = {{"dir", "", T::String, nullptr, "The folder of release dumps. compat/releases in the source tree when left out."}},
        .undoable = false,
        .run = [](const Args& a) -> json {
            fs::path dir = paths::fromUtf8(a.get<std::string>("dir"));
#ifdef LILA_SOURCE_DIR
            if (dir.empty())
                dir = paths::fromUtf8(LILA_SOURCE_DIR) / "compat" / "releases";
#endif
            return compat::checkReleases(dir);
        },
    });

    ops::registerCommand({
        .name = "lessons",
        .doc = "Every Apprentice lesson Lila found: id, title, source, chapters, steps, minutes and the learner's progress.",
        .flags = {{"rescan", "", T::Bool, false, "Read the lesson folders again first."}},
        .undoable = false,
        .run = [](const Args& a) -> json {
            if (a.get<bool>("rescan"))
                library::rescan();
            json out = json::array();
            for (const Lesson* l : library::all())
                out.push_back({{"id", l->id},
                               {"title", l->title},
                               {"summary", l->summary},
                               {"source", l->source},
                               {"version", l->version},
                               {"minutes", l->minutes},
                               {"chapters", l->chapters.size()},
                               {"steps", l->stepCount()},
                               {"stepsDone", progress::stepsDone(*l)},
                               {"started", progress::started(l->id)},
                               {"finished", progress::finished(l->id)},
                               {"root", paths::toUtf8(l->root)}});
            return out;
        },
    });

    ops::registerCommand({
        .name = "lessonInfo",
        .doc = "One lesson in full (chapters, steps with text, checks and solutions) plus its health check.",
        .positionalDoc = "lessonId",
        .undoable = false,
        .run = [](const Args& a) -> json {
            if (a.positional.empty())
                throw CommandError("lessonInfo: give a lesson id");
            const Lesson* l = library::find(a.positional[0].get<std::string>());
            if (!l)
                throw CommandError("lessonInfo: no lesson '" + a.positional[0].get<std::string>() + "'");
            json j = fullJson(*l);
            j["health"] = verify::health(*l).toJson();
            j["progress"] = progress::raw(l->id);
            return j;
        },
    });

    ops::registerCommand({
        .name = "lessonRecord",
        .doc = "Record a lesson take: what you do, markers between steps, and checkpoint scenes. Returns the recorder's status.",
        .flags = {{"start", "", T::Bool, false, "Start recording."},
                  {"stop", "", T::Bool, false, "Stop and save the recording."},
                  {"marker", "", T::String, nullptr, "Drop a step boundary here, with this note (empty for none)."},
                  {"dir", "", T::String, nullptr, "With start: the folder to record into. A new one under recordings when left out."},
                  {"interval", "", T::Float, 180.0, "With start: seconds between periodic checkpoints.", {}, {}, 0.0},
                  {"auto", "", T::Bool, nullptr,
                   "With start: each edit becomes a step by itself (markers still add boundaries). Off: only markers make "
                   "steps. general.json /apprentice/autoSteps when left out (on)."}},
        .undoable = false,
        .run = [](const Args& a) -> json {
            if (a.get<bool>("start"))
            {
                std::string err;
                recorder::Options o;
                o.dir = paths::fromUtf8(a.get<std::string>("dir"));
                o.checkpointEvery = a.get<double>("interval", 180.0);
                o.autoSteps = a.has("auto") ? a.get<bool>("auto") : PrefStore::get().value<bool>("general", "/apprentice/autoSteps", true);
                if (!recorder::start(o, &err))
                    throw CommandError("lessonRecord: " + err);
            }
            if (a.has("marker"))
            {
                if (!recorder::active())
                    throw CommandError("lessonRecord: not recording");
                recorder::marker(a.get<std::string>("marker"));
            }
            if (a.get<bool>("stop"))
                gLastRecording = recorder::stop();
            return recorderStatus();
        },
    });

    ops::registerCommand({
        .name = "lessonFromRecording",
        .doc = "Cut a recording into a lesson draft: markers become steps, steps group into chapters, and checks are suggested "
               "from what each step changed. The draft is what lessonEdit and lessonSave work on.",
        .positionalDoc = "[recordingDir]",
        .flags = {{"id", "", T::String, nullptr, "Lesson id, made from the title when left out."},
                  {"title", "", T::String, nullptr, "Lesson title."},
                  {"includeAgent", "", T::Bool, false, "Keep commands an agent ran over MCP (labelled in the journal)."},
                  {"autoChapter", "", T::Bool, true, "Group steps into chapters by the kind of work."}},
        .undoable = false,
        .run = [](const Args& a) -> json {
            fs::path dir = a.positional.empty() ? gLastRecording : paths::fromUtf8(a.positional[0].get<std::string>());
            if (dir.empty())
                throw CommandError("lessonFromRecording: give a recording folder");
            authoring::FromRecordingOptions o;
            o.id = a.get<std::string>("id");
            o.title = a.get<std::string>("title");
            o.includeAgent = a.get<bool>("includeAgent");
            o.autoChapter = a.get<bool>("autoChapter", true);
            try
            {
                authoring::Draft& d = authoring::setCurrent({authoring::fromRecording(dir, o), dir, {}});
                d.work = workDirFor(d);
                return fullJson(d.lesson);
            }
            catch (const std::exception& e)
            {
                throw CommandError(std::string("lessonFromRecording: ") + e.what());
            }
        },
    });

    ops::registerCommand({
        .name = "lessonDraft",
        .doc = "The lesson draft being edited, or open a saved lesson (by id or package folder) as the draft.",
        .flags = {{"open", "", T::String, nullptr, "A lesson id or package folder to edit."},
                  {"close", "", T::Bool, false, "Drop the draft."}},
        .undoable = false,
        .run = [](const Args& a) -> json {
            if (a.get<bool>("close"))
            {
                authoring::clearCurrent();
                return nullptr;
            }
            if (a.has("open"))
            {
                const std::string what = a.get<std::string>("open");
                Lesson l;
                if (const Lesson* found = library::find(what))
                    l = *found;
                else
                {
                    try
                    {
                        l = loadPackage(paths::fromUtf8(what));
                    }
                    catch (const std::exception& e)
                    {
                        throw CommandError(std::string("lessonDraft: ") + e.what());
                    }
                }
                fs::path rec = l.root / "recording";
                authoring::Draft& d = authoring::setCurrent({l, fs::exists(rec / "journal.jsonl") ? rec : fs::path(), {}});
                d.work = workDirFor(d);
            }
            authoring::Draft* d = authoring::current();
            return d ? fullJson(d->lesson) : json();
        },
    });

    ops::registerCommand({
        .name = "lessonEdit",
        .doc = "Edit the lesson draft. Flags named lesson... and the summary, minutes, author and licence apply to the whole "
               "lesson. The others apply to the step named by `step`.",
        .flags = {{"step", "", T::String, nullptr, "The step to edit."},
                  {"title", "", T::String, nullptr, "The step's title."},
                  {"text", "", T::String, nullptr, "The step's instruction text, with {action:...} and {attr:...} tokens."},
                  {"hints", "", T::List, nullptr, "The step's hints."},
                  {"check", "", T::String, nullptr, "A check id of the step."},
                  {"checkState", "", T::String, nullptr, "accepted, rejected or suggested.", {"accepted", "rejected", "suggested"}},
                  {"checkParams", "", T::Any, nullptr, "New params for the check (a dict)."},
                  {"addCheck", "", T::Any, nullptr, "{type, params}: adds an accepted check to the step."},
                  {"target", "", T::String, nullptr, "A target id of the step."},
                  {"targetAccepted", "", T::Bool, nullptr, "Whether Show me points at the target."},
                  {"addTarget", "", T::Any, nullptr, "{kind, id}: adds an accepted target."},
                  {"trim", "", T::List, nullptr, "Solution call indices to remove. Later checkpoints are replayed."},
                  {"mergeStep", "", T::Bool, false, "Fold the step into the one before it."},
                  {"deleteStep", "", T::Bool, false, "Drop the step. The steps after it are replayed from the one before."},
                  {"splitChapter", "", T::Bool, false, "Start a new chapter at the step."},
                  {"mergeChapter", "", T::Bool, false, "Merge the step's chapter into the one before it."},
                  {"chapterTitle", "", T::String, nullptr, "Rename the step's chapter."},
                  {"autoChapter", "", T::Bool, false, "Regroup every step into chapters."},
                  {"lessonTitle", "", T::String, nullptr, "The lesson's title."},
                  {"lessonId", "", T::String, nullptr, "The lesson's id."},
                  {"summary", "", T::String, nullptr, "The lesson's one-line summary."},
                  {"minutes", "", T::Int, nullptr, "About how long the lesson takes."},
                  {"author", "", T::String, nullptr, "Who made it."},
                  {"licence", "", T::String, nullptr, "Its licence, such as CC-BY-4.0."},
                  {"thumbnail", "", T::String, nullptr, "An image file for the lesson's card. Saving copies it into the package."},
                  {"presenter", "", T::Any, nullptr, "How the lesson presents, merged in: autoAdvance, offerHints, offerShowMe, offerDoIt, "
                                                        "showAccuracy (true or false), mode (follow or makeItYours), modeLocked."}},
        .undoable = false,
        .run = [](const Args& a) -> json {
            authoring::Draft& d = draftOrThrow("lessonEdit");
            Lesson& l = d.lesson;
            if (a.has("lessonTitle"))
                l.title = a.get<std::string>("lessonTitle");
            if (a.has("lessonId"))
            {
                const std::string id = a.get<std::string>("lessonId");
                if (!validId(id))
                    throw CommandError("lessonEdit: '" + id + "' is not a valid lesson id (lowercase letters, digits, '-', '_', '.')");
                l.id = id;
            }
            if (a.has("summary"))
                l.summary = a.get<std::string>("summary");
            if (a.has("minutes"))
                l.minutes = a.get<int>("minutes");
            if (a.has("author"))
                l.author = a.get<std::string>("author");
            if (a.has("licence"))
                l.licence = a.get<std::string>("licence");
            if (a.has("presenter"))
            {
                if (!a.flags["presenter"].is_object())
                    throw CommandError("lessonEdit: presenter takes a dict");
                json& p = l.extra["presenter"];
                if (!p.is_object())
                    p = json::object();
                p.update(a.flags["presenter"]);
            }
            if (a.has("thumbnail"))
            {
                const fs::path p = paths::fromUtf8(a.get<std::string>("thumbnail"));
                if (!fs::exists(p))
                    throw CommandError("lessonEdit: no image at " + paths::toUtf8(p));
                l.thumbnail = paths::toUtf8(fs::absolute(p));
            }
            if (a.get<bool>("autoChapter"))
                authoring::autoChapter(l);
            if (!a.has("step"))
                return fullJson(l);

            const std::string stepId = a.get<std::string>("step");
            Step& s = stepOrThrow(l, stepId, "lessonEdit");
            if (a.get<bool>("mergeStep") || a.get<bool>("deleteStep"))
            {
                std::string err;
                const bool ok = a.get<bool>("mergeStep") ? authoring::mergeIntoPrevious(l, stepId, &err) : authoring::removeStep(l, stepId, d.work, &err);
                if (!ok)
                    throw CommandError("lessonEdit: " + err);
                return fullJson(l);
            }
            if (a.has("title"))
                s.title = a.get<std::string>("title");
            if (a.has("text"))
                s.text = a.get<std::string>("text");
            if (a.has("hints"))
            {
                s.hints.clear();
                for (const json& h : a.flags["hints"])
                    if (h.is_string())
                        s.hints.push_back(h);
            }
            if (a.has("check"))
            {
                const std::string id = a.get<std::string>("check");
                auto it = std::ranges::find_if(s.checks, [&](const Check& c) { return c.id == id; });
                if (it == s.checks.end())
                    throw CommandError(std::format("lessonEdit: step {} has no check {}", stepId, id));
                if (a.has("checkState"))
                    it->state = a.get<std::string>("checkState");
                if (a.has("checkParams") && a.flags["checkParams"].is_object())
                    it->params.update(a.flags["checkParams"]);
            }
            if (a.has("addCheck"))
            {
                const json c = a.flags["addCheck"];
                Check check;
                check.type = c.value("type", std::string());
                const std::vector<std::string> known = checks::types();
                if (std::ranges::find(known, check.type) == known.end())
                    throw CommandError("lessonEdit: unknown check type '" + check.type + "'");
                check.params = c.value("params", json::object());
                check.id = std::format("a{}", s.checks.size() + 1);
                s.checks.push_back(std::move(check));
            }
            if (a.has("target"))
            {
                const std::string id = a.get<std::string>("target");
                auto it = std::ranges::find_if(s.targets, [&](const Target& t) { return t.id == id; });
                if (it == s.targets.end())
                    throw CommandError(std::format("lessonEdit: step {} has no target {}", stepId, id));
                if (a.has("targetAccepted"))
                    it->accepted = a.get<bool>("targetAccepted");
            }
            if (a.has("addTarget"))
            {
                Target t = Target::fromJson(a.flags["addTarget"]);
                t.accepted = true;
                if (t.kind.empty() || t.id.empty())
                    throw CommandError("lessonEdit: addTarget needs kind and id");
                s.targets.push_back(std::move(t));
            }
            if (a.has("trim"))
            {
                std::vector<int> idx;
                for (const json& v : a.flags["trim"])
                    if (v.is_number_integer())
                        idx.push_back(v.get<int>());
                std::string err;
                if (!authoring::trim(l, stepId, idx, d.work, &err))
                    throw CommandError("lessonEdit: " + err);
            }
            int ci = 0, si = 0;
            l.findStep(stepId, &ci, &si);
            if (a.get<bool>("splitChapter") && si > 0)
            {
                Chapter fresh;
                fresh.id = std::format("ch{}", l.chapters.size() + 1);
                for (int n = 2; std::ranges::any_of(l.chapters, [&](const Chapter& c) { return c.id == fresh.id; }); ++n)
                    fresh.id = std::format("ch{}", l.chapters.size() + n);
                fresh.title = l.chapters[ci].title;
                auto& steps = l.chapters[ci].steps;
                fresh.steps.assign(std::make_move_iterator(steps.begin() + si), std::make_move_iterator(steps.end()));
                steps.erase(steps.begin() + si, steps.end());
                l.chapters.insert(l.chapters.begin() + ci + 1, std::move(fresh));
                l.findStep(stepId, &ci, &si);
            }
            if (a.get<bool>("mergeChapter") && ci > 0)
            {
                auto& into = l.chapters[ci - 1].steps;
                for (Step& moved : l.chapters[ci].steps)
                    into.push_back(std::move(moved));
                l.chapters.erase(l.chapters.begin() + ci);
                l.findStep(stepId, &ci, &si);
            }
            if (a.has("chapterTitle"))
                l.chapters[ci].title = a.get<std::string>("chapterTitle");
            return fullJson(l);
        },
    });

    ops::registerCommand({
        .name = "lessonSave",
        .doc = "Save the lesson draft as a package: in your lessons folder, or with builtin=True into resources/lessons/<id> "
               "of the source tree (and beside the binaries) so it ships with Lila. Returns the package folder.",
        .flags = {{"builtin", "", T::Bool, false, "Add it to Lila's built-in lessons."},
                  {"dir", "", T::String, nullptr, "A folder to save the package under instead."}},
        .undoable = false,
        .run = [](const Args& a) -> json {
            authoring::Draft& d = draftOrThrow("lessonSave");
            fs::path root = library::userDir();
            if (a.has("dir"))
                root = paths::fromUtf8(a.get<std::string>("dir"));
            json out = json::object();
            try
            {
                if (a.get<bool>("builtin"))
                {
                    const fs::path tree = library::sourceTreeDir();
                    if (tree.empty())
                        throw CommandError("lessonSave: no source tree here to add built-in lessons to");
                    const fs::path saved = authoring::save(d.lesson, tree, d.recording);
                    out["sourceTree"] = paths::toUtf8(saved);
                    root = library::builtinDir();
                }
                const fs::path dir = authoring::save(d.lesson, root, d.recording);
                d.lesson.root = dir;
                out["dir"] = paths::toUtf8(dir);
            }
            catch (const CommandError&)
            {
                throw;
            }
            catch (const std::exception& e)
            {
                throw CommandError(std::string("lessonSave: ") + e.what());
            }
            library::rescan();
            return out;
        },
    });

    ops::registerCommand({
        .name = "lessonRerecord",
        .doc = "Re-record one step of the draft. Start opens the step's start checkpoint and records. Stop puts the new take "
               "in place of the step and replays the steps after it.",
        .flags = {{"step", "", T::String, nullptr, "With start: the step to re-record."},
                  {"start", "", T::Bool, false, "Open the step's start and record."},
                  {"stop", "", T::Bool, false, "Stop and use the take."},
                  {"cancel", "", T::Bool, false, "Stop and throw the take away."}},
        .undoable = false,
        .run = [](const Args& a) -> json {
            authoring::Draft& d = draftOrThrow("lessonRerecord");
            if (a.get<bool>("start"))
            {
                if (recorder::active())
                    throw CommandError("lessonRerecord: a recording is running. Stop it first");
                const std::string stepId = a.get<std::string>("step");
                Step& s = stepOrThrow(d.lesson, stepId, "lessonRerecord");
                try
                {
                    replay::openCheckpoint(d.lesson.resolve(s.startCheckpoint));
                }
                catch (const std::exception& e)
                {
                    throw CommandError(std::string("lessonRerecord: ") + e.what());
                }
                fs::path dir = d.work / std::format("rerecord-{}", stepId);
                for (int n = 2; fs::exists(dir); ++n)
                    dir = d.work / std::format("rerecord-{}-{}", stepId, n);
                std::string err;
                // A re-take replaces one step, so it isn't cut into steps of its own.
                if (!recorder::start({dir, 0.0, false}, &err))
                    throw CommandError("lessonRerecord: " + err);
                gRerecordDir = dir;
                gRerecordStep = stepId;
                return {{"recording", true}, {"step", stepId}, {"dir", paths::toUtf8(dir)}};
            }
            if (a.get<bool>("stop") || a.get<bool>("cancel"))
            {
                if (gRerecordStep.empty())
                    throw CommandError("lessonRerecord: no step is being re-recorded");
                const fs::path dir = recorder::stop();
                const std::string stepId = std::exchange(gRerecordStep, {});
                if (a.get<bool>("cancel"))
                    return {{"recording", false}, {"step", stepId}, {"kept", false}};
                std::string err;
                if (!authoring::replaceStep(d.lesson, stepId, dir, d.work, &err))
                    throw CommandError("lessonRerecord: " + err);
                return {{"recording", false}, {"step", stepId}, {"kept", true}};
            }
            return {{"recording", !gRerecordStep.empty()}, {"step", gRerecordStep}};
        },
    });

    ops::registerCommand({
        .name = "lessonRun",
        .doc = "Follow a lesson as a learner. Each flag is one thing a learner does in the step panel. Returns where the "
               "lesson stands, with each check's result.",
        .flags = {{"start", "", T::String, nullptr, "Start (or resume) this lesson."},
                  {"fresh", "", T::Bool, false, "With start: from the beginning, not where you left off."},
                  {"next", "", T::Bool, false, "On to the next step (once the step passes)."},
                  {"back", "", T::Bool, false, "Back a step."},
                  {"closeEnough", "", T::Bool, false, "Count the step as done and move on."},
                  {"doIt", "", T::Bool, false, "Do it for me: replay the step's solution."},
                  {"chapter", "", T::Int, nullptr, "Skip to this chapter (0 based), opening its start."},
                  {"step", "", T::String, nullptr, "Go to this step."},
                  {"check", "", T::Bool, false, "Run the step's checks now."},
                  {"mode", "", T::String, nullptr, "follow runs every check. makeItYours runs only the structural ones.", {"follow", "makeItYours"}},
                  {"pause", "", T::Bool, false, "Pause (saves your scene)."},
                  {"resume", "", T::Bool, false, "Resume after a pause."},
                  {"stop", "", T::Bool, false, "Stop the lesson (saves your scene)."}},
        .undoable = false,
        .run = [](const Args& a) -> json {
            std::string err;
            if (a.has("start") && !runner::start(a.get<std::string>("start"), !a.get<bool>("fresh"), &err))
                throw CommandError("lessonRun: " + err);
            if (a.get<bool>("doIt") && !runner::doItForMe(&err))
                throw CommandError("lessonRun: " + err);
            if (a.has("mode") && !runner::setMakeItYours(a.get<std::string>("mode") == "makeItYours"))
                throw CommandError("lessonRun: this lesson keeps one mode");
            if (a.get<bool>("check"))
                runner::refresh();
            if (a.get<bool>("closeEnough"))
                runner::closeEnough();
            if (a.get<bool>("next"))
                runner::next();
            if (a.get<bool>("back"))
                runner::back();
            if (a.has("chapter") && !runner::skipToChapter(a.get<int>("chapter"), &err))
                throw CommandError("lessonRun: " + err);
            if (a.has("step") && !runner::goToStep(a.get<std::string>("step"), false, &err))
                throw CommandError("lessonRun: " + err);
            if (a.get<bool>("pause"))
                runner::pause();
            if (a.get<bool>("resume"))
                runner::resume();
            if (a.get<bool>("stop"))
                runner::stop();
            return runner::status();
        },
    });

    ops::registerCommand({
        .name = "lessonVerify",
        .doc = "Check a lesson still works: every reference resolves, and each step's solution replayed from its start "
               "checkpoint passes its checks. Replaces the open scene unless healthOnly.",
        .positionalDoc = "lessonId or packageDir",
        .flags = {{"healthOnly", "", T::Bool, false, "Resolve references only; don't replay."}},
        .undoable = false,
        .run = [](const Args& a) -> json {
            Lesson l;
            if (a.positional.empty())
            {
                authoring::Draft& d = draftOrThrow("lessonVerify");
                l = d.lesson;
            }
            else
            {
                const std::string what = a.positional[0].get<std::string>();
                if (const Lesson* found = library::find(what))
                    l = *found;
                else
                {
                    try
                    {
                        l = loadPackage(paths::fromUtf8(what));
                    }
                    catch (const std::exception& e)
                    {
                        throw CommandError(std::string("lessonVerify: ") + e.what());
                    }
                }
            }
            return (a.get<bool>("healthOnly") ? verify::health(l) : verify::run(l)).toJson();
        },
    });

    ops::registerCommand({
        .name = "lessonReplay",
        .doc = "Read a recording back: its checkpoints and markers, or the scene as it was at a time or checkpoint "
               "(opens the checkpoint before it and replays the commands up to it).",
        .positionalDoc = "recordingDir",
        .flags = {{"time", "", T::Float, nullptr, "Seconds into the recording to show."},
                  {"checkpoint", "", T::Int, nullptr, "A checkpoint index to open."}},
        .undoable = false,
        .run = [](const Args& a) -> json {
            fs::path dir = a.positional.empty() ? gLastRecording : paths::fromUtf8(a.positional[0].get<std::string>());
            if (dir.empty())
                throw CommandError("lessonReplay: give a recording folder");
            replay::Recording rec;
            try
            {
                rec = replay::load(dir);
            }
            catch (const std::exception& e)
            {
                throw CommandError(std::string("lessonReplay: ") + e.what());
            }
            std::string err;
            if (a.has("checkpoint"))
            {
                const int i = a.get<int>("checkpoint");
                if (i < 0 || i >= int(rec.checkpoints.size()))
                    throw CommandError("lessonReplay: no checkpoint " + std::to_string(i));
                replay::openCheckpoint(dir / paths::fromUtf8(rec.checkpoints[i].file));
            }
            if (a.has("time") && !replay::seek(rec, a.get<double>("time"), &err))
                throw CommandError("lessonReplay: " + err);
            json cps = json::array();
            for (const replay::Checkpoint& c : rec.checkpoints)
                cps.push_back({{"file", c.file}, {"time", c.time}, {"reason", c.reason}, {"marker", c.marker}, {"note", c.note}});
            int commands = 0;
            for (const json& e : rec.events)
                commands += e.value("type", std::string()) == "command" ? 1 : 0;
            return {{"dir", paths::toUtf8(dir)}, {"duration", rec.duration}, {"checkpoints", cps}, {"commands", commands}, {"lila", rec.manifest.value("lila", std::string())}};
        },
    });

    ops::registerCommand({
        .name = "lessonNote",
        .doc = "Notes on a recording's timeline, one layer per author, for reviewing a take or someone else's. Returns every "
               "author's notes by time.",
        .positionalDoc = "[recordingDir]",
        .flags = {{"time", "", T::Float, nullptr, "Seconds into the recording."},
                  {"text", "", T::String, nullptr, "With time: add this note."},
                  {"remove", "", T::Bool, false, "With time: remove your note there."},
                  {"author", "", T::String, nullptr, "The layer to write. Your user name when left out."}},
        .undoable = false,
        .run = [](const Args& a) -> json {
            fs::path dir = a.positional.empty() ? fs::path() : paths::fromUtf8(a.positional[0].get<std::string>());
            if (dir.empty())
                if (authoring::Draft* d = authoring::current())
                    dir = d->recording;
            if (dir.empty())
                dir = gLastRecording;
            if (dir.empty())
                throw CommandError("lessonNote: give a recording folder");
            const std::string author = a.get<std::string>("author");
            if (a.has("time") && a.has("text"))
                replay::addNote(dir, a.get<double>("time"), a.get<std::string>("text"), author);
            if (a.has("time") && a.get<bool>("remove") && !replay::removeNote(dir, a.get<double>("time"), author))
                throw CommandError("lessonNote: no note of yours at that time");
            json out = json::array();
            for (const replay::Note& n : replay::notes(dir))
                out.push_back({{"time", n.time}, {"text", n.text}, {"author", n.author}, {"date", n.date}});
            return out;
        },
    });

    ops::registerCommand({
        .name = "lessonProgress",
        .doc = "Your progress in a lesson: steps done (by step id), the current step and your saved scene.",
        .positionalDoc = "lessonId",
        .flags = {{"reset", "", T::Bool, false, "Forget the progress and start the lesson over next time."}},
        .undoable = false,
        .run = [](const Args& a) -> json {
            if (a.positional.empty())
                throw CommandError("lessonProgress: give a lesson id");
            const std::string id = a.positional[0].get<std::string>();
            if (a.get<bool>("reset"))
                progress::reset(id);
            return progress::raw(id);
        },
    });
}
} // namespace lila::learn
