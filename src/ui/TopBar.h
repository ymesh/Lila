#pragma once

#include "ui/IconBars.h"

#include <QWidget>

#include <functional>

class QAction;
class QMenuBar;
class QToolButton;

namespace lila::ui
{
class LayoutTabs;

/**
 * The right part of the menu bar row: the layout tabs centred on the window (right of the menus when they would meet, one menu
 * button when there is no room for them), then the folder name, the
 * mode (when more than one is installed), a chip naming a pinned menu set, extensions' items (the "topBar" icon bar), the command search and
 * Send to Unreal.
 */
class TopBar : public QWidget
{
public:
    TopBar(QMenuBar* bar, LayoutTabs* layoutTabs, QWidget* folder, QWidget* modes, iconBars::StateFn state, QWidget* parent);
    ~TopBar() override;

    /** Minimize, maximize and close at the right end, for when Lila draws the window's title bar. */
    void setWindowButtons(bool show);
    QToolButton* maximizeButton() const { return mMax; }
    /** Whether a point on the bar (the bar's coordinates) is empty space that drags the window. */
    bool isEmptySpace(QPoint at) const;

    /** Sizes the bar to the room the menus leave; call when the menus shown change. */
    void relayout();
    QSize sizeHint() const override;

protected:
    bool eventFilter(QObject* watched, QEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;
    void moveEvent(QMoveEvent* event) override;

private:
    void refreshPin();
    void refreshUnreal();
    void refreshMaximize();
    /** The room the tabs need beside the row: they always fit between the menus and the right-hand controls. */
    int tabsReserve() const;
    /** The menu titles' width, counting the rows shown says to (the row and its index in the bar). */
    int menusWidth(const std::function<bool(const QAction*, size_t)>& shown) const;
    /** The width of the widest menu set's menus. */
    int widestMenus() const;
    void placeTabs();

    QMenuBar* mBar;
    QToolButton* mPin = nullptr;
    QToolButton* mUnreal = nullptr;
    QToolButton* mSearch = nullptr;
    QWidget* mFolder = nullptr;
    QWidget* mModes = nullptr;
    LayoutTabs* mTabs = nullptr;
    QWidget* mItems = nullptr;
    QWidget* mWindowButtons = nullptr;
    QToolButton* mMin = nullptr;
    QToolButton* mMax = nullptr;
    QToolButton* mClose = nullptr;
    bool mConnected = false;
    int mWidth = 0;
    /** The icon bar's size hint at the last relayout: its overflow showing or hiding items leaves it unchanged. */
    QSize mItemsHint;
    int mPrefListener = 0;
};
} // namespace lila::ui
