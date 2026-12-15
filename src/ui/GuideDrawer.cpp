#include "ui/GuideDrawer.h"

#include "core/PrefStore.h"
#include "ui/Actions.h"
#include "ui/Apprentice.h"
#include "ui/BorderSweep.h"
#include "ui/Controls.h"
#include "ui/DocsUi.h"
#include "ui/Guide.h"
#include "ui/Icons.h"
#include "ui/Layouts.h"
#include "ui/Panels.h"
#include "ui/Theme.h"
#include "ui/ToolBox.h"
#include "ui/ViewportToast.h"

#include <QAbstractButton>
#include <QAction>
#include <QApplication>
#include <QCursor>
#include <QDockWidget>
#include <QElapsedTimer>
#include <QFrame>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMainWindow>
#include <QMenu>
#include <QMenuBar>
#include <QPainter>
#include <QPainterPath>
#include <QPointer>
#include <QPropertyAnimation>
#include <QScrollArea>
#include <QScrollBar>
#include <QStackedWidget>
#include <QStatusBar>
#include <QTabWidget>
#include <QTimer>
#include <QToolBar>
#include <QToolButton>
#include <QVBoxLayout>
#include <QVariantAnimation>

#include <algorithm>
#include <cmath>
#include <map>

namespace lila::ui::guideDrawer
{
namespace
{
constexpr int kWidth = 360;
/** How long after the last key, click or wheel the user counts as busy, holding the button's sweep back. */
constexpr qint64 kBusyMs = 1500;

QPointer<QMainWindow> gWindow;

bool opened()
{
    return PrefStore::get().value<bool>("general", guide::kOpenedPref, false);
}

QString qs(const std::string& s)
{
    return QString::fromStdString(s);
}

QFont scaled(QFont f, qreal by, QFont::Weight weight)
{
    if (f.pointSizeF() > 0)
        f.setPointSizeF(f.pointSizeF() * by);
    f.setWeight(weight);
    return f;
}

/** Remembers when the user last pressed a key, a mouse button or turned the wheel. */
class InputClock : public QObject
{
public:
    InputClock() : QObject(qApp)
    {
        mClock.start();
        qApp->installEventFilter(this);
    }
    // Not QApplication::mouseButtons(): it can stay set after a native window drag, which would hold the sweep for good.
    bool busy() const { return mClock.elapsed() < kBusyMs; }

protected:
    bool eventFilter(QObject* o, QEvent* e) override
    {
        switch (e->type())
        {
        case QEvent::KeyPress:
        case QEvent::MouseButtonPress:
        case QEvent::Wheel:
            mClock.restart();
            break;
        default:
            break;
        }
        return QObject::eventFilter(o, e);
    }

private:
    QElapsedTimer mClock;
};

/** A ring pulsing round a widget, drawn over its window, so "it's here" reads even on a small button. */
class Spotlight : public QWidget
{
public:
    explicit Spotlight(QWidget* target) : QWidget(target->window()), mTarget(target)
    {
        setAttribute(Qt::WA_TransparentForMouseEvents);
        setAttribute(Qt::WA_NoSystemBackground);
        place();
        mAnim.setStartValue(0.0);
        mAnim.setEndValue(3.0);
        mAnim.setDuration(1800);
        connect(&mAnim, &QVariantAnimation::valueChanged, this, [this](const QVariant& v) {
            mT = v.toReal();
            place();
            update();
        });
        connect(&mAnim, &QVariantAnimation::finished, this, &QObject::deleteLater);
        mAnim.start();
        raise();
        show();
    }

protected:
    void paintEvent(QPaintEvent*) override
    {
        // Three pulses, each easing in and out, the ring widening a little as it fades.
        const qreal phase = mT - std::floor(mT);
        const qreal strength = std::sin(phase * M_PI);
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        QColor c = themeColor("brightText");
        const qreal grow = 2.0 * phase;
        const QRectF ring = QRectF(rect()).adjusted(kPad - grow, kPad - grow, -kPad + grow, -kPad + grow);
        c.setAlphaF(float(0.3 * strength));
        p.setPen(QPen(c, 5));
        p.drawRoundedRect(ring, 6, 6);
        c.setAlphaF(float(0.95 * strength));
        p.setPen(QPen(c, 2));
        p.drawRoundedRect(ring, 6, 6);
    }

private:
    static constexpr int kPad = 6;

    void place()
    {
        if (!mTarget || !mTarget->isVisible())
        {
            hide();
            return;
        }
        const QPoint at = mTarget->mapTo(parentWidget(), QPoint(0, 0));
        setGeometry(QRect(at, mTarget->size()).adjusted(-2 * kPad, -2 * kPad, 2 * kPad, 2 * kPad));
    }

