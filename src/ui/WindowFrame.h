#pragma once

#include "core/Export.h"

#include <QtGlobal>

#include <functional>

class QByteArray;
class QPoint;
class QWidget;
class QMainWindow;

/**
 * Lila's own title bar on Windows: the system caption is removed and the menu bar row stands in for it, while the window
 * keeps its native frame (Snap, Snap Layouts, Aero Shake, edge resize, shadow, Win+arrows).
 */
namespace lila::ui::windowFrame
{
/** True uses the system title bar instead of Lila's. */
inline constexpr const char* kSystemTitleBarPref = "/ui/systemTitleBar";

struct Hooks
{
    /** Window-local logical point: true where a press drags the window (empty menu bar space). */
    std::function<bool(QPoint)> isCaption;
    /** The maximize button, which answers as the system's so Windows 11 shows Snap Layouts over it. */
    std::function<QWidget*()> maximizeButton;
};

/** Whether Lila can draw its own title bar on this platform. */
LILA_UI_API bool supported();

/** Turns Lila's title bar on or off for the window; call again when the window's state, screen or the pref changes. */
LILA_UI_API void apply(QMainWindow* window, bool custom, Hooks hooks);

/** Whether Lila's title bar is on for the window. */
LILA_UI_API bool active(const QMainWindow* window);

/** The window's nativeEvent: hit testing for the caption, top edge and maximize button. */
LILA_UI_API bool nativeEvent(QMainWindow* window, const QByteArray& eventType, void* message, qintptr* result);
} // namespace lila::ui::windowFrame
