#include "ui/Apprentice.h"

#include "core/Log.h"
#include "core/PrefStore.h"
#include "learn/Authoring.h"
#include "learn/Compat.h"
#include "learn/Ghosts.h"
#include "learn/Library.h"
#include "learn/Progress.h"
#include "learn/Recorder.h"
#include "learn/Runner.h"
#include "learn/Tokens.h"
#include "learn/Verify.h"
#include "ops/Command.h"
#include "stream/ChangeStream.h"
#include "ui/AchievementRules.h"
#include "ui/Actions.h"
#include "ui/ApprenticePanels.h"
#include "ui/BorderSweep.h"
#include "ui/Hotkeys.h"
#include "ui/Icons.h"
#include "ui/Menus.h"
#include "ui/Overlay.h"
#include "ui/Panels.h"
#include "ui/Telemetry.h"
#include "ui/Theme.h"
#include "ui/ToolBox.h"
#include "ui/ViewInfo.h"
#include "ui/ViewportHooks.h"
#include "ui/ViewportWidget.h"

#include <QApplication>
#include <QGuiApplication>
#include <QElapsedTimer>
#include <QMainWindow>
#include <QPointer>
#include <QTimer>
#include <QWidget>
#include <QToolBar>
#include <QToolButton>

#include <algorithm>
#include <cmath>
#include <optional>
#include <cstdlib>
#include <format>

