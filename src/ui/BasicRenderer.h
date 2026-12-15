#pragma once

#include "core/Export.h"

class QMainWindow;
class QMenu;
class QString;
class QWidget;

namespace lila::ui
{
/**
 * Choosing between the full renderer and Basic, and getting back what a GPU driver crash turned off. Every switch
 * restarts Lila, the normal way, so unsaved work is asked about first.
 */
namespace basicRenderer
{
/** Basic is what first-run setup suggests: the driver crashed, or it is an integrated GPU with an old driver. */
LILA_UI_API bool recommended();
/** Whether running with this choice needs a restart. */
LILA_UI_API bool needsRestart(bool basic);
/** Stores the choice for the next start. Full also lifts the block a driver crash left, so it is tried again. */
LILA_UI_API void choose(bool basic);
/** Closes Lila, asking to save, and reopens it on the same scene. False when the close was cancelled. */
LILA_UI_API bool restart();

/** Opens the new Lila restart() asked for. Call last: the MCP port and the GPU must be free by then. */
LILA_UI_API void relaunchIfAsked();
/** Asks whether to restart now for a changed setting. True for Restart Now; Later leaves it to the next start. */
LILA_UI_API bool askRestart(QWidget* parent, const QString& what);

/** The one-time dialog on the first start after a driver crash selected Basic. True when Lila is restarting. */
LILA_UI_API bool explainCrash(QMainWindow* window);
/** The status bar chip, shown while anything is off because of Basic or a driver crash. */
LILA_UI_API void install(QMainWindow* window);
LILA_UI_API void registerActions();
/** Adds the switch between full and Basic to a viewport's Renderer menu. */
LILA_UI_API void addMenuItem(QMenu* menu);
} // namespace basicRenderer
} // namespace lila::ui