    QPointer<QWidget> mTarget;
    QVariantAnimation mAnim;
    qreal mT = 0;
};

/** One goal in a list: its title over a one-line summary, and its area on the right in search results. */
class GoalRow : public QAbstractButton
{
public:
    GoalRow(const guide::Goal& goal, const QString& area, QWidget* parent)
        : QAbstractButton(parent), mTitle(qs(goal.title)), mSummary(qs(goal.summary)), mArea(area)
    {
        setCursor(Qt::PointingHandCursor);
        setFocusPolicy(Qt::StrongFocus);
        setToolTip(mSummary);
        setAccessibleName(mTitle);
        setAttribute(Qt::WA_Hover);
        QSizePolicy policy(QSizePolicy::Expanding, QSizePolicy::Fixed);
        policy.setHeightForWidth(true);
        setSizePolicy(policy);
    }

    bool hasHeightForWidth() const override { return true; }
    int heightForWidth(int width) const override { return 10 + titleHeight() + summaryRect(width).height() + (mSummary.isEmpty() ? 0 : 2); }
    QSize sizeHint() const override { return {kWidth - 24, heightForWidth(kWidth - 24)}; }

protected:
    void paintEvent(QPaintEvent*) override
    {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        if (isDown() || underMouse() || hasFocus())
        {
            p.setPen(Qt::NoPen);
            p.setBrush(themeColor(isDown() ? "checked" : "hover"));
            p.drawRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5), 6, 6);
        }
        const QRect inner = rect().adjusted(10, 5, -10, -5);
        QFont title = scaled(font(), 1.0, QFont::Medium);
        QFontMetrics tm(title);
        int right = inner.right();
        if (!mArea.isEmpty())
        {
            p.setFont(font());
            p.setPen(themeColor("dimText"));
            const int w = fontMetrics().horizontalAdvance(mArea);
            p.drawText(QRect(right - w, inner.top(), w, tm.height()), Qt::AlignRight | Qt::AlignVCenter, mArea);
            right -= w + 8;
        }
        p.setFont(title);
        p.setPen(themeColor("text"));
        p.drawText(QRect(inner.left(), inner.top(), right - inner.left(), tm.height()), Qt::AlignLeft | Qt::AlignVCenter,
                   tm.elidedText(mTitle, Qt::ElideRight, right - inner.left()));
        if (!mSummary.isEmpty())
        {
            p.setFont(font());
            p.setPen(themeColor("dimText"));
            p.drawText(summaryRect(width()).translated(inner.left(), inner.top() + tm.height() + 2), Qt::AlignLeft | Qt::TextWordWrap, mSummary);
        }
    }

private:
    int titleHeight() const { return QFontMetrics(scaled(font(), 1.0, QFont::Medium)).height(); }
    /** The summary wrapped to the row's width, at most two lines. */
    QRect summaryRect(int width) const
    {
        if (mSummary.isEmpty())
            return {};
        const int w = std::max(40, width - 20);
        const QRect r = fontMetrics().boundingRect(QRect(0, 0, w, 1000), Qt::TextWordWrap, mSummary);
        return QRect(0, 0, w, std::min(r.height(), 2 * fontMetrics().lineSpacing()));
    }

    QString mTitle, mSummary, mArea;
};

QToolButton* flatButton(const char* iconName, const QString& tip, QWidget* parent)
{
    auto* b = new QToolButton(parent);
    b->setIcon(icon(iconName));
    b->setIconSize(QSize(16, 16));
    b->setToolTip(tip);
    b->setAutoRaise(true);
    b->setCursor(Qt::PointingHandCursor);
    return b;
}

QToolButton* pushButton(const QString& text, const char* iconName, QWidget* parent)
{
    auto* b = new QToolButton(parent);
    b->setText(text);
    if (iconName)
    {
        b->setIcon(icon(iconName));
        b->setIconSize(QSize(16, 16));
        b->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    }
    b->setCursor(Qt::PointingHandCursor);
    controls::setRole(b, "push");
    return b;
}

bool inside(QWidget* w, QWidget* ancestor)
{
    for (; w; w = w->parentWidget())
        if (w == ancestor)
            return true;
    return false;
}

class Drawer;
Drawer* gDrawer = nullptr;
QPointer<QToolButton> gButton;
QPointer<BorderSweep> gSweep;

