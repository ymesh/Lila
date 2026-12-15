#include "learn/Runner.h"

#include "core/Log.h"
#include "core/MainQueue.h"
#include "core/Paths.h"
#include "io/SceneFile.h"
#include "learn/Library.h"
#include "learn/Progress.h"
#include "learn/Replay.h"
#include "ops/Undo.h"

#include <map>
#include <thread>

namespace lila::learn::runner
{
namespace fs = std::filesystem;

namespace
{
State gState;
Lesson gLesson; // a copy, so a rescan can't pull it out from under a running session
std::map<int, Listener> gListeners;
int gNextListener = 1;

void emit(const std::string& event, const json& data = json::object())
{
    auto listeners = gListeners;
    for (auto& [id, fn] : listeners)
        fn(event, data);
}

Step* current()
{
    if (!gState.active || gState.chapter < 0 || gState.chapter >= int(gLesson.chapters.size()))
        return nullptr;
    auto& steps = gLesson.chapters[gState.chapter].steps;
    return gState.step >= 0 && gState.step < int(steps.size()) ? &steps[gState.step] : nullptr;
}

void setStep(int chapter, int index)
{
    gState.chapter = chapter;
    gState.step = index;
    gState.results.clear();
    gState.passed = false;
    if (Step* s = current())
    {
        progress::setCurrent(gLesson, s->id);
        emit("step", {{"step", s->id}, {"chapter", chapter}});
    }
}

void saveLearnerScene()
{
    if (!gState.active)
        return;
    const fs::path p = progress::scenePath(gLesson.id);
    try
    {
        std::error_code ec;
        fs::create_directories(p.parent_path(), ec);
        io::saveCopy(p);
        progress::setScene(gLesson.id, p);
    }
    catch (const std::exception& e)
    {
        log::warn("Apprentice: couldn't save your lesson scene: {}", e.what());
    }
}

bool openStart(const Step& s, std::string* err)
{
    if (s.startCheckpoint.empty())
        return true;
    try
    {
        replay::openCheckpoint(gLesson.resolve(s.startCheckpoint));
        return true;
    }
    catch (const std::exception& e)
    {
        if (err)
            *err = e.what();
        return false;
    }
}

/** Reports chapters finished since the last call, and the lesson when every step is done. */
void reportCompletion()
{
    for (int c = 0; c < int(gLesson.chapters.size()); ++c)
        if (progress::chapterDone(gLesson, c) && progress::markChapterReported(gLesson, c))
            emit("chapterDone", {{"chapter", c}, {"id", gLesson.chapters[c].id}, {"title", gLesson.chapters[c].title}});
    if (progress::stepsDone(gLesson) == gLesson.stepCount() && progress::markFinished(gLesson))
        emit("finished", {{"lesson", gLesson.id}});
}

void markDone(bool closeEnoughFlag)
{
    if (Step* s = current())
    {
        progress::markStep(gLesson, *s, closeEnoughFlag);
        // Resume opens this scene, so a learner who quits without pausing comes back to their own work.
        saveLearnerScene();
        reportCompletion();
    }
}
} // namespace

bool start(const std::string& id, bool resumeIt, std::string* err)
{
    const Lesson* l = library::find(id);
    if (!l)
    {
        if (err)
            *err = "no lesson '" + id + "'";
        return false;
    }
    if (l->stepCount() == 0)
    {
        if (err)
            *err = "lesson '" + id + "' has no steps";
        return false;
    }
    if (gState.active)
        stop();
    gLesson = *l;
    gState = {};
    gState.lesson = id;
    gState.active = true;
    {
        // The lesson's default mode, unless the learner picked one and the lesson doesn't lock it.
        const json presenter = gLesson.extra.value("presenter", json::object());
        std::string m = presenter.is_object() ? presenter.value("mode", gLesson.extra.value("mode", std::string("follow"))) : std::string("follow");
        if (!gLesson.presenter("modeLocked", gLesson.extra.value("modeLocked", false)) && !progress::mode(id).empty())
            m = progress::mode(id);
        gState.makeItYours = m == "makeItYours";
    }

    std::string stepId = resumeIt ? progress::resumeStep(gLesson) : std::string();
    int chapter = 0, index = 0;
    if (stepId.empty() || !gLesson.findStep(stepId, &chapter, &index))
        chapter = index = 0;
    const fs::path own = resumeIt ? progress::scene(id) : fs::path();
    try
    {
        if (!own.empty())
        {
            io::load(own);
            io::setCurrentPath({});
        }
        else if (!openStart(gLesson.chapters[chapter].steps[index], err))
        {
            gState = {};
            return false;
        }
    }
    catch (const std::exception& e)
    {
        if (err)
            *err = e.what();
        gState = {};
        return false;
    }
    progress::markStarted(gLesson);
    emit("started", {{"lesson", id}, {"resumed", !own.empty()}});
    setStep(chapter, index);
    refresh();
    return true;
}

void stop()
{
    if (!gState.active)
        return;
    saveLearnerScene();
    const std::string id = gState.lesson;
    gState = {};
    emit("stopped", {{"lesson", id}});
}

void pause()
{
    if (!gState.active || gState.paused)
        return;
    saveLearnerScene();
    gState.paused = true;
    emit("paused");
}

void resume()
{
    if (!gState.active || !gState.paused)
        return;
    gState.paused = false;
    emit("resumed");
    refresh();
}

const State& state()
{
    return gState;
}

const Lesson* lesson()
{
    return gState.active ? &gLesson : nullptr;
}

const Step* step()
{
    return current();
}

int flatStep()
{
    if (!gState.active)
        return -1;
    int n = 0;
    for (int c = 0; c < gState.chapter; ++c)
        n += int(gLesson.chapters[c].steps.size());
    return n + gState.step;
}

namespace
{
uint64_t gGeneration = 0;

void apply(std::vector<checks::Result> results)
{
    Step* s = current();
    if (!s)
        return;
    gState.results = std::move(results);
    const bool was = gState.passed;
    gState.passed = gState.results.empty() || checks::allPass(gState.results);
    if (gState.passed && !was && !gState.results.empty())
    {
        if (!progress::step(gLesson, *s).done)
            markDone(false);
        emit("passed", {{"step", s->id}});
        // The author can have a passed step move on by itself; the last one stays so the learner sees it finish.
        if (gLesson.presenter("autoAdvance", false) && flatStep() + 1 < gLesson.stepCount())
            mainq::post([] {
                if (gState.active && gState.passed && !gState.paused)
                    next();
            });
    }
    emit("checked", {{"step", s->id}});
}
} // namespace

const std::vector<checks::Result>& refresh()
{
    Step* s = current();
    if (!s || gState.paused)
        return gState.results;
    ++gGeneration;
    apply(checks::evaluate(*s, gState.makeItYours, &gLesson));
    return gState.results;
}

void refreshLater()
{
    Step* s = current();
    if (!s || gState.paused)
        return;
    std::vector<checks::Result> results;
    std::vector<std::pair<size_t, std::function<checks::Result()>>> jobs;
    for (const Check& c : s->checks)
    {
        if (c.state != "accepted" || (gState.makeItYours && !checks::structural(c)))
            continue;
        if (std::function<checks::Result()> job = checks::deferred(c, &gLesson, s))
        {
            jobs.emplace_back(results.size(), std::move(job));
            results.push_back({});
        }
        else
            results.push_back(checks::evaluate(c));
    }
    const uint64_t generation = ++gGeneration;
    if (jobs.empty())
    {
        apply(std::move(results));
        return;
    }
    const std::string stepId = s->id;
    // Results from an older edit or another step are dropped: only the newest run lands.
    std::thread([jobs = std::move(jobs), results = std::move(results), generation, stepId]() mutable {
        for (auto& [index, job] : jobs)
            results[index] = job();
        mainq::post([results = std::move(results), generation, stepId]() mutable {
            if (generation != gGeneration || !current() || current()->id != stepId || gState.paused)
                return;
            apply(std::move(results));
        });
    }).detach();
}

bool next()
{
    Step* s = current();
    if (!s)
        return false;
    if (!gState.passed)
        return false;
    // A step with nothing to check (in this mode) counts once the learner moves past it.
    if (gState.results.empty())
        markDone(false);
    if (gState.step + 1 < int(gLesson.chapters[gState.chapter].steps.size()))
        setStep(gState.chapter, gState.step + 1);
    else if (gState.chapter + 1 < int(gLesson.chapters.size()))
        setStep(gState.chapter + 1, 0);
    else
    {
        reportCompletion();
        saveLearnerScene();
        return false;
    }
    refresh();
    return true;
}

bool back()
{
    if (!current())
        return false;
    if (gState.step > 0)
        setStep(gState.chapter, gState.step - 1);
    else if (gState.chapter > 0)
        setStep(gState.chapter - 1, int(gLesson.chapters[gState.chapter - 1].steps.size()) - 1);
    else
        return false;
    refresh();
    return true;
}

bool closeEnough()
{
    if (!current())
        return false;
    markDone(true);
    gState.passed = true;
    return next() || true;
}

bool doItForMe(std::string* err)
{
    Step* s = current();
    if (!s)
        return false;
    bool replayed = false;
    std::string why = s->replayable() ? std::string() : "it was done with interactive tools";
    const uint64_t before = UndoStack::get().newestId();
    if (s->replayable())
    {
        UndoChunk chunk("Do it for me");
        replayed = replay::run(s->solution, nullptr, &why);
    }
    if (!replayed)
    {
        // Partial replays were their own undo step; take them back before falling back to the checkpoint.
        if (UndoStack::get().newestId() != before)
            UndoStack::get().undo();
        try
        {
            replay::openCheckpoint(gLesson.resolve(s->endCheckpoint));
            log::info("Apprentice: the step's commands didn't replay here ({}), so its end state was opened instead", why);
        }
        catch (const std::exception& e)
        {
            if (err)
                *err = why + "; " + e.what();
            return false;
        }
    }
    refresh();
    return true;
}

bool skipToChapter(int chapter, std::string* err)
{
    if (!gState.active || chapter < 0 || chapter >= int(gLesson.chapters.size()) || gLesson.chapters[chapter].steps.empty())
    {
        if (err)
            *err = "no such chapter";
        return false;
    }
    if (!openStart(gLesson.chapters[chapter].steps.front(), err))
        return false;
    setStep(chapter, 0);
    refresh();
    return true;
}

bool setMakeItYours(bool on)
{
    if (!gState.active || gLesson.presenter("modeLocked", gLesson.extra.value("modeLocked", false)))
        return false;
    gState.makeItYours = on;
    progress::setMode(gLesson, on ? "makeItYours" : "follow");
    gState.passed = false;
    refresh();
    emit("mode", {{"makeItYours", on}});
    return true;
}

bool goToStep(const std::string& stepId, bool open, std::string* err)
{
    int c = 0, i = 0;
    const Step* s = gState.active ? gLesson.findStep(stepId, &c, &i) : nullptr;
    if (!s)
    {
        if (err)
            *err = "no step '" + stepId + "'";
        return false;
    }
    if (open && !openStart(*s, err))
        return false;
    setStep(c, i);
    refresh();
    return true;
}

json status()
{
    json j = {{"active", gState.active}, {"paused", gState.paused}, {"lesson", gState.lesson}};
    const Step* s = current();
    if (!s)
        return j;
    j["chapter"] = gState.chapter;
    j["chapterTitle"] = gLesson.chapters[gState.chapter].title;
    j["step"] = s->id;
    j["stepIndex"] = flatStep();
    j["stepCount"] = gLesson.stepCount();
    j["title"] = s->title;
    j["text"] = s->text;
    j["passed"] = gState.passed;
    j["mode"] = gState.makeItYours ? "makeItYours" : "follow";
    j["stepsDone"] = progress::stepsDone(gLesson);
    json results = json::array();
    for (const checks::Result& r : gState.results)
        results.push_back({{"id", r.id}, {"pass", r.pass}, {"score", r.score}, {"detail", r.detail}, {"node", r.node}, {"error", r.error}});
    j["checks"] = results;
    return j;
}

int addListener(Listener fn)
{
    const int id = gNextListener++;
    gListeners[id] = std::move(fn);
    return id;
}

void removeListener(int id)
{
    gListeners.erase(id);
}
} // namespace lila::learn::runner
