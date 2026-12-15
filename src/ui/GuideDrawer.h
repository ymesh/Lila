#pragma once

#include "core/Export.h"

#include <string>

class QMainWindow;

/**
 * The Guide drawer: a button at the foot of the tool box opens a panel that slides out beside it, listing what to use
 * for a piece of work (guide::Goal) by area, with search. A goal lists its tools in order; Show points at each one's
 * button in the real UI. Until the Guide has been opened once, a light sweeps round the button every few seconds while
 * the user is idle.
 */
namespace lila::ui::guideDrawer
{
/** Loads Lila's goals, adds the tool box button, the drawer and the help.guide action. */
LILA_UI_API void install(QMainWindow* window);

LILA_UI_API void open();
LILA_UI_API void close();
LILA_UI_API void toggle();
LILA_UI_API bool isOpen();
/** Opens the drawer at a goal's page. False when no goal has that id. */
LILA_UI_API bool openGoal(const std::string& id);

/**
 * Points at the button that runs `action`: opens `panel` (or applies `layout`) when no button exists yet, reveals its
 * dock, tab and collapsed section, scrolls it into view and rings it. Falls back to opening its menu, then to a message
 * naming where it can be run from.
 */
LILA_UI_API void showAction(const std::string& action, const std::string& panel = {}, const std::string& layout = {});
} // namespace lila::ui::guideDrawer