class Drawer : public QFrame
{
public:
    // An owned tool window: the viewport is a native surface that paints over any child widget.
    explicit Drawer(QMainWindow* window)
        : QFrame(window, Qt::Tool | Qt::FramelessWindowHint | Qt::NoDropShadowWindowHint), mWindow(window)
    {
        setObjectName("guideDrawer");
        setAttribute(Qt::WA_StyledBackground);
        setStyleSheet(themedStyleSheet("#guideDrawer { background: #303030; border-right: 1px solid #262626; }"));
        setFocusPolicy(Qt::StrongFocus);
        hide();

        auto* v = new QVBoxLayout(this);
        v->setContentsMargins(12, 10, 8, 8);
        v->setSpacing(8);

        auto* header = new QHBoxLayout;
        header->setSpacing(2);
        auto* title = new QLabel("Guide", this);
        title->setFont(scaled(font(), 1.15, QFont::DemiBold));
        header->addWidget(title);
        header->addStretch(1);
        mPin = flatButton("pin", "Keep open while you work", this);
        mPin->setCheckable(true);
        mPin->setChecked(PrefStore::get().value<bool>("general", "/guide/pinned", false));
        mPin->setIcon(icon(mPin->isChecked() ? "pinned" : "pin"));
        connect(mPin, &QToolButton::toggled, this, [this](bool on) {
            mPin->setIcon(icon(on ? "pinned" : "pin"));
            PrefStore::get().set("general", "/guide/pinned", on);
        });
        header->addWidget(mPin);
        auto* closeButton = flatButton("x", "Close (Esc)", this);
        connect(closeButton, &QToolButton::clicked, this, [] { guideDrawer::close(); });
        header->addWidget(closeButton);
        v->addLayout(header);

        mSearch = new QLineEdit(this);
        mSearch->setPlaceholderText("What are you making?");
        mSearch->setClearButtonEnabled(true);
        mSearch->addAction(icon("search"), QLineEdit::LeadingPosition);
        mSearch->installEventFilter(this);
        connect(mSearch, &QLineEdit::textChanged, this, [this] { showList(); });
        connect(mSearch, &QLineEdit::returnPressed, this, [this] {
            if (!mFirstResult.empty())
                showGoal(mFirstResult);
        });
        v->addWidget(mSearch);

        mPages = new QStackedWidget(this);
        mListScroll = scrollPage();
        mGoalScroll = scrollPage();
        mPages->addWidget(mListScroll);
        mPages->addWidget(mGoalScroll);
        v->addWidget(mPages, 1);

        mGoalsListener = guide::goals().addListener([this](RegistryChange, const std::string&, const std::string&) { scheduleRefresh(); });
        mAreasListener = guide::areas().addListener([this](RegistryChange, const std::string&, const std::string&) { scheduleRefresh(); });
        mActionsListener = actions::registry().addListener([this](RegistryChange, const std::string&, const std::string&) { scheduleRefresh(); });
        window->installEventFilter(this);
        qApp->installEventFilter(this);
    }

    ~Drawer() override
    {
        guide::goals().removeListener(mGoalsListener);
        guide::areas().removeListener(mAreasListener);
        actions::registry().removeListener(mActionsListener);
        gDrawer = nullptr;
    }

    void openDrawer()
    {
        if (!opened())
            PrefStore::get().set("general", guide::kOpenedPref, true);
        if (gSweep)
            gSweep->stop();
        const std::string layout = layouts::current();
        if (layout != mLayoutAtOpen || mExpanded.empty())
        {
            mLayoutAtOpen = layout;
            // A new layout opens on its own area, so the list starts at the work in hand.
            if (std::string area = guide::areaForLayout(layout); !area.empty())
            {
                mExpanded.clear();
                mExpanded[area] = true;
            }
            else if (mExpanded.empty())
                if (auto all = guide::sortedAreas(); !all.empty())
                    mExpanded[all.front()->id] = true;
        }
        refresh();
        if (!isVisible())
            mShift = 0;
        place();
        if (isVisible())
        {
            mSearch->setFocus();
            return;
        }
        setWindowOpacity(0.0);
        show();
        raise();
        activateWindow();
        // Slides in from the tool box edge as it fades up.
        auto* anim = new QPropertyAnimation(this, "windowOpacity", this);
        anim->setDuration(150);
        anim->setStartValue(0.0);
        anim->setEndValue(1.0);
        auto* slide = new QPropertyAnimation(this, "pos", this);
        slide->setDuration(150);
        slide->setEasingCurve(QEasingCurve::OutCubic);
        slide->setStartValue(pos() - QPoint(16, 0));
        slide->setEndValue(pos());
        anim->start(QAbstractAnimation::DeleteWhenStopped);
        slide->start(QAbstractAnimation::DeleteWhenStopped);
        mSearch->setFocus();
        syncButton();
    }

    void closeDrawer()
    {
        hide();
        syncButton();
    }

    bool goal(const std::string& id)
    {
        if (!guide::goals().find(id))
            return false;
        openDrawer();
        showGoal(id);
        return true;
    }

