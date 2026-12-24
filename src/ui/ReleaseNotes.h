#pragma once

#include "core/Export.h"

class QPainter;
class QPointF;
class QString;
class QWidget;

namespace lila::ui
{
/**
 * Help > Release Notes: every release in the docs' changelog, versions grouped by month on the left and each release's
 * changes, updates before fixes, on the right. One window, raised if already open; opens the docs page when there is
 * no local changelog.
 */
LILA_UI_API void showReleaseNotes(QWidget* parent);

/** A change's bullet: a solid dot for an update, a ring for a fix, so the two also read apart with no hue. */
void paintChangeMark(QPainter& p, const QPointF& center, bool fix);

/** Fills $update, $fix and their $updateSoft and $fixSoft backgrounds in a style sheet. The hues stay in Monotone. */
void replaceChangeColors(QString& sheet);
} // namespace lila::ui