namespace lila::ui::apprentice
{
namespace
{
QPointer<QMainWindow> gWindow;
std::function<bool()> gMayReplaceScene;
std::function<ViewportWidget*()> gActiveView;
QPointer<QToolButton> gLearnButton;
QPointer<BorderSweep> gSweep;
QTimer* gTick = nullptr;
QTimer* gCheckDebounce = nullptr;
uint64_t gStream = 0;
std::vector<std::function<void()>> gAfterLesson;
json gLastCamera;

QString qs(const std::string& s)
{
    return QString::fromStdString(s);
}

bool hubOpened()
{
    return PrefStore::get().value<bool>("general", kHubOpenedPref, false);
}

/** "Extrude (Ctrl+E)": the learner's own binding, so a lesson never names a key they don't have. */
std::string tokenText(const learn::tokens::Token& t)
{
    if (t.kind == "action")
    {
        const Action* a = actions::find(t.arg);
        std::string label = a ? actions::displayLabel(a->id) : t.arg;
        const QString key = Hotkeys::get().keyFor(a ? a->id : t.arg);
        return key.isEmpty() ? label : std::format("{} ({})", label, key.toStdString());
    }
    if (t.kind == "panel")
        if (const panels::Panel* p = panels::registry().find(t.arg))
            return p->title;
    return t.arg;
}

void drawBadge(render::FrameState&, OverlayPainter& p, const ViewInfo& view)
{
    if (!learn::recorder::active())
        return;
    const int secs = int(learn::recorder::elapsed());
    const int markers = learn::recorder::markerCount();
    QString text = QString("REC  %1:%2").arg(secs / 60, 2, 10, QChar('0')).arg(secs % 60, 2, 10, QChar('0'));
    text += markers == 1 ? QString("   1 marker") : QString("   %1 markers").arg(markers);
    const QString stopKey = Hotkeys::get().keyFor("help.apprentice.record");
    if (!stopKey.isEmpty())
        text += QString("   %1 stops").arg(stopKey);
    const QPointF at(26, view.height - 14);
    p.label(at, text);
    // Recording red, with the "REC" text carrying it when colour is off.
    p.smoothDisc(QPointF(16, view.height - 18), 4.5, {0.90f, 0.28f, 0.30f, 1.0f});
}

bool ghostOn()
{
    return PrefStore::get().value<bool>("general", kGhostPref, true);
}

/** The step's end result as a see-through wireframe, so the learner can see what to match. */
void drawGhost(render::FrameState&, OverlayPainter& p, const ViewInfo& view)
{
    const learn::runner::State& st = learn::runner::state();
    const learn::Lesson* l = learn::runner::lesson();
    const learn::Step* s = learn::runner::step();
    if (!st.active || st.paused || !l || !s || st.passed || !ghostOn())
        return;
    const float alpha = float(std::clamp(PrefStore::get().value<double>("general", kGhostOpacityPref, 0.5), 0.05, 1.0));
    const glm::vec4 color{0.80f, 0.90f, 1.0f, alpha};
    std::vector<std::optional<QPointF>> screen;
    // An under-stroke, so the ghost reads over the learner's own light grey mesh too.
    p.setShadow(true);
    for (const learn::ghosts::Mesh& m : learn::ghosts::forStep(*l, *s))
    {
        screen.assign(m.points.size(), std::nullopt);
        for (size_t i = 0; i < m.points.size(); ++i)
            screen[i] = view.project(glm::dvec3(m.points[i]));
        for (size_t e = 0; e + 1 < m.edges.size(); e += 2)
        {
            const auto& a = screen[m.edges[e]];
            const auto& b = screen[m.edges[e + 1]];
            if (a && b)
                p.line(*a, *b, 1.25f, color);
        }
    }
    p.setShadow(false);
}

QPointer<QWidget> gStepDock;

bool stepDockShown()
{
    if (!gStepDock && gWindow)
        gStepDock = gWindow->findChild<QWidget*>(apprenticePanels::kStepDock);
    return gStepDock && gStepDock->isVisible();
}

/** With the Lesson panel closed (one small screen), the step's title and progress sit in the viewport's corner. */
void drawStepOverlay(render::FrameState&, OverlayPainter& p, const ViewInfo& view)
{
    const learn::runner::State& st = learn::runner::state();
    const learn::Lesson* l = learn::runner::lesson();
    const learn::Step* s = learn::runner::step();
    if (!st.active || !l || !s || stepDockShown())
        return;
    const int passing = int(std::ranges::count_if(st.results, [](const learn::checks::Result& r) { return r.pass; }));
    QString line = QString("Step %1 of %2: %3").arg(learn::runner::flatStep() + 1).arg(l->stepCount()).arg(QString::fromStdString(s->title));
    QString status = st.paused ? QString("Paused") : st.results.empty() ? QString() : QString("%1 of %2 checks pass").arg(passing).arg(st.results.size());
    const QString next = Hotkeys::get().keyFor("help.apprentice.next");
    if (st.passed && !next.isEmpty())
        status += QString("   %1 for the next step").arg(next);
    const double y = view.height - (learn::recorder::active() ? 40.0 : 14.0);
    if (!status.isEmpty())
        p.label(QPointF(12, y), status);
    p.label(QPointF(12, y - 22), line);
}

void requestBadgeFrame()
{
    if (gActiveView)
        if (ViewportWidget* v = gActiveView())
            v->requestFrame();
}

void sampleCamera()
{
    if (!learn::recorder::active() || !gActiveView)
        return;
    ViewportWidget* v = gActiveView();
    if (!v)
        return;
    const Camera& c = v->camera();
    // Rounded, so a still camera isn't recorded again for float noise.
    auto r = [](double x) { return std::round(x * 1000.0) / 1000.0; };
    json cam = {{"target", {r(c.target.x), r(c.target.y), r(c.target.z)}}, {"distance", r(c.distance)}, {"yaw", r(c.yaw)},
                {"pitch", r(c.pitch)}, {"ortho", c.ortho}};
    if (cam == gLastCamera)
        return;
    gLastCamera = cam;
    learn::recorder::note("camera", cam);
}

void onActionRun(const actions::RunEvent& e)
{
    if (!e.done || !e.ok || !learn::recorder::active())
        return;
    if (!e.target.is_string())
        return;
    const std::string id = e.target.get<std::string>();
    if (id.starts_with("help.apprentice"))
        return;
    // Repeatable means it edits the scene; framing, views and windows are not.
    json note = {{"id", id}, {"label", actions::displayLabel(id)}, {"edits", actions::repeatable(e.target)}};
    if (!e.trigger.path.empty())
        note["menu"] = e.trigger.path;
    learn::recorder::note(id.starts_with("tool.") ? "tool" : "action", note);
}

void watchScene(bool on)
{
    if (on && !gStream)
        gStream = stream::subscribe(
            [](const json& m) {
                const std::string type = m.value("type", std::string());
                if ((type == "group" || type == "resync") && gCheckDebounce)
                    gCheckDebounce->start();
            },
            {}, "apprentice.checks");
    else if (!on && gStream)
    {
        stream::unsubscribe(gStream);
        gStream = 0;
    }
}

void onRunnerEvent(const std::string& event, const json& data)
{
    requestBadgeFrame();
    const learn::Lesson* l = learn::runner::lesson();
    const std::string lessonId = l ? l->id : data.value("lesson", std::string());
    if (event == "started")
    {
        watchScene(true);
        telemetry::lessonEvent("lesson_started", {{"lesson", lessonId}, {"resumed", data.value("resumed", false)}});
    }
    else if (event == "chapterDone")
    {
        telemetry::lessonEvent("lesson_chapter_done", {{"lesson", lessonId}, {"chapter", data.value("id", std::string())}});
        achievementRules::lessonChapterDone();
    }
    else if (event == "finished")
    {
        telemetry::lessonEvent("lesson_finished", {{"lesson", lessonId}});
        achievementRules::lessonFinished();
    }
    else if (event == "stopped")
    {
        watchScene(false);
        std::vector<std::function<void()>> waiting;
        waiting.swap(gAfterLesson);
        for (auto& fn : waiting)
            fn();
    }
}

void addLearnButton(QMainWindow* window)
{
    auto* box = window->findChild<QToolBar*>("toolBox", Qt::FindDirectChildrenOnly);
    if (!box)
        return;
    auto* b = new QToolButton(box);
    b->setObjectName("learnButton");
    b->setIcon(icon("school"));
    b->setIconSize(QSize(toolBox::kIconSize, toolBox::kIconSize));
    b->setAutoRaise(true);
    b->setToolTip(qs(actions::tooltip("help.apprentice")));
    b->setStyleSheet(themedStyleSheet(R"(
        QToolButton#learnButton { border: none; border-radius: 4px; padding: 3px; }
        QToolButton#learnButton:hover { background: #4a4a4a; }
    )"));
    QObject::connect(b, &QToolButton::clicked, b, [] { openHub(); });
    // Above the Guide compass, the other "where do I start" button.
    QAction* before = nullptr;
    for (QAction* a : box->actions())
        if (QWidget* w = box->widgetForAction(a); w && w->objectName() == "guideButton")
            before = a;
    if (before)
        box->insertWidget(before, b);
    else
        box->addWidget(b);
    gLearnButton = b;
    if (!hubOpened())
    {
        static QElapsedTimer* lastInput = [] {
            auto* t = new QElapsedTimer;
            t->start();
            return t;
        }();
        // The same rules as the Guide's sweep: hold while the user is busy, or the button is hidden.
        struct InputWatch : QObject
        {
            bool eventFilter(QObject*, QEvent* e) override
            {
                if (e->type() == QEvent::KeyPress || e->type() == QEvent::MouseButtonPress || e->type() == QEvent::Wheel)
                    lastInput->restart();
                return false;
            }
        };
        static InputWatch* watch = [] {
            auto* w = new InputWatch;
            qApp->installEventFilter(w);
            return w;
        }();
        (void)watch;
        gSweep = new BorderSweep(b, {.delayMs = 2000, .durationMs = 1300, .radius = 4, .repeatMs = 2500, .hold = [] {
                                         return lastInput->elapsed() < 1500 || !gLearnButton || !gLearnButton->isVisible() ||
                                                learn::runner::state().active || learn::library::all().empty();
                                     }});
    }
}

void registerActions()
{
    actions::add({.id = "help.apprentice",
                  .label = "Learn",
                  .category = "Help",
                  .run = [] { openHub(); },
                  .doc = "Lessons you follow step by step in your own scene, with checks that tick as you go.",
                  .python = "lila.ui.run_action(\"help.apprentice\")",
                  .icon = "school",
                  .keywords = {"learn", "lesson", "lessons", "tutorial", "apprentice", "course", "teach", "getting started"}});
    actions::add({.id = "help.apprentice.record",
                  .label = "Record Lesson",
                  .category = "Help",
                  .run =
                      [] {
                          if (!learn::recorder::active())
                          {
                              ops::execute("lessonRecord", {{"start", true}}, CallSource::UI);
                              panels::show(apprenticePanels::kRecordingDock);
                              return;
                          }
                          ops::execute("lessonRecord", {{"stop", true}}, CallSource::UI);
                          try
                          {
                              ops::execute("lessonFromRecording", json::object(), CallSource::UI);
                              openEditor();
                          }
                          catch (const std::exception& e)
                          {
                              log::warn("Apprentice: {}", e.what());
                          }
                      },
                  .doc = "Start or stop recording a lesson. Each edit becomes a step, and a marker adds a boundary of your own. "
                         "Stopping opens the take in the Lesson Editor.",
                  .python = "lila.lessons.record()",
                  .checked = [] { return learn::recorder::active(); },
                  .icon = "player-record",
                  .keywords = {"record", "lesson", "tutorial", "capture"}});
    actions::add({.id = "help.apprentice.marker",
                  .label = "Drop Lesson Marker",
                  .category = "Help",
                  .run =
                      [] {
                          if (learn::recorder::active())
                              ops::execute("lessonRecord", {{"marker", ""}}, CallSource::UI);
                      },
                  .doc = "End a step here while recording a lesson, with steps that span several edits or in Steps From Markers Only.",
                  .python = "lila.lessons.marker()",
                  .icon = "flag",
                  .keywords = {"marker", "step", "lesson"}});
    actions::setEnabledWhen("help.apprentice.marker", [] { return learn::recorder::active(); });
    actions::add({.id = "help.apprentice.stopRecording",
                  .label = "Stop Recording",
                  .category = "Help",
                  .run = [] {
                      if (learn::recorder::active())
                          actions::run("help.apprentice.record");
                  },
                  .doc = "Stop recording the lesson and open the take in the Lesson Editor.",
                  .python = "lila.lessons.stop()",
                  .icon = "player-stop",
                  .keywords = {"stop", "record", "lesson"}});
    actions::setEnabledWhen("help.apprentice.stopRecording", [] { return learn::recorder::active(); });
    // The start page is built around the day-one lesson, so it isn't offered without it.
    if (firstLessonInstalled())
        actions::add({.id = "help.apprentice.startPage",
                      .label = "Getting Started...",
                      .category = "Help",
                      .run =
                          [] {
                              const std::string choice = runStartPage(gWindow);
                              if (choice == "lesson")
                                  startLesson(kFirstLesson, true);
                              else if (choice == "sample")
                                  actions::run("file.welcome");
                          },
                      .doc = "The first-run choice again: learn the basics with a lesson, explore a sample scene or start empty, and "
                             "pick whose keys to use.",
                      .python = "lila.ui.run_action(\"help.apprentice.startPage\")",
                      .icon = "school",
                      .keywords = {"start", "getting started", "welcome", "keymap", "first run", "learn"}});
    actions::add({.id = "help.apprentice.markersOnly",
                  .label = "Steps From Markers Only",
                  .category = "Help",
                  .run = [] { PrefStore::get().set("general", "/apprentice/autoSteps", !PrefStore::get().value<bool>("general", "/apprentice/autoSteps", true)); },
                  .doc = "Off: each edit you make while recording becomes a step by itself. On: only the markers you drop make steps.",
                  .python = "lila.ui.run_action(\"help.apprentice.markersOnly\")",
                  .checked = [] { return !PrefStore::get().value<bool>("general", "/apprentice/autoSteps", true); },
                  .keywords = {"marker", "lesson", "record", "steps"}});
    actions::add({.id = "help.apprentice.editor",
                  .label = "Lesson Editor",
                  .category = "Help",
                  .run = [] { openEditor(); },
                  .doc = "Turn a recording into a lesson: steps, chapters, text with live hotkeys, checks and targets.",
                  .python = "lila.ui.run_action(\"help.apprentice.editor\")",
                  .icon = "pencil",
                  .keywords = {"lesson", "editor", "tutorial", "author"}});
    actions::add({.id = "help.apprentice.step",
                  .label = "Step Panel",
                  .category = "Help",
                  .run = [] { panels::toggle(apprenticePanels::kStepDock); },
                  .doc = "The running lesson's current step, its checks, and Show Me and Do It for Me.",
                  .python = "lila.ui.run_action(\"help.apprentice.step\")",
                  .icon = "list-check",
                  .keywords = {"lesson", "step"}});

    auto lessonAction = [](const char* id, const char* label, const char* doc, std::function<void()> run, const char* icon) {
        actions::add({.id = id,
                      .label = label,
                      .category = "Help",
                      .run = std::move(run),
                      .doc = doc,
                      .python = std::string("lila.ui.run_action(\"") + id + "\")",
                      .icon = icon,
                      .keywords = {"lesson", "step"}});
        actions::setEnabledWhen(id, [] { return learn::runner::state().active; });
    };
    lessonAction("help.apprentice.next", "Next Lesson Step", "On to the lesson's next step, once this one passes.",
                 [] { ops::execute("lessonRun", {{"next", true}}, CallSource::UI); }, "player-track-next");
    lessonAction("help.apprentice.hint", "Lesson Hint", "The step's next hint.", [] { apprenticePanels::nextHint(); }, "bulb");
    lessonAction("help.apprentice.showMe", "Show Me", "Point at what the lesson step uses.", [] { apprenticePanels::showMe(); }, "hand-finger");
    lessonAction("help.apprentice.doIt", "Do It for Me", "Do the lesson step in your scene, as one undo step.",
                 [] { ops::execute("lessonRun", {{"doIt", true}}, CallSource::UI); }, "wand");

    menus::addItem({.menu = "Help", .kind = menus::Kind::Submenu, .label = "Apprentice", .after = "Help/help.guide"});
    // At the top of Help, where someone who closed it at startup looks for it again.
    if (firstLessonInstalled())
        menus::addItem({.menu = "Help", .action = "help.apprentice.startPage", .before = "Help/help.guide"});
    menus::addActions("Help/Apprentice", {"help.apprentice", "help.apprentice.step", "help.apprentice.next", "help.apprentice.hint",
                                          "help.apprentice.showMe", "help.apprentice.doIt", "", "help.apprentice.record",
                                          "help.apprentice.stopRecording", "help.apprentice.marker", "help.apprentice.markersOnly", "help.apprentice.editor"});
}
} // namespace

void install(QMainWindow* window, std::function<ViewportWidget*()> activeView, std::function<bool()> mayReplaceScene)
{
    gWindow = window;
    gMayReplaceScene = std::move(mayReplaceScene);
    gActiveView = std::move(activeView);
    learn::tokens::setResolver(tokenText);
    learn::verify::setActionResolver([](const std::string& id) { return actions::find(id) != nullptr; });
    compat::setUiNames([] {
        json acts = json::array(), docks = json::array();
        for (const std::string& id : actions::registry().ids())
            if (const std::string* owner = actions::registry().ownerOf(id); owner && *owner == kLilaOwner)
                acts.push_back(id);
        for (const std::string& id : panels::registry().ids())
            if (const std::string* owner = panels::registry().ownerOf(id); owner && *owner == kLilaOwner)
                docks.push_back(id);
        return json{{"actions", acts}, {"panels", docks}};
    });
    registerActions();
    apprenticePanels::registerPanels();
    addLearnButton(window);
    viewportHooks::addDrawer("apprentice.recordingBadge", drawBadge);
    viewportHooks::addDrawer("apprentice.ghost", drawGhost);
    viewportHooks::addDrawer("apprentice.stepOverlay", drawStepOverlay);
    actions::addRunListener(onActionRun);
    learn::runner::addListener(onRunnerEvent);
    learn::recorder::onChanged([] { requestBadgeFrame(); });

    gCheckDebounce = new QTimer(window);
    gCheckDebounce->setSingleShot(true);
    gCheckDebounce->setInterval(350);
    QObject::connect(gCheckDebounce, &QTimer::timeout, window, [] {
        if (learn::runner::state().active)
            learn::runner::refreshLater();
        apprenticePanels::refreshStep();
    });

    gTick = new QTimer(window);
    gTick->setInterval(500);
    QObject::connect(gTick, &QTimer::timeout, window, [] {
        if (!learn::recorder::active())
            return;
        learn::recorder::tick();
        sampleCamera();
        requestBadgeFrame();
    });
    gTick->start();
}

bool startLesson(const std::string& id, bool resume, bool confirm)
{
    // A running lesson saves the learner's scene when it stops, so only other work needs the save prompt.
    if (confirm && !learn::runner::state().active && gMayReplaceScene && !gMayReplaceScene())
        return false;
    std::string err;
    try
    {
        ops::execute("lessonRun", {{"start", id}, {"fresh", !resume}}, CallSource::UI);
    }
    catch (const std::exception& e)
    {
        log::warn("Apprentice: couldn't start {}: {}", id, e.what());
        return false;
    }
    panels::show(apprenticePanels::kStepDock);
    apprenticePanels::refreshStep();
    return true;
}

void openHub()
{
    if (!hubOpened())
        PrefStore::get().set("general", kHubOpenedPref, true);
    if (gSweep)
        gSweep->stop();
    panels::show(apprenticePanels::kHubDock);
}

void openEditor()
{
    panels::show(apprenticePanels::kEditorDock);
    apprenticePanels::refreshEditor();
}

void redrawViews()
{
    requestBadgeFrame();
}

bool learnSweepPending()
{
    return gSweep && !hubOpened() && !learn::library::all().empty();
}

bool firstLessonInstalled()
{
    return learn::library::find(kFirstLesson) != nullptr;
}

bool welcomeOffersFirstLesson()
{
    // Test instances and agents have nobody to take the offer.
    const char* noUi = std::getenv("LILA_CRASH_NO_UI");
    if (QGuiApplication::platformName() == "offscreen" || (noUi && *noUi && *noUi != '0'))
        return false;
    return firstLessonInstalled() && !learn::progress::started(kFirstLesson) && PrefStore::get().value<int>("general", kWelcomeSkipsPref, 0) < 2;
}

void welcomeOfferSkipped()
{
    if (learn::progress::started(kFirstLesson))
        return;
    PrefStore::get().set("general", kWelcomeSkipsPref, PrefStore::get().value<int>("general", kWelcomeSkipsPref, 0) + 1);
}

void afterLesson(std::function<void()> fn)
{
    if (!learn::runner::state().active)
        fn();
    else
        gAfterLesson.push_back(std::move(fn));
}

void setupChoice(const std::string& choice, bool wasOffered)
{
    // First-run setup runs before the telemetry session starts; send once it has.
    QTimer::singleShot(20000, qApp, [choice, wasOffered] {
        if (wasOffered)
            telemetry::lessonEvent("lesson_offered", {{"lesson", kFirstLesson}, {"where", "setup"}});
        if (choice != "lesson" && wasOffered)
            telemetry::lessonEvent("lesson_setup_skipped", {{"lesson", kFirstLesson}, {"choice", choice}});
    });
}

void offered(const std::string& where)
{
    telemetry::lessonEvent("lesson_offered", {{"lesson", kFirstLesson}, {"where", where}});
}
} // namespace lila::ui::apprentice