    /**
     * Panels dock beside the tool box in most layouts, under the drawer. When the target is covered, the drawer moves
     * past the panel holding it, or closes when there is no room for it there.
     */
    void stepAsideFrom(QWidget* target)
    {
        const QRect mine(mapToGlobal(QPoint(0, 0)), size());
        if (!mine.intersects(QRect(target->mapToGlobal(QPoint(0, 0)), target->size())))
            return;
        QWidget* holder = target;
        for (QWidget* w = target; w && w != mWindow; w = w->parentWidget())
            if (qobject_cast<QDockWidget*>(w) || w->isWindow())
                holder = w;
        const int right = mWindow->mapFromGlobal(holder->mapToGlobal(QPoint(holder->width(), 0))).x() + 1;
        if (right + width() > mWindow->width() - 200)
            return guideDrawer::close();
        mShift = right - mColumnLeft;
        auto* slide = new QPropertyAnimation(this, "pos", this);
        slide->setDuration(150);
        slide->setEasingCurve(QEasingCurve::OutCubic);
        slide->setEndValue(QPoint(mWindow->mapToGlobal(QPoint(right, 0)).x(), y()));
        slide->start(QAbstractAnimation::DeleteWhenStopped);
    }

    void place()
    {
        QRect column;
        auto* box = mWindow->findChild<QToolBar*>("toolBox", Qt::FindDirectChildrenOnly);
        if (box && box->isVisible())
            column = QRect(box->geometry().right() + 1, box->geometry().top(), kWidth, box->geometry().height());
        else
        {
            const int top = mWindow->menuWidget() ? mWindow->menuWidget()->geometry().bottom() + 1 : 0;
            const int bottom = mWindow->statusBar() && mWindow->statusBar()->isVisible() ? mWindow->statusBar()->geometry().top() : mWindow->height();
            column = QRect(0, top, kWidth, bottom - top);
        }
        mColumnLeft = column.left();
        setGeometry(QRect(mWindow->mapToGlobal(column.topLeft()), column.size()).translated(mShift, 0));
    }

protected:
    bool eventFilter(QObject* o, QEvent* e) override
    {
        if (o == mWindow && (e->type() == QEvent::Resize || e->type() == QEvent::Move || e->type() == QEvent::LayoutRequest) && isVisible())
            place();
        if (o == mSearch && e->type() == QEvent::KeyPress)
        {
            auto* k = static_cast<QKeyEvent*>(e);
            if (k->key() == Qt::Key_Escape)
            {
                escape();
                return true;
            }
            if (k->key() == Qt::Key_Down)
            {
                focusNextChild();
                return true;
            }
        }
        if (e->type() == QEvent::MouseButtonPress && isVisible() && !mPin->isChecked())
            clickAway(static_cast<QMouseEvent*>(e));
        return QFrame::eventFilter(o, e);
    }

    void keyPressEvent(QKeyEvent* e) override
    {
        if (e->key() == Qt::Key_Escape)
        {
            escape();
            return;
        }
        QFrame::keyPressEvent(e);
    }

private:
    void clickAway(QMouseEvent* e)
    {
        QWidget* hit = QApplication::widgetAt(e->globalPosition().toPoint());
        if (!hit)
            return;
        // Only a click in the viewport closes it: clicks in panels are usually the steps the drawer is pointing at.
        if (hit->window() != mWindow || inside(hit, this) || !mWindow->centralWidget() || !inside(hit, mWindow->centralWidget()))
            return;
        guideDrawer::close();
    }

    void escape()
    {
        if (mPages->currentIndex() == 1)
        {
            showList();
            mSearch->setFocus();
            return;
        }
        if (!mSearch->text().isEmpty())
        {
            mSearch->clear();
            return;
        }
        guideDrawer::close();
    }

    QScrollArea* scrollPage()
    {
        auto* scroll = new QScrollArea(this);
        scroll->setWidgetResizable(true);
        scroll->setFrameShape(QFrame::NoFrame);
        scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        scroll->setStyleSheet("QScrollArea { background: transparent; border: none; } QScrollArea > QWidget > QWidget { background: transparent; }");
        scroll->viewport()->setAutoFillBackground(false);
        return scroll;
    }

    QWidget* freshPage(QScrollArea* scroll, QVBoxLayout*& v)
    {
        auto* page = new QWidget;
        page->setAutoFillBackground(false);
        v = new QVBoxLayout(page);
        v->setContentsMargins(0, 0, 4, 0);
        v->setSpacing(2);
        if (QWidget* old = scroll->takeWidget())
            old->deleteLater();
        scroll->setWidget(page);
        return page;
    }

    void scheduleRefresh()
    {
        if (mRefreshQueued)
            return;
        mRefreshQueued = true;
        QTimer::singleShot(0, this, [this] {
            mRefreshQueued = false;
            if (isVisible())
                refresh();
        });
    }

    void refresh()
    {
        if (mPages->currentIndex() == 1 && guide::goals().find(mGoal))
            showGoal(mGoal);
        else
            showList();
    }

