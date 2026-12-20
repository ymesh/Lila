#pragma once

#include "core/Export.h"

#include <vector>

class QAction;
class QMenu;

namespace lila::ui::menuColumns
{
/** A QMenu property: wrap into columns once the menu runs past this many rows, even when it fits the screen. */
inline constexpr const char* kMaxRowsProperty = "lilaMenuMaxRows";

/**
 * Lays a menu that is too tall for the space below it out in columns, each starting at a section, so it opens below the
 * menu bar without scrolling. Qt draws, navigates and tears off the menu as usual; only where its columns break changes.
 */
LILA_UI_API void install();

/** Lays out one open menu now. install() calls it when a menu shows. */
LILA_UI_API void layout(QMenu* menu);

/** The blank actions layout() puts before a column break, which menu readers such as tear-offs skip. */
LILA_UI_API bool isSpacer(const QAction* a);

/**
 * Packs groups of item heights into columns no taller than limit, whole groups first. Returns the index of the item
 * each column after the first starts at, counted across every group. A group taller than limit is split between items.
 */
LILA_UI_API std::vector<int> pack(const std::vector<std::vector<int>>& groups, int limit);
} // namespace lila::ui::menuColumns
