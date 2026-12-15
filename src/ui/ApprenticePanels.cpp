#include "ui/ApprenticePanels.h"

#include "core/Log.h"
#include "core/Paths.h"
#include "core/Version.h"
#include "core/PrefStore.h"
#include "learn/Authoring.h"
#include "learn/Checks.h"
#include "learn/Ghosts.h"
#include "learn/LearnCommands.h"
#include "learn/Library.h"
#include "learn/Progress.h"
#include "learn/Recorder.h"
#include "learn/Replay.h"
#include "learn/Runner.h"
#include "learn/Tokens.h"
#include "learn/Verify.h"
#include "ops/Command.h"
#include "ui/Actions.h"
#include "ui/Apprentice.h"
#include "ui/Controls.h"
#include "ui/DocsUi.h"
#include "ui/GuideDrawer.h"
#include "ui/Hotkeys.h"
#include "ui/Icons.h"
#include "ui/Panels.h"
#include "ui/Theme.h"

#include <QCheckBox>
#include <QCompleter>
#include <QDesktopServices>
#include <QDoubleSpinBox>
#include <QFormLayout>
#include <QFrame>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMenu>
#include <QPlainTextEdit>
#include <QPointer>
#include <QProgressBar>
#include <QPushButton>
#include <QRegularExpression>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QSlider>
#include <QSpinBox>
#include <QSplitter>
#include <QStringListModel>
#include <QTimer>
#include <QToolButton>
#include <QTreeWidget>
#include <QUrl>
#include <QVBoxLayout>

#include <format>
#include <optional>

namespace lila::ui::apprenticePanels
{
namespace fs = std::filesystem;
using json = nlohmann::json;

namespace
{
QString qs(const std::string& s)
{
    return QString::fromStdString(s);
}

/** Runs a command from the UI; failures go to the log and come back false. */
bool runUi(const char* name, const json& call, json* result = nullptr)
{
    try
    {
        json r = ops::execute(name, call, CallSource::UI);
        if (result)
            *result = std::move(r);
        return true;
    }
    catch (const std::exception& e)
    {
        log::warn("{}", e.what());
        return false;
    }
}

QToolButton* pushButton(const QString& text, QWidget* parent, const char* role = "push")
{
    auto* b = new QToolButton(parent);
    b->setText(text);
    b->setToolButtonStyle(Qt::ToolButtonTextOnly);
    controls::setRole(b, role);
    return b;
}

QLabel* dimLabel(const QString& text, QWidget* parent)
{
    auto* l = new QLabel(text, parent);
    controls::setRole(l, "dim");
    l->setWordWrap(true);
    return l;
}

void clearLayout(QLayout* layout)
{
    while (QLayoutItem* item = layout->takeAt(0))
    {
        if (QWidget* w = item->widget())
        {
            // Hidden at once: until the deferred delete runs it would otherwise sit at the parent's top left.
            w->hide();
            w->deleteLater();
        }
        else if (QLayout* l = item->layout())
            clearLayout(l);
        delete item;
    }
}

/** Points at a step target in the real UI, through the Guide's Show. */
void showTarget(const learn::Target& t)
{
    if (t.kind == "action")
        guideDrawer::showAction(t.id);
    else if (t.kind == "panel")
        panels::show(t.id);
    else if (t.kind == "command")
    {
        const std::string command = t.id.substr(0, t.id.find('.'));
        for (const Action* a : actions::all())
            if (a->command == command)
            {
                guideDrawer::showAction(a->id);
                return;
            }
        guideDrawer::showAction(command);
    }
    else if (t.kind == "attr")
        guideDrawer::showAction("window.attributeEditor", "attributeEditor");
}

QPointer<QWidget> gStep;
QPointer<QWidget> gHub;
QPointer<QWidget> gEditor;

// ---------------------------------------------------------------------------------------------------------------- step

class StepPanel : public QWidget
{
public:
    explicit StepPanel(QWidget* parent) : QWidget(parent)
    {
        auto* outer = new QVBoxLayout(this);
        outer->setContentsMargins(10, 8, 10, 10);
        outer->setSpacing(8);

        auto* header = new QHBoxLayout;
        header->setSpacing(4);
        mChapter = dimLabel({}, this);
        mChapter->setWordWrap(false);
        header->addWidget(mChapter, 1);
        mCount = dimLabel({}, this);
        mCount->setWordWrap(false);
        header->addWidget(mCount);
        mPause = new QToolButton(this);
        mPause->setAutoRaise(true);
        connect(mPause, &QToolButton::clicked, this, [] {
            runUi("lessonRun", {{learn::runner::state().paused ? "resume" : "pause", true}});
            refreshStep();
        });
        header->addWidget(mPause);
        mGhost = new QToolButton(this);
        mGhost->setIcon(icon("ghost"));
        mGhost->setAutoRaise(true);
        mGhost->setCheckable(true);
        mGhost->setToolTip("Ghost: draw the step's result over your scene to match it");
        connect(mGhost, &QToolButton::toggled, this, [](bool on) {
            PrefStore::get().set("general", apprentice::kGhostPref, on);
            apprentice::redrawViews();
        });
        header->addWidget(mGhost);
        mMore = new QToolButton(this);
        mMore->setIcon(icon("dots"));
        mMore->setAutoRaise(true);
        mMore->setPopupMode(QToolButton::InstantPopup);
        mMore->setToolTip("Back, chapters, restart the step and stop the lesson");
        mMore->setMenu(new QMenu(mMore));
        mMore->setStyleSheet("QToolButton::menu-indicator { image: none; width: 0; }");
        connect(mMore->menu(), &QMenu::aboutToShow, this, [this] { fillMore(mMore->menu()); });
        header->addWidget(mMore);
        outer->addLayout(header);

        mBar = new QProgressBar(this);
        mBar->setTextVisible(false);
        mBar->setFixedHeight(3);
        outer->addWidget(mBar);

        mUpdated = dimLabel("Updated since you did it", this);
        mUpdated->setVisible(false);
        mTitle = new QLabel(this);
        mTitle->setWordWrap(true);
        QFont f = mTitle->font();
        f.setPointSizeF(f.pointSizeF() * 1.15);
        f.setWeight(QFont::DemiBold);
        mTitle->setFont(f);
        outer->addWidget(mUpdated);
        outer->addWidget(mTitle);

        mText = new QLabel(this);
        mText->setWordWrap(true);
        mText->setTextFormat(Qt::RichText);
        mText->setTextInteractionFlags(Qt::TextSelectableByMouse);
        outer->addWidget(mText);

        mChecks = new QVBoxLayout;
        mChecks->setSpacing(3);
        outer->addLayout(mChecks);

        auto* main = new QHBoxLayout;
        main->setSpacing(6);
        mNext = new QPushButton("Next", this);
        mNext->setDefault(true);
        mNext->setMinimumHeight(28);
        connect(mNext, &QPushButton::clicked, this, [] {
            runUi("lessonRun", {{"next", true}});
            refreshStep();
        });
        main->addWidget(mNext, 1);
        mClose = pushButton("Close Enough", this, "overflow");
        mClose->setToolTip("Count this step as done and move on, even though the checks don't all pass");
        connect(mClose, &QToolButton::clicked, this, [] {
            runUi("lessonRun", {{"closeEnough", true}});
            refreshStep();
        });
        main->addWidget(mClose);
        outer->addLayout(main);

        mHint = dimLabel({}, this);
        mHint->setTextFormat(Qt::RichText);
        mHint->setVisible(false);
        outer->addWidget(mHint);

        auto* help = new QHBoxLayout;
        help->setSpacing(6);
        mHintButton = pushButton("Hint", this);
        mHintButton->setToolTip("A nudge in the right direction, one at a time");
        connect(mHintButton, &QToolButton::clicked, this, [this] { nextHint(); });
        help->addWidget(mHintButton);
        mShow = pushButton("Show Me", this);
        mShow->setIcon(icon("hand-finger"));
        mShow->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
        connect(mShow, &QToolButton::clicked, this, [this] { showNext(); });
        help->addWidget(mShow, 1);
        mDo = pushButton("Do It for Me", this);
        mDo->setIcon(icon("wand"));
        mDo->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
        mDo->setToolTip("Replay this step's actions in your scene, as one undo step");
        connect(mDo, &QToolButton::clicked, this, [] {
            runUi("lessonRun", {{"doIt", true}});
            refreshStep();
        });
        help->addWidget(mDo, 1);
        for (QToolButton* b : {mShow, mDo})
            b->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
        outer->addLayout(help);

        mResume = new QPushButton("Resume Lesson", this);
        mResume->setDefault(true);
        connect(mResume, &QPushButton::clicked, this, [] {
            runUi("lessonRun", {{"resume", true}});
            refreshStep();
        });
        outer->addWidget(mResume);

        mEmpty = new QWidget(this);
        auto* emptyLayout = new QVBoxLayout(mEmpty);
        emptyLayout->setContentsMargins(0, 0, 0, 0);
        emptyLayout->addWidget(dimLabel("No lesson running. Pick one in Learn.", mEmpty));
        auto* open = pushButton("Open Learn", mEmpty);
        connect(open, &QToolButton::clicked, this, [] { apprentice::openHub(); });
        emptyLayout->addWidget(open, 0, Qt::AlignLeft);
        outer->addWidget(mEmpty);
        outer->addStretch(1);

        QPointer<StepPanel> self = this;
        mListener = learn::runner::addListener([self](const std::string&, const json&) {
            if (self)
                QTimer::singleShot(0, self, [self] { self->refresh(); });
        });
        refresh();
    }