    void showList()
    {
        mPages->setCurrentIndex(0);
        QVBoxLayout* v = nullptr;
        QWidget* page = freshPage(mListScroll, v);
        mFirstResult.clear();
        const std::string query = mSearch->text().trimmed().toStdString();
        if (!query.empty())
        {
            const std::vector<const guide::Goal*> hits = guide::search(query);
            for (const guide::Goal* g : hits)
            {
                const guide::Area* a = guide::areas().find(g->area);
                v->addWidget(goalRow(*g, a ? qs(a->title) : QString(), page));
            }
            if (!hits.empty())
                mFirstResult = hits.front()->id;
            else
            {
                auto* none = new QLabel(QString("Nothing in the Guide for \"%1\". Search the menus or the docs instead.").arg(qs(query)), page);
                none->setWordWrap(true);
                none->setContentsMargins(4, 6, 4, 6);
                controls::setRole(none, "hint");
                v->addWidget(none);
                auto* row = new QHBoxLayout;
                row->setSpacing(6);
                auto* menus = pushButton("Search Menus", "search", page);
                connect(menus, &QToolButton::clicked, this, [] { actions::run(nlohmann::json("window.searchMenus")); });
                auto* docsButton = pushButton("Docs", "book", page);
                connect(docsButton, &QToolButton::clicked, this, [] { docs::open(); });
                row->addWidget(menus);
                row->addWidget(docsButton);
                row->addStretch(1);
                v->addLayout(row);
            }
            v->addStretch(1);
            return;
        }
        for (const guide::Area* a : guide::sortedAreas())
        {
            const std::vector<const guide::Goal*> goals = guide::goalsIn(a->id);
            if (goals.empty())
                continue;
            auto* header = new QToolButton(page);
            header->setText(qs(a->title));
            header->setCheckable(true);
            header->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
            header->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
            header->setIconSize(QSize(14, 14));
            header->setFont(scaled(font(), 1.0, QFont::DemiBold));
            controls::setRole(header, "sectionHeader");
            const bool open = mExpanded[a->id];
            header->setChecked(open);
            header->setIcon(icon(open ? "chevron-down" : "chevron-right"));
            v->addSpacing(4);
            v->addWidget(header);
            auto* body = new QWidget(page);
            auto* bv = new QVBoxLayout(body);
            bv->setContentsMargins(0, 0, 0, 4);
            bv->setSpacing(0);
            for (const guide::Goal* g : goals)
                bv->addWidget(goalRow(*g, {}, body));
            body->setVisible(open);
            v->addWidget(body);
            const std::string id = a->id;
            connect(header, &QToolButton::toggled, this, [this, header, body, id](bool on) {
                mExpanded[id] = on;
                body->setVisible(on);
                header->setIcon(icon(on ? "chevron-down" : "chevron-right"));
            });
        }
        v->addStretch(1);
    }

    GoalRow* goalRow(const guide::Goal& g, const QString& area, QWidget* parent)
    {
        auto* row = new GoalRow(g, area, parent);
        const std::string id = g.id;
        connect(row, &QAbstractButton::clicked, this, [this, id] { QTimer::singleShot(0, this, [this, id] { showGoal(id); }); });
        return row;
    }

