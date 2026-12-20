#pragma once

#include "core/Export.h"

class QWidget;

namespace lila::ui
{
/**
 * Help > Release Notes: every release in the docs' changelog, versions grouped by month on the left and each release's
 * changes, updates before fixes, on the right. One window, raised if already open; opens the docs page when there is
 * no local changelog.
 */
LILA_UI_API void showReleaseNotes(QWidget* parent);
} // namespace lila::ui