    ~StepPanel() override { learn::runner::removeListener(mListener); }

    void refresh()
    {
        const learn::runner::State& st = learn::runner::state();
        const learn::Lesson* l = learn::runner::lesson();
        const learn::Step* s = learn::runner::step();
        const bool on = st.active && l && s;
        mEmpty->setVisible(!on);
        mUpdated->setVisible(false);
        for (QWidget* w : std::initializer_list<QWidget*>{mChapter, mCount, mPause, mMore, mBar, mTitle, mText, mNext, mClose, mShow, mDo})
            w->setVisible(on);
        mResume->setVisible(on && st.paused);
        mGhost->setVisible(on && !learn::ghosts::forStep(*l, *s).empty());
        {
            const QSignalBlocker block(mGhost);
            mGhost->setChecked(PrefStore::get().value<bool>("general", apprentice::kGhostPref, true));
        }
        clearLayout(mChecks);
        if (!on)
        {
            mHint->setVisible(false);
            mHintButton->setVisible(false);
        }
        if (!on)
            return;
        mChapter->setText(qs(l->chapters[st.chapter].title));
        const int index = learn::runner::flatStep();
        mCount->setText(QString("Step %1 of %2").arg(index + 1).arg(l->stepCount()));
        mBar->setRange(0, l->stepCount());
        mBar->setValue(learn::progress::stepsDone(*l));
        mPause->setIcon(icon(st.paused ? "player-play" : "player-pause"));
        mPause->setToolTip(st.paused ? "Resume the lesson" : "Pause the lesson (saves your scene)");
        mTitle->setText(qs(s->title));
        mText->setText(richStepText(s->text));
        mText->setVisible(!s->text.empty());

        const learn::progress::StepState progressState = learn::progress::step(*l, *s);
        mUpdated->setVisible(progressState.updated);
        for (const learn::Check& c : s->checks)
        {
            if (c.state != "accepted" || (st.makeItYours && !learn::checks::structural(c)))
                continue;
            auto found = std::ranges::find_if(st.results, [&](const learn::checks::Result& x) { return x.id == c.id; });
            const learn::checks::Result* res = found != st.results.end() ? &*found : nullptr;
            auto* row = new QHBoxLayout;
            row->setSpacing(6);
            auto* mark = new QLabel(this);
            const bool pass = res && res->pass;
            mark->setPixmap(icon(pass ? "circle-check" : "circle").pixmap(16, 16));
            row->addWidget(mark, 0, Qt::AlignTop);
            auto* text = new QVBoxLayout;
            text->setSpacing(0);
            auto* name = new QLabel(qs(learn::checks::label(c)), this);
            name->setWordWrap(true);
            if (!pass)
                controls::setRole(name, "dim");
            text->addWidget(name);
            if (res && !res->pass && !res->detail.empty())
            {
                // How close, so a learner one face off knows they're nearly there.
                const QString close = res->score > 0.0 && !res->error && l->presenter("showAccuracy", true)
                                          ? QString("%1% there. ").arg(int(res->score * 100))
                                          : QString();
                text->addWidget(dimLabel(close + qs(res->detail), this));
            }
            row->addLayout(text, 1);
            mChecks->addLayout(row);
        }

        const bool last = index + 1 >= l->stepCount();
        mNext->setText(last ? "Finish" : "Next");
        mNext->setEnabled(st.passed && !st.paused);
        mClose->setVisible(!st.passed);
        mClose->setEnabled(!st.paused);
        const bool targets = std::ranges::any_of(s->targets, [](const learn::Target& t) { return t.accepted; });
        mShow->setEnabled(targets && !st.paused);
        mShow->setToolTip(targets ? "Point at what this step uses" : "This step has nothing to point at");
        mDo->setEnabled(!st.paused && !s->solution.empty());
        for (QWidget* w : std::initializer_list<QWidget*>{mTitle, mText})
            w->setEnabled(!st.paused);
        mHintButton->setVisible(!s->hints.empty() && l->presenter("offerHints", true));
        mShow->setVisible(l->presenter("offerShowMe", true));
        mDo->setVisible(l->presenter("offerDoIt", true));
        mHintButton->setEnabled(!st.paused);
        if (mLastStep != s->id)
        {
            mLastStep = s->id;
            mShowIndex = 0;
            mHintIndex = 0;
            mHint->setVisible(false);
        }
    }

    void showNext()
    {
        const learn::Step* s = learn::runner::step();
        if (!s)
            return;
        std::vector<const learn::Target*> targets;
        for (const learn::Target& t : s->targets)
            if (t.accepted)
                targets.push_back(&t);
        if (targets.empty())
            return;
        showTarget(*targets[size_t(mShowIndex++) % targets.size()]);
    }

public:
    void nextHint()
    {
        const learn::Step* s = learn::runner::step();
        if (!s || s->hints.empty())
            return;
        const size_t i = size_t(mHintIndex) % s->hints.size();
        mHint->setText(richStepText(s->hints[i]));
        mHint->setVisible(true);
        ++mHintIndex;
        mHintButton->setText(s->hints.size() > 1 ? QString("Hint %1 of %2").arg(i + 1).arg(s->hints.size()) : QString("Hint"));
    }

private:
    void fillMore(QMenu* m)
    {
        m->clear();
        const learn::Lesson* l = learn::runner::lesson();
        if (!l)
            return;
        m->addAction(icon("arrow-back-up"), "Back a Step", [] {
            runUi("lessonRun", {{"back", true}});
            refreshStep();
        });
        QMenu* chapters = m->addMenu("Chapters");
        for (int c = 0; c < int(l->chapters.size()); ++c)
        {
            const bool done = learn::progress::chapterDone(*l, c);
            QAction* a = chapters->addAction(QString("%1. %2%3").arg(c + 1).arg(qs(l->chapters[c].title)).arg(done ? "  (done)" : ""), [c] {
                runUi("lessonRun", {{"chapter", c}});
                refreshStep();
            });
            a->setToolTip("Opens the chapter's starting scene");
        }
        QAction* mine = m->addAction("Make It Yours", [](bool on) {
            runUi("lessonRun", {{"mode", on ? "makeItYours" : "follow"}});
            refreshStep();
        });
        mine->setCheckable(true);
        mine->setChecked(learn::runner::state().makeItYours);
        mine->setEnabled(!l->extra.value("modeLocked", false));
        mine->setToolTip("Only check that the work exists, not how close it is to the lesson's. For making your own version.");
        m->addAction(icon("refresh"), "Restart Step", [] {
            if (const learn::Step* s = learn::runner::step())
            {
                std::string err;
                learn::runner::goToStep(s->id, true, &err);
                if (!err.empty())
                    log::warn("Apprentice: {}", err);
            }
            refreshStep();
        });
        m->addSeparator();
        m->addAction(icon("player-stop"), "Stop Lesson", [] {
            runUi("lessonRun", {{"stop", true}});
            refreshStep();
        });
    }