    void showGoal(const std::string& id)
    {
        const guide::Goal* g = guide::goals().find(id);
        if (!g)
            return showList();
        mGoal = id;
        mPages->setCurrentIndex(1);
        QVBoxLayout* v = nullptr;
        QWidget* page = freshPage(mGoalScroll, v);
        v->setSpacing(6);

        const guide::Area* area = guide::areas().find(g->area);
        auto* back = new QToolButton(page);
        back->setText(area ? qs(area->title) : QString("Back"));
        back->setIcon(icon("chevron-left"));
        back->setIconSize(QSize(14, 14));
        back->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
        back->setToolTip("Back to the list (Esc)");
        back->setCursor(Qt::PointingHandCursor);
        controls::setRole(back, "overflow");
        connect(back, &QToolButton::clicked, this, [this] { QTimer::singleShot(0, this, [this] { showList(); }); });
        auto* backRow = new QHBoxLayout;
        backRow->addWidget(back);
        backRow->addStretch(1);
        v->addLayout(backRow);

        auto* title = new QLabel(qs(g->title), page);
        title->setFont(scaled(font(), 1.3, QFont::DemiBold));
        title->setWordWrap(true);
        title->setContentsMargins(4, 0, 4, 0);
        v->addWidget(title);
        if (!g->summary.empty())
        {
            auto* summary = new QLabel(qs(g->summary), page);
            summary->setWordWrap(true);
            summary->setContentsMargins(4, 0, 4, 0);
            controls::setRole(summary, "dim");
            v->addWidget(summary);
        }

        auto* buttons = new QHBoxLayout;
        buttons->setSpacing(6);
        buttons->setContentsMargins(4, 2, 4, 2);
        if (!g->layout.empty() && layouts::find(g->layout) && layouts::current() != g->layout)
        {
            auto* use = pushButton(QString("Use %1 Layout").arg(qs(g->layout)), "layout-2", page);
            use->setToolTip(QString("Switch to the %1 layout, which has this work's panels open").arg(qs(g->layout)));
            const std::string layout = g->layout;
            connect(use, &QToolButton::clicked, this, [this, layout, use] {
                actions::run(nlohmann::json("layout.apply." + layout));
                use->hide();
                place();
            });
            buttons->addWidget(use);
        }
        if (!g->docs.empty())
        {
            auto* read = pushButton("Docs", "book", page);
            read->setToolTip(QString("Open %1 in the docs (Shift+click for the browser)").arg(qs(docs::pageTitle(g->docs))));
            const std::string docsPage = g->docs;
            connect(read, &QToolButton::clicked, this, [docsPage] { docs::open(docsPage); });
            buttons->addWidget(read);
        }
        buttons->addStretch(1);
        v->addLayout(buttons);

        const std::vector<std::string> missing = guide::missingActions(*g);
        if (!missing.empty())
        {
            const QString what = g->extension.empty() ? QString("Some of these tools aren't loaded.")
                                                      : QString("Needs the %1 extension.").arg(qs(g->extension));
            auto* note = new QLabel(what, page);
            note->setWordWrap(true);
            note->setContentsMargins(4, 2, 4, 0);
            controls::setRole(note, "hint");
            v->addWidget(note);
            if (actions::find("window.extensionManager"))
            {
                auto* manager = pushButton("Extension Manager", "puzzle", page);
                connect(manager, &QToolButton::clicked, this, [] { actions::run(nlohmann::json("window.extensionManager")); });
                auto* row = new QHBoxLayout;
                row->setContentsMargins(4, 0, 4, 0);
                row->addWidget(manager);
                row->addStretch(1);
                v->addLayout(row);
            }
        }

        v->addSpacing(6);
        int n = 0;
        for (const guide::Step& s : g->steps)
            v->addWidget(stepRow(*g, s, ++n, page));
        v->addStretch(1);
        mGoalScroll->verticalScrollBar()->setValue(0);
    }

    QWidget* stepRow(const guide::Goal& g, const guide::Step& s, int n, QWidget* parent)
    {
        const bool present = actions::find(s.action) != nullptr;
        auto* row = new QWidget(parent);
        auto* h = new QHBoxLayout(row);
        h->setContentsMargins(4, 4, 0, 6);
        h->setSpacing(10);
        auto* number = new QLabel(QString::number(n), row);
        number->setAlignment(Qt::AlignRight | Qt::AlignTop);
        number->setFixedWidth(14);
        number->setFont(scaled(font(), 1.0, QFont::DemiBold));
        controls::setRole(number, "dim");
        h->addWidget(number, 0, Qt::AlignTop);

        auto* text = new QVBoxLayout;
        text->setSpacing(1);
        auto* name = new QLabel(qs(guide::stepLabel(s)), row);
        name->setFont(scaled(font(), 1.0, QFont::Medium));
        name->setWordWrap(true);
        name->setEnabled(present);
        if (present)
            name->setToolTip(qs(actions::tooltip(s.action)));
        text->addWidget(name);
        if (!s.why.empty())
        {
            auto* why = new QLabel(qs(s.why), row);
            why->setWordWrap(true);
            controls::setRole(why, "dim");
            text->addWidget(why);
        }
        h->addLayout(text, 1);

        auto* show = pushButton("Show", nullptr, row);
        show->setEnabled(present);
        show->setToolTip(present ? QString("Point at %1 in the window").arg(name->text()) : QString("Not loaded"));
        const std::string action = s.action, panel = s.panel.empty() ? g.panel : s.panel, layout = g.layout;
        connect(show, &QToolButton::clicked, this, [action, panel, layout] { showAction(action, panel, layout); });
        h->addWidget(show, 0, Qt::AlignTop);
        if (!s.docs.empty())
            h->addWidget(docs::helpButton(s.docs, row), 0, Qt::AlignTop);
        return row;
    }

    void syncButton()
    {
        if (gButton)
            gButton->setChecked(isVisible());
    }

    QMainWindow* mWindow;
    QToolButton* mPin;
    QLineEdit* mSearch;
    QStackedWidget* mPages;
    QScrollArea* mListScroll;
    QScrollArea* mGoalScroll;
    std::map<std::string, bool> mExpanded;
    std::string mGoal;
    std::string mFirstResult;
    std::string mLayoutAtOpen;
    bool mRefreshQueued = false;
    /** How far the drawer has stepped aside from the tool box for a Show; back to 0 each time it opens. */
    int mShift = 0;
    int mColumnLeft = 0;
    int mGoalsListener = 0;
    int mAreasListener = 0;
    int mActionsListener = 0;
};

