#pragma once

#include "core/Export.h"

#include "scene/Graph.h"

#include <QString>

#include <cstdint>
#include <vector>

class QMenu;

/**
 * The per-object states an outliner row shows and edits: visibility, lock, template and the rest. Each is a row icon, or
 * only a right-click menu item, as its preference says. A row still shows the icon of a menu-only state that is on.
 */
namespace lila::ui::outlinerStates
{
enum class Id
{
    Visibility,
    Lock,
    Template,
    Isolate,
    BoundingBox,
    Smooth,
    CastShadows,
    ReceiveShadows,
    Renderable,
    Timelapse,
    Count,
};
inline constexpr int kCount = int(Id::Count);

/** How a state reads on a row. On means changed from the default: hidden, locked, casting no shadows. */
enum class Value
{
    None, // the node doesn't have the state
    Off,
    On,
    Inherited, // from an ancestor or a display layer
};

struct Def
{
    Id id;
    const char* key;      // in prefs and action ids
    const char* label;    // the menu item and the preference
    const char* iconOff;
    const char* iconOn;
    bool icon;            // whether it has a row icon by default
    bool checkedWhenOff;  // the menu item is checked while the state is off (Visible, Cast Shadows)
};

LILA_UI_API const Def& def(Id id);
LILA_UI_API std::string prefKey(Id id);
/** Whether the state has a column of its own on every row. */
LILA_UI_API bool shownAsIcon(Id id);
/** Whether a column's icon shows while its state is off, not only under the cursor. The eye always shows. */
LILA_UI_API bool showOffIcons();

LILA_UI_API Value valueOf(scene::Graph& g, scene::NodeId id, Id state);
/** Every state's value, two bits each, as a row stores them. */
LILA_UI_API uint32_t packed(scene::Graph& g, scene::NodeId id);
inline Value unpack(uint32_t bits, Id state) { return Value((bits >> (2 * int(state))) & 3u); }

/** Turns a state on or off for the objects, as one undo step. */
LILA_UI_API void set(Id state, const std::vector<scene::NodeId>& ids, bool on);

/** A row's icons from right to left: the columns, then the menu-only states that are on. -1 for a column the row leaves empty. */
LILA_UI_API std::vector<int> slots(uint32_t bits);

/** The tooltip of a row's icon: the state, where it is inherited from, and what a click does. */
LILA_UI_API QString tooltip(scene::Graph& g, scene::NodeId id, Id state);

/** The states as checkable items for the right-click menu. */
LILA_UI_API void fillMenu(QMenu* menu, const std::vector<scene::NodeId>& targets);

/** The "outliner.icon.<key>" toggles in state order, then the Always Show Icons toggle. */
LILA_UI_API std::vector<std::string> iconActions();
LILA_UI_API void registerActions();
} // namespace lila::ui::outlinerStates