    QLabel* mChapter;
    QLabel* mCount;
    QToolButton* mPause;
    QToolButton* mGhost;
    QToolButton* mMore;
    QProgressBar* mBar;
    QLabel* mUpdated;
    QLabel* mTitle;
    QLabel* mText;
    QVBoxLayout* mChecks;
    QPushButton* mNext;
    QToolButton* mClose;
    QToolButton* mShow;
    QToolButton* mDo;
    QPushButton* mResume;
    QWidget* mEmpty;
    QLabel* mHint;
    QToolButton* mHintButton;
    std::string mLastStep;
    int mShowIndex = 0;
    int mHintIndex = 0;
    int mListener = 0;
};

// ----------------------------------------------------------------------------------------------------------- recording

/** While recording: the steps so far, the one in progress, and Stop. */
class RecordingPanel : public QWidget
{
public:
    explicit RecordingPanel(QWidget* parent) : QWidget(parent)
    {
        auto* outer = new QVBoxLayout(this);
        outer->setContentsMargins(10, 8, 10, 10);
        outer->setSpacing(8);
        auto* row = new QHBoxLayout;
        row->setSpacing(6);
        mStatus = new QLabel(this);
        row->addWidget(mStatus, 1);
        mMarker = pushButton("Drop Marker", this);
        mMarker->setToolTip(qs(actions::tooltip("help.apprentice.marker")));
        connect(mMarker, &QToolButton::clicked, this, [] { actions::run("help.apprentice.marker"); });
        row->addWidget(mMarker);
        mStop = new QPushButton(this);
        mStop->setDefault(true);
        connect(mStop, &QPushButton::clicked, this, [] { actions::run("help.apprentice.record"); });
        row->addWidget(mStop);
        outer->addLayout(row);
        mSteps = new QListWidget(this);
        mSteps->setSelectionMode(QAbstractItemView::NoSelection);
        mSteps->setFocusPolicy(Qt::NoFocus);
        outer->addWidget(mSteps, 1);
        mHint = dimLabel({}, this);
        outer->addWidget(mHint);

        mListener = learn::recorder::onChanged([this] { QTimer::singleShot(0, this, [this] { refresh(); }); });
        auto* clock = new QTimer(this);
        clock->setInterval(1000);
        connect(clock, &QTimer::timeout, this, [this] { updateStatus(); });
        clock->start();
        refresh();
    }

    ~RecordingPanel() override { learn::recorder::removeOnChanged(mListener); }

private:
    void updateStatus()
    {
        if (!learn::recorder::active())
        {
            mStatus->setText("Not recording");
            return;
        }
        const int secs = int(learn::recorder::elapsed());
        mStatus->setText(QString("Recording  %1:%2").arg(secs / 60).arg(secs % 60, 2, 10, QChar('0')));
    }

    void refresh()
    {
        const bool on = learn::recorder::active();
        updateStatus();
        mStop->setText(on ? "Stop Recording" : "Record Lesson");
        mMarker->setVisible(on);
        const bool markersOnly = !PrefStore::get().value<bool>("general", "/apprentice/autoSteps", true);
        mHint->setText(!on ? QString("Steps you record show here as you work.")
                           : markersOnly ? QString("Steps end where you drop a marker.")
                                         : QString("Each edit becomes a step. Drop a marker to end one that spans several edits."));
        mSteps->clear();
        const json steps = learn::recorder::liveSteps();
        int n = 0;
        for (const json& s : steps)
        {
            const bool current = s.value("current", false);
            const json commands = s.value("commands", json::array());
            QString title = qs(s.value("title", std::string()));
            if (title.isEmpty())
                title = current ? QString("Waiting for your next edit") : QString("(no edits)");
            auto* item = new QListWidgetItem(QString("%1.  %2").arg(++n).arg(title), mSteps);
            item->setToolTip(commands.empty() ? QString() : QString("%1 command%2").arg(commands.size()).arg(commands.size() == 1 ? "" : "s"));
            if (current)
            {
                QFont f = item->font();
                f.setItalic(true);
                item->setFont(f);
                item->setForeground(themeColor("dimText"));
            }
        }
        mSteps->scrollToBottom();
    }

    QLabel* mStatus;
    QToolButton* mMarker;
    QPushButton* mStop;
    QListWidget* mSteps;
    QLabel* mHint;
    int mListener = 0;
};

// ----------------------------------------------------------------------------------------------------------------- hub

class HubPanel : public QWidget
{
public:
    explicit HubPanel(QWidget* parent) : QWidget(parent)
    {
        auto* outer = new QVBoxLayout(this);
        outer->setContentsMargins(12, 10, 12, 10);
        outer->setSpacing(10);
        auto* notice = dimLabel("Apprentice is experimental: lessons, recordings and progress may stop loading after an update until it is "
                                "released. Tell us what works and what doesn't.",
                                this);
        outer->addWidget(notice);

        auto* scroll = new QScrollArea(this);
        scroll->setFrameShape(QFrame::NoFrame);
        scroll->setWidgetResizable(true);
        auto* holder = new QWidget(scroll);
        mGrid = new QGridLayout(holder);
        mGrid->setContentsMargins(0, 0, 0, 0);
        mGrid->setSpacing(12);
        scroll->setWidget(holder);
        outer->addWidget(scroll, 1);

        auto* footer = new QHBoxLayout;
        footer->setSpacing(4);
        auto* own = dimLabel("Make your own:", this);
        own->setWordWrap(false);
        footer->addWidget(own);
        auto* record = pushButton(learn::recorder::active() ? "Stop Recording" : "Record Lesson", this, "overflow");
        connect(record, &QToolButton::clicked, this, [] { actions::run("help.apprentice.record"); });
        mRecorderListener = learn::recorder::onChanged([record] { record->setText(learn::recorder::active() ? "Stop Recording" : "Record Lesson"); });
        auto* editor = pushButton("Lesson Editor", this, "overflow");
        connect(editor, &QToolButton::clicked, this, [] { apprentice::openEditor(); });
        auto* takes = pushButton("Open a Take", this, "overflow");
        takes->setPopupMode(QToolButton::InstantPopup);
        takes->setStyleSheet("QToolButton::menu-indicator { image: none; width: 0; }");
        takes->setToolTip("Cut one of your recordings into a lesson draft");
        auto* takesMenu = new QMenu(takes);
        connect(takesMenu, &QMenu::aboutToShow, takesMenu, [takesMenu] {
            takesMenu->clear();
            std::vector<fs::path> dirs;
            std::error_code ec;
            for (const auto& e : fs::directory_iterator(learn::recorder::recordingsDir(), ec))
                if (e.is_directory() && fs::exists(e.path() / "journal.jsonl"))
                    dirs.push_back(e.path());
            std::ranges::sort(dirs, std::greater<>());
            for (size_t i = 0; i < dirs.size() && i < 12; ++i)
            {
                const fs::path dir = dirs[i];
                takesMenu->addAction(qs(paths::toUtf8(dir.filename())), [dir] {
                    if (runUi("lessonFromRecording", {{"args", {paths::toUtf8(dir)}}}))
                        apprentice::openEditor();
                });
            }
            if (dirs.empty())
                takesMenu->addAction("No recordings yet")->setEnabled(false);
        });
        takes->setMenu(takesMenu);
        auto* folder = pushButton("Lessons Folder", this, "overflow");
        folder->setToolTip(qs(paths::toUtf8(learn::library::userDir())));
        connect(folder, &QToolButton::clicked, this, [] {
            std::error_code ec;
            fs::create_directories(learn::library::userDir(), ec);
            QDesktopServices::openUrl(QUrl::fromLocalFile(qs(paths::toUtf8(learn::library::userDir()))));
        });
        auto* docsButton = pushButton("Docs", this, "overflow");
        connect(docsButton, &QToolButton::clicked, this, [] { docs::open("apprentice"); });
        for (QToolButton* b : {record, takes, editor, folder, docsButton})
            footer->addWidget(b);
        footer->addStretch(1);
        outer->addLayout(footer);

        mLibraryListener = learn::library::onChanged([this] { QTimer::singleShot(0, this, [this] { rebuild(); }); });
        mRunnerListener = learn::runner::addListener([this](const std::string& e, const json&) {
            if (e == "started" || e == "stopped" || e == "finished" || e == "chapterDone" || e == "passed" || e == "step")
                QTimer::singleShot(0, this, [this] { rebuild(); });
        });
        rebuild();
    }