// ---- Show ----

/** Buttons that run the action, visible ones first, then those in docked panels. The drawer's own never count. */
std::vector<QAbstractButton*> buttonsFor(const std::string& action)
{
    std::vector<QAbstractButton*> out;
    const QString id = qs(action);
    for (QWidget* w : QApplication::allWidgets())
    {
        auto* b = qobject_cast<QAbstractButton*>(w);
        if (!b || b->property(controls::kActionProperty).toString() != id || (gDrawer && inside(b, gDrawer)))
            continue;
        out.push_back(b);
    }
    auto rank = [](QAbstractButton* b) {
        if (b->isVisible())
            return 0;
        for (QWidget* w = b; w; w = w->parentWidget())
            if (qobject_cast<QDockWidget*>(w))
                return 1;
        return 2;
    };
    std::ranges::stable_sort(out, [&](QAbstractButton* a, QAbstractButton* b) { return rank(a) < rank(b); });
    return out;
}

/** Opens what hides the button: its dock, the tab it sits on and any collapsed section above it. */
void reveal(QWidget* target)
{
    for (QWidget* w = target; w; w = w->parentWidget())
    {
        QWidget* parent = w->parentWidget();
        if (auto* dock = qobject_cast<QDockWidget*>(w); dock && !dock->objectName().isEmpty())
            panels::show(dock->objectName().toStdString());
        if (parent)
            if (auto* tabs = qobject_cast<QTabWidget*>(parent->parentWidget()); tabs && tabs->indexOf(w) >= 0)
                tabs->setCurrentWidget(w);
        if (w->isHidden() && parent)
            for (QObject* sibling : parent->children())
                if (auto* header = qobject_cast<QToolButton*>(sibling);
                    header && header->property("role").toString() == "sectionHeader" && header->isCheckable() && !header->isChecked())
                    header->setChecked(true);
    }
}

void ensureVisible(QWidget* target)
{
    for (QWidget* w = target->parentWidget(); w; w = w->parentWidget())
        if (auto* scroll = qobject_cast<QScrollArea*>(w); scroll && scroll->widget() && inside(target, scroll->widget()))
            scroll->ensureWidgetVisible(target, 16, 32);
}

/** The chain of menu rows from the menu bar to the row that runs the action. */
bool menuPath(QMenu* menu, const QString& id, std::vector<QAction*>& path)
{
    for (QAction* a : menu->actions())
    {
        if (a->isSeparator())
            continue;
        if (a->data().toString() == id && !a->menu())
        {
            path.push_back(a);
            return true;
        }
        if (a->menu())
        {
            path.push_back(a);
            if (menuPath(a->menu(), id, path))
                return true;
            path.pop_back();
        }
    }
    return false;
}

QString pathText(QAction* top, const std::vector<QAction*>& rows)
{
    QStringList parts{top->text().remove('&')};
    for (QAction* a : rows)
        parts << a->text().remove('&');
    return parts.join(QString::fromUtf8(" › "));
}

/** Highlights each row once its menu is up, opening the submenus along the way. */
void highlightRows(QPointer<QMenu> menu, std::vector<QAction*> rows, size_t i)
{
    QTimer::singleShot(60, qApp, [menu, rows, i] {
        if (!menu || !menu->isVisible() || i >= rows.size())
            return;
        QAction* row = rows[i];
        menu->setActiveAction(row);
        if (QMenu* sub = row->menu())
        {
            sub->popup(menu->mapToGlobal(menu->actionGeometry(row).topRight()));
            highlightRows(sub, rows, i + 1);
        }
    });
}

bool showInMenus(const std::string& action)
{
    if (!gWindow || !gWindow->menuBar())
        return false;
    QMenuBar* bar = gWindow->menuBar();
    for (QAction* top : bar->actions())
    {
        if (!top->menu())
            continue;
        std::vector<QAction*> rows;
        if (!menuPath(top->menu(), qs(action), rows))
            continue;
        viewportToast::showActive(pathText(top, rows), 4000);
        QMenu* menu = top->menu();
        const QRect at = top->isVisible() && bar->isVisible() ? bar->actionGeometry(top) : QRect();
        const QPoint where = at.isValid() ? bar->mapToGlobal(at.bottomLeft()) : (gButton ? gButton->mapToGlobal(QPoint(gButton->width(), 0)) : QCursor::pos());
        menu->popup(where);
        highlightRows(menu, rows, 0);
        return true;
    }
    return false;
}

