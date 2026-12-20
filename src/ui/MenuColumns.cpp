#include "ui/MenuColumns.h"

#include <QAbstractButton>
#include <QAction>
#include <QApplication>
#include <QEvent>
#include <QMenu>
#include <QMenuBar>
#include <QPointer>
#include <QScreen>
#include <QStyle>
#include <QWidgetAction>

#include <algorithm>

namespace lila::ui::menuColumns
{
namespace
{
constexpr const char* kSpacerProp = "lilaMenuColumnSpacer";
constexpr const char* kSizeProp = "lilaMenuColumnSize";

/** Where the menu may start: below its menu bar entry, or the screen's top for any other menu. */
int topLimit(QMenu* menu, const QRect& screen)
{
    for (QObject* o : menu->menuAction()->associatedObjects())
        if (auto* bar = qobject_cast<QMenuBar*>(o))
        {
            const QRect at = bar->actionGeometry(menu->menuAction());
            if (at.isValid())
                return std::max(screen.top(), bar->mapToGlobal(at.bottomLeft()).y() + 1);
        }
    return screen.top();
}

std::vector<QAction*> shown(QMenu* menu)
{
    std::vector<QAction*> out;
    for (QAction* a : menu->actions())
        if (a->isVisible() && !isSpacer(a))
            out.push_back(a);
    return out;
}

void removeSpacers(QMenu* menu)
{
    for (QAction* a : menu->actions())
        if (isSpacer(a))
        {
            menu->removeAction(a);
            a->deleteLater();
        }
    menu->setProperty(kSizeProp, QVariant());
}

QWidgetAction* addSpacer(QMenu* menu, QAction* before)
{
    auto* a = new QWidgetAction(menu);
    auto* w = new QWidget;
    w->setAttribute(Qt::WA_TransparentForMouseEvents);
    w->setFocusPolicy(Qt::NoFocus);
    w->setFixedSize(1, 0);
    a->setDefaultWidget(w);
    a->setEnabled(false);
    a->setProperty(kSpacerProp, true);
    menu->insertAction(before, a);
    return a;
}

void setSpacerHeight(QWidgetAction* spacer, int h)
{
    spacer->defaultWidget()->setFixedHeight(h);
    // A changed action makes the menu lay its items out again.
    spacer->setVisible(false);
    spacer->setVisible(true);
}

/**
 * Grows the spacer until the item after it starts the next column. Qt breaks a column only where the screen runs out, so
 * the spacer fills the rest of its column; the menu is then cut off below its tallest real column.
 */
void fitSpacer(QMenu* menu, QWidgetAction* spacer, QAction* prev, QAction* next, int most)
{
    int lo = 0, hi = most;
    while (lo < hi)
    {
        const int mid = (lo + hi) / 2;
        setSpacerHeight(spacer, mid);
        if (menu->actionGeometry(next).x() > menu->actionGeometry(prev).x())
            hi = mid;
        else
            lo = mid + 1;
    }
    setSpacerHeight(spacer, lo);
}

class Watcher : public QObject
{
public:
    using QObject::QObject;

    bool eventFilter(QObject* o, QEvent* e) override
    {
        const QEvent::Type t = e->type();
        if (t != QEvent::Show && t != QEvent::Hide && t != QEvent::Resize)
            return false;
        auto* menu = qobject_cast<QMenu*>(o);
        if (!menu || mBusy)
            return false;
        mBusy = true;
        if (t == QEvent::Show)
            layout(menu);
        else if (t == QEvent::Hide)
            removeSpacers(menu);
        else if (QVariant want = menu->property(kSizeProp); want.isValid() && menu->size() != want.toSize())
            menu->resize(want.toSize());
        mBusy = false;
        return false;
    }

private:
    bool mBusy = false;
};
} // namespace

bool isSpacer(const QAction* a) { return a && a->property(kSpacerProp).toBool(); }

std::vector<int> pack(const std::vector<std::vector<int>>& groups, int limit)
{
    std::vector<int> breaks;
    int used = 0, index = 0;
    for (const std::vector<int>& g : groups)
    {
        int h = 0;
        for (int v : g)
            h += v;
        if (used > 0 && used + h > limit)
        {
            breaks.push_back(index);
            used = 0;
        }
        for (int v : g)
        {
            if (used > 0 && used + v > limit)
            {
                breaks.push_back(index);
                used = 0;
            }
            used += v;
            ++index;
        }
    }
    return breaks;
}

void layout(QMenu* menu)
{
    removeSpacers(menu);
    const std::vector<QAction*> items = shown(menu);
    if (items.size() < 2 || !menu->screen())
        return;
    const QRect screen = menu->screen()->availableGeometry();
    const int top = topLimit(menu, screen);
    QStyle* st = menu->style();
    const int frame = st->pixelMetric(QStyle::PM_MenuPanelWidth, nullptr, menu) + st->pixelMetric(QStyle::PM_MenuVMargin, nullptr, menu);
    const int bottomPad = frame + menu->contentsMargins().bottom();

    // Item heights don't depend on the column, so the first item's top is where every column starts.
    std::vector<std::vector<int>> groups;
    int total = 0;
    for (QAction* a : items)
    {
        if (groups.empty() || a->isSeparator())
            groups.emplace_back();
        const int h = menu->actionGeometry(a).height();
        groups.back().push_back(h);
        total += h;
    }
    const int start = menu->actionGeometry(items.front()).top();
    int limit = screen.bottom() + 1 - top - start - bottomPad;
    const int rows = menu->property(kMaxRowsProperty).toInt();
    if (auto row = std::find_if(items.begin(), items.end(), [](QAction* a) { return !a->isSeparator(); }); rows > 0 && row != items.end())
    {
        limit = std::min(limit, rows * menu->actionGeometry(*row).height());
    }
    if (limit <= 0 || total <= limit)
        return;
    // A button's menu Qt opened above the button keeps its bottom on the button once it shrinks.
    int anchorBottom = -1;
    if (auto* button = qobject_cast<QAbstractButton*>(menu->parentWidget()))
        if (const int buttonTop = button->mapToGlobal(QPoint(0, 0)).y(); menu->geometry().top() < buttonTop)
            anchorBottom = buttonTop - 1;

    const std::vector<int> breaks = pack(groups, limit);
    for (int b : breaks)
    {
        QAction* next = items[size_t(b)];
        QWidgetAction* spacer = addSpacer(menu, next);
        fitSpacer(menu, spacer, items[size_t(b) - 1], next, screen.height());
    }

    // Cut the menu off below its tallest real column: the spacers fill the rest down to the screen's edge.
    int bottom = 0;
    for (QAction* a : items)
        bottom = std::max(bottom, menu->actionGeometry(a).bottom() + 1);
    const QSize size(menu->sizeHint().width(), bottom + bottomPad);
    menu->setProperty(kSizeProp, size);
    QPoint at = menu->pos();
    if (anchorBottom >= 0)
        at.setY(anchorBottom + 1 - size.height());
    at.setY(std::clamp(at.y(), top, std::max(top, screen.bottom() + 1 - size.height())));
    at.setX(std::clamp(at.x(), screen.left(), std::max(screen.left(), screen.right() + 1 - size.width())));
    menu->setGeometry(QRect(at, size));
}

void install()
{
    static QPointer<Watcher> watcher;
    if (!watcher && qApp)
    {
        watcher = new Watcher(qApp);
        qApp->installEventFilter(watcher);
    }
}
} // namespace lila::ui::menuColumns