    ~HubPanel() override
    {
        learn::recorder::removeOnChanged(mRecorderListener);
        learn::library::removeOnChanged(mLibraryListener);
        learn::runner::removeListener(mRunnerListener);
    }

    void rebuild()
    {
        clearLayout(mGrid);
        std::vector<const learn::Lesson*> lessons = learn::library::all();
        // The day-one lesson first, then by title.
        std::ranges::sort(lessons, [](const learn::Lesson* a, const learn::Lesson* b) {
            const bool fa = a->id == apprentice::kFirstLesson, fb = b->id == apprentice::kFirstLesson;
            return fa != fb ? fa : a->title < b->title;
        });
        if (lessons.empty())
        {
            mGrid->addWidget(dimLabel("No lessons installed yet. Record one with Record Lesson, or put lesson folders in your lessons "
                                      "folder.",
                                      this),
                             0, 0);
            return;
        }
        const int columns = 2;
        for (int i = 0; i < int(lessons.size()); ++i)
            mGrid->addWidget(card(*lessons[i]), i / columns, i % columns, Qt::AlignTop);
        mGrid->setRowStretch(int(lessons.size() + columns - 1) / columns, 1);
    }

private:
    QWidget* card(const learn::Lesson& l)
    {
        auto* c = new QFrame(this);
        c->setObjectName("lessonCard");
        c->setStyleSheet(themedStyleSheet("QFrame#lessonCard { background: #3c3c3c; border-radius: 8px; }"));
        c->setMinimumWidth(280);
        auto* v = new QVBoxLayout(c);
        v->setContentsMargins(12, 12, 12, 12);
        v->setSpacing(6);
        if (!l.thumbnail.empty())
        {
            const QPixmap pix(qs(paths::toUtf8(l.resolve(l.thumbnail))));
            if (!pix.isNull())
            {
                auto* image = new QLabel(c);
                image->setPixmap(pix.scaled(QSize(256, 144), Qt::KeepAspectRatioByExpanding, Qt::SmoothTransformation));
                image->setFixedSize(256, 144);
                v->addWidget(image);
            }
        }
        auto* title = new QLabel(qs(l.title), c);
        QFont f = title->font();
        f.setWeight(QFont::DemiBold);
        f.setPointSizeF(f.pointSizeF() * 1.1);
        title->setFont(f);
        v->addWidget(title);
        if (!l.summary.empty())
            v->addWidget(dimLabel(qs(l.summary), c));

        const int done = learn::progress::stepsDone(l);
        const bool started = learn::progress::started(l.id);
        const bool finished = learn::progress::finished(l.id);
        QStringList meta;
        if (l.minutes > 0)
            meta << QString("About %1 min").arg(l.minutes);
        meta << QString("%1 chapters").arg(l.chapters.size());
        if (finished)
            meta << "Finished";
        else if (started)
            meta << QString("%1 of %2 steps").arg(done).arg(l.stepCount());
        if (!l.author.empty())
            meta << QString("By %1").arg(qs(l.author));
        // A lesson made with another Lila still runs; saying which helps when a step looks different.
        if (!l.testedWith.empty() && l.testedWith != version::number())
            meta << QString("Made with Lila %1").arg(qs(l.testedWith));
        v->addWidget(dimLabel(meta.join(QString::fromUtf8("  ·  ")), c));
        const learn::verify::Report health = learn::verify::health(l);
        if (health.health == "red")
        {
            auto* warn = new QLabel("Some steps use tools this Lila doesn't have, so Do It for Me may not work on them.", c);
            warn->setWordWrap(true);
            QStringList problems;
            for (const std::string& p : health.problems)
                problems << qs(p);
            warn->setToolTip(problems.join("\n"));
            v->addWidget(warn);
        }

        auto* row = new QHBoxLayout;
        const bool running = learn::runner::state().active && learn::runner::state().lesson == l.id;
        auto* go = new QPushButton(running ? "Show Step" : started && !finished ? "Resume" : finished ? "Start Again" : "Start", c);
        go->setDefault(true);
        const std::string id = l.id;
        connect(go, &QPushButton::clicked, this, [id, running, started, finished] {
            if (running)
                panels::show(kStepDock);
            else
                apprentice::startLesson(id, started && !finished);
        });
        row->addWidget(go);
        row->addStretch(1);
        auto* more = new QToolButton(c);
        more->setIcon(icon("dots"));
        more->setAutoRaise(true);
        more->setPopupMode(QToolButton::InstantPopup);
        auto* menu = new QMenu(more);
        menu->addAction("Start Over", [id] { apprentice::startLesson(id, false); });
        menu->addAction("Edit Lesson", [id] {
            if (runUi("lessonDraft", {{"open", id}}))
                apprentice::openEditor();
        });
        menu->addAction("Forget Progress", [id] { runUi("lessonProgress", {{"args", {id}}, {"reset", true}}); });
        more->setMenu(menu);
        more->setStyleSheet("QToolButton::menu-indicator { image: none; width: 0; }");
        row->addWidget(more);
        v->addLayout(row);
        return c;
    }