void pointAt(QWidget* target)
{
    reveal(target);
    QPointer<QWidget> t = target;
    QTimer::singleShot(80, qApp, [t] {
        if (!t)
            return;
        ensureVisible(t);
        QTimer::singleShot(30, qApp, [t] {
            if (!t || !t->isVisible())
                return;
            if (gDrawer && gDrawer->isVisible())
                gDrawer->stepAsideFrom(t);
            new Spotlight(t);
        });
    });
}

bool inDock(QWidget* w)
{
    for (; w; w = w->parentWidget())
        if (qobject_cast<QDockWidget*>(w))
            return true;
    return false;
}

/**
 * Stage 0 looks for the button, opening the goal's panel when there is none; stage 1 applies the goal's layout; stage 2
 * takes any button there is, then the menus, then says where to find it.
 */
void tryShow(const std::string& action, const std::string& panel, const std::string& layout, int stage)
{
    const std::vector<QAbstractButton*> found = buttonsFor(action);
    // A hidden button outside every dock (a tool palette not up, a closed dialog) can't be revealed from here.
    if (!found.empty() && (found.front()->isVisible() || inDock(found.front()) || stage >= 2))
        return pointAt(found.front());
    auto next = [=](int delayMs) { QTimer::singleShot(delayMs, qApp, [=] { tryShow(action, panel, layout, stage + 1); }); };
    if (stage == 0)
    {
        if (!panel.empty())
            panels::show(panel);
        return next(panel.empty() ? 0 : 120);
    }
    if (stage == 1)
    {
        if (!layout.empty() && layouts::current() != layout && layouts::find(layout))
        {
            actions::run(nlohmann::json("layout.apply." + layout));
            if (gDrawer)
                gDrawer->place();
            return next(250);
        }
        return next(0);
    }
    if (showInMenus(action))
        return;
    const Action* a = actions::find(action);
    viewportToast::showActive(QString("%1 has no button or menu row here. Run it from Search Menus (Ctrl+T).").arg(a ? qs(a->label) : qs(action)),
                              4000);
}

QToolButton* makeButton(QToolBar* box)
{
    auto* b = new QToolButton(box);
    b->setObjectName("guideButton");
    b->setIcon(icon("compass"));
    b->setIconSize(QSize(toolBox::kIconSize, toolBox::kIconSize));
    b->setCheckable(true);
    b->setAutoRaise(true);
    b->setToolTip(qs(actions::tooltip("help.guide")));
    b->setStyleSheet(themedStyleSheet(R"(
        QToolButton#guideButton { border: none; border-radius: 4px; padding: 3px; }
        QToolButton#guideButton:hover { background: #4a4a4a; }
        QToolButton#guideButton:checked { background: #5c5c5c; }
    )"));
    QObject::connect(b, &QToolButton::clicked, b, [b] {
        toggle();
        b->setChecked(isOpen());
    });
    return b;
}
} // namespace

void install(QMainWindow* window)
{
    gWindow = window;
    guide::loadBuiltins();
    actions::add({.id = "help.guide",
                  .label = "Guide",
                  .category = "Help",
                  .run = [] { toggle(); },
                  .doc = "Pick what you want to make and the Guide lists the tools for it in order. Show points at each tool in the window.",
                  .python = "lila.ui.run_action(\"help.guide\")",
                  .checked = [] { return isOpen(); },
                  .icon = "compass",
                  .keywords = {"learn", "how do i", "what next", "where", "tutorial", "help", "toolkit", "find tool", "getting started"}});
    gDrawer = new Drawer(window);
    if (auto* box = window->findChild<QToolBar*>("toolBox", Qt::FindDirectChildrenOnly))
    {
        gButton = makeButton(box);
        box->addWidget(gButton);
        if (!opened())
        {
            static InputClock* clock = new InputClock;
            gSweep = new BorderSweep(gButton, {.delayMs = 2000, .durationMs = 1300, .radius = 4, .repeatMs = 2500, .hold = [] {
                                                   return clock->busy() || (gDrawer && gDrawer->isVisible()) || !gButton || !gButton->isVisible() ||
                                                          apprentice::learnSweepPending();
                                               }});
        }
    }
}

void open()
{
    if (gDrawer)
        gDrawer->openDrawer();
}

void close()
{
    if (gDrawer)
        gDrawer->closeDrawer();
}

void toggle()
{
    if (isOpen())
        close();
    else
        open();
}

bool isOpen()
{
    return gDrawer && gDrawer->isVisible();
}

bool openGoal(const std::string& id)
{
    return gDrawer && gDrawer->goal(id);
}

void showAction(const std::string& action, const std::string& panel, const std::string& layout)
{
    tryShow(action, panel, layout, 0);
}
} // namespace lila::ui::guideDrawer
