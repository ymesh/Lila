#pragma once

#include <qnamespace.h>

#include <functional>

namespace lila::ui
{
/**
 * Hears the mouse wheel while a QDrag runs. Windows' drag loop keeps wheel messages from widgets, so this listens
 * below it from construction until the dragging button is released or it is destroyed. Does nothing on other platforms.
 */
class DragWheel
{
public:
    /** onWheel gets the wheel's angle delta and returns true to use the event up. */
    explicit DragWheel(std::function<bool(int delta)> onWheel, Qt::MouseButton button = Qt::MiddleButton);
    ~DragWheel();
    DragWheel(const DragWheel&) = delete;
    DragWheel& operator=(const DragWheel&) = delete;
};
} // namespace lila::ui