    QGridLayout* mGrid;
    int mLibraryListener = 0;
    int mRunnerListener = 0;
    int mRecorderListener = 0;
};

// -------------------------------------------------------------------------------------------------------------- editor

class EditorPanel : public QWidget
{
public:
    explicit EditorPanel(QWidget* parent) : QWidget(parent)
    {
        auto* outer = new QVBoxLayout(this);
        outer->setContentsMargins(10, 8, 10, 8);
        outer->setSpacing(8);

        // Lesson fields and the actions on the whole lesson.
        auto* top = new QHBoxLayout;
        top->setSpacing(6);
        mLessonTitle = new QLineEdit(this);
        mLessonTitle->setPlaceholderText("Lesson title");
        connect(mLessonTitle, &QLineEdit::editingFinished, this, [this] { edit({{"lessonTitle", mLessonTitle->text().toStdString()}}); });
        top->addWidget(mLessonTitle, 2);
        mLessonId = new QLineEdit(this);
        mLessonId->setPlaceholderText("id");
        mLessonId->setToolTip("The lesson's id, kept forever: progress and the welcome offer find it by this");
        connect(mLessonId, &QLineEdit::editingFinished, this, [this] { edit({{"lessonId", mLessonId->text().toStdString()}}); });
        top->addWidget(mLessonId, 1);
        mMinutes = new QSpinBox(this);
        mMinutes->setRange(1, 600);
        mMinutes->setSuffix(" min");
        mMinutes->setToolTip("About how long the lesson takes");
        connect(mMinutes, &QSpinBox::editingFinished, this, [this] { edit({{"minutes", mMinutes->value()}}); });
        top->addWidget(mMinutes);
        auto* chapterButton = pushButton("Auto-Chapter", this);
        chapterButton->setToolTip("Group the steps into chapters by the kind of work (model, UVs, texture) and pauses");
        connect(chapterButton, &QToolButton::clicked, this, [this] { edit({{"autoChapter", true}}); });
        top->addWidget(chapterButton);
        auto* verifyButton = pushButton("Verify", this);
        verifyButton->setToolTip("Replay every step from its start and run its accepted checks");
        connect(verifyButton, &QToolButton::clicked, this, [this] {
            json r;
            if (runUi("lessonVerify", json::object(), &r))
                mStatus->setText(r.value("ok", false) ? QString("Verified: all %1 steps pass").arg(r.value("steps", 0))
                                                      : QString("%1 problems: %2")
                                                            .arg(r["problems"].size())
                                                            .arg(r["problems"].empty() ? QString() : qs(r["problems"][0].get<std::string>())));
        });
        top->addWidget(verifyButton);
        auto* save = new QPushButton("Save", this);
        save->setDefault(true);
        save->setToolTip("Save the lesson to your lessons folder");
        connect(save, &QPushButton::clicked, this, [this] { saveLesson(false); });
        top->addWidget(save);
        auto* more = new QToolButton(this);
        more->setIcon(icon("dots"));
        more->setAutoRaise(true);
        more->setPopupMode(QToolButton::InstantPopup);
        more->setStyleSheet("QToolButton::menu-indicator { image: none; width: 0; }");
        auto* moreMenu = new QMenu(more);
        moreMenu->addAction("Thumbnail From View", [this] { thumbnailFromView(); })
            ->setToolTip("Capture the active view as the image on the lesson's card");
        QMenu* presenting = moreMenu->addMenu("How It Presents");
        struct Setting
        {
            const char* key;
            const char* label;
            bool fallback;
        };
        for (const Setting& s : {Setting{"autoAdvance", "Next Step When One Passes", false}, Setting{"offerHints", "Offer Hints", true},
                                 Setting{"offerShowMe", "Offer Show Me", true}, Setting{"offerDoIt", "Offer Do It for Me", true},
                                 Setting{"showAccuracy", "Show How Close Checks Are", true}, Setting{"modeLocked", "Learners Can't Switch to Make It Yours", false}})
        {
            QAction* a = presenting->addAction(s.label);
            a->setCheckable(true);
            const std::string key = s.key;
            const bool fallback = s.fallback;
            connect(presenting, &QMenu::aboutToShow, a, [a, key, fallback] {
                const learn::authoring::Draft* d = learn::authoring::current();
                a->setEnabled(d != nullptr);
                const QSignalBlocker block(a);
                a->setChecked(d ? d->lesson.presenter(key.c_str(), fallback) : fallback);
            });
            connect(a, &QAction::toggled, this, [this, key](bool on) { edit({{"presenter", {{key, on}}}}); });
        }
        moreMenu->addAction("Close Draft", [this] {
            runUi("lessonDraft", {{"close", true}});
            reload();
        });
        more->setMenu(moreMenu);
        if (!learn::library::sourceTreeDir().empty())
        {
            auto* builtin = pushButton("Save as Built-in", this);
            builtin->setToolTip("Save into resources/lessons in the source tree, so the lesson ships with Lila");
            connect(builtin, &QToolButton::clicked, this, [this] { saveLesson(true); });
            top->addWidget(builtin);
        }
        top->addWidget(more);
        outer->addLayout(top);
        mSummary = new QLineEdit(this);
        mSummary->setPlaceholderText("One line on what the learner makes");
        connect(mSummary, &QLineEdit::editingFinished, this, [this] { edit({{"summary", mSummary->text().toStdString()}}); });
        outer->addWidget(mSummary);

        auto* split = new QSplitter(Qt::Horizontal, this);
        mTree = new QTreeWidget(split);
        mTree->setHeaderHidden(true);
        mTree->setContextMenuPolicy(Qt::CustomContextMenu);
        mTree->setMinimumWidth(200);
        connect(mTree, &QTreeWidget::currentItemChanged, this, [this](QTreeWidgetItem* item) {
            if (item && item->data(0, Qt::UserRole).isValid())
            {
                mStepId = item->data(0, Qt::UserRole).toString().toStdString();
                showStep();
            }
        });
        connect(mTree, &QTreeWidget::customContextMenuRequested, this, [this](const QPoint& at) { treeMenu(at); });
        connect(mTree, &QTreeWidget::itemChanged, this, [this](QTreeWidgetItem* item) {
            if (mFilling || item->data(0, Qt::UserRole + 1).toString().isEmpty())
                return;
            // A chapter row renamed: the edit goes to its first step's chapter.
            edit({{"step", item->data(0, Qt::UserRole + 1).toString().toStdString()}, {"chapterTitle", item->text(0).toStdString()}});
        });

        auto* stepScroll = new QScrollArea(split);
        stepScroll->setFrameShape(QFrame::NoFrame);
        stepScroll->setWidgetResizable(true);
        auto* stepHolder = new QWidget(stepScroll);
        mStepLayout = new QVBoxLayout(stepHolder);
        mStepLayout->setContentsMargins(8, 0, 4, 0);
        mStepLayout->setSpacing(8);
        buildStepEditor(stepHolder);
        stepScroll->setWidget(stepHolder);
        split->addWidget(mTree);
        split->addWidget(stepScroll);
        split->setStretchFactor(1, 1);
        split->setSizes({240, 760});
        outer->addWidget(split, 1);

        mStatus = dimLabel({}, this);
        outer->addWidget(mStatus);

        mEmpty = dimLabel("No lesson draft. Record a lesson (Help > Apprentice > Record Lesson), or open one from Learn with Edit Lesson.", this);
        outer->addWidget(mEmpty);

        mPlay = new QTimer(this);
        mPlay->setInterval(100);
        connect(mPlay, &QTimer::timeout, this, [this] { playTick(); });
        mRecorderListener = learn::recorder::onChanged([this] { QTimer::singleShot(0, this, [this] { updateRerecord(); }); });
        reload();
    }

    ~EditorPanel() override { learn::recorder::removeOnChanged(mRecorderListener); }

    void reload()
    {
        learn::authoring::Draft* d = learn::authoring::current();
        mEmpty->setVisible(!d);
        for (QWidget* w : findChildren<QSplitter*>())
            w->setVisible(d != nullptr);
        for (QLineEdit* w : {mLessonTitle, mLessonId, mSummary})
            w->setEnabled(d != nullptr);
        if (!d)
            return;
        mFilling = true;
        const learn::Lesson& l = d->lesson;
        mLessonTitle->setText(qs(l.title));
        mLessonId->setText(qs(l.id));
        mSummary->setText(qs(l.summary));
        mMinutes->setValue(std::max(1, l.minutes));
        mTree->clear();
        QTreeWidgetItem* select = nullptr;
        for (const learn::Chapter& c : l.chapters)
        {
            auto* ci = new QTreeWidgetItem(mTree, {qs(c.title)});
            ci->setFlags(ci->flags() | Qt::ItemIsEditable);
            ci->setData(0, Qt::UserRole + 1, c.steps.empty() ? QString() : qs(c.steps.front().id));
            QFont f = ci->font(0);
            f.setWeight(QFont::DemiBold);
            ci->setFont(0, f);
            for (const learn::Step& s : c.steps)
            {
                const int accepted = int(std::ranges::count_if(s.checks, [](const learn::Check& k) { return k.state == "accepted"; }));
                const int suggested = int(std::ranges::count_if(s.checks, [](const learn::Check& k) { return k.state == "suggested"; }));
                QString meta = accepted ? QString("  %1 checks").arg(accepted) : QString();
                if (suggested)
                    meta += QString("  %1 to review").arg(suggested);
                auto* si = new QTreeWidgetItem(ci, {qs(s.title) + meta});
                si->setData(0, Qt::UserRole, qs(s.id));
                if (s.id == mStepId)
                    select = si;
            }
            ci->setExpanded(true);
        }
        if (!select && mTree->topLevelItemCount() && mTree->topLevelItem(0)->childCount())
            select = mTree->topLevelItem(0)->child(0);
        mFilling = false;
        if (select)
        {
            mStepId = select->data(0, Qt::UserRole).toString().toStdString();
            mTree->setCurrentItem(select);
        }
        showStep();
        loadRecording();
    }

private:
    learn::Step* step()
    {
        learn::authoring::Draft* d = learn::authoring::current();
        return d ? d->lesson.findStep(mStepId) : nullptr;
    }

    void edit(json call)
    {
        // Fields can report an edit while the panel is built or emptied, with no draft to apply it to.
        if (mFilling || !learn::authoring::current())
            return;
        if (runUi("lessonEdit", call))
            reload();
    }

    void thumbnailFromView()
    {
        learn::authoring::Draft* d = learn::authoring::current();
        if (!d)
            return;
        std::error_code ec;
        fs::create_directories(d->work, ec);
        const fs::path file = d->work / "thumbnail.png";
        if (runUi("captureView", {{"path", paths::toUtf8(file)}, {"width", 512}, {"height", 288}, {"label", false}}) &&
            runUi("lessonEdit", {{"thumbnail", paths::toUtf8(file)}}))
            mStatus->setText("Thumbnail captured. Save to keep it.");
    }

