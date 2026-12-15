#pragma once

class QMainWindow;

namespace lila::ui
{
/**
 * Drops the copy of its dock state a window that opened maximized keeps until its size settles. Restoring another state
 * frees the items that copy points to, and Qt would still lay them out. Call before QMainWindow::restoreState.
 */
void forgetRestoredState(QMainWindow* window);
} // namespace lila::ui
