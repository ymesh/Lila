#pragma once

#include "core/Export.h"
#include "core/Registry.h"
#include "ui/Owner.h"

#include <qnamespace.h>

#include <cstdint>
#include <functional>
#include <string>

class QDockWidget;
class QWidget;

namespace lila::ui
{
/** Dock object names for the API reference and terminal panels. */
inline constexpr const char* kApiReferenceDock = "apiReference";
inline constexpr const char* kTerminalDock = "terminal";
inline constexpr const char* kReferenceEditorDock = "referenceEditor";
inline constexpr const char* kScriptEditorDock = "scriptEditor";

/** Registers "window.apiReference", "window.scriptEditor", "window.terminal", "window.referenceEditor", "window.displayLayers" (plus the layers.* actions) and "window.undoHistory". They do nothing until a dock hook is set. */
LILA_UI_API void registerPanelActions();

/** How a dock is shown: the main window raises the QDockWidget with that object name. */
LILA_UI_API void setShowDockHook(std::function<void(const char* dockName)> showDock);

/** How the window.* panel actions show a dock, or tuck it away when it is already showing. */
LILA_UI_API void setToggleDockHook(std::function<void(const char* dockName)> toggleDock);

/**
 * Dockable panels (Maya's workspaceControl). The main window makes a dock for every registered panel, Lila's own
 * included, and adds or removes docks as panels come and go, so an extension's panel docks, tabs, collapses and saves
 * with layouts like any other.
 */
namespace panels
{
struct Panel
{
    std::string id;    // the dock's object name, which layouts and the window state save it under
    std::string title;
    /** Makes the content; parent is the main window. Called once per dock. */
    std::function<QWidget*(QWidget* parent)> create;
    Qt::DockWidgetArea area = Qt::RightDockWidgetArea;
    std::string icon; // Tabler name, for the collapsed sidebar tab
    bool open = true; // shown when the dock is first made
    /** Runs on the new dock: split or tabify it with docks made before it, give it a title bar. */
    std::function<void(QDockWidget*)> place;
    /** An action that shows or tucks away the panel, registered with it under the same owner; empty for none. */
    std::string toggleAction;
    /** Extra search words for the toggle action. */
    std::vector<std::string> keywords;
    /**
     * Opens as a floating window, floatWidth x floatHeight and centred on the main window, whatever a saved layout says, until the
     * user docks it themselves; from then on it opens wherever they put it.
     */
    bool floatFirst = false;
    /** A viewport tool's palette: only its tool shows it, so a restored window state or layout leaves it closed. */
    bool toolPalette = false;
    /** The size floatFirst opens it at. */
    int floatWidth = 1000;
    int floatHeight = 750;
    /** A docs page ("topology", "essentials?id=filter-the-outliner") for a help button in the dock's title bar, comma-separated for a menu of several; empty for none. */
    std::string docs;
    /** A wide editor: docked at the side, it takes a full-height column of its own beside the channel box, like the UV Editor. */
    bool ownColumn = false;
};

LILA_UI_API Registry<Panel>& registry();
/** Adds or replaces. */
LILA_UI_API void add(Panel p, std::string owner = kLilaOwner);
/** Owned by the extension and removed with its dock when it unloads. toggleAction defaults to "window.<id>". */
LILA_UI_API uint64_t add(ext::Context& ctx, Panel p);
LILA_UI_API bool remove(const std::string& id);

/** Shows and raises the panel's dock, through the window's dock hook. */
LILA_UI_API void show(const std::string& id);
/** Shows the panel, or tucks it away when it is showing. */
LILA_UI_API void toggle(const std::string& id);
/** For a floatFirst panel the user has never docked: floats the dock, sized and centred. Called as a dock is revealed. */
LILA_UI_API void floatUnplaced(QDockWidget* dock);
/** Floats the dock at a comfortable size, centred on the main window. */
LILA_UI_API void placeFloating(QDockWidget* dock);
/** A floating tool palette's first showing: sized to its content beside the cursor. Later showings leave it where the user put it. */
LILA_UI_API void placeToolPalette(QDockWidget* dock);
/** The toolPalette panels whose docks under window are showing. */
LILA_UI_API std::vector<std::string> shownToolPalettes(QWidget* window);
/** Hides every toolPalette panel's dock under window but those in keep. Called after a window state or layout is restored. */
LILA_UI_API void hideToolPalettes(QWidget* window, const std::vector<std::string>& keep = {});
/** A dock property: the dock sizes itself to its content, so a small floating size is not misplaced. */
inline constexpr const char* kOwnSizeProperty = "lilaOwnSize";
/** A floating dock too small to use (unless it has kOwnSizeProperty), or with its title bar off every screen. */
LILA_UI_API bool floatingMisplaced(const QDockWidget* dock);
} // namespace panels
} // namespace lila::ui