    void saveLesson(bool builtin)
    {
        json r;
        if (runUi("lessonSave", {{"builtin", builtin}}, &r))
            mStatus->setText("Saved to " + qs(r.value(builtin ? "sourceTree" : "dir", std::string())));
    }

    void buildStepEditor(QWidget* holder)
    {
        auto* form = new QFormLayout;
        form->setLabelAlignment(Qt::AlignRight);
        mStepTitle = new QLineEdit(holder);
        connect(mStepTitle, &QLineEdit::editingFinished, this, [this] { edit({{"step", mStepId}, {"title", mStepTitle->text().toStdString()}}); });
        form->addRow("Title", mStepTitle);
        mStepLayout->addLayout(form);

        mStepLayout->addWidget(heading("Instructions", holder));
        mStepText = new QPlainTextEdit(holder);
        mStepText->setPlaceholderText("What the learner does in this step. Insert hotkeys so they show the learner's own keys.");
        mStepText->setFixedHeight(90);
        mTextCommit = new QTimer(this);
        mTextCommit->setSingleShot(true);
        mTextCommit->setInterval(600);
        connect(mTextCommit, &QTimer::timeout, this, [this] {
            if (!mFilling && step())
                runUi("lessonEdit", {{"step", mStepId}, {"text", mStepText->toPlainText().toStdString()}});
            mPreview->setText(richStepText(mStepText->toPlainText().toStdString()));
        });
        connect(mStepText, &QPlainTextEdit::textChanged, this, [this] { mTextCommit->start(); });
        mStepLayout->addWidget(mStepText);
        auto* insertRow = new QHBoxLayout;
        mInsert = new QLineEdit(holder);
        mInsert->setPlaceholderText("Insert hotkey: type an action's name");
        QStringList names;
        for (const Action* a : actions::all())
            names << QString("%1  [%2]").arg(qs(a->label), qs(a->id));
        names.sort();
        auto* completer = new QCompleter(names, mInsert);
        completer->setCaseSensitivity(Qt::CaseInsensitive);
        completer->setFilterMode(Qt::MatchContains);
        mInsert->setCompleter(completer);
        connect(completer, qOverload<const QString&>(&QCompleter::activated), this, [this](const QString& picked) {
            const qsizetype open = picked.lastIndexOf('['), close = picked.lastIndexOf(']');
            if (open < 0 || close < open)
                return;
            mStepText->insertPlainText("{action:" + picked.mid(open + 1, close - open - 1) + "}");
            QTimer::singleShot(0, mInsert, [this] { mInsert->clear(); });
        });
        insertRow->addWidget(mInsert, 1);
        mStepLayout->addLayout(insertRow);
        mPreview = new QLabel(holder);
        mPreview->setWordWrap(true);
        mPreview->setTextFormat(Qt::RichText);
        controls::setRole(mPreview, "dim");
        mStepLayout->addWidget(mPreview);

        mStepLayout->addWidget(heading("Hints", holder));
        mHints = new QPlainTextEdit(holder);
        mHints->setPlaceholderText("One hint per line, shown one at a time when the learner asks. Tokens work here too.");
        mHints->setFixedHeight(54);
        mHintsCommit = new QTimer(this);
        mHintsCommit->setSingleShot(true);
        mHintsCommit->setInterval(600);
        connect(mHintsCommit, &QTimer::timeout, this, [this] {
            if (mFilling || !step())
                return;
            json hints = json::array();
            for (const QString& line : mHints->toPlainText().split('\n'))
                if (!line.trimmed().isEmpty())
                    hints.push_back(line.trimmed().toStdString());
            runUi("lessonEdit", {{"step", mStepId}, {"hints", hints}});
        });
        connect(mHints, &QPlainTextEdit::textChanged, this, [this] { mHintsCommit->start(); });
        mStepLayout->addWidget(mHints);

        mStepLayout->addWidget(heading("Show Me points at", holder));
        mTargets = new QListWidget(holder);
        mTargets->setMaximumHeight(72);
        connect(mTargets, &QListWidget::itemChanged, this, [this](QListWidgetItem* item) {
            if (!mFilling)
                edit({{"step", mStepId}, {"target", item->data(Qt::UserRole).toString().toStdString()}, {"targetAccepted", item->checkState() == Qt::Checked}});
        });
        mStepLayout->addWidget(mTargets);

        mStepLayout->addWidget(heading("Checks", holder));
        mChecks = new QVBoxLayout;
        mChecks->setSpacing(4);
        mStepLayout->addLayout(mChecks);
        auto* addCheck = pushButton("Add Check", holder, "overflow");
        addCheck->setPopupMode(QToolButton::InstantPopup);
        addCheck->setStyleSheet("QToolButton::menu-indicator { image: none; width: 0; }");
        auto* addMenu = new QMenu(addCheck);
        for (const std::string& type : learn::checks::types())
        {
            addMenu->addAction(qs(learn::checks::typeLabel(type)), [this, type] { edit({{"step", mStepId}, {"addCheck", {{"type", type}, {"params", defaultParams(type)}}}}); });
        }
        addCheck->setMenu(addMenu);
        mStepLayout->addWidget(addCheck, 0, Qt::AlignLeft);

        mStepLayout->addWidget(heading("Solution", holder));
        mReplayNote = dimLabel("Part of this step was done with interactive tools, which leave no command to replay. Do It for Me "
                               "opens the step's finished scene instead, and Verify checks that scene.",
                               holder);
        mStepLayout->addWidget(mReplayNote);
        mSolution = new QListWidget(holder);
        mSolution->setMaximumHeight(140);
        mStepLayout->addWidget(mSolution);
        auto* solutionRow = new QHBoxLayout;
        auto* trim = pushButton("Trim Ticked", holder);
        trim->setToolTip("Remove the ticked commands. Later steps are replayed to match");
        connect(trim, &QToolButton::clicked, this, [this] {
            json idx = json::array();
            for (int i = 0; i < mSolution->count(); ++i)
                if (mSolution->item(i)->checkState() == Qt::Checked)
                    idx.push_back(i);
            if (!idx.empty())
                edit({{"step", mStepId}, {"trim", idx}});
        });
        solutionRow->addWidget(trim);
        mRerecord = pushButton("Re-record Step", holder);
        mRerecord->setToolTip("Open this step's starting scene and record it again");
        connect(mRerecord, &QToolButton::clicked, this, [this] {
            if (learn::recorder::active())
            {
                if (runUi("lessonRerecord", {{"stop", true}}))
                    reload();
            }
            else
                runUi("lessonRerecord", {{"start", true}, {"step", mStepId}});
            updateRerecord();
        });
        solutionRow->addWidget(mRerecord);
        solutionRow->addStretch(1);
        mStepLayout->addLayout(solutionRow);

        mStepLayout->addWidget(heading("Watch", holder));
        auto* watch = new QHBoxLayout;
        auto* prev = new QToolButton(holder);
        prev->setIcon(icon("player-track-prev"));
        prev->setAutoRaise(true);
        prev->setToolTip("Previous checkpoint");
        connect(prev, &QToolButton::clicked, this, [this] { stepCheckpoint(-1); });
        mPlayButton = new QToolButton(holder);
        mPlayButton->setIcon(icon("player-play"));
        mPlayButton->setAutoRaise(true);
        mPlayButton->setToolTip("Play the recording from here");
        connect(mPlayButton, &QToolButton::clicked, this, [this] { togglePlay(); });
        auto* next = new QToolButton(holder);
        next->setIcon(icon("player-track-next"));
        next->setAutoRaise(true);
        next->setToolTip("Next checkpoint");
        connect(next, &QToolButton::clicked, this, [this] { stepCheckpoint(1); });
        mScrub = new QSlider(Qt::Horizontal, holder);
        mScrub->setRange(0, 1000);
        connect(mScrub, &QSlider::sliderReleased, this, [this] { seek(mScrub->value() / 10.0); });
        mTime = dimLabel("0:00", holder);
        mTime->setWordWrap(false);
        for (QWidget* w : std::initializer_list<QWidget*>{prev, mPlayButton, next})
            watch->addWidget(w);
        watch->addWidget(mScrub, 1);
        watch->addWidget(mTime);
        mStepLayout->addLayout(watch);
        mNoteText = new QLineEdit(holder);
        mNoteText->setPlaceholderText("Note at the playhead, then Enter");
        connect(mNoteText, &QLineEdit::returnPressed, this, [this] {
            const QString text = mNoteText->text().trimmed();
            if (text.isEmpty() || !learn::authoring::current() || learn::authoring::current()->recording.empty())
                return;
            if (runUi("lessonNote", {{"time", mT}, {"text", text.toStdString()}}))
                mNoteText->clear();
            loadNotes();
        });
        mStepLayout->addWidget(mNoteText);
        mNotes = new QListWidget(holder);
        mNotes->setMaximumHeight(90);
        connect(mNotes, &QListWidget::itemActivated, this, [this](QListWidgetItem* item) {
            const double t = item->data(Qt::UserRole).toDouble();
            mScrub->setValue(int(t * 10));
            seek(t);
        });
        mStepLayout->addWidget(mNotes);
        mStepLayout->addStretch(1);
    }

    QLabel* heading(const QString& text, QWidget* parent)
    {
        auto* l = new QLabel(text, parent);
        QFont f = l->font();
        f.setWeight(QFont::DemiBold);
        l->setFont(f);
        l->setContentsMargins(0, 6, 0, 0);
        return l;
    }

    void showStep()
    {
        learn::Step* s = step();
        mFilling = true;
        mStepTitle->setText(s ? qs(s->title) : QString());
        mStepText->setPlainText(s ? qs(s->text) : QString());
        mPreview->setText(s ? richStepText(s->text) : QString());
        {
            QStringList hints;
            if (s)
                for (const std::string& h : s->hints)
                    hints << qs(h);
            mHints->setPlainText(hints.join('\n'));
        }
        mTargets->clear();
        mSolution->clear();
        clearLayout(mChecks);
        if (!s)
        {
            mFilling = false;
            return;
        }
        for (const learn::Target& t : s->targets)
        {
            QString label = qs(t.label.empty() ? t.id : t.label);
            if (t.kind == "action")
                label = qs(actions::displayLabel(t.id)) + "  (" + qs(t.id) + ")";
            auto* item = new QListWidgetItem(label, mTargets);
            item->setData(Qt::UserRole, qs(t.id));
            item->setFlags(item->flags() | Qt::ItemIsUserCheckable);
            item->setCheckState(t.accepted ? Qt::Checked : Qt::Unchecked);
        }
        if (s->targets.empty())
            new QListWidgetItem("Nothing recorded to point at", mTargets);
        mReplayNote->setVisible(!s->replayable());
        for (const learn::Call& c : s->solution)
        {
            auto* item = new QListWidgetItem(qs(ops::toPython(c.command, c.call)), mSolution);
            item->setFlags(item->flags() | Qt::ItemIsUserCheckable);
            item->setCheckState(Qt::Unchecked);
        }
        for (const learn::Check& c : s->checks)
            mChecks->addWidget(checkRow(c));
        if (s->checks.empty())
            mChecks->addWidget(dimLabel("No checks: the step ticks when the learner presses Next.", this));
        mFilling = false;
    }

    QWidget* checkRow(const learn::Check& c)
    {
        auto* row = new QWidget(this);
        auto* h = new QHBoxLayout(row);
        h->setContentsMargins(0, 0, 0, 0);
        h->setSpacing(6);
        auto* seg = new QWidget(row);
        controls::setRole(seg, "segmented");
        auto* segLayout = new QHBoxLayout(seg);
        segLayout->setContentsMargins(2, 2, 2, 2);
        segLayout->setSpacing(0);
        const std::string id = c.id;
        for (auto [label, state] : {std::pair{"Use", "accepted"}, std::pair{"Skip", "rejected"}})
        {
            auto* b = new QToolButton(seg);
            b->setText(label);
            b->setCheckable(true);
            b->setChecked(c.state == state);
            controls::setRole(b, "segment");
            const std::string st = state;
            connect(b, &QToolButton::clicked, this, [this, id, st] { edit({{"step", mStepId}, {"check", id}, {"checkState", st}}); });
            segLayout->addWidget(b);
        }
        h->addWidget(seg);
        auto* name = new QLabel(qs(learn::checks::label(c)), row);
        if (c.state != "accepted")
            controls::setRole(name, "dim");
        h->addWidget(name, 1);
        // Numbers the author tunes (ranges, thresholds) as fields, low end first; names stay as recorded.
        std::vector<std::string> keys;
        for (auto& [key, value] : c.params.items())
            if (value.is_number())
                keys.push_back(key);
        std::ranges::sort(keys, [](const std::string& a, const std::string& b) {
            auto rank = [](const std::string& k) { return k == "min" ? 0 : k == "max" ? 1 : 2; };
            return rank(a) != rank(b) ? rank(a) < rank(b) : a < b;
        });
        for (const std::string& key : keys)
        {
            const json& value = c.params[key];
            auto* field = new QDoubleSpinBox(row);
            field->setRange(-1e9, 1e9);
            field->setDecimals(value.is_number_integer() ? 0 : 3);
            field->setValue(value.get<double>());
            field->setPrefix(qs(key) + " ");
            field->setAlignment(Qt::AlignRight);
            field->setMaximumWidth(130);
            const std::string k = key;
            const bool integer = value.is_number_integer();
            connect(field, &QDoubleSpinBox::editingFinished, this, [this, id, k, integer, field] {
                json v = integer ? json(int(std::lround(field->value()))) : json(field->value());
                edit({{"step", mStepId}, {"check", id}, {"checkParams", {{k, v}}}});
            });
            h->addWidget(field);
        }
        // Names the check reads (a mesh, a plug, a material) as text fields.
        for (const char* key : {"node", "plug", "material", "type"})
        {
            if (!c.params.contains(key) || !c.params[key].is_string())
                continue;
            auto* field = new QLineEdit(qs(c.params[key].get<std::string>()), row);
            field->setPlaceholderText(key);
            field->setToolTip(QString("The check's %1").arg(key));
            field->setMaximumWidth(140);
            const std::string k = key;
            connect(field, &QLineEdit::editingFinished, this, [this, id, k, field] {
                edit({{"step", mStepId}, {"check", id}, {"checkParams", {{k, field->text().toStdString()}}}});
            });
            h->addWidget(field);
        }
        return row;
    }

    /** A new check's starting params: something to tune rather than a blank. */
    json defaultParams(const std::string& type)
    {
        std::string mesh;
        if (learn::Step* s = step())
            for (const learn::Check& c : s->checks)
                if (c.params.contains("node") && c.params["node"].is_string())
                    mesh = c.params["node"];
        if (type == "faceCount")
            return {{"node", mesh}, {"min", 1}, {"max", 100000}};
        if (type == "uvStretch")
            return {{"node", mesh}, {"max", 0.25}};
        if (type == "uvOverlap")
            return {{"node", mesh}, {"maxFaces", 0}};
        if (type == "texelDensity")
            return {{"node", mesh}, {"min", 5.0}, {"max", 20.0}, {"resolution", 1024}};
        if (type == "attribute")
            return {{"plug", mesh.empty() ? std::string() : mesh + ".translateX"}, {"value", 0.0}, {"tolerance", 0.001}};
        if (type == "nodeExists")
            return {{"type", "mesh"}, {"min", 1}};
        if (type == "shape")
            return {{"node", mesh}, {"tolerance", 0.05}, {"anywhere", true}};
        if (type == "validation")
            return json::object();
        return {{"node", mesh}};
    }

    void treeMenu(const QPoint& at)
    {
        QTreeWidgetItem* item = mTree->itemAt(at);
        if (!item || !item->data(0, Qt::UserRole).isValid())
            return;
        const std::string id = item->data(0, Qt::UserRole).toString().toStdString();
        QMenu m;
        m.addAction("New Chapter Here", [this, id] { edit({{"step", id}, {"splitChapter", true}}); });
        m.addAction("Merge Into Previous Step", [this, id] { edit({{"step", id}, {"mergeStep", true}}); });
        m.addAction("Delete Step", [this, id] { edit({{"step", id}, {"deleteStep", true}}); })
            ->setToolTip("The steps after it are replayed from the step before");
        m.addAction("Merge Chapter Into Previous", [this, id] { edit({{"step", id}, {"mergeChapter", true}}); });
        m.exec(mTree->viewport()->mapToGlobal(at));
    }

    void updateRerecord()
    {
        const bool recording = learn::recorder::active();
        mRerecord->setText(recording ? "Use This Take" : "Re-record Step");
    }

    // Watch: the recording the draft came from.
    void loadRecording()
    {
        mRec.reset();
        learn::authoring::Draft* d = learn::authoring::current();
        if (!d || d->recording.empty())
            return;
        try
        {
            mRec = learn::replay::load(d->recording);
        }
        catch (const std::exception&)
        {
            return;
        }
        mScrub->setRange(0, std::max(1, int(mRec->duration * 10)));
        loadNotes();
        if (learn::Step* s = step())
            mScrub->setValue(int(s->startTime * 10));
    }

    void loadNotes()
    {
        mNotes->clear();
        learn::authoring::Draft* d = learn::authoring::current();
        if (!d || d->recording.empty())
            return;
        for (const learn::replay::Note& n : learn::replay::notes(d->recording))
        {
            auto* item = new QListWidgetItem(QString("%1:%2  %3  (%4)")
                                                 .arg(int(n.time) / 60)
                                                 .arg(int(n.time) % 60, 2, 10, QChar('0'))
                                                 .arg(qs(n.text), qs(n.author)),
                                             mNotes);
            item->setData(Qt::UserRole, n.time);
        }
    }

    void seek(double t)
    {
        if (!mRec)
            return;
        std::string err;
        if (!learn::replay::seek(*mRec, t, &err))
            mStatus->setText(qs(err));
        mT = t;
        mTime->setText(QString("%1:%2").arg(int(t) / 60).arg(int(t) % 60, 2, 10, QChar('0')));
    }

    void stepCheckpoint(int dir)
    {
        if (!mRec || mRec->checkpoints.empty())
            return;
        int i = mRec->checkpointAt(mT);
        i = std::clamp(i + dir, 0, int(mRec->checkpoints.size()) - 1);
        const double t = mRec->checkpoints[i].time;
        mScrub->setValue(int(t * 10));
        seek(t);
    }

    void togglePlay()
    {
        if (!mRec)
            return;
        if (mPlay->isActive())
            mPlay->stop();
        else
        {
            seek(mScrub->value() / 10.0);
            mPlay->start();
        }
        mPlayButton->setIcon(icon(mPlay->isActive() ? "player-pause" : "player-play"));
    }

    void playTick()
    {
        const double next = mT + 0.1;
        std::string err;
        if (!learn::replay::run(mRec->commandsBetween(mT, next), nullptr, &err))
        {
            mStatus->setText(qs(err));
            mPlay->stop();
        }
        mT = next;
        mScrub->setValue(int(mT * 10));
        mTime->setText(QString("%1:%2").arg(int(mT) / 60).arg(int(mT) % 60, 2, 10, QChar('0')));
        if (mT >= mRec->duration)
        {
            mPlay->stop();
            mPlayButton->setIcon(icon("player-play"));
        }
    }

    QLineEdit* mLessonTitle;
    QLineEdit* mLessonId;
    QLineEdit* mSummary;
    QSpinBox* mMinutes;
    QTreeWidget* mTree;
    QVBoxLayout* mStepLayout;
    QLineEdit* mStepTitle;
    QPlainTextEdit* mStepText;
    QTimer* mTextCommit;
    QLineEdit* mInsert;
    QLabel* mPreview;
    QPlainTextEdit* mHints;
    QTimer* mHintsCommit;
    QListWidget* mTargets;
    QVBoxLayout* mChecks;
    QListWidget* mSolution;
    QLabel* mReplayNote;
    QToolButton* mRerecord;
    QToolButton* mPlayButton;
    QSlider* mScrub;
    QLabel* mTime;
    QLineEdit* mNoteText;
    QListWidget* mNotes;
    QLabel* mStatus;
    QLabel* mEmpty;
    QTimer* mPlay;
    std::optional<learn::replay::Recording> mRec;
    double mT = 0.0;
    std::string mStepId;
    bool mFilling = false;
    int mRecorderListener = 0;
};
} // namespace

QString richStepText(const std::string& text)
{
    const QString key = themeColor("button").name();
    QString out;
    size_t at = 0;
    auto plain = [](std::string_view s) {
        QString t = QString::fromUtf8(s.data(), qsizetype(s.size())).toHtmlEscaped();
        // **bold**, the one emphasis lesson text has.
        static const QRegularExpression bold("\\*\\*([^*]+)\\*\\*");
        t.replace(bold, "<b>\\1</b>");
        t.replace("\n", "<br>");
        return t;
    };
    for (const learn::tokens::Token& t : learn::tokens::parse(text))
    {
        out += plain(std::string_view(text).substr(at, t.begin - at));
        if (t.kind == "action")
        {
            const Action* a = actions::find(t.arg);
            const QString label = qs(a ? actions::displayLabel(a->id) : t.arg).toHtmlEscaped();
            const QString hotkey = Hotkeys::get().keyFor(a ? a->id : t.arg);
            out += "<b>" + label + "</b>";
            if (!hotkey.isEmpty())
                out += QString(" <span style=\"background-color:%1;\">&nbsp;%2&nbsp;</span>").arg(key, hotkey.toHtmlEscaped());
        }
        else
            out += "<b>" + qs(learn::tokens::render(text.substr(t.begin, t.end - t.begin))).toHtmlEscaped() + "</b>";
        at = t.end;
    }
    out += plain(std::string_view(text).substr(at));
    return out;
}

void refreshStep()
{
    if (auto* p = dynamic_cast<StepPanel*>(gStep.data()))
        p->refresh();
}

void nextHint()
{
    panels::show(kStepDock);
    if (auto* p = dynamic_cast<StepPanel*>(gStep.data()))
        p->nextHint();
}

void showMe()
{
    if (auto* p = dynamic_cast<StepPanel*>(gStep.data()))
        p->showNext();
}

void refreshEditor()
{
    if (auto* p = dynamic_cast<EditorPanel*>(gEditor.data()))
        p->reload();
}

void registerPanels()
{
    panels::add({.id = kStepDock,
                 .title = "Lesson",
                 .create = [](QWidget* p) -> QWidget* {
                     auto* w = new StepPanel(p);
                     gStep = w;
                     return w;
                 },
                 .area = Qt::RightDockWidgetArea,
                 .icon = "list-check",
                 .open = false,
                 .docs = "apprentice"});
    panels::add({.id = kRecordingDock,
                 .title = "Recording",
                 .create = [](QWidget* p) -> QWidget* { return new RecordingPanel(p); },
                 .area = Qt::RightDockWidgetArea,
                 .icon = "player-record",
                 .open = false,
                 .docs = "apprentice?id=record-a-lesson"});
    panels::add({.id = kHubDock,
                 .title = "Learn",
                 .create = [](QWidget* p) -> QWidget* {
                     auto* w = new HubPanel(p);
                     gHub = w;
                     return w;
                 },
                 .area = Qt::RightDockWidgetArea,
                 .icon = "school",
                 .open = false,
                 .floatFirst = true,
                 .floatWidth = 720,
                 .floatHeight = 560,
                 .docs = "apprentice"});
    panels::add({.id = kEditorDock,
                 .title = "Lesson Editor",
                 .create = [](QWidget* p) -> QWidget* {
                     auto* w = new EditorPanel(p);
                     gEditor = w;
                     return w;
                 },
                 .area = Qt::RightDockWidgetArea,
                 .icon = "pencil",
                 .open = false,
                 .floatFirst = true,
                 .floatWidth = 1100,
                 .floatHeight = 720,
                 .docs = "apprentice?id=record-a-lesson",
                 .ownColumn = true});
}
} // namespace lila::ui::apprenticePanels
